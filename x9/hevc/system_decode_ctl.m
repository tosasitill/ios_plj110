// SPDX-License-Identifier: MIT
// Read-only client for authorized local images and unprotected video.
#import <AVFoundation/AVFoundation.h>
#include "system_decode.h"
#import "system_render_probe.h"
#include <time.h>

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static int preview(NSURL *url, PLJ110RenderProbe *probe)
{
    uint64_t start = now();
    CGImageRef image = PLJ110SystemCopyHEIFPreview((__bridge CFURLRef)url,4096);
    if (!image) { fprintf(stderr,"ImageIO: no HEIF primary preview\n"); return 1; }
    if (probe) {
        BOOL ok = [probe drawImage:image];
        CGImageRelease(image);
        return ok ? 0 : 1;
    }
    size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image);
    // Exercise the decoded pixels without writing an output photo.
    uint8_t luma[32*32] = {0};
    CGColorSpaceRef grey = CGColorSpaceCreateDeviceGray();
    if (!grey) { CGImageRelease(image); return 1; }
    CGContextRef ctx = CGBitmapContextCreate(luma,32,32,8,32,grey,(CGBitmapInfo)kCGImageAlphaNone);
    CGColorSpaceRelease(grey);
    if (!ctx) { CGImageRelease(image); return 1; }
    CGContextDrawImage(ctx,CGRectMake(0,0,32,32),image);
    uint64_t elapsed = now() - start;
    CGContextRelease(ctx);
    CGImageRelease(image);
    unsigned lo=255, hi=0;
    for (size_t i=0; i<sizeof(luma); ++i) {
        if (luma[i]<lo) lo=luma[i];
        if (luma[i]>hi) hi=luma[i];
    }
    printf("ImageIO primary=%zux%zu grey=%u..%u draw_ms=%.3f\n",w,h,lo,hi,elapsed/1e6);
    return 0;
}

static int movie(NSURL *url, bool software, PLJ110RenderProbe *probe)
{
    uint64_t start = now(), first = 0, warm = 0, worst = 0;
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
    dispatch_semaphore_t loaded = dispatch_semaphore_create(0);
    __block AVAssetTrack *track = nil;
    [asset loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray<AVAssetTrack *> *tracks, NSError *error) {
        if (!error) track = tracks.firstObject;
        dispatch_semaphore_signal(loaded);
    }];
    if (dispatch_semaphore_wait(loaded,dispatch_time(DISPATCH_TIME_NOW,15*NSEC_PER_SEC))) return 1;
    if (!track || asset.hasProtectedContent) {
        fprintf(stderr,"AVFoundation: missing video track or protected content\n");
        return 1;
    }
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:NULL];
    AVAssetReaderTrackOutput *output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:nil];
    if (![reader canAddOutput:output]) return 1;
    [reader addOutput:output];
    if (![reader startReading]) return 1;
    VTDecompressionSessionRef session = NULL;
    unsigned count=0;
    OSStatus e = 0;
    while (!e) @autoreleasepool {
        CMSampleBufferRef sample = [output copyNextSampleBuffer];
        if (!sample) break;
        if (CMSampleBufferGetNumSamples(sample) == 0) { CFRelease(sample); continue; }
        if (!session) e = PLJ110SystemCreateHEVC(CMSampleBufferGetFormatDescription(sample),software,&session);
        CVPixelBufferRef pixel = NULL;
        uint64_t t = now();
        if (!e) e = PLJ110SystemCopyHEVCFrame(session,sample,&pixel);
        uint64_t elapsed = now()-t;
        CFRelease(sample);
        if (e) break;
        if (probe) {
            if (![probe drawPixel:pixel]) e = kVTVideoDecoderBadDataErr;
            else if (!count) {
                OSType f = CVPixelBufferGetPixelFormatType(pixel);
                first = now()-start;
                printf("render_input=%c%c%c%c\n",(char)(f>>24),(char)(f>>16),(char)(f>>8),(char)f);
            }
        } else {
            CVPixelBufferLockFlags lock = kCVPixelBufferLock_ReadOnly;
            if (CVPixelBufferLockBaseAddress(pixel,lock)) e = kVTVideoDecoderBadDataErr;
            else {
                const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pixel,0);
                if (!y || CVPixelBufferGetPlaneCount(pixel)!=2 || !CVPixelBufferGetBaseAddressOfPlane(pixel,1))
                    e = kVTVideoDecoderBadDataErr;
                else if (!count) {
                    OSType f = CVPixelBufferGetPixelFormatType(pixel);
                    first = now() - start;
                    size_t w = CVPixelBufferGetWidthOfPlane(pixel,0), h = CVPixelBufferGetHeightOfPlane(pixel,0);
                    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pixel,0);
                    bool ten = f == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                               f == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
                    unsigned lo=255, hi=0;
                    for (unsigned i=0; i<32; ++i) for (unsigned j=0; j<32; ++j) {
                        const uint8_t *row = y + (i*h/32)*stride;
                        unsigned l = ten ? row[2*(j*w/32)+1] : row[j*w/32];
                        if (l<lo) lo=l;
                        if (l>hi) hi=l;
                    }
                    printf("VideoToolbox first=%zux%zu format=%c%c%c%c y8=%u..%u\n",w,h,
                           (char)(f>>24),(char)(f>>16),(char)(f>>8),(char)f,lo,hi);
                }
                if (CVPixelBufferUnlockBaseAddress(pixel,lock)) e = kVTVideoDecoderBadDataErr;
            }
        }
        CVPixelBufferRelease(pixel);
        if (!e) {
            if (count) {
                warm += elapsed;
                if (elapsed > worst) worst = elapsed;
            }
            ++count;
        }
    }
    uint64_t total = now()-start;
    if (session) {
        CFTypeRef used = NULL;
        OSStatus query = VTSessionCopyProperty(session,
            kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,NULL,&used);
        const char *mode = query || !used ? "unknown" : CFEqual(used,kCFBooleanTrue) ? "yes" :
                           CFEqual(used,kCFBooleanFalse) ? "no" : "unknown";
        printf("frames=%u hardware=%s query=%d first_ms=%.3f through_eof_ms=%.3f",count,
               mode,(int)query,first/1e6,total/1e6);
        if (count > 1) printf(" warm_mean_ms=%.3f warm_max_ms=%.3f",warm/1e6/(count-1),worst/1e6);
        putchar('\n');
        if (used) CFRelease(used);
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
    }
    if (e || !count || reader.status != AVAssetReaderStatusCompleted) {
        fprintf(stderr,"decoder=%d reader=%ld\n",(int)e,(long)reader.status);
        [reader cancelReading];
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        BOOL render = argc == 4 && (!strcmp(argv[3],"--metal") || !strcmp(argv[3],"--metal-rebuild"));
        if (argc != 3 && !render) {
            fprintf(stderr,"usage: %s heif|hevc|hevc-software LOCAL_FILE [--metal|--metal-rebuild]\n",argv[0]);
            return 2;
        }
        NSString *path = [NSString stringWithUTF8String:argv[2]];
        if (!path.length) return 2;
        NSURL *url = [NSURL fileURLWithPath:path];
        PLJ110RenderProbe *probe = nil;
        if (render) {
            probe = [[PLJ110RenderProbe alloc] initWithReuse:!strcmp(argv[3],"--metal")];
            if (!probe) { fprintf(stderr,"Metal unavailable\n"); return 1; }
        }
        int status;
        if (!strcmp(argv[1],"heif")) status = preview(url,probe);
        else if (!strcmp(argv[1],"hevc")) status = movie(url,false,probe);
        else if (!strcmp(argv[1],"hevc-software")) status = movie(url,true,probe);
        else return 2;
        if (probe && ![probe finish]) return 1;
        return status;
    }
}

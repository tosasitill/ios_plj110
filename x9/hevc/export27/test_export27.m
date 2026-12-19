// SPDX-License-Identifier: MIT
// Reuse only the macOS memory transport and real Capture27 implementation.
// No physical camera, library permissions, PhotoKit import or device access.
// Preview main relies on C's implicit return 0, lost only when renamed here.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"
#define main PLJ110UnusedPreviewMain
#include "../../camera/test_capture27_preview.m"
#undef main
#pragma clang diagnostic pop
#import "export27.h"
#import "photo_capture27.h"
#import <ImageIO/ImageIO.h>

enum { Frames = 12, FPS = 30 };

static BOOL finish(PLJ110Movie27 *movie)
{
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block BOOL result = NO;
    [movie finishWithStatus:noErr completion:^(BOOL success) {
        result = success;
        dispatch_semaphore_signal(done);
    }];
    assert(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 15*NSEC_PER_SEC)));
    return result;
}

static void checkMovie(NSURL *url)
{
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
    __block AVAssetTrack *track;
    dispatch_semaphore_t loaded = dispatch_semaphore_create(0);
    [asset loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray<AVAssetTrack *> *tracks, NSError *error) {
        assert(!error && tracks.count == 1);
        track = tracks.firstObject;
        dispatch_semaphore_signal(loaded);
    }];
    assert(!dispatch_semaphore_wait(loaded,dispatch_time(DISPATCH_TIME_NOW,15*NSEC_PER_SEC)));
    // Portrait is stored in the track matrix, not a rotated pixel copy.
    CGAffineTransform t = track.preferredTransform;
    assert(fabs(t.a)<0.001 && fabs(t.b-1)<0.001 && fabs(t.c+1)<0.001 && fabs(t.d)<0.001);
    // Ask AVFoundation to decode the on-disk movie; no PLJ110 decoder or renderer.
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:NULL];
    NSDictionary *settings = @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)};
    AVAssetReaderTrackOutput *output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track outputSettings:settings];
    output.alwaysCopiesSampleData = NO;
    assert([reader canAddOutput:output]);
    [reader addOutput:output];
    assert([reader startReading]);
    int count = 0;
    while (1) @autoreleasepool {
        CMSampleBufferRef sample = [output copyNextSampleBuffer];
        if (!sample) break;
        check_image(CMSampleBufferGetImageBuffer(sample), 1920, 1080);
        check_color(sample);
        double seconds = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample));
        assert(fabs(seconds - (double)count / FPS) < 0.001);
        CFRelease(sample);
        count++;
    }
    assert(count == Frames && reader.status == AVAssetReaderStatusCompleted);
    printf("AVAssetReader 1920x1080: %d frames, PTS + pixels + colour tags OK\n", count);
}

static void checkStill(NSURL *url)
{
    CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL);
    assert(src && CFEqual(CGImageSourceGetType(src), CFSTR("public.heic")));
    CGImageRef image = CGImageSourceCreateImageAtIndex(src, CGImageSourceGetPrimaryImageIndex(src), NULL);
    assert(image && CGImageGetWidth(image) == 1920 && CGImageGetHeight(image) == 1080);
    uint8_t pixels[16*16] = {0};
    CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
    CGContextRef ctx = CGBitmapContextCreate(pixels, 16,16,8,16,gray,(CGBitmapInfo)kCGImageAlphaNone);
    assert(ctx);
    CGContextDrawImage(ctx, CGRectMake(0,0,16,16), image);
    assert(abs(pixels[4*16+8] - pixels[12*16+8]) > 32);
    CGContextRelease(ctx);
    CGColorSpaceRelease(gray);
    CGImageRelease(image);
    CFRelease(src);
    puts("ImageIO HEIC primary 1920x1080 pixels OK");
}

// Simulate retirement while a requested frame is still pending. A prior
// explicitly retained photo may finish encoding across Stop and reconfigure;
// the failed request must never silently turn into that previous image.
static void checkRetiredStill(NSURL *dir)
{
    memset(&source,0,sizeof(source));
    PLJ110Capture27 *s = NULL;
    struct observer o = {0};
    assert(!PLJ110Capture27StartFormat(PLJ110_CAMERA_BACK,1920,1080,FPS,&s));
    assert(!PLJ110Capture27Publish(s,observe,&o));
    CMSampleBufferRef held = copy_checked(s,1920,1080), next = held;
    source.readError = EAGAIN;
    source.advanceOnTimeout = true;
    assert(PLJ110CopyPhotoPreview27(s,&next) == ESTALE && !next && o.withdrawals == 1);
    check_stop(&s,&o);
    next = held;
    assert(PLJ110CopyPhotoPreview27(s,&next) == EINVAL && !next);
    NSURL *url = [dir URLByAppendingPathComponent:@"held.heic"];
    assert(!PLJ110WriteHEIC27(next,0.9f,url) && ![NSFileManager.defaultManager fileExistsAtPath:url.path]);
    source.readError = 0;
    source.advanceOnTimeout = false;
    assert(!PLJ110Capture27Start(PLJ110_CAMERA_FRONT,&s));
    CFRelease(copy_checked(s,1280,720));
    assert(PLJ110WriteHEIC27(held,0.9f,url));
    CFRelease(held);
    assert(!PLJ110Capture27Stop(&s) && source.stops == 2 && source.closes == 2);
    checkStill(url);
    puts("Mac synthetic RAW10: stale request produced no file; retained 1080p still survived 720p reopen");
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        assert(argc == 2);
        NSURL *dir = [NSURL fileURLWithPath:@(argv[1]) isDirectory:YES];
        NSURL *video = [dir URLByAppendingPathComponent:@"capture.mov"];
        NSURL *still = [dir URLByAppendingPathComponent:@"capture.heic"];
        PLJ110Movie27 *movie = [[PLJ110Movie27 alloc] initWithURL:video nominalFPS:FPS];
        assert(movie && [movie setVideoTransformBeforeStart:CGAffineTransformMakeRotation(M_PI_2)]);
        PLJ110Encoder27 *encoder = NULL;
        assert(!PLJ110HEVC27Create(1920,1080,FPS,8000000,PLJ110Movie27Receive,(__bridge void *)movie,&encoder));
        PLJ110Capture27 *s = NULL;
        assert(!PLJ110Capture27StartFormat(PLJ110_CAMERA_BACK,1920,1080,FPS,&s));
        for (int i=0; i<Frames; ++i) @autoreleasepool {
            uint64_t sof = 100 + CMClockConvertHostTimeToSystemUnits(CMTimeMake(i,FPS));
            assert(sof <= UINT32_MAX);
            source.head.sof_time_lo = (uint32_t)sof;
            source.head.time = sof + 10;
            CMSampleBufferRef sample = copy_checked(s,1920,1080);
            if (!i) {
                assert(PLJ110WriteHEIC27(sample,0.9f,still));
                assert(!PLJ110WriteHEIC27(sample,0.9f,still));
                assert(!PLJ110WriteHEIC27(sample,0.9f,video));
            }
            assert(!PLJ110HEVC27Encode(encoder,sample,NULL));
            CFRelease(sample);
            // Synthetic capture cadence; no throughput measurement.
            usleep(1000000/FPS);
        }
        assert(!PLJ110HEVC27Finish(&encoder));
        assert(!PLJ110Capture27Stop(&s));
        assert(finish(movie) && !finish(movie));
        assert(![movie setVideoTransformBeforeStart:CGAffineTransformIdentity]);
        assert(![[PLJ110Movie27 alloc] initWithURL:video nominalFPS:FPS]);
        PLJ110Movie27 *bad = [[PLJ110Movie27 alloc] initWithURL:[dir URLByAppendingPathComponent:@"bad.mov"] nominalFPS:FPS];
        assert(bad);
        PLJ110Movie27Receive((__bridge void *)bad,NULL,noErr,kVTEncodeInfo_FrameDropped,NULL);
        assert(!finish(bad));
        checkStill(still);
        checkMovie(video);
        checkRetiredStill(dir);
        return 0;
    }
}

// SPDX-License-Identifier: MIT
// Reuse only the macOS memory transport and real Capture27 implementation.
// No physical camera, library permissions, PhotoKit import or device access.
// Preview main relies on C's implicit return 0, lost only when renamed here.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"
#define main X9UnusedPreviewMain
#include "../../camera/test_capture27_preview.m"
#undef main
#pragma clang diagnostic pop
#import "export27.h"
#import <ImageIO/ImageIO.h>

enum { Frames = 12, FPS = 30 };

static BOOL finish(X9Movie27 *movie)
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
    // Ask AVFoundation to decode the on-disk movie; no X9 decoder or renderer.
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

int main(int argc, char **argv)
{
    @autoreleasepool {
        assert(argc == 2);
        NSURL *dir = [NSURL fileURLWithPath:@(argv[1]) isDirectory:YES];
        NSURL *video = [dir URLByAppendingPathComponent:@"capture.mov"];
        NSURL *still = [dir URLByAppendingPathComponent:@"capture.heic"];
        X9Movie27 *movie = [[X9Movie27 alloc] initWithURL:video nominalFPS:FPS];
        assert(movie);
        X9Encoder27 *encoder = NULL;
        assert(!X9HEVC27Create(1920,1080,FPS,8000000,X9Movie27Receive,(__bridge void *)movie,&encoder));
        X9Capture27 *s = NULL;
        assert(!X9Capture27StartFormat(X9_CAMERA_BACK,1920,1080,FPS,&s));
        for (int i=0; i<Frames; ++i) @autoreleasepool {
            uint64_t sof = 100 + CMClockConvertHostTimeToSystemUnits(CMTimeMake(i,FPS));
            assert(sof <= UINT32_MAX);
            source.head.sof_time_lo = (uint32_t)sof;
            source.head.time = sof + 10;
            CMSampleBufferRef sample = copy_checked(s,1920,1080);
            if (!i) {
                assert(X9WriteHEIC27(sample,0.9f,still));
                assert(!X9WriteHEIC27(sample,0.9f,still));
                assert(!X9WriteHEIC27(sample,0.9f,video));
            }
            assert(!X9HEVC27Encode(encoder,sample,NULL));
            CFRelease(sample);
            // Synthetic capture cadence; no throughput measurement.
            usleep(1000000/FPS);
        }
        assert(!X9HEVC27Finish(&encoder));
        assert(!X9Capture27Stop(&s));
        assert(finish(movie) && !finish(movie));
        assert(![[X9Movie27 alloc] initWithURL:video nominalFPS:FPS]);
        X9Movie27 *bad = [[X9Movie27 alloc] initWithURL:[dir URLByAppendingPathComponent:@"bad.mov"] nominalFPS:FPS];
        assert(bad);
        X9Movie27Receive((__bridge void *)bad,NULL,noErr,kVTEncodeInfo_FrameDropped,NULL);
        assert(!finish(bad));
        checkStill(still);
        checkMovie(video);
        return 0;
    }
}

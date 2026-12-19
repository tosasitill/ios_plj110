// SPDX-License-Identifier: MIT
// Synthetic RAW10 and PCM. Real ISP, VT, MOV, HEIC, AAC and decoded samples.
// This program never invokes a camera, microphone, PhotoKit or hardware driver.
#import "record27.h"
#import <ImageIO/ImageIO.h>
#import "render27.h"
#import "plj110_camera_hs_profiles.h"
#include <assert.h>
#include <unistd.h>
#if !TARGET_OS_OSX || defined(NDEBUG)
#error macOS host test only
#endif

extern CMSampleBufferRef test_graph27(void);

static void waitFor(dispatch_semaphore_t sem)
{
    assert(!dispatch_semaphore_wait(sem,dispatch_time(DISPATCH_TIME_NOW,15*NSEC_PER_SEC)));
}

static CMSampleBufferRef pcm(int index,int fps,BOOL stereo)
{
    int rate = stereo ? 44100 : 48000, count = rate / fps;
    int16_t mono[1600];
    float pair[2*1600];
    assert(count > 0 && count <= 1600 && rate % fps == 0);
    for (int i=0;i<count;i++) {
        double wave = sin((index*count+i)*2*M_PI*1000/rate);
        mono[i] = (int16_t)(9000 * wave);
        pair[2*i] = wave/3;
        pair[2*i+1] = wave/4;
    }
    size_t size = stereo ? 8 : 2, bytes = count * size;
    AudioStreamBasicDescription asbd = {.mFormatID=kAudioFormatLinearPCM, .mSampleRate=rate,
        .mFormatFlags=(stereo ? kAudioFormatFlagIsFloat : kAudioFormatFlagIsSignedInteger)|kAudioFormatFlagIsPacked,
        .mChannelsPerFrame=stereo?2:1, .mBitsPerChannel=stereo?32:16, .mBytesPerFrame=(UInt32)size,
        .mBytesPerPacket=(UInt32)size, .mFramesPerPacket=1};
    CMAudioFormatDescriptionRef fmt = NULL;
    CMBlockBufferRef block = NULL;
    CMSampleBufferRef sample = NULL;
    assert(!CMAudioFormatDescriptionCreate(NULL,&asbd,0,NULL,0,NULL,NULL,&fmt));
    assert(!CMBlockBufferCreateWithMemoryBlock(NULL,NULL,bytes,NULL,NULL,0,bytes,0,&block));
    assert(!CMBlockBufferReplaceDataBytes(stereo ? (const void *)pair : (const void *)mono,block,0,bytes));
    CMSampleTimingInfo timing = { CMTimeMake(1,rate), CMTimeMake(index+fps,fps), kCMTimeInvalid };
    assert(!CMSampleBufferCreateReady(NULL,block,fmt,count,1,&timing,1,&size,&sample));
    CFRelease(fmt);
    CFRelease(block);
    return sample;
}

static AVAssetTrack *track(AVAsset *asset,AVMediaType type)
{
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block AVAssetTrack *found = nil;
    [asset loadTracksWithMediaType:type completionHandler:^(NSArray<AVAssetTrack *> *tracks, NSError *error) {
        assert(!error && tracks.count == 1);
        found = tracks.firstObject;
        dispatch_semaphore_signal(done);
    }];
    waitFor(done);
    return found;
}

static void decode(PLJ110CameraAsset27 *item, BOOL front, BOOL audio, CMVideoDimensions size, int fps)
{
    AVAsset *asset = item.playbackItem.asset;
    assert(asset);
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:NULL];
    NSDictionary *settings = audio ? @{AVFormatIDKey:@(kAudioFormatLinearPCM),AVLinearPCMBitDepthKey:@16,
        AVLinearPCMIsFloatKey:@NO,AVLinearPCMIsBigEndianKey:@NO,AVLinearPCMIsNonInterleaved:@NO} :
        @{(id)kCVPixelBufferPixelFormatTypeKey:@(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)};
    AVAssetReaderTrackOutput *out = [[AVAssetReaderTrackOutput alloc]
        initWithTrack:track(asset,audio?AVMediaTypeAudio:AVMediaTypeVideo) outputSettings:settings];
    assert([reader canAddOutput:out]);
    [reader addOutput:out];
    assert([reader startReading]);
    int samples = 0;
    long long magnitude = 0;
    while (1) @autoreleasepool {
        CMSampleBufferRef sb = [out copyNextSampleBuffer];
        if (!sb) break;
        double pts = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sb));
        if (audio) {
            CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sb);
            size_t count = CMSampleBufferGetNumSamples(sb);
            assert(count > 0 && count <= 48000 && fabs(pts - (double)samples/48000) < 0.001);
            int16_t *copy = malloc(2*count);
            assert(copy && !CMBlockBufferCopyDataBytes(block,0,2*count,copy));
            for (size_t i=0;i<count;i++) magnitude += abs(copy[i]);
            free(copy);
            samples += count;
        } else {
            assert(fabs(pts - (double)samples/fps) < 0.001);
            CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
            assert(pb && CVPixelBufferGetWidth(pb)==(size_t)size.width && CVPixelBufferGetHeight(pb)==(size_t)size.height);
            assert(!CVPixelBufferLockBaseAddress(pb,kCVPixelBufferLock_ReadOnly));
            uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb,0);
            size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb,0);
            unsigned marker = 0;
            for (int j=0;j<6;j++) {
                size_t row = ((front ? 5-j : j)*2+1)*size.height/12;
                if (y[row*stride+size.width/2] > 140) marker |= 1u<<j;
            }
            assert(marker == (unsigned)samples);
            assert(!CVPixelBufferUnlockBaseAddress(pb,kCVPixelBufferLock_ReadOnly));
            ++samples;
        }
        CFRelease(sb);
    }
    assert(reader.status == AVAssetReaderStatusCompleted);
    if (audio) {
        assert(abs(samples - 48000) <= 1 && magnitude / samples > 1000);
        printf("AAC: %d decoded non-silent PCM samples, audio PTS OK\n",samples);
    } else {
        assert(samples==fps);
        printf("%s: %d unique RAW patterns decoded at %dx%d/%d, every video PTS OK\n",
               front ? "front" : "back",samples,size.width,size.height,fps);
    }
}

static PLJ110Recording27 *start(NSURL *dir,BOOL audio,CMVideoDimensions size,int fps)
{
    int bps = size.width == 3840 ? 32000000 : (fps == 60 ? 16000000 : 8000000);
    PLJ110Recording27 *clip = [[PLJ110Recording27 alloc] initInDirectory:dir width:size.width height:size.height
        nominalFPS:fps bitRate:bps withAudio:audio];
    assert(clip);
    return clip;
}

static PLJ110CameraAsset27 *finish(PLJ110Recording27 *movie,BOOL cancel)
{
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block PLJ110CameraAsset27 *asset;
    [movie finishCancelled:cancel completion:^(PLJ110CameraAsset27 *item) {
        asset = item;
        dispatch_semaphore_signal(done);
    }];
    waitFor(done);
    return asset;
}

static void testMovie(NSURL *dir,BOOL front,CMVideoDimensions size,int fps)
{
    assert(PLJ110CameraModeEligible27(front?AVCaptureDevicePositionFront:AVCaptureDevicePositionBack,size,fps));
    struct isp isp;
    isp_init(&isp);
    isp.turned = front;
    struct hakios_camera_frame frame = {.black=64,.bayer=front ? 0u : 3u,
        .width=fps == 60 ? (front ? PLJ110_HHFRONT_HS_WIDTH : PLJ110_HHMAIN_HS_WIDTH)
                         : (front ? PLJ110_HHFRONT_VIDEO_WIDTH : PLJ110_HHMAIN_VIDEO_WIDTH),
        .height=fps == 60 ? (front ? PLJ110_HHFRONT_HS_HEIGHT : PLJ110_HHMAIN_HS_HEIGHT)
                          : (front ? PLJ110_HHFRONT_VIDEO_HEIGHT : PLJ110_HHMAIN_VIDEO_HEIGHT)};
    assert(frame.width >= (uint32_t)size.width && frame.height >= (uint32_t)size.height);
    frame.stride = (frame.width*5/4 + 63u)&~63u;
    uint8_t *raw = malloc(frame.stride*frame.height);
    assert(raw);
    NSDictionary *attrs = @{(id)kCVPixelBufferWidthKey:@(size.width),(id)kCVPixelBufferHeightKey:@(size.height),
        (id)kCVPixelBufferIOSurfacePropertiesKey:@{},
        (id)kCVPixelBufferPixelFormatTypeKey:@(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)};
    CVPixelBufferPoolRef pool = NULL;
    assert(!CVPixelBufferPoolCreate(NULL,NULL,(__bridge CFDictionaryRef)attrs,&pool));
    NSDictionary *limit = @{(id)kCVPixelBufferPoolAllocationThresholdKey:@3};
    PLJ110Recording27 *movie = start(dir,YES,size,fps);
    CMSampleBufferRef first = NULL, second = NULL;
    for (int i=0;i<fps;i++) @autoreleasepool {
        // Unique binary luma stripes before the ISP, never stamped on output.
        for (int j=0;j<6;j++)
            memset(raw+j*frame.height/6*frame.stride,(i & (1<<j)) ? 196 : 23,frame.height/6*frame.stride);
        CVPixelBufferRef pb = NULL;
        assert(!CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(NULL,pool,(__bridge CFDictionaryRef)limit,&pb));
        assert(!CVPixelBufferLockBaseAddress(pb,0));
        assert(plj110_render27_size(&isp,&frame,raw,CVPixelBufferGetBaseAddressOfPlane(pb,0),
            CVPixelBufferGetBytesPerRowOfPlane(pb,0),CVPixelBufferGetBaseAddressOfPlane(pb,1),
            CVPixelBufferGetBytesPerRowOfPlane(pb,1),size.width,size.height));
        assert(!CVPixelBufferUnlockBaseAddress(pb,0));
        CMVideoFormatDescriptionRef format = NULL;
        CMSampleBufferRef video = NULL;
        CMSampleTimingInfo timing = {kCMTimeInvalid,CMTimeMake(i+fps,fps),kCMTimeInvalid};
        assert(!CMVideoFormatDescriptionCreateForImageBuffer(NULL,pb,&format));
        assert(!CMSampleBufferCreateReadyWithImageBuffer(NULL,pb,format,&timing,&video));
        // Retain the final pair for negative cases, not during the earlier pool reuse.
        if (i == fps - 2) first = (CMSampleBufferRef)CFRetain(video);
        if (i == fps - 1) second = (CMSampleBufferRef)CFRetain(video);
        CMSampleBufferRef audio = pcm(i,fps,front);
        assert([movie appendVideo:video sequence:i+1]);
        if (!i) {
            CMSampleBufferRef preRoll = pcm(-1,fps,front);
            assert([movie appendAudio:preRoll]);
            CFRelease(preRoll);
        }
        assert([movie appendAudio:audio]);
        CFRelease(audio);
        CFRelease(video);
        CFRelease(format);
        CVPixelBufferRelease(pb);
        usleep(1000000/fps); // synthetic timestamps, not a throughput benchmark
    }
    // Simulate the last real mic callback straddling stop. The MOV writer
    // must trim the extra packet at the video-derived end, not shift PTS.
    CMSampleBufferRef tail = pcm(fps,fps,front);
    assert([movie appendAudio:tail]);
    CFRelease(tail);
    PLJ110CameraAsset27 *asset = finish(movie,NO);
    assert(asset && !finish(movie,NO));
    decode(asset,front,NO,size,fps);
    decode(asset,front,YES,size,fps);
    if (!front && fps == 60) {
        for (unsigned bad=0;bad<7;bad++) {
            PLJ110Recording27 *m = start(dir,bad==2 || bad==3 || bad>=5,size,fps);
            assert([m appendVideo:first sequence:1]);
            if (bad<2) {
                CMSampleBufferRef next = NULL;
                CMSampleTimingInfo t = { kCMTimeInvalid,CMTimeMake(2*fps-2+(bad?1:2),fps),kCMTimeInvalid };
                assert(!CMSampleBufferCreateCopyWithNewTiming(NULL,first,1,&t,&next));
                assert(![m appendVideo:next sequence:bad?3:2]);
                CFRelease(next);
            }
            if (bad >= 2) assert([m appendVideo:second sequence:2]);
            if (bad == 3) assert(![m appendAudio:first]);
            if (bad >= 5) {
                // Last pair has PTS 118/60 and 119/60; PCM starts at (60+index)/60.
                CMSampleBufferRef a = pcm(58,fps,NO);
                CMSampleBufferRef b = pcm(bad==5?59:60,fps,bad==5);
                assert([m appendAudio:a]);
                assert(![m appendAudio:b]);
                CFRelease(a);
                CFRelease(b);
            }
            assert(!finish(m,bad==4));
        }
        PLJ110Recording27 *uhd = start(dir,NO,(CMVideoDimensions){3840,2160},30);
        assert(![uhd appendVideo:first sequence:1] && !finish(uhd,NO));
        puts("30-as-60 / HD-as-UHD / skipped sequence / missing, invalid or changed mic / audio gap / interruption: no published asset");
    }
    CFRelease(first);
    CFRelease(second);
    CVPixelBufferPoolRelease(pool);
    free(raw);
}

int main(int argc,char **argv)
{
    @autoreleasepool {
        assert(argc==2);
        NSURL *dir = [NSURL fileURLWithPath:@(argv[1]) isDirectory:YES];
        CMSampleBufferRef still = test_graph27();
        PLJ110CameraAsset27 *asset = [PLJ110CameraAsset27 photo:still inDirectory:dir quality:0.9f];
        CFRelease(still);
        assert(asset && !asset.playbackItem);
        CGImageSourceRef src = CGImageSourceCreateWithURL((__bridge CFURLRef)asset.url,NULL);
        assert(src && CFEqual(CGImageSourceGetType(src),CFSTR("public.heic")));
        CGImageRef image = CGImageSourceCreateImageAtIndex(src,0,NULL);
        assert(image && CGImageGetWidth(image)==1280 && CGImageGetHeight(image)==720);
        CGImageRelease(image);
        CFRelease(src);
        puts("mock graph StillImage -> HEIC -> ImageIO readback OK");
        CMVideoDimensions fullHD = {1920,1080}, uhd = {3840,2160};
        assert(!PLJ110CameraModeEligible27(AVCaptureDevicePositionFront,uhd,30));
        assert(!PLJ110CameraModeEligible27(AVCaptureDevicePositionFront,uhd,60));
        assert(!PLJ110CameraModeEligible27(AVCaptureDevicePositionBack,uhd,60));
        assert(![[PLJ110Recording27 alloc] initInDirectory:dir width:3840 height:2160 nominalFPS:60
            bitRate:32000000 withAudio:NO]);
        for (int fps=30;fps<=60;fps+=30) {
            testMovie(dir,NO,fullHD,fps);
            testMovie(dir,YES,fullHD,fps);
        }
        testMovie(dir,NO,uhd,30);
        assert([NSFileManager.defaultManager contentsOfDirectoryAtURL:dir includingPropertiesForKeys:nil
            options:0 error:NULL].count == 6);
    }
}

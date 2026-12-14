// SPDX-License-Identifier: MIT
#import "export27.h"
#import <AVFoundation/AVFoundation.h>

static BOOL isNew(NSURL *url, NSString *ext)
{
    return url.isFileURL && [url.pathExtension.lowercaseString isEqualToString:ext] &&
        ![NSFileManager.defaultManager fileExistsAtPath:url.path];
}

BOOL X9WriteHEIC27(CMSampleBufferRef sample, float quality, NSURL *url)
{
    if (!isNew(url, @"heic")) return NO;
    NSData *data = CFBridgingRelease(X9HEIC27CopyData(sample, quality));
    return [data writeToURL:url options:NSDataWritingWithoutOverwriting error:NULL];
}

@implementation X9Movie27 {
    AVAssetWriter *_writer;
    AVAssetWriterInput *_video;
    CMTime _last, _tail;
    BOOL _failed, _finished;
}

- (instancetype)initWithURL:(NSURL *)url nominalFPS:(int)fps
{
    if (!(self = [super init]) || fps <= 0 || !isNew(url, @"mov")) return nil;
    _writer = [[AVAssetWriter alloc] initWithURL:url fileType:AVFileTypeQuickTimeMovie error:NULL];
    _video = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:nil];
    _video.expectsMediaDataInRealTime = YES;
    if (![_writer canAddInput:_video]) return nil;
    [_writer addInput:_video];
    _last = kCMTimeInvalid;
    _tail = CMTimeMake(1, fps);
    return self;
}

- (BOOL)append:(CMSampleBufferRef)sample
{
    if (!sample || !CMSampleBufferDataIsReady(sample) || CMSampleBufferGetNumSamples(sample) != 1)
        return NO;
    CMFormatDescriptionRef desc = CMSampleBufferGetFormatDescription(sample);
    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
    if (!desc || CMFormatDescriptionGetMediaSubType(desc) != kCMVideoCodecType_HEVC ||
        !CMTIME_IS_NUMERIC(pts)) return NO;
    if (!CMTIME_IS_VALID(_last)) {
        if (![_writer startWriting]) return NO;
        [_writer startSessionAtSourceTime:pts];
    } else if (CMTimeCompare(pts, _last) <= 0) return NO;
    // The input is compressed. Never busy-wait or silently drop on backpressure.
    if (!_video.readyForMoreMediaData || ![_video appendSampleBuffer:sample]) return NO;
    _last = pts;
    return YES;
}

- (void)receive:(CMSampleBufferRef)sample
{
    @synchronized (self) {
        if (!_failed && !_finished && ![self append:sample]) _failed = YES;
    }
}

- (void)finishWithStatus:(OSStatus)status completion:(void (^)(BOOL))done
{
    if (_finished) { done(NO); return; }
    _finished = YES;
    if (status || _failed || !CMTIME_IS_VALID(_last) || _writer.status != AVAssetWriterStatusWriting) {
        if (_writer.status == AVAssetWriterStatusWriting) [_writer cancelWriting];
        done(NO);
        return;
    }
    // Capture27 supplies SOF PTS but no duration. End one nominal frame after
    // the final sample; preserve all intervening source timestamps as-is.
    [_writer endSessionAtSourceTime:CMTimeAdd(_last, _tail)];
    [_video markAsFinished];
    AVAssetWriter *writer = _writer;
    [writer finishWritingWithCompletionHandler:^{
        done(writer.status == AVAssetWriterStatusCompleted);
    }];
}
@end

void X9Movie27Receive(void *context, void *frameContext, OSStatus status,
                      VTEncodeInfoFlags flags, CMSampleBufferRef sample)
{
    (void)frameContext;
    @autoreleasepool {
        X9Movie27 *movie = (__bridge X9Movie27 *)context;
        [movie receive:(status || (flags & kVTEncodeInfo_FrameDropped)) ? NULL : sample];
    }
}

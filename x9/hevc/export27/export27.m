// SPDX-License-Identifier: MIT
#import "export27.h"
#import <AVFoundation/AVFoundation.h>

static BOOL isNew(NSURL *url, NSString *ext)
{
    return url.isFileURL && [url.pathExtension.lowercaseString isEqualToString:ext] &&
        ![NSFileManager.defaultManager fileExistsAtPath:url.path];
}

BOOL PLJ110WriteHEIC27(CMSampleBufferRef sample, float quality, NSURL *url)
{
    if (!isNew(url, @"heic")) return NO;
    NSData *data = CFBridgingRelease(PLJ110HEIC27CopyData(sample, quality));
    return [data writeToURL:url options:NSDataWritingWithoutOverwriting error:NULL];
}

@implementation PLJ110Movie27 {
    AVAssetWriter *_writer;
    AVAssetWriterInput *_video, *_audio;
    CMTime _start, _last, _tail, _audioEnd;
    CMFormatDescriptionRef _audioFormat;
    BOOL _failed, _finished;
}

- (void)dealloc
{
    if (_audioFormat) CFRelease(_audioFormat);

}

- (instancetype)initWithURL:(NSURL *)url nominalFPS:(int)fps
{
    return [self initWithURL:url nominalFPS:fps withAudio:NO];
}

- (instancetype)initWithURL:(NSURL *)url nominalFPS:(int)fps withAudio:(BOOL)audio
{
    if (!(self = [super init]) || fps <= 0 || !isNew(url, @"mov")) return nil;
    _writer = [[AVAssetWriter alloc] initWithURL:url fileType:AVFileTypeQuickTimeMovie error:NULL];
    _video = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:nil];
    _video.expectsMediaDataInRealTime = YES;
    if (![_writer canAddInput:_video]) return nil;
    [_writer addInput:_video];
    if (audio) {
        NSDictionary *settings = @{AVFormatIDKey: @(kAudioFormatMPEG4AAC),
                                   AVSampleRateKey: @48000, AVNumberOfChannelsKey: @1,
                                   AVEncoderBitRateKey: @96000};
        if (![_writer canApplyOutputSettings:settings forMediaType:AVMediaTypeAudio]) return nil;
        _audio = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:settings];
        _audio.expectsMediaDataInRealTime = YES;
        if (![_writer canAddInput:_audio]) return nil;
        [_writer addInput:_audio];
    }
    _start = _last = _audioEnd = kCMTimeInvalid;
    _tail = CMTimeMake(1, fps);
    return self;
}

- (BOOL)setVideoTransformBeforeStart:(CGAffineTransform)transform
{
    @synchronized (self) {
        if (_finished || _failed || CMTIME_IS_VALID(_start)) return NO;
        _video.transform = transform;
        return YES;
    }
}

- (BOOL)beginAtVideoPTS:(CMTime)pts
{
    @synchronized (self) {
        if (_finished || _failed || CMTIME_IS_VALID(_start)) return NO;
        if (!CMTIME_IS_NUMERIC(pts) || pts.epoch || ![_writer startWriting]) {
            _failed = YES;
            return NO;
        }
        [_writer startSessionAtSourceTime:pts];
        _start = pts;
        return YES;
    }
}

// AVAssetWriter performs AAC compression. Never use wall time as a
// substitute for missing samples, or reinterpret a different PCM layout.
- (BOOL)appendAudio:(CMSampleBufferRef)pcm
{
    @synchronized (self) {
        if (!_audio || _finished || _failed) return NO;
        _failed = YES;
        if (!pcm || !CMSampleBufferIsValid(pcm) || !CMSampleBufferDataIsReady(pcm) ||
            !CMTIME_IS_NUMERIC(_start)) return NO;
        CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(pcm);
        if (!fmt || CMFormatDescriptionGetMediaType(fmt) != kCMMediaType_Audio) return NO;
        const AudioStreamBasicDescription *asbd = CMAudioFormatDescriptionGetStreamBasicDescription(fmt);
        CMTime pts = CMSampleBufferGetPresentationTimeStamp(pcm);
        CMItemCount count = CMSampleBufferGetNumSamples(pcm);
        CMTime duration = CMSampleBufferGetDuration(pcm);
        if (!asbd || asbd->mFormatID != kAudioFormatLinearPCM ||
            (asbd->mSampleRate != 48000 && asbd->mSampleRate != 44100) ||
            (asbd->mChannelsPerFrame != 1 && asbd->mChannelsPerFrame != 2) ||
            asbd->mFramesPerPacket != 1 || count <= 0 || count > (CMItemCount)asbd->mSampleRate ||
            !CMTIME_IS_NUMERIC(pts) || pts.epoch || !CMTIME_IS_NUMERIC(duration) ||
            CMTimeCompare(duration,CMTimeMake(count,(int32_t)asbd->mSampleRate)) != 0) return NO;
        UInt32 flags = asbd->mFormatFlags;
        UInt32 bytes = 0;
        if (flags == (kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked) &&
            asbd->mBitsPerChannel == 16) bytes = 2;
        if (flags == (kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked) &&
            asbd->mBitsPerChannel == 32) bytes = 4;
        bytes *= asbd->mChannelsPerFrame;
        if (!bytes || asbd->mBytesPerPacket != bytes || asbd->mBytesPerFrame != bytes ||
            CMSampleBufferGetTotalSampleSize(pcm) != (size_t)count*bytes ||
            (_audioFormat && !CMFormatDescriptionEqual(fmt,_audioFormat))) return NO;
        // Skip only complete pre-roll packets. A straddling packet is given
        // to AVAssetWriter to trim at the original start, never retimed.
        if (!CMTIME_IS_VALID(_audioEnd) && CMTimeCompare(CMTimeAdd(pts,duration),_start) <= 0) {
            _failed = NO;
            return YES;
        }
        // A microphone buffer can straddle the start. Use at most one
        // video period of leading skew; trim against the session range.
        CMTime gap = CMTimeSubtract(pts,CMTIME_IS_VALID(_audioEnd) ? _audioEnd : _start);
        CMTime tolerance = CMTIME_IS_VALID(_audioEnd) ? CMTimeMake(1,(int32_t)asbd->mSampleRate) : _tail;
        if (CMTimeCompare(CMTimeAbsoluteValue(gap),tolerance) > 0 ||
            !_audio.readyForMoreMediaData || ![_audio appendSampleBuffer:pcm]) return NO;
        if (!_audioFormat) _audioFormat = (CMFormatDescriptionRef)CFRetain(fmt);
        _audioEnd = CMTimeAdd(pts,duration);
        _failed = NO;
        return YES;
    }
}

- (CMTime)audioEnd
{
    @synchronized (self) { return _audioEnd; }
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
        if (!CMTIME_IS_VALID(_start) && (_audio || ![self beginAtVideoPTS:pts])) return NO;
        if (CMTimeCompare(pts,_start)) return NO;
    } else if (CMTimeCompare(pts, _last) <= 0) return NO;
    // The input is compressed. Never busy-wait or silently drop on backpressure.
    if (!_video.readyForMoreMediaData || ![_video appendSampleBuffer:sample]) return NO;
    _last = pts;
    _videoCount++;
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
    CMTime end = CMTimeAdd(_last,_tail);
    if (status || _failed || !CMTIME_IS_NUMERIC(end) || _writer.status != AVAssetWriterStatusWriting ||
        (_audio && (!CMTIME_IS_NUMERIC(_audioEnd) || CMTimeCompare(_audioEnd,_start) <= 0 ||
                    CMTimeCompare(_audioEnd,CMTimeSubtract(end,_tail)) < 0 ||
                    CMTimeCompare(_audioEnd,CMTimeAdd(end,CMTimeMake(1,4))) > 0))) {
        if (_writer.status == AVAssetWriterStatusWriting) [_writer cancelWriting];
        done(NO);
        return;
    }
    // Capture27 supplies SOF PTS but no duration. End one nominal frame after
    // the final sample; preserve all intervening source timestamps as-is.
    [_writer endSessionAtSourceTime:end];
    [_video markAsFinished];
    [_audio markAsFinished];
    AVAssetWriter *writer = _writer;
    [writer finishWritingWithCompletionHandler:^{
        done(writer.status == AVAssetWriterStatusCompleted);
    }];
}
@end

void PLJ110Movie27Receive(void *context, void *frameContext, OSStatus status,
                      VTEncodeInfoFlags flags, CMSampleBufferRef sample)
{
    (void)frameContext;
    @autoreleasepool {
        PLJ110Movie27 *movie = (__bridge PLJ110Movie27 *)context;
        [movie receive:(status || (flags & kVTEncodeInfo_FrameDropped)) ? NULL : sample];
    }
}

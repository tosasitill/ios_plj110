// SPDX-License-Identifier: MIT
#import "record27.h"
#import "../hevc/export27/export27.h"
#if TARGET_OS_IOS
#import <UIKit/UIKit.h>
#import <ImageIO/ImageIO.h>
#endif

static BOOL authorized(BOOL audio)
{
#if TARGET_OS_IOS
    NSString *videoUse = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSCameraUsageDescription"];
    if (![videoUse isKindOfClass:NSString.class] || !videoUse.length ||
        [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo] != AVAuthorizationStatusAuthorized)
        return NO;
    if (audio) {
        NSString *micUse = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSMicrophoneUsageDescription"];
        if (![micUse isKindOfClass:NSString.class] || !micUse.length ||
            [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio] != AVAuthorizationStatusAuthorized)
            return NO;
    }
#else
    (void)audio; // macOS synthetic media only, no device/discovery API
#endif
    return YES;
}

BOOL PLJ110CameraModeEligible27(AVCaptureDevicePosition position, CMVideoDimensions size, int fps)
{
    if (position != AVCaptureDevicePositionBack && position != AVCaptureDevicePositionFront) return NO;
    if (size.width == 1920 && size.height == 1080) return fps == 30 || fps == 60;
    // HHFRONT 30/60 video is only 3264x1836. Do not upscale. The rear
    // 4096x2304 sensor table alone does not qualify a sustained UHD60 path.
    return position == AVCaptureDevicePositionBack && size.width == 3840 && size.height == 2160 && fps == 30;
}

#if TARGET_OS_IOS
AVCaptureDeviceInput *PLJ110CameraInput27(AVCaptureDevicePosition position, CMVideoDimensions wanted, int fps,
                                      AVCaptureDeviceFormat **selectedFormat, NSError **error)
{
    if (selectedFormat) *selectedFormat = nil;
    if (error) *error = nil;
    int code = EINVAL;
    if (selectedFormat) {
        if (!PLJ110CameraModeEligible27(position,wanted,fps)) code = ENOTSUP;
        else if (!authorized(NO)) code = EACCES;
        else if ((wanted.width == 3840 || fps == 60) &&
                 NSProcessInfo.processInfo.thermalState >= NSProcessInfoThermalStateSerious) code = EAGAIN;
        else {
            code = ENODEV;
            AVCaptureDeviceDiscoverySession *session = [AVCaptureDeviceDiscoverySession
                discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera]
                mediaType:AVMediaTypeVideo position:position];
            for (AVCaptureDevice *device in session.devices) {
                if (!device.isConnected || device.position != position) continue;
                code = ENOTSUP;
                for (AVCaptureDeviceFormat *format in device.formats) {
                    CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format.formatDescription);
                    if (size.width != wanted.width || size.height != wanted.height) continue;
                    for (AVFrameRateRange *range in format.videoSupportedFrameRateRanges) {
                        if (range.minFrameRate > fps || range.maxFrameRate < fps) continue;
                        AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:error];
                        if (input) *selectedFormat = format;
                        return input;
                    }
                }
            }
        }
    }
    if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:code userInfo:nil];
    return nil;
}
#endif

static NSURL *output(NSURL *directory, NSString *ext)
{
    BOOL dir = NO;
    if (!directory.isFileURL ||
        ![NSFileManager.defaultManager fileExistsAtPath:directory.path isDirectory:&dir] || !dir) return nil;
    return [[directory URLByAppendingPathComponent:NSUUID.UUID.UUIDString] URLByAppendingPathExtension:ext];
}

@implementation PLJ110CameraAsset27
- (instancetype)initWithURL:(NSURL *)url
{
    if ((self = [super init])) _url = url;
    return self;
}
+ (instancetype)photo:(CMSampleBufferRef)sample inDirectory:(NSURL *)directory quality:(float)quality
{
    if (!authorized(NO)) return nil;
    NSURL *url = output(directory,@"heic");
    if (!url || !PLJ110WriteHEIC27(sample,quality,url)) return nil;
    return [[self alloc] initWithURL:url];
}
- (AVPlayerItem *)playbackItem
{
    return [_url.pathExtension isEqualToString:@"mov"] ? [AVPlayerItem playerItemWithURL:_url] : nil;
}
#if TARGET_OS_IOS
- (void)saveToPhotos:(void (^)(BOOL,NSError *))done
{
    if (!NSThread.isMainThread || UIApplication.sharedApplication.applicationState != UIApplicationStateActive) {
        done(NO,[NSError errorWithDomain:NSPOSIXErrorDomain code:EACCES userInfo:nil]);
        return;
    }
    PLJ110AddExportToPhotos27(_url,done);
}
#endif
@end

@interface PLJ110Recording27 ()
- (BOOL)hasAudioForStop;
- (BOOL)setPresentationRotation:(int)degrees;
@end

@implementation PLJ110Recording27 {
    PLJ110Movie27 *_writer;
    PLJ110Encoder27 *_encoder;
    NSURL *_url;
    int _fps;
    BOOL _withAudio, _failed, _finished, _strictCadence;
    uint64_t _sequence, _count;
    CMTime _start, _last;
}

- (instancetype)initInDirectory:(NSURL *)directory width:(int)width height:(int)height
                     nominalFPS:(int)fps bitRate:(int)bps withAudio:(BOOL)audio
{
    if (!(self = [super init]) || !authorized(audio) || (fps != 30 && fps != 60) ||
        !((width == 1280 && height == 720) || (width == 1920 && height == 1080) ||
          (width == 3840 && height == 2160 && fps == 30))) return nil;
    _strictCadence = fps == 60 || width == 3840;
    _url = output(directory,@"mov");
    if (!_url) return nil;
    _writer = [[PLJ110Movie27 alloc] initWithURL:_url nominalFPS:fps withAudio:audio];
    if (!_writer || PLJ110HEVC27Create(width,height,fps,bps,PLJ110Movie27Receive,(__bridge void *)_writer,&_encoder))
        return nil;
    _fps = fps;
    _withAudio = audio;
    return self;
}

- (BOOL)setPresentationRotation:(int)degrees
{
    if (degrees < 0 || degrees > 270 || degrees % 90) return NO;
    return [_writer setVideoTransformBeforeStart:CGAffineTransformMakeRotation(degrees*M_PI/180.0)];
}

- (BOOL)appendVideo:(CMSampleBufferRef)sample sequence:(uint64_t)sequence
{
    if (_failed || _finished) return NO;
    _failed = YES;
    if (!sample || !CMSampleBufferIsValid(sample) || !authorized(_withAudio) || sequence <= _sequence) return NO;
    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
    if (!CMTIME_IS_NUMERIC(pts) || pts.epoch) return NO;
    if (!_count) {
        if (![_writer beginAtVideoPTS:pts]) return NO;
        _start = pts;
    } else if (_strictCadence) {
        // Half a frame of jitter and 1% cumulative clock drift. Never fill
        // missed input, retime low-fps video or silently relabel a 30 Hz source.
        double delta = CMTimeGetSeconds(CMTimeSubtract(pts,_last)) * _fps;
        double span = CMTimeGetSeconds(CMTimeSubtract(pts,_start)) * _fps;
        if (sequence != _sequence + 1 || !isfinite(delta) || !isfinite(span) ||
            delta < 0.5 || delta > 1.5 || fabs(span - _count) > 0.5 + 0.01 * _count) return NO;
    }
    if (PLJ110HEVC27Encode(_encoder,sample,NULL)) return NO;
    _last = pts;
    _sequence = sequence;
    _count++;
    _failed = NO;
    return YES;
}

- (BOOL)appendAudio:(CMSampleBufferRef)pcm
{
    if (_failed || _finished || !_withAudio) return NO;
    if (!authorized(YES) || ![_writer appendAudio:pcm]) _failed = YES;
    return !_failed;
}

- (BOOL)hasAudioForStop
{
    if (!_withAudio) return YES;
    CMTime end = _writer.audioEnd;
    return CMTIME_IS_NUMERIC(end) && CMTIME_IS_NUMERIC(_last) && CMTimeCompare(end,_last)>=0;
}

- (void)finishCancelled:(BOOL)cancel completion:(void (^)(PLJ110CameraAsset27 *))done
{
    if (_finished) { done(nil); return; }
    _finished = YES;
    OSStatus status = PLJ110HEVC27Finish(&_encoder);
    if (cancel || _failed || !_count || (_strictCadence && _count < 2) || !authorized(_withAudio) || _writer.videoCount != _count)
        status = kVTParameterErr;
    NSURL *url = _url;
    [_writer finishWithStatus:status completion:^(BOOL ok) {
        if (!ok) [NSFileManager.defaultManager removeItemAtURL:url error:NULL];
        done(ok ? [[PLJ110CameraAsset27 alloc] initWithURL:url] : nil);
    }];
    _writer = nil;
}

- (void)dealloc
{
    // An interrupted host may release without explicit completion. VT must
    // drain while its non-owning callback target is still alive.
    if (!_finished && _encoder) {
        (void)PLJ110HEVC27Finish(&_encoder);
        [_writer finishWithStatus:kVTParameterErr completion:^(BOOL ok) { (void)ok; }];
        [NSFileManager.defaultManager removeItemAtURL:_url error:NULL];
    }
}
@end

#if TARGET_OS_IOS
static NSError *cameraError(int code)
{
    return [NSError errorWithDomain:NSPOSIXErrorDomain code:code userInfo:nil];
}

static void mediaResult(PLJ110MediaResult27 reply, PLJ110CameraAsset27 *asset, int error)
{
    if (reply) dispatch_async(dispatch_get_main_queue(), ^{
        reply(asset, error ? cameraError(error) : nil);
    });
}

@interface PLJ110ForegroundCamera27 () <AVCaptureVideoDataOutputSampleBufferDelegate,
                                   AVCaptureAudioDataOutputSampleBufferDelegate,
                                   AVCapturePhotoCaptureDelegate>
@property(atomic) BOOL closing;
@end

@implementation PLJ110ForegroundCamera27 {
    dispatch_queue_t _queue;
    NSURL *_directory;
    AVCaptureSession *_session;
    AVCaptureVideoDataOutput *_video;
    AVCapturePhotoOutput *_photo;
    AVCaptureAudioDataOutput *_audio;
    AVCaptureDeviceInput *_camera, *_mic;
    PLJ110Recording27 *_clip;
    PLJ110MediaResult27 _photoReply, _movieReply;
    void (^_opening)(AVCaptureSession *, NSError *);
    CMTime _recordFrom;
    int64_t _photoID;
    NSData *_photoBytes;
    int _fps;
    CMVideoDimensions _size;
    uint64_t _sequence;
    BOOL _hasVideo, _audioClosing;
}

- (instancetype)initWithDirectory:(NSURL *)directory
{
    if (!(self = [super init]) || !directory.isFileURL) return nil;
    _directory = directory;
    _queue = dispatch_queue_create("plj110.camera.foreground", DISPATCH_QUEUE_SERIAL);
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserver:self selector:@selector(thermalChanged:)
                   name:NSProcessInfoThermalStateDidChangeNotification object:nil];
    for (NSString *name in @[UIApplicationWillResignActiveNotification,UIApplicationDidEnterBackgroundNotification])
        [center addObserver:self selector:@selector(interrupted:) name:name object:nil];
    return self;
}

- (void)thermalChanged:(NSNotification *)note
{
    (void)note;
    dispatch_async(_queue, ^{
        NSProcessInfoThermalState state = NSProcessInfo.processInfo.thermalState;
        if (state == NSProcessInfoThermalStateCritical ||
            (state >= NSProcessInfoThermalStateSerious && (self->_size.width == 3840 || self->_fps == 60))) {
            self.closing = YES;
            [self reset:cameraError(EAGAIN)];
        }
    });
}

- (void)interrupted:(NSNotification *)note
{
    (void)note;
    [self close]; // no implicit restart when the app returns or pressure clears
}

// The system preview layer has its own connection. Keep the second, data
// output off between requests; do not wake the app for every preview frame.
- (void)updateVideoDemand
{
    AVCaptureConnection *data = [_video connectionWithMediaType:AVMediaTypeVideo];
    data.enabled = !self.closing && (_opening || (_clip && !_audioClosing));
}

- (void)finishMovie:(int)error
{
    if (!_movieReply) return;
    PLJ110MediaResult27 reply = _movieReply;
    _movieReply = nil;
    if (_audio) {
        [_audio setSampleBufferDelegate:nil queue:NULL];
        [_session beginConfiguration];
        [_session removeOutput:_audio];
        [_session removeInput:_mic];
        [_session commitConfiguration];
        _audio = nil;
        _mic = nil;
    }
    [_clip finishCancelled:error != 0 completion:^(PLJ110CameraAsset27 *asset) {
        mediaResult(reply,asset,asset ? 0 : (error ?: EIO));
    }];
    _clip = nil;
    _hasVideo = NO;
    _audioClosing = NO;
    [self updateVideoDemand];
}

- (void)reset:(NSError *)error
{
    if (_session) {
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        [center removeObserver:self name:AVCaptureSessionWasInterruptedNotification object:_session];
        [center removeObserver:self name:AVCaptureSessionRuntimeErrorNotification object:_session];
        [_video setSampleBufferDelegate:nil queue:NULL];
        [_audio setSampleBufferDelegate:nil queue:NULL];
        [_session stopRunning];
    }
    [self finishMovie:ECANCELED];
    mediaResult(_photoReply,nil,ECANCELED);
    _photoReply = nil;
    _photo = nil;
    _photoBytes = nil;
    _photoID = 0;
    if (_opening) {
        void (^reply)(AVCaptureSession *,NSError *) = _opening;
        _opening = nil;
        dispatch_async(dispatch_get_main_queue(), ^{ reply(nil,error); });
    }
    _session = nil;
    _video = nil;
    _camera = nil;
    _sequence = 0;
}

- (void)close
{
    self.closing = YES;
    dispatch_async(_queue, ^{ [self reset:cameraError(ECANCELED)]; });
}

- (void)dealloc
{
    [NSNotificationCenter.defaultCenter removeObserver:self];
    AVCaptureSession *session = _session;
    [_video setSampleBufferDelegate:nil queue:NULL];
    [_audio setSampleBufferDelegate:nil queue:NULL];
    if (session) dispatch_async(_queue, ^{ [session stopRunning]; });
}

- (BOOL)rateIsActive
{
    AVCaptureDevice *device = _camera.device;
    if (!device.isConnected) return NO;
    CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(device.activeFormat.formatDescription);
    CMTime period = CMTimeMake(1,_fps);
    return size.width == _size.width && size.height == _size.height &&
        !CMTimeCompare(device.activeVideoMinFrameDuration,period) &&
        !CMTimeCompare(device.activeVideoMaxFrameDuration,period);
}

- (void)openFacing:(AVCaptureDevicePosition)position size:(CMVideoDimensions)size fps:(int)fps
        completion:(void (^)(AVCaptureSession *, NSError *))ready
{
    if (!NSThread.isMainThread || UIApplication.sharedApplication.applicationState != UIApplicationStateActive) {
        ready(nil,cameraError(EACCES));
        return;
    }
    self.closing = NO;
    dispatch_async(_queue, ^{
        if (self->_clip || self->_photoReply || self->_opening) {
            dispatch_async(dispatch_get_main_queue(), ^{ ready(nil,cameraError(EBUSY)); });
            return;
        }
        NSError *error = nil;
        AVCaptureDeviceFormat *format = nil;
        AVCaptureDeviceInput *input = PLJ110CameraInput27(position,size,fps,&format,&error);
        if (!input) {
            dispatch_async(dispatch_get_main_queue(), ^{ ready(nil,error ?: cameraError(ENODEV)); });
            return; // unsupported requests do not tear down the working lens
        }
        [self reset:cameraError(ECANCELED)]; // stop old lens before configuring another
        self->_opening = [ready copy];
        self->_fps = fps;
        self->_size = size;
        AVCaptureSession *session = self->_session = [AVCaptureSession new];
        AVCaptureVideoDataOutput *video = self->_video = [AVCaptureVideoDataOutput new];
        if (![session canAddInput:input]) { [self reset:cameraError(ENODEV)]; return; }
        [session addInput:input];
        self->_camera = input;
        if (![session canAddOutput:video]) { [self reset:cameraError(ENOTSUP)]; return; }
        [session addOutput:video];
        AVCapturePhotoOutput *photo = [AVCapturePhotoOutput new];
        if ([session canAddOutput:photo]) {
            [session addOutput:photo];
            self->_photo = photo;
        }
        if (![session canSetSessionPreset:AVCaptureSessionPresetInputPriority]) {
            [self reset:cameraError(ENOTSUP)]; return;
        }
        video.alwaysDiscardsLateVideoFrames = YES;
        video.automaticallyConfiguresOutputBufferDimensions = NO;
        video.deliversPreviewSizedOutputBuffers = NO;
        [session beginConfiguration];
        session.sessionPreset = AVCaptureSessionPresetInputPriority;
        AVCaptureDevice *device = input.device;
        BOOL locked = [device lockForConfiguration:&error];
        if (locked) {
            device.activeFormat = format;
            device.activeVideoMinFrameDuration = CMTimeMake(1,fps);
            device.activeVideoMaxFrameDuration = CMTimeMake(1,fps);
            [device unlockForConfiguration];
        }
        [session commitConfiguration];
        NSNumber *pixel = @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
        if (!locked || ![self rateIsActive] || ![video.availableVideoCVPixelFormatTypes containsObject:pixel]) {
            [self reset:error ?: cameraError(ENOTSUP)];
            return;
        }
        video.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey:pixel};
        [video setSampleBufferDelegate:self queue:self->_queue];
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        for (NSString *name in @[AVCaptureSessionWasInterruptedNotification,AVCaptureSessionRuntimeErrorNotification])
            [center addObserver:self selector:@selector(interrupted:) name:name object:session];
        if (self.closing || !authorized(NO)) { [self reset:cameraError(ECANCELED)]; return; }
        [session startRunning];
        if (!session.isRunning || ![self rateIsActive]) { [self reset:cameraError(EIO)]; return; }
        __weak PLJ110ForegroundCamera27 *weakSelf = self;
        __weak AVCaptureSession *weakSession = session;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC),self->_queue,^{
            PLJ110ForegroundCamera27 *owner = weakSelf;
            if (owner && owner->_opening && owner->_session == weakSession)
                [owner reset:cameraError(ETIMEDOUT)];
        });
    });
}

// The native still output owns the shutter and HEIF/JPEG metadata.
// Save only the final original bytes belonging to this exact request.
- (void)takePhoto:(PLJ110MediaResult27)reply
{
    dispatch_async(_queue, ^{
        if (self.closing || self->_opening || !self->_session.isRunning) {
            mediaResult(reply,nil,ENODEV); return;
        }
        if (self->_photoReply || self->_clip) { mediaResult(reply,nil,EBUSY); return; }
        if (!authorized(NO)) { mediaResult(reply,nil,EACCES); return; }
        AVCaptureConnection *photoConnection = [self->_photo connectionWithMediaType:AVMediaTypeVideo];
        NSArray<AVVideoCodecType> *codecs = self->_photo.availablePhotoCodecTypes;
        AVVideoCodecType codec = [codecs containsObject:AVVideoCodecTypeHEVC] ? AVVideoCodecTypeHEVC :
            [codecs containsObject:AVVideoCodecTypeJPEG] ? AVVideoCodecTypeJPEG : nil;
        if (!photoConnection.isActive || !codec) { mediaResult(reply,nil,ENOTSUP); return; }
        int rotation = self.presentationRotationDegrees;
        if (rotation && ![photoConnection isVideoRotationAngleSupported:rotation]) {
            mediaResult(reply,nil,ENOTSUP); return;
        }
        if (rotation) photoConnection.videoRotationAngle = rotation;
        AVCapturePhotoSettings *settings = [AVCapturePhotoSettings photoSettingsWithFormat:@{AVVideoCodecKey:codec}];
        self->_photoReply = [reply copy];
        self->_photoID = settings.uniqueID;
        int64_t photoID = self->_photoID;
        [self->_photo capturePhotoWithSettings:settings delegate:self];
        __weak PLJ110ForegroundCamera27 *weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,8*NSEC_PER_SEC),self->_queue,^{
            PLJ110ForegroundCamera27 *owner = weakSelf;
            if (owner && owner->_photoReply && owner->_photoID == photoID) {
                // No second shutter on a graph whose first request never retired.
                [owner reset:cameraError(ETIMEDOUT)];
            }
        });
    });
}

- (void)captureOutput:(AVCapturePhotoOutput *)out didFinishProcessingPhoto:(AVCapturePhoto *)photo
                error:(NSError *)error
{
    int64_t request = photo.resolvedSettings.uniqueID;
    dispatch_async(_queue, ^{
        if (!self.closing && !error && out == self->_photo && self->_photoID == request)
            self->_photoBytes = photo.fileDataRepresentation;
    });
}

- (void)captureOutput:(AVCapturePhotoOutput *)out didFinishCaptureForResolvedSettings:(AVCaptureResolvedPhotoSettings *)settings
                error:(NSError *)error
{
    int64_t request = settings.uniqueID;
    dispatch_async(_queue, ^{
        if (out != self->_photo || self->_photoID != request) return;
        PLJ110MediaResult27 reply = self->_photoReply;
        NSData *bytes = self->_photoBytes;
        self->_photoBytes = nil;
        self->_photoReply = nil;
        self->_photoID = 0;
        if (self.closing || !authorized(NO)) { mediaResult(reply,nil,ECANCELED); return; }
        if (error || !bytes.length) { mediaResult(reply,nil,EIO); return; }
        CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)bytes,NULL);
        CFStringRef type = source ? CGImageSourceGetType(source) : NULL;
        NSString *ext = type && CFEqual(type,CFSTR("public.heic")) ? @"heic" :
            type && CFEqual(type,CFSTR("public.jpeg")) ? @"jpg" : nil;
        BOOL valid = source && CGImageSourceGetCount(source) && CGImageSourceGetStatus(source) == kCGImageStatusComplete;
        if (source) CFRelease(source);
        NSURL *url = ext && valid ? output(self->_directory,ext) : nil;
        BOOL written = url && [bytes writeToURL:url options:NSDataWritingWithoutOverwriting error:NULL];
        mediaResult(reply,written ? [[PLJ110CameraAsset27 alloc] initWithURL:url] : nil,written ? 0 : EIO);
    });
}

- (BOOL)addMicrophone
{
    AVCaptureDevice *device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeAudio];
    AVCaptureDeviceInput *mic = device ? [AVCaptureDeviceInput deviceInputWithDevice:device error:NULL] : nil;
    if (!mic || ![_session canAddInput:mic]) return NO;
    AVCaptureAudioDataOutput *audio = [AVCaptureAudioDataOutput new];
    [_session beginConfiguration];
    [_session addInput:mic];
    BOOL supported = [_session canAddOutput:audio];
    if (supported) [_session addOutput:audio];
    else [_session removeInput:mic];
    [_session commitConfiguration];
    if (!supported) return NO;
    _audio = audio;
    _mic = mic;
    [_audio setSampleBufferDelegate:self queue:_queue];
    return [self rateIsActive];
}

- (void)beginRecordingWithAudio:(BOOL)audio completion:(PLJ110MediaResult27)reply
{
    dispatch_async(_queue, ^{
        if (self.closing || !self->_session.isRunning || self->_opening) { mediaResult(reply,nil,ENODEV); return; }
        if (self->_clip || self->_photoReply) { mediaResult(reply,nil,EBUSY); return; }
        if (!authorized(audio)) { mediaResult(reply,nil,EACCES); return; }
        if (![self rateIsActive]) { mediaResult(reply,nil,ENOTSUP); return; }
        int bps = self->_size.width == 3840 ? 32000000 : (self->_fps == 60 ? 16000000 : 8000000);
        self->_clip = [[PLJ110Recording27 alloc] initInDirectory:self->_directory
            width:self->_size.width height:self->_size.height nominalFPS:self->_fps bitRate:bps withAudio:audio];
        self->_movieReply = [reply copy];
        if (!self->_clip) {
            self->_movieReply = nil;
            mediaResult(reply,nil,ENOTSUP);
            return;
        }
        if (![self->_clip setPresentationRotation:self.presentationRotationDegrees]) {
            [self finishMovie:EINVAL];
            return;
        }
        if (audio && ![self addMicrophone]) { [self finishMovie:ENOTSUP]; return; }
        CMClockRef clock = self->_session.synchronizationClock;
        self->_recordFrom = clock ? CMClockGetTime(clock) : kCMTimeInvalid;
        if (!CMTIME_IS_NUMERIC(self->_recordFrom)) { [self finishMovie:EIO]; return; }
        [self updateVideoDemand];
        __weak PLJ110ForegroundCamera27 *weakSelf = self;
        __weak PLJ110Recording27 *pending = self->_clip;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,3*NSEC_PER_SEC),self->_queue,^{
            PLJ110ForegroundCamera27 *owner = weakSelf;
            if (owner && owner->_clip && owner->_clip == pending && !owner->_hasVideo)
                [owner finishMovie:ETIMEDOUT];
        });
    });
}

- (void)endRecording
{
    dispatch_async(_queue, ^{
        if (!self->_clip || self->_audioClosing) return;
        if (self.closing || !self->_hasVideo || [self->_clip hasAudioForStop]) {
            [self finishMovie:self.closing ? ECANCELED : 0];
            return;
        }
        // Freeze video immediately. Wait for a bounded end-of-take mic
        // packet, without recording any additional video or spinning.
        self->_audioClosing = YES;
        [self updateVideoDemand];
        __weak PLJ110ForegroundCamera27 *weakSelf = self;
        __weak PLJ110Recording27 *pending = self->_clip;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC/4),self->_queue,^{
            PLJ110ForegroundCamera27 *owner = weakSelf;
            if (owner && owner->_audioClosing && owner->_clip && owner->_clip == pending)
                [owner finishMovie:ETIMEDOUT];
        });
    });
}

- (void)captureOutput:(AVCaptureOutput *)out didDropSampleBuffer:(CMSampleBufferRef)sample
       fromConnection:(AVCaptureConnection *)connection
{
    (void)sample; (void)connection;
    if (out == _video && _clip && !_audioClosing) [self finishMovie:ENOBUFS];
}

- (void)captureOutput:(AVCaptureOutput *)out didOutputSampleBuffer:(CMSampleBufferRef)sample
       fromConnection:(AVCaptureConnection *)connection
{
    (void)connection;
    if (self.closing || (out != _video && out != _audio)) return;
    if (out == _audio) {
        if (_clip && _hasVideo) {
            if (![_clip appendAudio:sample]) [self finishMovie:EPROTO];
            else if (_audioClosing && [_clip hasAudioForStop]) [self finishMovie:0];
        }
        return;
    }
    // The preview layer belongs to AVFoundation. Do not render, encode, or
    // retain another copy of each preview frame in the app.
    if (!_opening && (!_clip || _audioClosing)) return;
    if (_opening && !authorized(NO)) { [self reset:cameraError(EACCES)]; return; }
    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sample);
    if (!pb || !CMSampleBufferDataIsReady(sample) || !CMTIME_IS_NUMERIC(pts) ||
        CVPixelBufferGetWidth(pb)!=(size_t)_size.width || CVPixelBufferGetHeight(pb)!=(size_t)_size.height ||
        CVPixelBufferGetPixelFormatType(pb)!=kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
        [self reset:cameraError(EPROTO)]; return;
    }
    if (_opening) {
        void (^reply)(AVCaptureSession *,NSError *) = _opening;
        _opening = nil;
        AVCaptureSession *session = _session;
        [self updateVideoDemand];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self.closing) reply(nil,cameraError(ECANCELED));
            else reply(session,nil);
        });
    }
    if (_clip && CMTimeCompare(pts,_recordFrom)>=0) {
        // This is the delivery index; actual SOF cadence is validated
        // separately and didDropSampleBuffer terminates the take.
        if (![_clip appendVideo:sample sequence:++_sequence]) [self finishMovie:EIO];
        else _hasVideo = YES;
    }
}
@end
#endif

// SPDX-License-Identifier: MIT
#pragma once
#import <AVFoundation/AVFoundation.h>

// App-side consumers of an already authorized, foreground graph. The service
// never owns Photos access. Use a private, writable directory. On success the
// caller owns the returned file; no automatic upload, import or playback.
@interface PLJ110CameraAsset27 : NSObject
@property(nonatomic, readonly) NSURL *url;
+ (instancetype)photo:(CMSampleBufferRef)freshSample inDirectory:(NSURL *)directory quality:(float)quality;
- (AVPlayerItem *)playbackItem; // nil for a still
#if TARGET_OS_IOS
- (void)saveToPhotos:(void (^)(BOOL, NSError *))done; // explicit user action
#endif
- (instancetype)init NS_UNAVAILABLE;
@end

// Caller serializes start/append/finish off main. Stop sending samples and
// invoke finish (even on failure, background or interruption). Never share
// across lens changes. No implicit permission requests or silent fallback.
@interface PLJ110Recording27 : NSObject
- (instancetype)initInDirectory:(NSURL *)directory width:(int)width height:(int)height
                     nominalFPS:(int)fps bitRate:(int)bps withAudio:(BOOL)audio;
- (instancetype)init NS_UNAVAILABLE;
// Real monotonically increasing capture sequence and 420f SOF on the host clock.
// 60 Hz and UHD modes also reject skipped sequence numbers and wrong cadence.
- (BOOL)appendVideo:(CMSampleBufferRef)sample sequence:(uint64_t)sequence;
- (BOOL)appendAudio:(CMSampleBufferRef)pcm; // 44.1/48 kHz packed PCM16/Float32, mono/stereo
- (void)finishCancelled:(BOOL)cancel completion:(void (^)(PLJ110CameraAsset27 *asset))done;
@end

// Geometry eligibility only. This does not assert system enumeration, actual
// delivery at this rate, sustained power/temperature or hardware encoding.
BOOL PLJ110CameraModeEligible27(AVCaptureDevicePosition position, CMVideoDimensions size, int fps);

#if TARGET_OS_IOS
// Query only existing AVFoundation devices with prior camera authorization.
// No registration or change to the active format. An unsupported rate never
// selects a lower one. Caller owns session configuration and interruptions.
AVCaptureDeviceInput *PLJ110CameraInput27(AVCaptureDevicePosition position, CMVideoDimensions size, int fps,
                                      AVCaptureDeviceFormat **selectedFormat, NSError **error);

// Optional public consumer for an authorized foreground app, not a replacement
// camera provider. Submit commands on main, keep the object alive until close.
// Start returns an AVFoundation session only after a real video sample. Attach
// it to AVCaptureVideoPreviewLayer on main; do not reconfigure it concurrently.
typedef void (^PLJ110MediaResult27)(PLJ110CameraAsset27 *asset, NSError *error);
@interface PLJ110ForegroundCamera27 : NSObject
// 0, 90, 180 or 270. Match the caller's preview orientation. MOV uses an
// asset transform, not a rotated pixel copy or a changed sensor mode.
@property(atomic) int presentationRotationDegrees;
- (instancetype)initWithDirectory:(NSURL *)directory;
- (instancetype)init NS_UNAVAILABLE;
- (void)openFacing:(AVCaptureDevicePosition)position size:(CMVideoDimensions)size fps:(int)fps
        completion:(void (^)(AVCaptureSession *, NSError *))ready;
- (void)takePhoto:(PLJ110MediaResult27)result;
- (void)beginRecordingWithAudio:(BOOL)audio completion:(PLJ110MediaResult27)result;
- (void)endRecording;
- (void)close;
@end
#endif

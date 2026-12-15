// SPDX-License-Identifier: MIT
#pragma once
#import <Foundation/Foundation.h>
#import "../encode27/encode27.h"

// Direct pass-through from one X9HEVC27 session (no B frames). Caller keeps
// this object alive through X9HEVC27Finish. Only publish the new file on success.
@interface X9Movie27 : NSObject
- (instancetype)initWithURL:(NSURL *)url nominalFPS:(int)fps;
// Explicit opt-in: existing permission. Packed PCM16 or Float32 mono/stereo
// at 44.1 or 48 kHz on the same clock as video. Begin exactly once at the PTS of the first submitted video
// frame, before audio or VT submission. Never silently lose the audio track.
- (instancetype)initWithURL:(NSURL *)url nominalFPS:(int)fps withAudio:(BOOL)audio;
- (BOOL)beginAtVideoPTS:(CMTime)pts;
- (BOOL)setVideoTransformBeforeStart:(CGAffineTransform)transform;
- (BOOL)appendAudio:(CMSampleBufferRef)pcm;
@property(nonatomic,readonly) CMTime audioEnd; // last accepted audio endpoint
@property(nonatomic,readonly) uint64_t videoCount; // read only after drain
- (instancetype)init NS_UNAVAILABLE;
// Call once after draining, passing the first submit/drain failure, if any.
- (void)finishWithStatus:(OSStatus)status completion:(void (^)(BOOL success))done;
@end
void X9Movie27Receive(void *context, void *frameContext, OSStatus status,
                      VTEncodeInfoFlags flags, CMSampleBufferRef sample);
// Caller supplies a borrowed Capture27 sample and a new local .heic URL.
BOOL X9WriteHEIC27(CMSampleBufferRef sample, float quality, NSURL *url);

#if TARGET_OS_IOS
// Only for an explicit user save from a foreground app with add-only permission.
// Never requests permission. No read, deletion, album access or original move.
void X9AddExportToPhotos27(NSURL *url, void (^done)(BOOL success, NSError *error));
#endif

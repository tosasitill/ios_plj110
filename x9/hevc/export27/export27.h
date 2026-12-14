// SPDX-License-Identifier: MIT
#pragma once
#import <Foundation/Foundation.h>
#import "../encode27/encode27.h"

// Direct pass-through from one X9HEVC27 session (no B frames). Caller keeps
// this object alive through X9HEVC27Finish. Only publish the new file on success.
@interface X9Movie27 : NSObject
- (instancetype)initWithURL:(NSURL *)url nominalFPS:(int)fps;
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

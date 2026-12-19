// SPDX-License-Identifier: MIT
#pragma once
#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>

// Optional, single-producer input pool for apps supplying 420f buffers. Do not
// wait on the UI queue or the queue that releases buffers. A timeout never
// overrides the threshold. The caller owns and must release successful outputs.
@interface PLJ110InputPool27 : NSObject
- (instancetype)initWithPool:(CVPixelBufferPoolRef)pool limit:(NSUInteger)limit;
- (instancetype)init NS_UNAVAILABLE;
- (CVReturn)acquire:(CVPixelBufferRef *)pixel until:(dispatch_time_t)deadline;
@end

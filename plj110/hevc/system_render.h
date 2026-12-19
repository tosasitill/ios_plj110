// SPDX-License-Identifier: MIT
// Public app-side rendering only. No registration or global capability cache.
#pragma once
#import <Metal/Metal.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreGraphics/CoreGraphics.h>

typedef struct {
    NSUInteger width, height;
    OSType sourceFormat; // Observed CV FourCC; zero for an input CGImage.
    MTLPixelFormat targetFormat;
    NSTimeInterval kernelSeconds;
} PLJ110RenderedTexture;

// A borrowed observation of this completed texture only, not evidence of codec
// hardware, display scanout, sustained performance or support on another host.
// Callback runs on the caller's serial worker; do not reenter. NULL withdraws.
typedef void (^PLJ110RenderPublisher)(const PLJ110RenderedTexture *observation);

@interface PLJ110SystemRenderer : NSObject
- (instancetype)init NS_UNAVAILABLE;
- (instancetype)initWithDevice:(id<MTLDevice>)device publisher:(PLJ110RenderPublisher)publisher;
// Caller provides a same-size, shader-readable/writable BGRA8Unorm texture.
// Synchronous. Do not call on the UI thread. Reuse renderer across the stream.
// For video, caller owns PTS reordering and downstream texture lifetime.
- (BOOL)renderPixel:(CVPixelBufferRef)pixel toTexture:(id<MTLTexture>)texture;
- (BOOL)renderImage:(CGImageRef)image toTexture:(id<MTLTexture>)texture;
// Stop after decode failure or end of stream. Idempotent; no further publishes.
- (void)close;
@end

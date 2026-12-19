// SPDX-License-Identifier: MIT
#import "system_render.h"
#import <CoreImage/CoreImage.h>

@implementation PLJ110SystemRenderer {
    id<MTLCommandQueue> _queue;
    CIContext *_context;
    PLJ110RenderPublisher _publish;
    BOOL _active;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device publisher:(PLJ110RenderPublisher)publisher
{
    self = [super init];
    if (!self || !device) return nil;
    _queue = [device newCommandQueue];
    if (!_queue) return nil;
    _context = [CIContext contextWithMTLCommandQueue:_queue
        options:@{kCIContextCacheIntermediates:@NO}];
    if (!_context) return nil;
    _publish = [publisher copy];
    return self;
}

- (BOOL)withdraw
{
    if (_active && _publish) _publish(NULL);
    _active = NO;
    return NO;
}

- (void)close
{
    [self withdraw];
    _publish = nil;
    _context = nil;
    _queue = nil;
}

- (BOOL)render:(CIImage *)image format:(OSType)format toTexture:(id<MTLTexture>)texture
{
    const MTLTextureUsage required = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    if (!_context || !image || !texture || texture.device != _queue.device ||
        texture.textureType != MTLTextureType2D || texture.pixelFormat != MTLPixelFormatBGRA8Unorm ||
        texture.framebufferOnly || (texture.usage & required) != required ||
        !CGRectEqualToRect(image.extent,CGRectMake(0,0,texture.width,texture.height)))
        return [self withdraw];

    CIRenderDestination *dst = [[CIRenderDestination alloc] initWithMTLTexture:texture commandBuffer:nil];
    if (!dst) return [self withdraw];
    dst.flipped = YES; // Top row first, sRGB SDR preview.
    dst.alphaMode = CIRenderDestinationAlphaPremultiplied;
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!srgb) return [self withdraw];
    dst.colorSpace = srgb;
    CGColorSpaceRelease(srgb);
    NSError *error = nil;
    CIRenderTask *task = [_context startTaskToRender:image toDestination:dst error:&error];
    if (!task || error) return [self withdraw];
    CIRenderInfo *info = [task waitUntilCompletedAndReturnError:&error];
    if (!info || error) return [self withdraw];

    PLJ110RenderedTexture receipt = {texture.width,texture.height,format,texture.pixelFormat,
                                 info.kernelExecutionTime};
    _active = YES;
    if (_publish) _publish(&receipt);
    return YES;
}

- (BOOL)renderPixel:(CVPixelBufferRef)pixel toTexture:(id<MTLTexture>)texture
{
    if (!pixel || CVPixelBufferGetPlaneCount(pixel) != 2) return [self withdraw];
    OSType format = CVPixelBufferGetPixelFormatType(pixel);
    switch (format) {
        case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
        case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
        case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
        case kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
            return [self render:[CIImage imageWithCVPixelBuffer:pixel] format:format toTexture:texture];
        default: return [self withdraw];
    }
}

- (BOOL)renderImage:(CGImageRef)image toTexture:(id<MTLTexture>)texture
{
    if (!image) return [self withdraw];
    return [self render:[CIImage imageWithCGImage:image] format:0 toTexture:texture];
}
@end

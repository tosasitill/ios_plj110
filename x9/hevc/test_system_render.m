// SPDX-License-Identifier: MIT
// macOS only. Synthetic grayscale bars; no camera or device input.
#import "system_render.h"
#include <assert.h>
#include <stdio.h>

#if !TARGET_OS_OSX || defined(NDEBUG)
#error Use a Mac with Metal and enabled assertions.
#endif

static id<MTLTexture> target(id<MTLDevice> device, NSUInteger w)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:w height:32 mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModeShared;
    return [device newTextureWithDescriptor:d];
}

int main(void)
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        assert(device);
        id<MTLTexture> texture = target(device,64), wrong = target(device,32);
        assert(texture && wrong);
        __block unsigned observed=0, withdrawn=0;
        PLJ110SystemRenderer *renderer = [[PLJ110SystemRenderer alloc] initWithDevice:device
            publisher:^(const PLJ110RenderedTexture *r) {
                if (!r) { ++withdrawn; return; }
                assert(r->sourceFormat == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
                assert(r->targetFormat == MTLPixelFormatBGRA8Unorm && r->width == 64 && r->height == 32);
                ++observed;
            }];
        assert(renderer);
        CVPixelBufferRef pixel = NULL;
        NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey:@{}};
        assert(!CVPixelBufferCreate(NULL,64,32,kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                                    (__bridge CFDictionaryRef)attrs,&pixel));
        assert(!CVPixelBufferLockBaseAddress(pixel,0));
        for (size_t plane=0; plane<2; ++plane) {
            uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(pixel,plane);
            size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pixel,plane);
            for (size_t y=0; y<CVPixelBufferGetHeightOfPlane(pixel,plane); ++y)
                memset(base+y*stride,plane ? 128 : (y<16 ? 32 : 192),64);
        }
        assert(!CVPixelBufferUnlockBaseAddress(pixel,0));
        assert(![renderer renderPixel:pixel toTexture:wrong] && !observed && !withdrawn);
        assert([renderer renderPixel:pixel toTexture:texture] && observed==1 && !withdrawn);
        uint8_t bytes[32][64][4];
        [texture getBytes:bytes bytesPerRow:256 fromRegion:MTLRegionMake2D(0,0,64,32) mipmapLevel:0];
        assert(bytes[4][8][1]<80 && bytes[28][8][1]>150);
        assert(![renderer renderPixel:pixel toTexture:wrong] && observed==1 && withdrawn==1);
        assert(![renderer renderImage:NULL toTexture:texture] && withdrawn==1);
        assert([renderer renderPixel:pixel toTexture:texture] && observed==2 && withdrawn==1);
        [renderer close];
        [renderer close];
        assert(![renderer renderPixel:pixel toTexture:texture] && observed==2 && withdrawn==2);
        CVPixelBufferRelease(pixel);
        puts("CI + Metal: top/bottom pixel order, bad size, withdrawal, recovery and close OK");
    }
}

// SPDX-License-Identifier: MIT
// macOS host only. Synthetic BGGR RAW10 -> real Capture27 -> HEIC -> ImageIO sRGB.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"
#define main X9UnusedPreviewMain
#include "../../camera/test_capture27_preview.m"
#undef main
#pragma clang diagnostic pop
#import "export27.h"
#import <ImageIO/ImageIO.h>

enum { Bars=8, W=1920, H=1080 };
// Black-subtracted linear R, G, B. Saturated patches are excluded from AWB;
// neutral midgrey is the reference. 480 / (1023-64) rounds to sRGB code 188.
static const uint16_t linear[Bars][3] = {
    {959,0,0}, {0,959,0}, {0,0,959}, {0,959,959}, {959,959,0},
    {0,0,0}, {480,480,480}, {959,959,959}
};
static const uint8_t srgb[Bars][3] = {
    {255,0,0}, {0,255,0}, {0,0,255}, {0,255,255}, {255,255,0},
    {0,0,0}, {188,188,188}, {255,255,255}
};

static uint8_t *chart(void)
{
    struct hakios_camera_frame f = test_frame_header(&modes[X9_CAMERA_BACK-1]);
    assert(f.bayer == 3 && f.black == 64 && !(f.width % (4*Bars)));
    source.fixtureBytes = (size_t)f.stride * f.height;
    uint8_t *raw = calloc(1, source.fixtureBytes);
    assert(raw);
    for (unsigned y=0; y<f.height; ++y) {
        uint8_t *p = raw + (size_t)y*f.stride;
        for (unsigned x=0; x<f.width; x+=4, p+=5) {
            for (unsigned i=0; i<4; ++i) {
                unsigned channel = 2 - (y & 1) - (i & 1);
                unsigned v = f.black + linear[x * Bars / f.width][channel];
                p[i] = v >> 2;
                p[4] |= (v & 3) << (2*i);
            }
        }
    }
    source.fixture = raw;
    return raw;
}

static int check_chart(CFDataRef data)
{
    CGImageSourceRef src = CGImageSourceCreateWithData(data, NULL);
    assert(src && CFEqual(CGImageSourceGetType(src), CFSTR("public.heic")));
    CGImageRef image = CGImageSourceCreateImageAtIndex(src, CGImageSourceGetPrimaryImageIndex(src), NULL);
    assert(image && CGImageGetWidth(image) == W && CGImageGetHeight(image) == H);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef ctx = CGBitmapContextCreate(NULL,W,H,8,W*4,space,
        (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    assert(ctx);
    CGContextDrawImage(ctx, CGRectMake(0,0,W,H), image);
    uint8_t *row = (uint8_t *)CGBitmapContextGetData(ctx) + (H/2)*W*4;
    int worst = 0;
    for (unsigned i=0; i<Bars; ++i) {
        uint8_t *patch = row + ((2*i+1)*W/(2*Bars))*4;
        for (int c=0; c<3; ++c) {
            int error = abs(patch[c] - srgb[i][c]);
            if (error > worst) worst = error;
        }
        printf(" %u,%u,%u",patch[0],patch[1],patch[2]);
    }
    printf(" max abs RGB error=%d\n",worst);
    CGContextRelease(ctx);
    CGColorSpaceRelease(space);
    CGImageRelease(image);
    CFRelease(src);
    return worst;
}

int main(void)
{
    @autoreleasepool {
        uint8_t *raw = chart();
        X9Capture27 *s = NULL;
        assert(!X9Capture27StartFormat(X9_CAMERA_BACK,W,H,30,&s));
        CMSampleBufferRef sample = NULL;
        assert(!X9Capture27CopySample(s,&sample) && sample);
        check_color(sample);
        CFDataRef data = X9HEIC27CopyData(sample,0.9f);
        assert(data);
        int worst = check_chart(data);
        CFRelease(data);
        CFRelease(sample);
        assert(!X9Capture27Stop(&s));
        source.fixture = NULL;
        free(raw);
        return worst > 5;
    }
}

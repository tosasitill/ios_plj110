// SPDX-License-Identifier: MIT
#pragma once
#import <Metal/Metal.h>

// 24A446 backboardd uses 0x10005 for two 2D color targets. Translate just
// that combination for the planner; do not mutate the public usage or drop
// unknown bits from other formats, view types or operations.
static inline MTLTextureUsage plj110nmv2_planner_usage(MTLPixelFormat format, MTLTextureType type,
                                                   MTLTextureUsage usage) {
    constexpr MTLTextureUsage target = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    if (type == MTLTextureType2D && usage == (target | 0x10000UL) &&
        (format == MTLPixelFormatBGRA8Unorm || format == MTLPixelFormatRGBA16Float)) {
        return target;
    }
    return usage;
}

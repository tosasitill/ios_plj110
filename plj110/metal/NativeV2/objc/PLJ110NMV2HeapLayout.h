// SPDX-License-Identifier: MIT
#pragma once
#import <Metal/Metal.h>
#import "PLJ110NMV2TextureUsage.h"
#include "plj110nm.h"

// Private automatic heaps only. Keep the usual tiled layout unless real tile padding
// costs a whole target in a tight one- or two-target heap. The public size query
// stays conservative, and an explicit offset always gets the advertised layout.
// No aliasing, extra BO, change of pixel format, or change to the GPU fence rules.
static inline void plj110nmv2_fit_heap_target(MTLTextureDescriptor *desc, uint64_t capacity,
                                          uint32_t &layout, PLJ110NmTextureLayout &tl) {
    if (layout != PLJ110NM_IMAGE_LAYOUT_U_INTERLEAVED_16X16 || tl.size <= capacity / 2 ||
        desc.pixelFormat != MTLPixelFormatRGBA16Float || desc.storageMode != MTLStorageModePrivate ||
        desc.textureType != MTLTextureType2D || desc.depth != 1 || desc.arrayLength != 1 ||
        desc.mipmapLevelCount != 1 || desc.sampleCount != 1 ||
        plj110nmv2_planner_usage(desc.pixelFormat, desc.textureType, desc.usage) !=
            (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget)) return;

    const PLJ110NmTextureDesc linear = {(uint32_t)desc.pixelFormat, (uint32_t)desc.width, (uint32_t)desc.height,
                                    1, 1, 1, 1, PLJ110NM_IMAGE_LAYOUT_LINEAR, 0};
    PLJ110NmTextureLayout candidate;
    const uint64_t limit = tl.size > capacity ? capacity : capacity / 2;
    if (plj110nm_texture_layout(&linear, &candidate) == PLJ110NM_OK && candidate.size <= limit &&
        candidate.align == tl.align) {
        tl = candidate;
        layout = linear.layout;
    }
}

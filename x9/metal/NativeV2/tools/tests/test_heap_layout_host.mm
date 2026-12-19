// SPDX-License-Identifier: MIT
// Uses a public Metal descriptor and plj110nm-ffi's real Mali layout planner. No GPU/device required.
#import "PLJ110NMV2HeapLayout.h"
#include <cassert>

static void check(MTLTextureDescriptor *desc, uint64_t capacity, bool compact) {
    uint32_t layout = PLJ110NM_IMAGE_LAYOUT_U_INTERLEAVED_16X16;
    PLJ110NmTextureDesc td = {(uint32_t)desc.pixelFormat, (uint32_t)desc.width, (uint32_t)desc.height, 1, 1,
                           (uint32_t)desc.mipmapLevelCount, (uint32_t)desc.sampleCount, layout, 0};
    PLJ110NmTextureLayout tl;
    assert(plj110nm_texture_layout(&td, &tl) == PLJ110NM_OK);
    const uint64_t advertised = tl.size;
    plj110nmv2_fit_heap_target(desc, capacity, layout, tl);
    if (compact) {
        assert(advertised == 73728 && tl.size == 61440 && tl.align == 4096);
        assert(layout == PLJ110NM_IMAGE_LAYOUT_LINEAR && tl.level_row_stride[0] == 704);
        assert(tl.level_surface_stride[0] == 704 * desc.height);
    } else {
        assert(tl.size == advertised && layout == PLJ110NM_IMAGE_LAYOUT_U_INTERLEAVED_16X16);
    }
}

int main() {
    @autoreleasepool {
        constexpr auto hdr = MTLPixelFormatRGBA16Float;
        constexpr MTLTextureUsage target = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        constexpr MTLTextureUsage hinted = target | 0x10000UL;
        assert(plj110nmv2_planner_usage(MTLPixelFormatBGRA8Unorm, MTLTextureType2D, hinted) == target);
        assert(plj110nmv2_planner_usage(hdr, MTLTextureType2D, hinted) == target);
        assert(plj110nmv2_planner_usage(hdr, MTLTextureType2D, target) == target);
        assert(plj110nmv2_planner_usage(MTLPixelFormatRGBA8Unorm, MTLTextureType2D, hinted) == hinted);
        assert(plj110nmv2_planner_usage(hdr, MTLTextureType2DArray, hinted) == hinted);
        assert(plj110nmv2_planner_usage(hdr, MTLTextureType2D, 0x10001UL) == 0x10001UL);
        assert(plj110nmv2_planner_usage(hdr, MTLTextureType2D, 0x10007UL) == 0x10007UL);
        assert(plj110nmv2_planner_usage(hdr, MTLTextureType2D, 0x30005UL) == 0x30005UL);
        auto *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                    width:86 height:86 mipmapped:NO];
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        check(d, 131072, true);   // two fit instead of one
        d.usage = hinted;
        check(d, 131072, true);   // 24A446 private usage flag 0x10000 still compacts
        assert(d.usage == hinted);
        d.usage = hinted | MTLTextureUsageShaderWrite;
        check(d, 131072, false);
        d.usage = hinted | 0x20000UL;
        check(d, 131072, false);
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        check(d, 65536, true);    // one fits instead of none
        check(d, 147456, false);  // two already fit
        check(d, 98304, false);   // either way, just one
        check(d, 49152, false);   // too small even when linear
        d.width = d.height = 96;
        check(d, 131072, false);  // no padding to save
        d.width = d.height = 86;
        d.storageMode = MTLStorageModeShared;
        check(d, 131072, false);
        d.storageMode = MTLStorageModePrivate;
        d.usage = MTLTextureUsageShaderRead;
        check(d, 131072, false);
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        d.mipmapLevelCount = 2;
        check(d, 180224, false);
        d.mipmapLevelCount = 1;
        d.pixelFormat = MTLPixelFormatBGRA8Unorm;
        check(d, 65536, false);
    }
}

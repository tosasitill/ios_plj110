// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2, Phase 4: MTLSamplerState, MTLDepthStencilState and the lazily created plj110nm
// texture views every encoder binding / attachment / blit names.
//
//  - Samplers: plj110nm_sampler_create packs the Mali v14 SAMPLER descriptor; a sampler made with
//    supportArgumentBuffers gets a descriptor-heap entry (gpuResourceID = plj110nm_sampler_resource_id).
//  - Depth-stencil: plj110nm_depth_stencil_create; nil front/back stencil descriptors mean "disabled".
//  - Texture views: one plj110nm_texture_view_create per (texture object, pixel format). A Metal texture
//    object already fixes its type, swizzle, level and slice range, so the pixel format is the only
//    free part of the key (blits may reinterpret). Views live as long as the texture object; encoders
//    keep textures alive until their command buffer is released. Added as a C function, not as a
//    category method on PLJ110NMV2Texture (whose file this owner does not edit).
//
// UNCOMPILED: written against the iOS 16 SDK without one on the Linux host.
#import "PLJ110NMV2Internal.h"
#import "PLJ110NMV2TextureUsage.h"
#include <string.h>

static std::atomic<uint64_t> g_st_samplers{0}, g_st_dss{0}, g_st_views{0}, g_st_view_failed{0};

static inline PLJ110NmDevice *plj110nmv2_st_dev(id device) {
    PLJ110NMV2State *st = plj110nmv2_state(device);
    return st ? st->_dev : NULL;
}

// ---------------------------------------------------------------------------------------------
// Sampler state.

@implementation PLJ110NMV2SamplerState
- (void)dealloc {
    PLJ110NmDevice *d = plj110nmv2_st_dev(_device);
    if (d && _handle) plj110nm_sampler_destroy(d, _handle);
}
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _resourceID; return r; }
- (MTLSamplerDescriptor *)descriptor { return [_desc copy]; }   // SPI read by some Apple frameworks
@end

// ---------------------------------------------------------------------------------------------
// Depth-stencil state.

@implementation PLJ110NMV2DepthStencilState
- (void)dealloc {
    PLJ110NmDevice *d = plj110nmv2_st_dev(_device);
    if (d && _handle) plj110nm_depth_stencil_destroy(d, _handle);
}
- (MTLDepthStencilDescriptor *)descriptor { return [_desc copy]; }
@end

static void plj110nmv2_stencil(MTLStencilDescriptor *s, PLJ110NmStencilDesc *o) {
    if (!s) {
        o->compare = MTLCompareFunctionAlways;
        o->fail = o->depth_fail = o->pass = MTLStencilOperationKeep;
        o->read_mask = o->write_mask = 0xff;
        return;
    }
    o->compare = (uint32_t)s.stencilCompareFunction;
    o->fail = (uint32_t)s.stencilFailureOperation;
    o->depth_fail = (uint32_t)s.depthFailureOperation;
    o->pass = (uint32_t)s.depthStencilPassOperation;
    o->read_mask = s.readMask;
    o->write_mask = s.writeMask;
}

// ---------------------------------------------------------------------------------------------
// Texture views.

@interface PLJ110NMV2TextureView : NSObject {
@public
    id<MTLDevice> _device;
    uint64_t _handle;
    uint8_t _descriptor[32];
    uint64_t _resourceID;     // descriptor-heap id (0: not queried / unavailable)
    BOOL _resourceQueried;
}
@end
@implementation PLJ110NMV2TextureView
- (void)dealloc {
    PLJ110NmDevice *d = plj110nmv2_st_dev(_device);
    if (d && _handle) plj110nm_texture_view_destroy(d, _handle);
}
@end

static uint32_t plj110nmv2_layers(MTLTextureType t, NSUInteger arrayLength) {
    switch (t) {
    case MTLTextureTypeCube: return 6;
    case MTLTextureTypeCubeArray: return (uint32_t)(6 * arrayLength);
    case MTLTextureType1DArray:
    case MTLTextureType2DArray:
    case MTLTextureType2DMultisampleArray: return (uint32_t)arrayLength;
    default: return 1;
    }
}

static char kPLJ110NMV2ViewsKey;

static PLJ110NMV2TextureView *plj110nmv2_view_object(id texture, MTLPixelFormat format) {
    if (![texture isKindOfClass:[PLJ110NMV2Texture class]]) return nil;
    PLJ110NMV2Texture *view = (PLJ110NMV2Texture *)texture;
    PLJ110NmDevice *d = plj110nmv2_st_dev(view->_device);
    if (!d) return nil;
    MTLPixelFormat fmt = format == MTLPixelFormatInvalid ? view->_format : format;
    @synchronized(view) {
        NSMutableDictionary *views = objc_getAssociatedObject(view, &kPLJ110NMV2ViewsKey);
        if (!views) {
            views = [NSMutableDictionary dictionary];
            objc_setAssociatedObject(view, &kPLJ110NMV2ViewsKey, views, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        if (PLJ110NMV2TextureView *v = views[@(fmt)]) return v;
        // Walk to the texture that owns the memory; levels / slices of views are relative to their parent.
        PLJ110NMV2Texture *root = view;
        uint32_t baseLevel = 0, baseLayer = 0;
        while (root->_parent && [(id)root->_parent isKindOfClass:[PLJ110NMV2Texture class]]) {
            baseLevel += (uint32_t)root->_parentLevel;
            baseLayer += (uint32_t)root->_parentSlice;
            root = (PLJ110NMV2Texture *)root->_parent;
        }
        PLJ110NmTextureViewDesc vd;
        memset(&vd, 0, sizeof vd);
        vd.resource = [root plj110nmv2_resourceID];
        if (vd.resource) {
            PLJ110NmResourceInfo info;
            if (plj110nm_resource_info(d, vd.resource, &info) == PLJ110NM_OK && root->_gpuVA >= info.gpu_va) vd.byte_offset = root->_gpuVA - info.gpu_va;
        }
        vd.texture.pixel_format = root->_ycbcrConverted ? (uint32_t)MTLPixelFormatRGBA8Unorm
                              : root->_pvrtcDecoded ? (uint32_t)(((NSUInteger)root->_format % 2) ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm)
                              : (uint32_t)root->_format;
        vd.texture.width = (uint32_t)root->_width;
        vd.texture.height = (uint32_t)root->_height;
        vd.texture.depth = (uint32_t)root->_depth;
        vd.texture.layers = plj110nmv2_layers(root->_type, root->_arrayLength);
        vd.texture.levels = (uint32_t)root->_levels;
        vd.texture.samples = (uint32_t)root->_samples;
        vd.texture.layout = root->_layout;
        vd.texture.row_stride = root->_buffer ? root->_bufferBytesPerRow : root->_iosurface ? root->_tl.level_row_stride[0] : 0;
        vd.pixel_format = (root->_ycbcrConverted && (fmt == (MTLPixelFormat)500 || fmt == (MTLPixelFormat)503 || fmt == (MTLPixelFormat)540))
                              ? (uint32_t)MTLPixelFormatRGBA8Unorm
                              : (root->_pvrtcDecoded && fmt == root->_format)
                              ? (uint32_t)(((NSUInteger)fmt % 2) ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm)
                              : (uint32_t)fmt;
        vd.texture_type = (uint32_t)view->_type;
        vd.base_level = baseLevel;
        vd.level_count = (uint32_t)view->_levels;
        vd.base_layer = baseLayer;
        vd.layer_count = plj110nmv2_layers(view->_type, view->_arrayLength);
        vd.swizzle[0] = view->_swizzle.red;
        vd.swizzle[1] = view->_swizzle.green;
        vd.swizzle[2] = view->_swizzle.blue;
        vd.swizzle[3] = view->_swizzle.alpha;
        vd.usage = (uint32_t)plj110nmv2_planner_usage(fmt, view->_type, view->_usage);
        PLJ110NMV2TextureView *v = [PLJ110NMV2TextureView new];
        v->_device = view->_device;
        int32_t r = plj110nm_texture_view_create(d, &vd, &v->_handle, v->_descriptor);
        if (r != PLJ110NM_OK) {
            uint64_t n = ++g_st_view_failed;
            if (n <= 8 || n % 256 == 0)
                plj110nmv2_log("texture view refused r=%d format=%lu type=%lu %ux%u levels=%u+%u layers=%u+%u total=%llu why=\"%s\" root: res=%llu off=%llu fmt=%u levels=%u layout=%u stride=%llu iosurface=%d buffer=%d parent=%d",
                           r, (unsigned long)fmt, (unsigned long)view->_type, vd.texture.width, vd.texture.height, vd.base_level, vd.level_count,
                           vd.base_layer, vd.layer_count, (unsigned long long)n, plj110nmv2_last_error(plj110nmv2_state(view->_device)).UTF8String,
                           (unsigned long long)vd.resource, (unsigned long long)vd.byte_offset, vd.texture.pixel_format, vd.texture.levels,
                           vd.texture.layout, (unsigned long long)vd.texture.row_stride, root->_iosurface != NULL, root->_buffer != nil, root != view);
            if (n <= 8) plj110nmv2_log("texture view refused root detail: options=0x%lx storage=%lu usage=0x%lx heap=%d owner=%s", (unsigned long)root->_options,
                                   (unsigned long)((root->_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift), (unsigned long)root->_usage,
                                   root->_heap != nil, root->_owner ? class_getName(object_getClass(root->_owner)) : "-");
            return nil;
        }
        ++g_st_views;
        views[@(fmt)] = v;
        if (fmt == view->_format) {
            view->_defaultViewHandle.store(v->_handle, std::memory_order_release);
        }
        return v;
    }
}

extern "C" uint64_t plj110nmv2_texture_view(id texture, MTLPixelFormat format, uint8_t descriptor_out[32], uint64_t *resource_id) {
    if (__builtin_expect(format == MTLPixelFormatInvalid && !descriptor_out && !resource_id && texture != nil, 1)) {
        static Class g_tex_class = Nil;
        Class tex_cls = g_tex_class;
        if (__builtin_expect(!tex_cls, 0)) {
            tex_cls = [PLJ110NMV2Texture class];
            g_tex_class = tex_cls;
        }
        if (__builtin_expect(object_getClass(texture) == tex_cls, 1)) {
            uint64_t h = ((PLJ110NMV2Texture *)texture)->_defaultViewHandle.load(std::memory_order_acquire);
            if (__builtin_expect(h != 0, 1)) return h;
        }
    }
    PLJ110NMV2TextureView *v = plj110nmv2_view_object(texture, format);
    if (!v) return 0;
    if (descriptor_out) memcpy(descriptor_out, v->_descriptor, 32);
    if (resource_id) {
        @synchronized(v) {
            if (!v->_resourceQueried) {
                v->_resourceQueried = YES;
                PLJ110NmDevice *d = plj110nmv2_st_dev(v->_device);
                if (!d || plj110nm_texture_view_resource_id(d, v->_handle, &v->_resourceID) != PLJ110NM_OK) v->_resourceID = 0;
            }
            *resource_id = v->_resourceID;
        }
    }
    return v->_handle;
}

extern "C" MTLResourceID plj110nmv2_texture_gpu_resource_id(id texture) {
    MTLResourceID r;
    r._impl = 0;
    uint64_t id_ = 0;
    if (plj110nmv2_texture_view(texture, MTLPixelFormatInvalid, NULL, &id_)) r._impl = id_;
    return r;
}

// ---------------------------------------------------------------------------------------------
// Device methods.

@implementation PLJ110NMV2DeviceMethods (OEStates)
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)desc {
    PLJ110NmDevice *d = plj110nmv2_st_dev(self);
    if (!d || !desc) return nil;
    PLJ110NmSamplerDesc sd;
    memset(&sd, 0, sizeof sd);
    sd.min_filter = (uint32_t)desc.minFilter;
    sd.mag_filter = (uint32_t)desc.magFilter;
    sd.mip_filter = (uint32_t)desc.mipFilter;
    sd.s = (uint32_t)desc.sAddressMode;
    sd.t = (uint32_t)desc.tAddressMode;
    sd.r = (uint32_t)desc.rAddressMode;
    sd.border_color = (uint32_t)desc.borderColor;
    sd.compare = (uint32_t)desc.compareFunction;
    sd.max_anisotropy = (uint32_t)MAX(desc.maxAnisotropy, (NSUInteger)1);
    sd.normalized = desc.normalizedCoordinates ? 1 : 0;
    sd.lod_average = desc.lodAverage ? 1 : 0;
    sd.support_argument_buffers = desc.supportArgumentBuffers ? 1 : 0;
    sd.lod_min = desc.lodMinClamp;
    sd.lod_max = desc.lodMaxClamp;
    PLJ110NMV2SamplerState *s = [PLJ110NMV2SamplerState new];
    s->_device = (id<MTLDevice>)self;
    int32_t r = plj110nm_sampler_create(d, &sd, &s->_handle, s->_descriptor);
    if (r != PLJ110NM_OK) {
        plj110nmv2_log("sampler refused r=%d %s min=%u mag=%u mip=%u", r,
                   plj110nmv2_last_error(plj110nmv2_state(self)).UTF8String, sd.min_filter, sd.mag_filter, sd.mip_filter);
        return nil;
    }
    if (sd.min_filter == 2 || sd.mag_filter == 2) {
        static unsigned reported;
        if (__atomic_fetch_add(&reported, 1u, __ATOMIC_RELAXED) < 4)
            plj110nmv2_log("sampler filter 2 mapped to linear min=%u mag=%u mip=%u", sd.min_filter, sd.mag_filter, sd.mip_filter);
    }
    if (desc.supportArgumentBuffers && plj110nm_sampler_resource_id(d, s->_handle, &s->_resourceID) != PLJ110NM_OK) {
        plj110nmv2_log("sampler descriptor-heap entry refused (argument buffers will refuse it)");
        s->_resourceID = 0;
    }
    s->_desc = [desc copy];
    s.label = desc.label;
    ++g_st_samplers;
    return s;
}
- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)desc {
    PLJ110NmDevice *d = plj110nmv2_st_dev(self);
    if (!d || !desc) return nil;
    PLJ110NmDepthStencilDesc dd;
    memset(&dd, 0, sizeof dd);
    dd.depth_compare = (uint32_t)desc.depthCompareFunction;
    dd.depth_write = desc.depthWriteEnabled ? 1 : 0;
    dd.stencil_enabled = (desc.frontFaceStencil || desc.backFaceStencil) ? 1 : 0;
    plj110nmv2_stencil(desc.frontFaceStencil, &dd.front);
    plj110nmv2_stencil(desc.backFaceStencil, &dd.back);
    PLJ110NMV2DepthStencilState *s = [PLJ110NMV2DepthStencilState new];
    s->_device = (id<MTLDevice>)self;
    int32_t r = plj110nm_depth_stencil_create(d, &dd, &s->_handle);
    if (r != PLJ110NM_OK) {
        plj110nmv2_log("depth-stencil state refused r=%d %s", r, plj110nmv2_last_error(plj110nmv2_state(self)).UTF8String);
        return nil;
    }
    s->_desc = [desc copy];
    s.label = desc.label;
    ++g_st_dss;
    return s;
}
// Mali v14 renders 1x and 4x MSAA natively (Panfrost: 1/2/4/8/16 by arch; 4x is the tested subset).
- (BOOL)supportsTextureSampleCount:(NSUInteger)count { return count == 1 || count == 2 || count == 4; }
- (BOOL)areProgrammableSamplePositionsSupported { return NO; }
// Standard Metal / D3D positions for the supported counts (fractions of a pixel, origin top-left).
- (void)getDefaultSamplePositions:(MTLSamplePosition *)positions count:(NSUInteger)count {
    if (!positions) return;
    if (count == 4) {
        static const float p4[4][2] = {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}};
        for (int i = 0; i < 4; ++i) positions[i] = MTLSamplePositionMake(p4[i][0], p4[i][1]);
        return;
    }
    for (NSUInteger i = 0; i < count; ++i) positions[i] = MTLSamplePositionMake(0.5f, 0.5f);
}
- (BOOL)supportsPullModelInterpolation { return NO; }   // interpolateAt* is not lowered by the compiler port
@end

extern "C" size_t plj110nmv2_states_status(char *out, size_t size) {
    return (size_t)snprintf(out, size, "samplers=%llu depth_stencil=%llu views=%llu views_refused=%llu",
                            (unsigned long long)g_st_samplers.load(), (unsigned long long)g_st_dss.load(),
                            (unsigned long long)g_st_views.load(), (unsigned long long)g_st_view_failed.load());
}

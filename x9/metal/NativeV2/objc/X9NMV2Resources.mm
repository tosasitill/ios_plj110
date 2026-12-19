// SPDX-License-Identifier: MIT
// X9 NativeMetal V2, Phase 2: resources over the x9nm_* C ABI.
//
//  - MTLBuffer: x9nm_buffer_create / _import_host. Small buffers share cache-atom isolated slabs;
//    memory returns only after every command buffer that named it completed (Rust side).
//  - MTLTexture: Mali v14 layout from x9nm_texture_layout. CPU-visible storage uses LINEAR (CPU
//    replaceRegion / getBytes work in place), Private normally uses U_INTERLEAVED_16X16.
//    IOSurface textures address the plane inside one root import of the whole surface
//    (x9nm_iosurface_import); only planes the GPU cannot address in place get a shadow.
//  - MTLHeap: automatic and placement heaps, makeAliasable, purgeable state.
//  - MTLResidencySet (iOS 18 SDK protocol; no iOS 16 client calls it): real set semantics,
//    attached to queues it extends the lifetime of every member through each commit.
//  - Memory pressure trims the BO pool and discards idle Volatile resources.

#import "X9NMV2Internal.h"
#import "X9NMV2HeapLayout.h"
#include <string.h>
#include <memory>

static inline X9nmDevice *x9nmv2_dev(id device) {
    X9NMV2State *st = x9nmv2_state(device);
    return st ? st->_dev : NULL;
}
// PVRTC1 (MTLPixelFormat 160..167) has no Mali v14 hardware format: the texture is backed
// by a linear RGBA8/RGBA8_sRGB allocation, upload CPU-decodes into it (x9nm_pvrtc_decode),
// and views are planned as the backing format. _format stays PVRTC (YCbCr precedent).
static inline MTLPixelFormat x9nmv2_pvrtc_backing(MTLPixelFormat f) {
    if (f < (MTLPixelFormat)160 || f > (MTLPixelFormat)167) return MTLPixelFormatInvalid;
    return ((NSUInteger)f % 2) ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
}
static inline MTLStorageMode x9nmv2_storage(MTLResourceOptions o) { return (MTLStorageMode)((o >> MTLResourceStorageModeShift) & 0xf); }
static inline MTLCPUCacheMode x9nmv2_cache(MTLResourceOptions o) { return (MTLCPUCacheMode)(o & 0xf); }
static inline MTLHazardTrackingMode x9nmv2_hazard(MTLResourceOptions o) { return (MTLHazardTrackingMode)((o >> MTLResourceHazardTrackingModeShift) & 0x3); }

// ---------------------------------------------------------------------------------------------
// Resource base.

@implementation X9NMV2Resource
// Resource SPI (509: fallback zero on a texture): no protected-content path, nothing is protected.
- (NSUInteger)protectionOptions { return 0; }
- (void)setProtectionOptions:(NSUInteger)o {}
// The resource whose memory backs this object: itself, its buffer/parent/heap allocation, or the
// IOSurface root / shadow its plane lives in. 0 for memoryless.
- (uint64_t)x9nmv2_resourceID { return _info.id; }
- (void)dealloc {
    X9nmDevice *d = x9nmv2_dev(_device);
    if (d && _id) x9nm_resource_release(d, _id);
}
- (MTLCPUCacheMode)cpuCacheMode { return x9nmv2_cache(_options); }
- (MTLStorageMode)storageMode { return x9nmv2_storage(_options); }
- (MTLHazardTrackingMode)hazardTrackingMode {
    MTLHazardTrackingMode m = x9nmv2_hazard(_options);
    return m == MTLHazardTrackingModeDefault ? (_heap ? MTLHazardTrackingModeUntracked : MTLHazardTrackingModeTracked) : m;
}
- (MTLResourceOptions)resourceOptions { return _options; }
- (id<MTLHeap>)heap { return _heap; }
- (NSUInteger)heapOffset { return _heap ? (NSUInteger)_info.offset : 0; }
- (NSUInteger)allocatedSize { return _id ? (NSUInteger)_info.bytes : 0; }
- (BOOL)isAliasable {
    X9nmDevice *d = x9nmv2_dev(_device);
    uint32_t a = 0;
    return d && _id && x9nm_resource_is_aliasable(d, _id, &a) == X9NM_OK && a;
}
- (void)makeAliasable {
    X9nmDevice *d = x9nmv2_dev(_device);
    if (d && _id && _heap) x9nm_resource_make_aliasable(d, _id);
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    X9nmDevice *d = x9nmv2_dev(_device);
    if (!d || !_id) return MTLPurgeableStateNonVolatile;
    uint32_t old = MTLPurgeableStateNonVolatile;
    if (x9nm_resource_set_purgeable(d, _id, (uint32_t)state, &old) != X9NM_OK) return MTLPurgeableStateNonVolatile;
    X9nmResourceInfo i;
    if (x9nm_resource_info(d, _id, &i) == X9NM_OK) {
        _info = i;
        _gpuVA = i.gpu_va;
        _cpu = x9nmv2_storage(_options) == MTLStorageModePrivate ? NULL : (uint8_t *)i.cpu;
    }
    return (MTLPurgeableState)old;
}
- (BOOL)isShareable { return NO; }   // cross-process resources: not supported (honest)
- (uint64_t)gpuResourceID { return _gpuVA; }
@end

static void x9nmv2_adopt(X9NMV2Resource *r, id device, const X9nmResourceInfo &i, MTLResourceOptions options) {
    r->_device = device;
    r->_id = i.id;
    r->_info = i;
    r->_options = options;
    r->_gpuVA = i.gpu_va;
    r->_length = i.bytes;
    r->_cpu = x9nmv2_storage(options) == MTLStorageModePrivate ? NULL : (uint8_t *)i.cpu;
}

// ---------------------------------------------------------------------------------------------
// Buffer.

@interface X9NMV2Buffer () {
@public
    void (^_deallocator)(void *pointer, NSUInteger length);
    void *_noCopyPointer;
}
@end

@implementation X9NMV2Buffer
// This backend has no per-task attribution channel.
- (void)setResponsibleProcess:(pid_t)pid { (void)pid; }
- (void)dealloc {
    X9nmDevice *d = x9nmv2_dev(_device);
    uint64_t id_ = _id;
    if (d && _id) x9nm_resource_release(d, _id);
    _id = 0;
    if (_deallocator) {
        // Metal: the deallocator runs once the GPU no longer uses the memory. Wait for the
        // resource to retire (bounded by the device fence policy) off the releasing thread.
        auto block = _deallocator;
        void *p = _noCopyPointer;
        NSUInteger n = (NSUInteger)_length;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            for (int i = 0; d && id_ && i < 3000 && x9nm_resource_retired(d, id_) == 0; ++i) usleep(10000);
            block(p, n);
        });
    }
}
- (NSUInteger)length { return (NSUInteger)_length; }
- (void *)contents { return _cpu; }
- (void)didModifyRange:(NSRange)range { [self x9nmv2_didModifyRange:range]; }
- (void)x9nmv2_didModifyRange:(NSRange)range {
    X9nmDevice *d = x9nmv2_dev(_device);
    uint64_t id_ = [self x9nmv2_resourceID];
    if (d && id_) x9nm_resource_did_modify(d, id_, range.location, range.length);
}
- (uint64_t)gpuAddress { return _gpuVA; }
// _MTLBuffer SPI (509: fallback zero): a linear texture over the buffer; 2D only, as the public call.
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow
                                  bytesPerImage:(NSUInteger)bytesPerImage {
    return [self newTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow {
    if (offset % 64 || bytesPerRow % 64 || desc.mipmapLevelCount != 1 || desc.sampleCount != 1) {
        x9nmv2_log("buffer texture refused: offset=%lu bytesPerRow=%lu (64 B alignment, single level)", (unsigned long)offset, (unsigned long)bytesPerRow);
        return nil;
    }
    X9nmTextureDesc td = {(uint32_t)desc.pixelFormat, (uint32_t)desc.width, (uint32_t)desc.height, 1, 1, 1, 1, X9NM_IMAGE_LAYOUT_LINEAR, bytesPerRow};
    X9nmTextureLayout tl;
    if (x9nm_texture_layout(&td, &tl) != X9NM_OK || offset + tl.level_row_stride[0] * ((desc.height + tl.block_height - 1) / tl.block_height) > _length) return nil;
    X9NMV2Texture *t = [X9NMV2Texture new];
    t->_device = _device;
    t->_options = _options;
    t->_owner = self;
    t->_buffer = self;
    t->_bufferOffset = offset;
    t->_bufferBytesPerRow = bytesPerRow;
    t->_gpuVA = _gpuVA + offset;
    t->_cpu = _cpu ? _cpu + offset : NULL;
    t->_info = _info;
    t->_type = desc.textureType;
    t->_format = desc.pixelFormat;
    t->_width = desc.width; t->_height = desc.height; t->_depth = 1; t->_levels = 1; t->_samples = 1; t->_arrayLength = 1;
    t->_usage = desc.usage;
    t->_swizzle = desc.swizzle;
    t->_layout = X9NM_IMAGE_LAYOUT_LINEAR;
    t->_tl = tl;
    t->_length = tl.size;
    return t;
}
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range {}  // no capture tooling: nothing consumes markers
- (void)removeAllDebugMarkers {}
- (id<MTLBuffer>)newRemoteBufferViewForDevice:(id<MTLDevice>)device { return nil; }  // single GPU
- (id<MTLBuffer>)remoteStorageBuffer { return nil; }
@end

// ---------------------------------------------------------------------------------------------
// IOSurface root: one import of the whole surface per device, shared by every texture on it.

@implementation X9NMV2SurfaceRoot
- (void)dealloc {
    X9nmDevice *d = x9nmv2_dev(_device);
    if (d && _import.root.id) x9nm_resource_release(d, _import.root.id);
    if (_surface) CFRelease(_surface);
}
- (void)prepareForGPU {
    if (!_import.shadow.id) return;
    uint32_t seed = IOSurfaceGetSeed(_surface);
    if (_seedValid.load(std::memory_order_acquire) && _lastSeed.load(std::memory_order_relaxed) == seed) return;
    X9nmDevice *d = x9nmv2_dev(_device);
    uint32_t copied = 0;
    if (d && x9nm_iosurface_sync(d, _import.root.id, seed, &copied) == X9NM_OK) {
        _lastSeed.store(seed, std::memory_order_relaxed);
        _seedValid.store(true, std::memory_order_release);
    }
}
- (void)didCompleteGPUWrite {
    X9nmDevice *d = x9nmv2_dev(_device);
    if (!d || !_surface) return;
    uint32_t copied = 0;
    if (_import.shadow.id) {
        int32_t rc = x9nm_iosurface_writeback(d, _import.root.id, &copied);
        if (rc != X9NM_OK) {
            // A later in-flight user may still own the shadow. Never sync
            // old IOSurface pixels over it or advertise a completed copy.
            static std::atomic<unsigned> failures{0};
            if (failures.fetch_add(1, std::memory_order_relaxed) < 8)
                x9nmv2_log("IOSurface writeback id=%u mask=%x rc=%d", IOSurfaceGetID(_surface), _import.shadow_plane_mask, rc);
            return;
        }
    }
    // Bump the cross-process IOSurface seed when the GPU wrote a multi-planar
    // YCbCr surface (e.g. VTPixelTransferSession writing 420v/420f for ImageQueue)
    // so downstream consumers (backboardd's seed-gated x9nmv2_refreshYcbcr)
    // convert the new frame instead of displaying cached all-zero (solid green) pixels.
    bool bumped = false;
    if (IOSurfaceGetPlaneCount(_surface) >= 2 &&
        IOSurfaceLock(_surface, 0, NULL) == 0) {
        static std::atomic<unsigned> published{0};
        const OSType fmt = IOSurfaceGetPixelFormat(_surface);
        const bool preview = (fmt == 0x34323076 || fmt == 0x34323066) && IOSurfaceGetWidth(_surface) >= 640;
        const unsigned n = preview ? published.fetch_add(1, std::memory_order_relaxed) : 0;
        const bool sample = preview && (n < 48 || (n < 4096 && n % 32 == 0));
        int y = -1;
        if (sample) {
            const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(_surface, 0);
            if (base) y = base[(IOSurfaceGetHeightOfPlane(_surface, 0) / 2) * IOSurfaceGetBytesPerRowOfPlane(_surface, 0)
                                + IOSurfaceGetWidthOfPlane(_surface, 0) / 2];
        }
        uint32_t publishedSeed = 0;
        bumped = IOSurfaceUnlock(_surface, 0, &publishedSeed) == 0;
        if (sample && bumped)
            x9nmv2_log("YCBCR publish id=%u seed=%u %zux%zu Y=%d mask=%x copied=%u",
                       IOSurfaceGetID(_surface), publishedSeed, IOSurfaceGetWidth(_surface),
                       IOSurfaceGetHeight(_surface), y, _import.shadow_plane_mask, copied);
    }
    if (copied || bumped) {
        // Keep our own seed tracking in sync so the next GPU use in this process
        // does not treat this GPU writeback/seed-bump as a CPU modification.
        uint32_t ignored = 0;
        uint32_t seed = IOSurfaceGetSeed(_surface);
        if (x9nm_iosurface_sync(d, _import.root.id, seed, &ignored) == X9NM_OK) {
            _lastSeed.store(seed, std::memory_order_relaxed);
            _seedValid.store(true, std::memory_order_release);
        }
    }
}
@end

static X9NMV2SurfaceRoot *x9nmv2_surface_root(id device, IOSurfaceRef surface) {
    X9NMV2State *st = x9nmv2_state(device);
    if (!st || !surface) return nil;
    std::lock_guard<std::mutex> g(st->_surfaceLock);
    id key = (__bridge id)surface;
    X9NMV2SurfaceRoot *root = [st->_surfaceRoots objectForKey:key];
    if (root) return root;
    size_t planes = IOSurfaceGetPlaneCount(surface);
    size_t n = planes ? planes : 1;
    if (n > 4) return nil;
    X9nmPlaneFormat pf[4];
    uint32_t pfn = 0;
    bool known = x9nm_ycbcr_planes(IOSurfaceGetPixelFormat(surface), (uint32_t)IOSurfaceGetWidth(surface), (uint32_t)IOSurfaceGetHeight(surface), pf, &pfn) == X9NM_OK && pfn == n;
    uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(surface);
    X9nmSurfacePlane p[4] = {};
    for (size_t i = 0; i < n; ++i) {
        uint8_t *pb = planes ? (uint8_t *)IOSurfaceGetBaseAddressOfPlane(surface, i) : base;
        p[i].offset = (uint64_t)(pb - base);
        p[i].row_bytes = planes ? IOSurfaceGetBytesPerRowOfPlane(surface, i) : IOSurfaceGetBytesPerRow(surface);
        p[i].width = (uint32_t)(planes ? IOSurfaceGetWidthOfPlane(surface, i) : IOSurfaceGetWidth(surface));
        p[i].height = (uint32_t)(planes ? IOSurfaceGetHeightOfPlane(surface, i) : IOSurfaceGetHeight(surface));
        p[i].bytes_per_element = (uint32_t)(planes ? IOSurfaceGetBytesPerElementOfPlane(surface, i) : IOSurfaceGetBytesPerElement(surface));
        p[i].row_align = known ? pf[i].row_align : 64;
    }
    root = [X9NMV2SurfaceRoot new];
    root->_device = device;
    if (x9nm_iosurface_import(st->_dev, IOSurfaceGetID(surface), base, IOSurfaceGetAllocSize(surface), p, (uint32_t)n, &root->_import) != X9NM_OK) {
        x9nmv2_log("IOSurface import refused id=%u: %s", IOSurfaceGetID(surface), x9nmv2_last_error(st).UTF8String);
        return nil;
    }
    CFRetain(surface);
    root->_surface = surface;
    [st->_surfaceRoots setObject:root forKey:key];
    return root;
}

// ---------------------------------------------------------------------------------------------
// Texture.

static size_t x9nmv2_layer_count(MTLTextureType t, NSUInteger arrayLength) {
    switch (t) {
    case MTLTextureTypeCube: return 6;
    case MTLTextureTypeCubeArray: return 6 * arrayLength;
    case MTLTextureType1DArray:
    case MTLTextureType2DArray:
    case MTLTextureType2DMultisampleArray: return arrayLength;
    default: return 1;
    }
}

// YCbCr 4:2:0 -> RGBA8 conversion, optimized path.
// Chroma contributions are computed once per 2x2 block (the scalar version recomputed
// them 4x) and, on arm64, 8 pixels at a time with NEON. Large frames split row pairs
// across cores. Arithmetic matches the original BT.601 fixed-point coefficients.
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define X9NM_YCBCR_NEON 1
#endif

struct X9nmYcbcrCtx {
    const uint8_t *yPlane;
    const uint8_t *cPlane;
    size_t yStride;
    size_t cStride;
    uint8_t *dst;
    uint64_t dstStride;
    NSUInteger w;
    NSUInteger h;
    bool full;
};

static inline void x9nm_ycbcr_chroma_adds(bool full, int cb, int cr, int *rAdd, int *gAdd, int *bAdd) {
    if (full) {
        *rAdd = 91881 * cr >> 16;
        *gAdd = -(22554 * cb >> 16) - (46802 * cr >> 16);
        *bAdd = 116130 * cb >> 16;
    } else {
        *rAdd = 104597 * cr >> 16;
        *gAdd = -(25675 * cb >> 16) - (53279 * cr >> 16);
        *bAdd = 132252 * cb >> 16;
    }
}

static inline uint8_t x9nm_ycbcr_clamp(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

// Convert one pair of rows (yy and yy+1 when present) sharing one chroma row.
static void x9nm_ycbcr_convert_row_pair(const X9nmYcbcrCtx *c, NSUInteger yy) {
    const uint8_t *yRow0 = c->yPlane + yy * c->yStride;
    const uint8_t *yRow1 = (yy + 1 < c->h) ? c->yPlane + (yy + 1) * c->yStride : NULL;
    const uint8_t *cRow = c->cPlane + (yy / 2) * c->cStride;
    uint8_t *dst0 = c->dst + yy * c->dstStride;
    uint8_t *dst1 = yRow1 ? c->dst + (yy + 1) * c->dstStride : NULL;
    NSUInteger xx = 0;
#if X9NM_YCBCR_NEON
    // 8 pixels per iteration: 4 chroma pairs duplicated horizontally, adds reused for both rows.
    static const uint8_t cbIdx[8] = {0, 0, 2, 2, 4, 4, 6, 6};
    static const uint8_t crIdx[8] = {1, 1, 3, 3, 5, 5, 7, 7};
    const uint8x8_t cbSel = vld1_u8(cbIdx);
    const uint8x8_t crSel = vld1_u8(crIdx);
    const int32_t rCoef = c->full ? 91881 : 104597;
    const int32_t gCbCoef = c->full ? 22554 : 25675;
    const int32_t gCrCoef = c->full ? 46802 : 53279;
    const int32_t bCoef = c->full ? 116130 : 132252;
    for (; xx + 8 <= c->w; xx += 8) {
        uint8x8_t c8 = vld1_u8(cRow + xx);   // xx even: byte offset == pixel offset (2 bytes / 2 px)
        int16x8_t cb16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vtbl1_u8(c8, cbSel))), vdupq_n_s16(128));
        int16x8_t cr16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vtbl1_u8(c8, crSel))), vdupq_n_s16(128));
        int32x4_t cb[2] = {vmovl_s16(vget_low_s16(cb16)), vmovl_s16(vget_high_s16(cb16))};
        int32x4_t cr[2] = {vmovl_s16(vget_low_s16(cr16)), vmovl_s16(vget_high_s16(cr16))};
        int32x4_t rAdd[2], gAdd[2], bAdd[2];
        for (int k = 0; k < 2; ++k) {
            rAdd[k] = vshrq_n_s32(vmulq_n_s32(cr[k], rCoef), 16);
            gAdd[k] = vnegq_s32(vaddq_s32(vshrq_n_s32(vmulq_n_s32(cb[k], gCbCoef), 16),
                                          vshrq_n_s32(vmulq_n_s32(cr[k], gCrCoef), 16)));
            bAdd[k] = vshrq_n_s32(vmulq_n_s32(cb[k], bCoef), 16);
        }
        const uint8_t *yRows[2] = {yRow0, yRow1};
        uint8_t *dstRows[2] = {dst0, dst1};
        for (int row = 0; row < 2; ++row) {
            if (!yRows[row]) continue;
            uint16x8_t y16 = vmovl_u8(vld1_u8(yRows[row] + xx));
            int32x4_t yv[2] = {vmovl_s16(vreinterpret_s16_u16(vget_low_u16(y16))),
                               vmovl_s16(vreinterpret_s16_u16(vget_high_u16(y16)))};
            uint16x4_t r16[2], g16[2], b16[2];
            for (int k = 0; k < 2; ++k) {
                int32x4_t base = c->full ? yv[k]
                    : vshrq_n_s32(vmulq_n_s32(vsubq_s32(yv[k], vdupq_n_s32(16)), 76309), 16);
                r16[k] = vqmovun_s32(vaddq_s32(base, rAdd[k]));
                g16[k] = vqmovun_s32(vaddq_s32(base, gAdd[k]));
                b16[k] = vqmovun_s32(vaddq_s32(base, bAdd[k]));
            }
            uint8x8x4_t out;
            out.val[0] = vqmovn_u16(vcombine_u16(r16[0], r16[1]));
            out.val[1] = vqmovn_u16(vcombine_u16(g16[0], g16[1]));
            out.val[2] = vqmovn_u16(vcombine_u16(b16[0], b16[1]));
            out.val[3] = vdup_n_u8(255);
            vst4_u8(dstRows[row] + xx * 4, out);
        }
    }
#endif
    for (; xx < c->w; xx += 2) {
        int cb = cRow[xx] - 128, cr = cRow[xx + 1] - 128;   // xx even or last odd pixel: pair offset == xx (xx even here unless w odd tail handled below)
        if (xx & 1) { cb = cRow[xx - 1] - 128; cr = cRow[xx] - 128; }
        int rAdd, gAdd, bAdd;
        x9nm_ycbcr_chroma_adds(c->full, cb, cr, &rAdd, &gAdd, &bAdd);
        const uint8_t *yRows[2] = {yRow0, yRow1};
        uint8_t *dstRows[2] = {dst0, dst1};
        for (int row = 0; row < 2; ++row) {
            if (!yRows[row]) continue;
            for (NSUInteger px = xx; px < MIN(xx + 2, c->w); ++px) {
                int Y = yRows[row][px];
                int base = c->full ? Y : (76309 * (Y - 16) >> 16);
                uint8_t *d = dstRows[row] + px * 4;
                d[0] = x9nm_ycbcr_clamp(base + rAdd);
                d[1] = x9nm_ycbcr_clamp(base + gAdd);
                d[2] = x9nm_ycbcr_clamp(base + bAdd);
                d[3] = 255;
            }
        }
    }
}

static void x9nm_ycbcr444_convert(const X9nmYcbcrCtx *c) {
    for (NSUInteger yy = 0; yy < c->h; ++yy) {
        const uint8_t *yRow = c->yPlane + yy * c->yStride;
        const uint8_t *cRow = c->cPlane + yy * c->cStride;
        uint8_t *dst = c->dst + yy * c->dstStride;
        for (NSUInteger xx = 0; xx < c->w; ++xx) {
            int cb = cRow[xx * 2] - 128;
            int cr = cRow[xx * 2 + 1] - 128;
            int rAdd, gAdd, bAdd;
            x9nm_ycbcr_chroma_adds(c->full, cb, cr, &rAdd, &gAdd, &bAdd);
            int Y = yRow[xx];
            int base = c->full ? Y : (76309 * (Y - 16) >> 16);
            uint8_t *d = dst + xx * 4;
            d[0] = x9nm_ycbcr_clamp(base + rAdd);
            d[1] = x9nm_ycbcr_clamp(base + gAdd);
            d[2] = x9nm_ycbcr_clamp(base + bAdd);
            d[3] = 255;
        }
    }
}

static void x9nm_ycbcr_convert(const X9nmYcbcrCtx *c) {
    NSUInteger pairs = (c->h + 1) / 2;
    // Parallelize only where it pays: >=1 Mpx. Chunks of row pairs, bounded fan-out.
    if ((uint64_t)c->w * c->h >= (1u << 20) && pairs >= 8) {
        NSUInteger chunks = MIN((NSUInteger)8, pairs);
        dispatch_apply(chunks, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t chunk) {
            NSUInteger begin = pairs * chunk / chunks;
            NSUInteger end = pairs * (chunk + 1) / chunks;
            for (NSUInteger p = begin; p < end; ++p) x9nm_ycbcr_convert_row_pair(c, p * 2);
        });
    } else {
        for (NSUInteger p = 0; p < pairs; ++p) x9nm_ycbcr_convert_row_pair(c, p * 2);
    }
}

static void x9nm_ycbcr_pack_raw_row_pair(const X9nmYcbcrCtx *c, NSUInteger y0) {
    NSUInteger w = c->w;
    const uint8_t *yRow0 = c->yPlane + y0 * c->yStride;
    const uint8_t *yRow1 = (y0 + 1 < c->h) ? (c->yPlane + (y0 + 1) * c->yStride) : NULL;
    const uint8_t *uvRow = c->cPlane + (y0 / 2) * c->cStride;
    uint8_t *d0 = c->dst + y0 * c->dstStride;
    uint8_t *d1 = yRow1 ? (c->dst + (y0 + 1) * c->dstStride) : NULL;
    NSUInteger x = 0;
#if X9NM_YCBCR_NEON
    // Duplicate each interleaved chroma pair across its 2x2 luma block.
    for (; x + 16 <= w; x += 16) {
        uint8x8x2_t uv = vld2_u8(uvRow + x);
        uint8x16x4_t out;
        out.val[0] = vcombine_u8(vzip1_u8(uv.val[1], uv.val[1]), vzip2_u8(uv.val[1], uv.val[1]));
        out.val[1] = vld1q_u8(yRow0 + x);
        out.val[2] = vcombine_u8(vzip1_u8(uv.val[0], uv.val[0]), vzip2_u8(uv.val[0], uv.val[0]));
        out.val[3] = vdupq_n_u8(255);
        vst4q_u8(d0 + x * 4, out);
        if (d1) {
            out.val[1] = vld1q_u8(yRow1 + x);
            vst4q_u8(d1 + x * 4, out);
        }
    }
#endif
    for (; x < w; x += 2) {
        uint8_t u = uvRow[x];
        uint8_t v = uvRow[x + 1];
        d0[x * 4 + 0] = v; d0[x * 4 + 1] = yRow0[x]; d0[x * 4 + 2] = u; d0[x * 4 + 3] = 255;
        if (x + 1 < w) {
            d0[(x + 1) * 4 + 0] = v; d0[(x + 1) * 4 + 1] = yRow0[x + 1]; d0[(x + 1) * 4 + 2] = u; d0[(x + 1) * 4 + 3] = 255;
        }
        if (d1) {
            d1[x * 4 + 0] = v; d1[x * 4 + 1] = yRow1[x]; d1[x * 4 + 2] = u; d1[x * 4 + 3] = 255;
            if (x + 1 < w) {
                d1[(x + 1) * 4 + 0] = v; d1[(x + 1) * 4 + 1] = yRow1[x + 1]; d1[(x + 1) * 4 + 2] = u; d1[(x + 1) * 4 + 3] = 255;
            }
        }
    }
}

// Apple MTLPixelFormatRGB8_420_2P (540): verified on Apple Silicon GPU to return raw
// unconverted channels (R=V/Cr, G=Y, B=U/Cb, A=1.0), unlike 500 (YCBCR8_420_2P) which
// returns YCbCr->RGB.
static void x9nm_ycbcr_pack_raw(const X9nmYcbcrCtx *c) {
    NSUInteger pairs = (c->h + 1) / 2;
    if ((uint64_t)c->w * c->h >= (1u << 20) && pairs >= 8) {
        NSUInteger chunks = MIN((NSUInteger)8, pairs);
        dispatch_apply(chunks, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t chunk) {
            NSUInteger begin = pairs * chunk / chunks;
            NSUInteger end = pairs * (chunk + 1) / chunks;
            for (NSUInteger p = begin; p < end; ++p) x9nm_ycbcr_pack_raw_row_pair(c, p * 2);
        });
    } else {
        for (NSUInteger p = 0; p < pairs; ++p) x9nm_ycbcr_pack_raw_row_pair(c, p * 2);
    }
}

// Cross-texture cache: compositors may recreate the MTLTexture for the same IOSurface
// every frame; seed equality then makes conversion pure waste. Retaining the surface
// prevents IOSurfaceID reuse from aliasing a different image. Bounded: 4 entries / 64 MB.
struct X9nmYcbcrCacheEntry {
    IOSurfaceRef surface;   // retained
    uint32_t seed;
    NSUInteger w, h;
    OSType fourcc;
    MTLPixelFormat format;
    std::shared_ptr<const std::vector<uint8_t>> rgba;   // tight rows, w*4
};
static std::mutex &x9nm_ycbcr_cache_lock() { static std::mutex m; return m; }
static std::vector<X9nmYcbcrCacheEntry> &x9nm_ycbcr_cache() { static std::vector<X9nmYcbcrCacheEntry> v; return v; }

static std::shared_ptr<const std::vector<uint8_t>> x9nm_ycbcr_cache_get(IOSurfaceRef surface, uint32_t seed,
                                                                        NSUInteger w, NSUInteger h, OSType fourcc,
                                                                        MTLPixelFormat format) {
    std::lock_guard<std::mutex> g(x9nm_ycbcr_cache_lock());
    auto &v = x9nm_ycbcr_cache();
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i].surface == surface && v[i].seed == seed && v[i].w == w && v[i].h == h &&
            v[i].fourcc == fourcc && v[i].format == format) {
            auto hit = v[i].rgba;
            if (i + 1 != v.size()) { auto e = v[i]; v.erase(v.begin() + i); v.push_back(e); }   // LRU touch
            return hit;
        }
    }
    return nullptr;
}

static void x9nm_ycbcr_cache_put(IOSurfaceRef surface, uint32_t seed, NSUInteger w, NSUInteger h, OSType fourcc,
                                  MTLPixelFormat format, const uint8_t *dst, uint64_t dstStride) {
    size_t bytes = (size_t)w * 4 * h;
    if (!bytes || bytes > (64u << 20)) return;
    auto rgba = std::make_shared<std::vector<uint8_t>>(bytes);
    for (NSUInteger yy = 0; yy < h; ++yy) memcpy(rgba->data() + yy * w * 4, dst + yy * dstStride, w * 4);
    std::lock_guard<std::mutex> g(x9nm_ycbcr_cache_lock());
    auto &v = x9nm_ycbcr_cache();
    for (size_t i = 0; i < v.size();) {
        if (v[i].surface == surface && v[i].format == format) { CFRelease(v[i].surface); v.erase(v.begin() + i); }
        else ++i;
    }
    CFRetain(surface);
    v.push_back({surface, seed, w, h, fourcc, format, rgba});
    size_t total = 0;
    for (auto &e : v) total += e.rgba->size();
    while (v.size() > 4 || total > (64u << 20)) {
        total -= v.front().rgba->size();
        CFRelease(v.front().surface);
        v.erase(v.begin());
    }
}

@implementation X9NMV2Texture
// This backend has no per-task attribution channel.
- (void)setResponsibleProcess:(pid_t)pid { (void)pid; }
- (void)dealloc {
    if (_iosurface) CFRelease(_iosurface);
}
// NSDiscardableContent (544: MobileSlideShow): NativeMetal textures are never purged behind the client.
- (BOOL)beginContentAccess { return YES; }
// Convert the two-plane 420v/420f IOSurface into this texture's RGBA8 backing (BT.601;
// 420f full range, 420v limited). Seed-gated: static thumbnails convert once.
- (void)x9nmv2_refreshYcbcr {
    if (!_ycbcrConverted || !_iosurface || !_cpu) return;
    uint32_t seed = IOSurfaceGetSeed(_iosurface);
    if (_ycbcrSeedValid && _ycbcrSeed == seed) return;
    NSUInteger w = MIN(_width, IOSurfaceGetWidth(_iosurface));
    NSUInteger h = MIN(_height, IOSurfaceGetHeight(_iosurface));
    if (!w || !h) return;
    OSType fourcc = IOSurfaceGetPixelFormat(_iosurface);
    uint64_t dstStride = _tl.level_row_stride[0];
    // Same surface+seed+format already converted for another texture object: copy, don't reconvert.
    if (auto hit = x9nm_ycbcr_cache_get(_iosurface, seed, w, h, fourcc, _format)) {
        for (NSUInteger yy = 0; yy < h; ++yy) memcpy(_cpu + yy * dstStride, hit->data() + yy * w * 4, w * 4);
    } else {
        if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, NULL) != 0) return;
        const uint8_t *yPlane = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(_iosurface, 0);
        const uint8_t *uvPlane = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(_iosurface, 1);
        size_t yStride = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0);
        size_t uvStride = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1);
        static std::atomic<uint32_t> ycbcr_diag[2]{};
        uint32_t sample = w >= 640 ? ycbcr_diag[w > h].fetch_add(1, std::memory_order_relaxed) : 0;
        if (yPlane && uvPlane && w >= 640 && (sample < 32 || (sample < 4096 && sample % 32 == 0))) {
            size_t cy = h / 2, cx = w / 2;
            uint8_t ys = yPlane[cy * yStride + cx];
            uint8_t us = uvPlane[(cy / 2) * uvStride + (cx & ~1u)];
            uint8_t vs = uvPlane[(cy / 2) * uvStride + (cx & ~1u) + 1];
            x9nmv2_log("YCBCR refresh: fmt=%lu %lux%lu fourcc=%08x seed=%u center Y=%u U=%u V=%u id=%u n=%u",
                       (unsigned long)_format, (unsigned long)w, (unsigned long)h, fourcc, seed, ys, us, vs, IOSurfaceGetID(_iosurface), sample);
        }
        X9nmYcbcrCtx ctx{yPlane, uvPlane, yStride, uvStride,
                         _cpu, dstStride, w, h, fourcc == 0x34323066 || fourcc == 0x34343466};   // '420f'/'444f' full, '420v'/'444v' limited
        if (_format == (MTLPixelFormat)540) x9nm_ycbcr_pack_raw(&ctx);
        else if (fourcc == 0x34343466 || fourcc == 0x34343476 || _format == (MTLPixelFormat)503) x9nm_ycbcr444_convert(&ctx);
        else x9nm_ycbcr_convert(&ctx);
        IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, NULL);
        x9nm_ycbcr_cache_put(_iosurface, seed, w, h, fourcc, _format, _cpu, dstStride);
    }
    _ycbcrSeed = seed;
    _ycbcrSeedValid = YES;
    X9nmDevice *d = x9nmv2_dev(_device);
    if (d && _id) x9nm_resource_did_modify(d, _id, 0, _length);
}
- (void)endContentAccess {}
- (void)discardContentIfPossible {}
- (BOOL)isContentDiscarded { return NO; }
- (MTLTextureType)textureType { return _type; }
- (MTLPixelFormat)pixelFormat { return _format; }
- (NSUInteger)width { return _width; }
- (NSUInteger)height { return _height; }
- (NSUInteger)depth { return _depth; }
- (NSUInteger)mipmapLevelCount { return _levels; }
- (NSUInteger)sampleCount { return _samples; }
- (NSUInteger)arrayLength { return _arrayLength; }
- (MTLTextureUsage)usage { return _usage; }
- (BOOL)isFramebufferOnly { return _framebufferOnly; }
- (BOOL)allowGPUOptimizedContents { return _gpuOptimized; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (MTLTextureSwizzleChannels)swizzle { return _swizzle; }
- (BOOL)isSparse { return NO; }
- (IOSurfaceRef)iosurface { return _iosurface; }
- (NSUInteger)iosurfacePlane { return _plane; }
- (id<MTLBuffer>)buffer { return _buffer; }
- (NSUInteger)bufferOffset { return _bufferOffset; }
- (NSUInteger)bufferBytesPerRow { return _bufferBytesPerRow; }
- (id<MTLTexture>)parentTexture { return _parent; }
- (NSUInteger)parentRelativeLevel { return _parentLevel; }
- (NSUInteger)parentRelativeSlice { return _parentSlice; }
- (id<MTLResource>)rootResource { return _parent ? _parent.rootResource : (_buffer ?: (id<MTLResource>)self); }
- (uint64_t)gpuAddress { return _gpuVA; }
- (MTLResourceID)gpuResourceID { return x9nmv2_texture_gpu_resource_id(self); }
- (id<MTLTexture>)remoteStorageTexture { return nil; }
- (id<MTLTexture>)newRemoteTextureViewForDevice:(id<MTLDevice>)device { return nil; }
- (MTLSharedTextureHandle *)newSharedTextureHandle { return nil; } // cross-process textures: not supported
- (NSUInteger)firstMipmapInTail { return 0; }
- (NSUInteger)tailSizeInBytes { return 0; }

// CPU access works on LINEAR storage only (Metal forbids it for Private, where we tile).
- (BOOL)x9nmv2_cpuSlice:(NSUInteger)slice level:(NSUInteger)level region:(MTLRegion)region rowBytes:(NSUInteger *)rowBytes base:(uint8_t **)base {
    if (!_cpu || _layout != X9NM_IMAGE_LAYOUT_LINEAR || level >= _tl.level_count) return NO;
    NSUInteger w = MAX(_width >> level, (NSUInteger)1), h = MAX(_height >> level, (NSUInteger)1), dd = MAX(_depth >> level, (NSUInteger)1);
    if (region.origin.x + region.size.width > w || region.origin.y + region.size.height > h || region.origin.z + region.size.depth > dd) return NO;
    if (region.origin.x % _tl.block_width || region.origin.y % _tl.block_height) return NO;
    uint64_t rs = _tl.level_row_stride[level];
    *rowBytes = (NSUInteger)rs;
    *base = _cpu + slice * _tl.array_stride + _tl.level_offset[level] + region.origin.z * _tl.level_surface_stride[level]
          + (region.origin.y / _tl.block_height) * rs + (region.origin.x / _tl.block_width) * _tl.block_bytes;
    return YES;
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi {
    if (_pvrtcDecoded) {
        // Whole-level uploads only: PVRTC words are Morton-ordered and every texel depends
        // on neighbouring words, so a partial region has no well-defined decode.
        NSUInteger lw = MAX(_width >> level, (NSUInteger)1), lh = MAX(_height >> level, (NSUInteger)1);
        BOOL fourBpp = ((NSUInteger)_format - 160) / 2 % 2 == 1;
        NSUInteger bw = fourBpp ? 4 : 8;
        NSUInteger wordW = MAX((lw + bw - 1) / bw, (NSUInteger)2), wordH = MAX((lh + 3) / 4, (NSUInteger)2);
        while (wordW & (wordW - 1)) wordW <<= 1;
        while (wordH & (wordH - 1)) wordH <<= 1;
        uint64_t total = (uint64_t)wordW * wordH * 8;
        // Contiguous Morton array: bytesPerRow is either the block-row bytes or the
        // texel-row bytes (both describe the same unpadded array); padded rows refuse.
        BOOL contiguous = bpr == 0 || bpr == total / wordH || bpr == total / lh;
        if (!bytes || !_cpu || _layout != X9NM_IMAGE_LAYOUT_LINEAR || level >= _levels ||
            region.origin.x || region.origin.y || region.origin.z || region.size.width != lw ||
            region.size.height != lh || region.size.depth != 1 || !contiguous || (bpi && bpi < total)) {
            x9nmv2_log("PVRTC replaceRegion refused: fmt=%lu level=%lu region=%lux%lu bpr=%lu bpi=%lu cpu=%d",
                       (unsigned long)_format, (unsigned long)level, (unsigned long)region.size.width,
                       (unsigned long)region.size.height, (unsigned long)bpr, (unsigned long)bpi, _cpu != NULL);
            return;
        }
        uint8_t *dst = _cpu + slice * _tl.array_stride + _tl.level_offset[level];
        if (x9nm_pvrtc_decode((uint32_t)_format, (uint32_t)lw, (uint32_t)lh, (const uint8_t *)bytes, total,
                              dst, _tl.level_surface_stride[level], _tl.level_row_stride[level]) != X9NM_OK) {
            x9nmv2_log("PVRTC decode refused: fmt=%lu %lux%lu level=%lu", (unsigned long)_format,
                       (unsigned long)lw, (unsigned long)lh, (unsigned long)level);
            return;
        }
        X9nmDevice *d = x9nmv2_dev(_device);
        uint64_t id_ = [self x9nmv2_resourceID];
        if (d && id_) x9nm_resource_did_modify(d, id_, (uint64_t)(dst - (uint8_t *)_info.cpu), _tl.level_surface_stride[level]);
        return;
    }
    NSUInteger rs = 0;
    uint8_t *dst = NULL;
    if (!bytes || ![self x9nmv2_cpuSlice:slice level:level region:region rowBytes:&rs base:&dst]) {
        x9nmv2_log("replaceRegion refused: storage=%lu layout=%u level=%lu", (unsigned long)self.storageMode, _layout, (unsigned long)level);
        return;
    }
    NSUInteger rowsB = (region.size.height + _tl.block_height - 1) / _tl.block_height;
    NSUInteger rowLen = (region.size.width + _tl.block_width - 1) / _tl.block_width * _tl.block_bytes;
    for (NSUInteger z = 0; z < region.size.depth; ++z)
        for (NSUInteger y = 0; y < rowsB; ++y)
            memcpy(dst + z * _tl.level_surface_stride[level] + y * rs, (const uint8_t *)bytes + z * bpi + y * bpr, rowLen);
    X9nmDevice *d = x9nmv2_dev(_device);
    uint64_t id_ = [self x9nmv2_resourceID];
    if (d && id_) {
        uint64_t start = (uint64_t)(dst - (uint8_t *)_info.cpu);   // relative to the backing resource
        uint64_t span = (region.size.depth - 1) * _tl.level_surface_stride[level] + (rowsB - 1) * rs + rowLen;
        x9nm_resource_did_modify(d, id_, start, span);
    }
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bpr bytesPerImage:0];
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    if (_pvrtcDecoded) { // backing holds decoded RGBA8; PVRTC re-encode is not implemented
        x9nmv2_log("PVRTC getBytes refused: fmt=%lu (decoded backing, no re-encode)", (unsigned long)_format);
        return;
    }
    NSUInteger rs = 0;
    uint8_t *src = NULL;
    if (!bytes || ![self x9nmv2_cpuSlice:slice level:level region:region rowBytes:&rs base:&src]) {
        x9nmv2_log("getBytes refused: storage=%lu layout=%u", (unsigned long)self.storageMode, _layout);
        return;
    }
    NSUInteger rowsB = (region.size.height + _tl.block_height - 1) / _tl.block_height;
    NSUInteger rowLen = (region.size.width + _tl.block_width - 1) / _tl.block_width * _tl.block_bytes;
    for (NSUInteger z = 0; z < region.size.depth; ++z)
        for (NSUInteger y = 0; y < rowsB; ++y)
            memcpy((uint8_t *)bytes + z * bpi + y * bpr, src + z * _tl.level_surface_stride[level] + y * rs, rowLen);
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    [self getBytes:bytes bytesPerRow:bpr bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)f textureType:(MTLTextureType)t levels:(NSRange)levels slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)sw {
    if (levels.location + levels.length > _levels || levels.length == 0 || slices.length == 0) return nil;
    // A combined Depth32Float_Stencil8 texture is two planes: its Depth32Float and Stencil8 views name them (the
    // planner's zs_plane gives the offsets). Every other view keeps the element size.
    const BOOL zsPlane = _format == MTLPixelFormatDepth32Float_Stencil8 && (f == MTLPixelFormatDepth32Float || f == MTLPixelFormatStencil8);
    // A converted YCbCr texture views as its RGBA8 backing (same 4-byte element).
    MTLPixelFormat probeFmt = (_ycbcrConverted && (f == (MTLPixelFormat)500 || f == (MTLPixelFormat)503 || f == (MTLPixelFormat)540)) ? MTLPixelFormatRGBA8Unorm
                              : (_pvrtcDecoded && f == _format) ? x9nmv2_pvrtc_backing(f) : f;
    X9nmTextureDesc probe = {(uint32_t)probeFmt, 1, 1, 1, 1, 1, 1, X9NM_IMAGE_LAYOUT_LINEAR, 0};
    X9nmTextureLayout pl;
    if (!zsPlane && (x9nm_texture_layout(&probe, &pl) != X9NM_OK || pl.block_bytes != _tl.block_bytes)) return nil; // views keep the element size
    // The plane's layout and its offset inside the combined allocation (Z32 at 0, S8 after the Z32 plane).
    X9nmTextureLayout planeTL = _tl;
    uint64_t planeOff = 0;
    if (zsPlane) {
        X9nmTextureDesc pd = {(uint32_t)f, (uint32_t)_width, (uint32_t)_height, (uint32_t)_depth, (uint32_t)x9nmv2_layer_count(_type, _arrayLength),
                              (uint32_t)_levels, (uint32_t)_samples, _layout, 0};
        if (x9nm_texture_layout(&pd, &planeTL) != X9NM_OK) return nil;
        if (f == MTLPixelFormatStencil8) planeOff = _tl.size - planeTL.size;
    }
    X9NMV2Texture *v = [X9NMV2Texture new];
    v->_device = _device;
    v->_options = _options;
    v->_owner = self;
    v->_parent = self;
    v->_parentLevel = levels.location;
    v->_parentSlice = slices.location;
    v->_info = _info;
    v->_type = t;
    v->_format = f;
    v->_width = MAX(_width >> levels.location, (NSUInteger)1);
    v->_height = MAX(_height >> levels.location, (NSUInteger)1);
    v->_depth = MAX(_depth >> levels.location, (NSUInteger)1);
    v->_levels = levels.length;
    v->_samples = _samples;
    v->_arrayLength = (t == MTLTextureTypeCube || t == MTLTextureTypeCubeArray) ? MAX(slices.length / 6, (NSUInteger)1) : slices.length;
    v->_usage = _usage;
    v->_swizzle = sw;
    v->_layout = _layout;
    v->_tl = planeTL;
    for (NSUInteger i = 0; i < levels.length; ++i) {
        v->_tl.level_offset[i] = planeTL.level_offset[levels.location + i];
        v->_tl.level_row_stride[i] = planeTL.level_row_stride[levels.location + i];
        v->_tl.level_surface_stride[i] = planeTL.level_surface_stride[levels.location + i];
    }
    v->_tl.level_count = (uint32_t)levels.length;
    uint64_t base = planeOff + slices.location * planeTL.array_stride;
    v->_gpuVA = _gpuVA + base;
    v->_cpu = _cpu ? _cpu + base : NULL;
    v->_buffer = _buffer;
    v->_bufferOffset = _bufferOffset;
    v->_iosurface = _iosurface ? (IOSurfaceRef)CFRetain(_iosurface) : NULL;
    v->_plane = _plane;
    v->_root = _root;
    v->_pvrtcDecoded = _pvrtcDecoded && f == _format;
    return v;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)f textureType:(MTLTextureType)t levels:(NSRange)l slices:(NSRange)s {
    return [self newTextureViewWithPixelFormat:f textureType:t levels:l slices:s swizzle:MTLTextureSwizzleChannelsDefault];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)f {
    return [self newTextureViewWithPixelFormat:f textureType:_type levels:NSMakeRange(0, _levels) slices:NSMakeRange(0, x9nmv2_layer_count(_type, _arrayLength))];
}
@end

// ---------------------------------------------------------------------------------------------
// Heap.

extern "C" id<MTLTexture> x9nmv2_new_texture(id device, MTLTextureDescriptor *desc, X9NMV2Heap *heap, uint64_t heapOffset);

@implementation X9NMV2Heap
- (void)dealloc {
    X9nmDevice *d = x9nmv2_dev(_device);
    if (d && _id) x9nm_resource_release(d, _id);
}
- (NSUInteger)size { return (NSUInteger)_info.bytes; }
- (MTLHeapType)type { return _desc.type; }
- (MTLStorageMode)storageMode { return _desc.storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _desc.cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _desc.hazardTrackingMode == MTLHazardTrackingModeDefault ? MTLHazardTrackingModeUntracked : _desc.hazardTrackingMode; }
- (MTLResourceOptions)resourceOptions { return _desc.resourceOptions; }
- (uint64_t)x9nmv2_usage:(NSUInteger)i align:(NSUInteger)align {
    X9nmDevice *d = x9nmv2_dev(_device);
    uint64_t u[3] = {0, 0, 0};
    if (d) x9nm_heap_usage(d, _id, align ?: 1, u);
    return u[i];
}
- (NSUInteger)usedSize { return (NSUInteger)[self x9nmv2_usage:0 align:1]; }
- (NSUInteger)currentAllocatedSize { return _purgeable == MTLPurgeableStateEmpty ? 0 : (NSUInteger)_info.bytes; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment { return (NSUInteger)[self x9nmv2_usage:2 align:alignment]; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    X9nmDevice *d = x9nmv2_dev(_device);
    uint32_t old = MTLPurgeableStateNonVolatile;
    if (d && x9nm_resource_set_purgeable(d, _id, (uint32_t)state, &old) == X9NM_OK && state != MTLPurgeableStateKeepCurrent) _purgeable = state;
    return (MTLPurgeableState)old;
}
- (X9nmResourceInfo)x9nmv2_alloc:(uint64_t)bytes align:(uint64_t)align offset:(uint64_t)offset kind:(uint16_t)kind ok:(BOOL *)ok {
    X9nmResourceInfo i = {};
    X9nmDevice *d = x9nmv2_dev(_device);
    *ok = d && x9nm_heap_alloc(d, _id, bytes, align, offset, kind, &i) == X9NM_OK;
    return i;
}
- (id<MTLBuffer>)x9nmv2_buffer:(NSUInteger)length options:(MTLResourceOptions)options offset:(uint64_t)offset {
    BOOL ok = NO;
    X9nmResourceInfo i = [self x9nmv2_alloc:length align:256 offset:offset kind:X9NM_RESOURCE_KIND_BUFFER ok:&ok];
    if (!ok) return nil;
    X9NMV2Buffer *b = [X9NMV2Buffer new];
    x9nmv2_adopt(b, _device, i, (options & ~(0xfULL << MTLResourceStorageModeShift)) | ((MTLResourceOptions)_desc.storageMode << MTLResourceStorageModeShift));
    b->_length = length;
    b->_heap = self;
    return b;
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    if (_desc.type == MTLHeapTypePlacement) return nil;
    return [self x9nmv2_buffer:length options:options offset:UINT64_MAX];
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    if (_desc.type != MTLHeapTypePlacement) return nil;
    return [self x9nmv2_buffer:length options:options offset:offset];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    if (_desc.type == MTLHeapTypePlacement) return nil;
    return x9nmv2_new_texture(_device, desc, self, UINT64_MAX);
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {
    if (_desc.type != MTLHeapTypePlacement) return nil;
    return x9nmv2_new_texture(_device, desc, self, offset);
}
// Ray tracing is on the honest-unsupported list.
- (id)newAccelerationStructureWithSize:(NSUInteger)size { return nil; }
- (id)newAccelerationStructureWithDescriptor:(id)d { return nil; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)o { return nil; }
- (id)newAccelerationStructureWithDescriptor:(id)d offset:(NSUInteger)o { return nil; }
@end

static uint32_t x9nmv2_choose_layout(MTLTextureDescriptor *desc) {
    // CPU-visible storage stays linear so CPU access needs no (de)tiling; Private storage and
    // render targets tile (u-interleaved 16x16) for GPU locality. Compressed formats tile too.
    // 1D and texture-buffer texels are one tight row, so they stay linear at any storage mode.
    if (desc.storageMode == MTLStorageModePrivate && desc.textureType != MTLTextureType1D && desc.textureType != MTLTextureType1DArray &&
        desc.textureType != MTLTextureTypeTextureBuffer)
        return X9NM_IMAGE_LAYOUT_U_INTERLEAVED_16X16;
    return X9NM_IMAGE_LAYOUT_LINEAR;
}

static BOOL x9nmv2_texture_layout(MTLTextureDescriptor *desc, X9nmTextureLayout *tl, uint32_t layout) {
    MTLPixelFormat backing = x9nmv2_pvrtc_backing(desc.pixelFormat);
    X9nmTextureDesc td = {(uint32_t)(backing != MTLPixelFormatInvalid ? backing : desc.pixelFormat), (uint32_t)desc.width, (uint32_t)desc.height, (uint32_t)desc.depth,
                          (uint32_t)x9nmv2_layer_count(desc.textureType, desc.arrayLength), (uint32_t)desc.mipmapLevelCount,
                          (uint32_t)desc.sampleCount, layout, 0};
    return x9nm_texture_layout(&td, tl) == X9NM_OK;
}

extern "C" id<MTLTexture> x9nmv2_new_texture(id device, MTLTextureDescriptor *desc, X9NMV2Heap *heap, uint64_t heapOffset) {
    X9nmDevice *d = x9nmv2_dev(device);
    if (!d || !desc) return nil;
    const BOOL pvrtc = x9nmv2_pvrtc_backing(desc.pixelFormat) != MTLPixelFormatInvalid;
    if (pvrtc && ((desc.usage & MTLTextureUsageRenderTarget) || desc.sampleCount > 1 ||
                  desc.textureType == MTLTextureType3D || desc.textureType == MTLTextureType1D ||
                  desc.textureType == MTLTextureType1DArray || desc.textureType == MTLTextureTypeTextureBuffer)) {
        x9nmv2_log("PVRTC texture refused: fmt=%lu usage=%#lx samples=%lu type=%lu (sample-only 2D/cube decode backing)",
                   (unsigned long)desc.pixelFormat, (unsigned long)desc.usage, (unsigned long)desc.sampleCount,
                   (unsigned long)desc.textureType);
        return nil;
    }
    // Decoded backing stays linear so replaceRegion can CPU-decode into it at any storage mode.
    uint32_t layout = pvrtc ? X9NM_IMAGE_LAYOUT_LINEAR : x9nmv2_choose_layout(desc);
    X9nmTextureLayout tl;
    if (!x9nmv2_texture_layout(desc, &tl, layout)) {
        x9nmv2_log("newTexture refused: format=%lu %lux%lux%lu levels=%lu samples=%lu", (unsigned long)desc.pixelFormat, (unsigned long)desc.width,
                   (unsigned long)desc.height, (unsigned long)desc.depth, (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.sampleCount);
        return nil;
    }
    if (heap && heapOffset == UINT64_MAX && heap.type == MTLHeapTypeAutomatic && heap.storageMode == MTLStorageModePrivate)
        x9nmv2_fit_heap_target(desc, heap.size, layout, tl);
    X9NMV2Texture *t = [X9NMV2Texture new];
    MTLResourceOptions options = desc.resourceOptions;
    // Memoryless textures get real backing too: the render path needs a texture view (a live
    // resource) for every attachment, and a texture with no resource refused every view (502:
    // QuartzCore's attachments, "resource id"). On-chip-only attachments are a later optimisation.
    {
        X9nmResourceInfo i = {};
        X9NMV2Heap *ownerHeap = heap;
        int32_t r = heap ? x9nm_heap_alloc(d, heap->_id, tl.size, tl.align, heapOffset, X9NM_RESOURCE_KIND_TEXTURE, &i)
                         : x9nm_buffer_create(d, tl.size, &i);
        // Automatic heaps do not expose offsets to callers. On Apple GPUs, backboardd
        // sizes its 27 MiB automatic heaps assuming lossless framebuffer compression;
        // uncompressed RGBA16Float backdrop targets can overflow them during App Switcher
        // transitions, causing nil textures and black frames. Spill automatic-heap OOMs
        // to a standalone BO (ownerHeap = nil so makeAliasable is a no-op and dealloc
        // returns the BO cleanly). Placement heaps (explicit offset) never spill.
        if ((r == X9NM_ERR_NO_MEMORY || (r == X9NM_ERR_INVALID_ARG && tl.size > heap.size)) &&
            heap && heapOffset == UINT64_MAX && heap.type == MTLHeapTypeAutomatic) {
            r = x9nm_buffer_create(d, tl.size, &i);
            if (r == X9NM_OK) {
                ownerHeap = nil;
                static std::atomic<unsigned> spills{0};
                unsigned n = spills.fetch_add(1, std::memory_order_relaxed);
                if (n < 8)
                    x9nmv2_log("heap id=%llu automatic spill to BO #%u bytes=%llu fmt=%lu usage=%#lx",
                               (unsigned long long)heap->_id, n + 1, (unsigned long long)tl.size,
                               (unsigned long)desc.pixelFormat, (unsigned long)desc.usage);
            }
        }
        if (r != X9NM_OK) {
            x9nmv2_log("newTexture allocation failed bytes=%llu r=%d heap=%d align=%llu fmt=%lu usage=%#lx why=%s",
                       (unsigned long long)tl.size, r, heap != nil, (unsigned long long)tl.align,
                       (unsigned long)desc.pixelFormat, (unsigned long)desc.usage, x9nmv2_last_error(x9nmv2_state(device)).UTF8String);
            if (heap) {
                static std::atomic<unsigned> reports{0};
                if (reports.fetch_add(1, std::memory_order_relaxed) < 8)
                    x9nmv2_log("heap id=%llu capacity=%lu used=%lu largest=%lu type=%lu",
                               (unsigned long long)heap->_id, (unsigned long)heap.size, (unsigned long)heap.usedSize,
                               (unsigned long)[heap maxAvailableSizeWithAlignment:tl.align], (unsigned long)heap.type);
            }
            return nil;
        }
        x9nmv2_adopt(t, device, i, options);
        t->_heap = ownerHeap;
    }
    t->_type = desc.textureType;
    t->_format = desc.pixelFormat;
    t->_width = desc.width; t->_height = desc.height; t->_depth = desc.depth;
    t->_levels = desc.mipmapLevelCount; t->_samples = desc.sampleCount; t->_arrayLength = desc.arrayLength;
    t->_usage = desc.usage;
    t->_swizzle = desc.swizzle;
    t->_gpuOptimized = desc.allowGPUOptimizedContents;
    t->_layout = layout;
    t->_pvrtcDecoded = pvrtc;
    t->_tl = tl;
    t->_length = tl.size;
    return t;
}

// ---------------------------------------------------------------------------------------------
// Residency set (MTLResidencySet; protocol attached at run time when the OS defines it).

@interface X9NMV2ResidencySet : X9NMV2Object {
@public
    uint32_t _set;
    NSUInteger _initialCapacity;
    NSMutableSet *_members; // retains allocations while they are members (Metal semantics)
    std::mutex _lock;
}
@end

static uint64_t x9nmv2_allocation_id(id a) {
    if ([a isKindOfClass:[X9NMV2Resource class]]) return [(X9NMV2Resource *)a x9nmv2_resourceID];
    if ([a isKindOfClass:[X9NMV2Heap class]]) return ((X9NMV2Heap *)a)->_id;
    return 0;
}

@implementation X9NMV2ResidencySet
+ (void)load {
    if (Protocol *p = objc_getProtocol("MTLResidencySet")) class_addProtocol(self, p);
}
- (void)dealloc {
    X9nmDevice *d = x9nmv2_dev(_device);
    if (d && _set) x9nm_residency_set_destroy(d, _set);
}
- (void)x9nmv2_op:(uint32_t)op allocation:(id)a {
    X9nmDevice *d = x9nmv2_dev(_device);
    uint64_t id_ = a ? x9nmv2_allocation_id(a) : 0;
    if (!d || (a && !id_)) return;
    uint64_t gen = 0;
    x9nm_residency_set_op(d, _set, op, id_, &gen);
}
- (void)addAllocation:(id)a {
    { std::lock_guard<std::mutex> g(_lock); if (a) [_members addObject:a]; }
    [self x9nmv2_op:1 allocation:a];
}
- (void)addAllocations:(const id __unsafe_unretained *)as count:(NSUInteger)n { for (NSUInteger i = 0; i < n; ++i) [self addAllocation:as[i]]; }
- (void)removeAllocation:(id)a {
    [self x9nmv2_op:2 allocation:a];
    std::lock_guard<std::mutex> g(_lock);
    if (a) [_members removeObject:a];
}
- (void)removeAllocations:(const id __unsafe_unretained *)as count:(NSUInteger)n { for (NSUInteger i = 0; i < n; ++i) [self removeAllocation:as[i]]; }
- (void)removeAllAllocations {
    [self x9nmv2_op:3 allocation:nil];
    std::lock_guard<std::mutex> g(_lock);
    [_members removeAllObjects];
}
- (BOOL)containsAllocation:(id)a { std::lock_guard<std::mutex> g(_lock); return [_members containsObject:a]; }
- (NSArray *)allAllocations { std::lock_guard<std::mutex> g(_lock); return _members.allObjects; }
- (NSUInteger)allocationCount {
    X9nmDevice *d = x9nmv2_dev(_device);
    uint64_t s[2] = {0, 0};
    if (d) x9nm_residency_set_size(d, _set, s);
    return (NSUInteger)s[0];
}
- (uint64_t)allocatedSize {
    X9nmDevice *d = x9nmv2_dev(_device);
    uint64_t s[2] = {0, 0};
    if (d) x9nm_residency_set_size(d, _set, s);
    return s[1];
}
- (void)commit { [self x9nmv2_op:4 allocation:nil]; }
- (void)requestResidency { [self x9nmv2_op:5 allocation:nil]; }
- (void)endResidency { [self x9nmv2_op:6 allocation:nil]; }
@end

@implementation X9NMV2CommandQueue (Residency)
- (void)addResidencySet:(id)set {
    if (![set isKindOfClass:[X9NMV2ResidencySet class]]) return;
    X9nmDevice *d = x9nmv2_dev(_device);
    if (d && x9nm_queue_residency_set(d, _queue, ((X9NMV2ResidencySet *)set)->_set, 1) == X9NM_OK) {
        if (!_residencySets) _residencySets = [NSMutableArray array];
        [_residencySets addObject:set];
    }
}
- (void)addResidencySets:(const id __unsafe_unretained *)sets count:(NSUInteger)n { for (NSUInteger i = 0; i < n; ++i) [self addResidencySet:sets[i]]; }
- (void)removeResidencySet:(id)set {
    if (![set isKindOfClass:[X9NMV2ResidencySet class]]) return;
    X9nmDevice *d = x9nmv2_dev(_device);
    if (d) x9nm_queue_residency_set(d, _queue, ((X9NMV2ResidencySet *)set)->_set, 0);
    [_residencySets removeObject:set];
}
- (void)removeResidencySets:(const id __unsafe_unretained *)sets count:(NSUInteger)n { for (NSUInteger i = 0; i < n; ++i) [self removeResidencySet:sets[i]]; }
@end

// ---------------------------------------------------------------------------------------------
// Device methods (category on the template class; copied onto X9NMV2MetalDevice).

@implementation X9NMV2DeviceMethods (Resources)
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    X9NMV2State *st = x9nmv2_state(self);
    X9nmResourceInfo i;
    if (!st || !length || x9nm_buffer_create(st->_dev, length, &i) != X9NM_OK) {
        x9nmv2_log("newBuffer failed length=%lu: %s", (unsigned long)length, x9nmv2_last_error(st).UTF8String);
        return nil;
    }
    X9NMV2Buffer *b = [X9NMV2Buffer new];
    x9nmv2_adopt(b, self, i, options);
    b->_length = length;
    return b;
}
- (id<MTLBuffer>)newBufferWithBytes:(const void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options {
    X9NMV2Buffer *b = (X9NMV2Buffer *)[self newBufferWithLength:length options:options];
    if (!b || !pointer) return b;
    memcpy(b->_info.cpu, pointer, length);   // private storage too: the copy happens before any GPU use
    x9nm_resource_did_modify(x9nmv2_state(self)->_dev, b->_id, 0, length);
    return b;
}
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options deallocator:(void (^)(void *, NSUInteger))deallocator {
    X9NMV2State *st = x9nmv2_state(self);
    X9nmResourceInfo i;
    if (!st || !pointer || x9nm_buffer_import_host(st->_dev, pointer, length, &i) != X9NM_OK) {
        x9nmv2_log("newBufferWithBytesNoCopy refused length=%lu: %s", (unsigned long)length, x9nmv2_last_error(st).UTF8String);
        return nil;
    }
    X9NMV2Buffer *b = [X9NMV2Buffer new];
    x9nmv2_adopt(b, self, i, options);
    b->_length = length;
    b->_deallocator = [deallocator copy];
    b->_noCopyPointer = pointer;
    if (i.offset) {
        static std::atomic<unsigned> imports{0};
        if (imports.fetch_add(1, std::memory_order_relaxed) < 6)
            x9nmv2_log("no-copy subrange bytes=%lu pageOffset=%llu", (unsigned long)length, (unsigned long long)i.offset);
    }
    return b;
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    return x9nmv2_new_texture(self, desc, nil, UINT64_MAX);
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane {
    // Private 4:2:0 formats describe both planes. Mali sampling here has no combined
    // YCbCr conversion, so a two-plane 420v/420f surface gets an RGBA8 conversion
    // backing (seed-refreshed); anything else keeps the honest refusal below.
    constexpr MTLPixelFormat ycbcr8_420_2p = (MTLPixelFormat)500;
    constexpr MTLPixelFormat ycbcr8_444_2p = (MTLPixelFormat)503;
    constexpr MTLPixelFormat rgb8_420_2p = (MTLPixelFormat)540;
    MTLPixelFormat format = desc.pixelFormat;
    OSType sfcc = surface ? IOSurfaceGetPixelFormat(surface) : 0;
    const bool is420 = (format == ycbcr8_420_2p || format == rgb8_420_2p) &&
                       (sfcc == 0x34323066 || sfcc == 0x34323076);
    const bool is444 = (format == ycbcr8_444_2p) &&
                       (sfcc == 0x34343466 || sfcc == 0x34343476);
    if (surface && (is420 || is444) && plane == 0 &&
        IOSurfaceGetPlaneCount(surface) == 2 &&
        desc.mipmapLevelCount == 1 && desc.sampleCount == 1) {
        X9nmTextureDesc td = {(uint32_t)MTLPixelFormatRGBA8Unorm, (uint32_t)desc.width, (uint32_t)desc.height,
                              1, 1, 1, 1, X9NM_IMAGE_LAYOUT_LINEAR, 0};
        X9nmTextureLayout tl;
        X9nmResourceInfo info;
        X9NMV2State *st = x9nmv2_state(self);
        if (!st || x9nm_texture_layout(&td, &tl) != X9NM_OK ||
            x9nm_buffer_create(st->_dev, tl.size, &info) != X9NM_OK) return nil;
        X9NMV2Texture *t = [X9NMV2Texture new];
        x9nmv2_adopt(t, self, info, desc.resourceOptions);
        t->_cpu = (uint8_t *)info.cpu;   // conversion writes CPU-side regardless of storage mode
        t->_type = desc.textureType;
        t->_format = format;
        t->_width = desc.width; t->_height = desc.height; t->_depth = 1; t->_levels = 1; t->_samples = 1; t->_arrayLength = 1;
        t->_usage = desc.usage;
        t->_swizzle = desc.swizzle;
        t->_layout = X9NM_IMAGE_LAYOUT_LINEAR;
        t->_tl = tl;
        t->_length = tl.size;
        t->_iosurface = (IOSurfaceRef)CFRetain(surface);
        t->_plane = 0;
        t->_ycbcrConverted = YES;
        [t x9nmv2_refreshYcbcr];
        return t;
    }
    if (surface && (format == ycbcr8_420_2p || format == ycbcr8_444_2p || format == rgb8_420_2p)) {
        static std::atomic<uint64_t> refusals[2]{};
        uint64_t count = refusals[format == rgb8_420_2p].fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 4 || count % 256 == 0) {
            x9nmv2_log("IOSurface texture refused: format=%lu plane=%lu before import; fourcc=%08x planes=%zu size=%lux%lu usage=%#lx count=%llu",
                       (unsigned long)format, (unsigned long)plane, IOSurfaceGetPixelFormat(surface),
                       IOSurfaceGetPlaneCount(surface), (unsigned long)desc.width, (unsigned long)desc.height,
                       (unsigned long)desc.usage, (unsigned long long)count);
        }
        return nil;
    }
    X9NMV2SurfaceRoot *root = x9nmv2_surface_root(self, surface);
    if (!root || plane >= root->_import.plane_count) return nil;
    X9nmTextureDesc td = {(uint32_t)format, (uint32_t)desc.width, (uint32_t)desc.height, 1, 1, 1, 1, X9NM_IMAGE_LAYOUT_LINEAR, root->_import.plane_row_stride[plane]};
    X9nmTextureLayout tl;
    if (desc.mipmapLevelCount != 1 || desc.sampleCount != 1 || x9nm_texture_layout(&td, &tl) != X9NM_OK) {
        static std::atomic<uint64_t> layoutRefusals{0};
        uint64_t count = layoutRefusals.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 8 || count % 256 == 0) {
            x9nmv2_log("IOSurface texture refused: format=%lu plane=%lu fourcc=%08x planes=%zu size=%lux%lu mips=%lu samples=%lu usage=%#lx count=%llu",
                       (unsigned long)desc.pixelFormat, (unsigned long)plane,
                       surface ? IOSurfaceGetPixelFormat(surface) : 0,
                       surface ? IOSurfaceGetPlaneCount(surface) : 0,
                       (unsigned long)desc.width, (unsigned long)desc.height,
                       (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.sampleCount,
                       (unsigned long)desc.usage, (unsigned long long)count);
        }
        return nil;
    }
    BOOL shadow = (root->_import.shadow_plane_mask >> plane) & 1;
    const X9nmResourceInfo &mem = shadow ? root->_import.shadow : root->_import.root;
    X9NMV2Texture *t = [X9NMV2Texture new];
    t->_device = self;
    t->_options = desc.resourceOptions;
    t->_owner = root;
    t->_root = root;
    t->_info = mem;
    t->_gpuVA = root->_import.plane_va[plane];
    t->_cpu = (uint8_t *)mem.cpu + (t->_gpuVA - mem.gpu_va);
    t->_iosurface = (IOSurfaceRef)CFRetain(surface);
    t->_plane = plane;
    t->_type = desc.textureType;
    t->_format = desc.pixelFormat;
    t->_width = desc.width; t->_height = desc.height; t->_depth = 1; t->_levels = 1; t->_samples = 1; t->_arrayLength = 1;
    t->_usage = desc.usage;
    t->_swizzle = desc.swizzle;
    t->_layout = X9NM_IMAGE_LAYOUT_LINEAR;
    t->_tl = tl;
    t->_length = tl.size;
    [root prepareForGPU];
    return t;
}
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)desc {
    X9NMV2State *st = x9nmv2_state(self);
    if (!st || !desc.size || desc.type == MTLHeapTypeSparse) return nil;  // sparse: honest-unsupported
    X9NMV2Heap *h = [X9NMV2Heap new];
    if (x9nm_heap_create(st->_dev, desc.size, desc.type == MTLHeapTypePlacement, &h->_info) != X9NM_OK) return nil;
    h->_device = self;
    h->_id = h->_info.id;
    h->_desc = [desc copy];
    h->_purgeable = MTLPurgeableStateNonVolatile;
    return h;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    MTLSizeAndAlign r = {(length + 255) & ~(NSUInteger)255, 256};
    return r;
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc {
    X9nmTextureLayout tl;
    MTLSizeAndAlign r = {0, 4096};
    if (x9nmv2_texture_layout(desc, &tl, x9nmv2_choose_layout(desc))) { r.size = (NSUInteger)tl.size; r.align = (NSUInteger)tl.align; }
    return r;
}
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format { return 64; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format { return 64; }
- (NSUInteger)currentAllocatedSize {
    X9NMV2State *st = x9nmv2_state(self);
    X9nmMemoryStats s = {};
    if (st) x9nm_device_memory_stats(st->_dev, &s);
    return (NSUInteger)s.allocated_bytes;
}
- (id)newResidencySetWithDescriptor:(id)desc error:(NSError **)error {
    X9NMV2State *st = x9nmv2_state(self);
    X9NMV2ResidencySet *s = [X9NMV2ResidencySet new];
    if (!st || x9nm_residency_set_create(st->_dev, &s->_set) != X9NM_OK) {
        if (error) *error = [NSError errorWithDomain:@"X9NativeMetalV2" code:-1 userInfo:@{NSLocalizedDescriptionKey: @"residency set"}];
        return nil;
    }
    s->_device = (id<MTLDevice>)self;
    s->_members = [NSMutableSet set];
    if ([desc respondsToSelector:@selector(label)]) s.label = [desc label];
    if ([desc respondsToSelector:@selector(initialCapacity)]) s->_initialCapacity = [[desc valueForKey:@"initialCapacity"] unsignedIntegerValue]; // selector absent from the iOS 16 SDK
    return s;
}
- (id<MTLTexture>)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)desc { return nil; } // cross-process textures: honest nil
- (id<MTLTexture>)newSharedTextureWithHandle:(MTLSharedTextureHandle *)handle { return nil; }
@end

// ---------------------------------------------------------------------------------------------
// Attach per-device resource state (called once from x9nmv2_open_device).

extern "C" void x9nmv2_resources_attach(id device) {
    X9NMV2State *st = x9nmv2_state(device);
    if (!st) return;
    st->_surfaceRoots = [NSMapTable weakToWeakObjectsMapTable];
    dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
        DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    if (!src) return;
    X9nmDevice *dev = st->_dev;
    dispatch_source_set_event_handler(src, ^{
        unsigned long level = dispatch_source_get_data(src);
        uint64_t freed = 0;
        x9nm_device_trim(dev, (level & DISPATCH_MEMORYPRESSURE_CRITICAL) ? 1 : 0, &freed);
        x9nmv2_log("memory pressure level=%lu returned=%llu", level, (unsigned long long)freed);
    });
    dispatch_resume(src);
    st->_pressure = src;
}

// ---- remaining Phase 2 device surface

static X9nmTextureLayout x9nmv2_linear_layout(MTLTextureDescriptor *desc, uint64_t rowBytes, BOOL *ok) {
    X9nmTextureLayout tl = {};
    // Mipmapped descriptors still have a level-0 linear layout; answering 0/nil for them
    // zeroed ImageIO's untwiddle temp buffer (decodeRGBXFromTwiddled sliceBytes check).
    X9nmTextureDesc td = {(uint32_t)desc.pixelFormat, (uint32_t)desc.width, (uint32_t)desc.height, (uint32_t)desc.depth,
                          (uint32_t)x9nmv2_layer_count(desc.textureType, desc.arrayLength),
                          (uint32_t)MAX(desc.mipmapLevelCount, (NSUInteger)1), 1, X9NM_IMAGE_LAYOUT_LINEAR, rowBytes};
    *ok = desc.sampleCount == 1 && x9nm_texture_layout(&td, &tl) == X9NM_OK;
    return tl;
}

// MTLTextureLayout SPI (IOGPUMetalTextureLayout on AGX): callers (CG/ImageIO/RenderBox)
// size a temp linear buffer from -size and move pixels with the copy methods. Our texture
// memory is LINEAR, so size/alignment are the linear layout's and copies are row copies.
// Returning nil here zeroed tempLinearBufferSize and broke ATX pre-twiddled ASTC wallpaper
// thumbnails (SpringBoard decodeRGBXFromTwiddled, 314x690 blocks).
@interface X9NMV2TextureLayout : NSObject {
@public
    X9nmTextureLayout _tl;
    NSUInteger _width, _height, _depth;
}
@end
@implementation X9NMV2TextureLayout
- (uint64_t)size { return _tl.size; }
- (uint64_t)alignment { return MAX(_tl.align, (uint64_t)64); }
- (MTLSize)copyGranularity { return MTLSizeMake(_tl.block_width, _tl.block_height, 1); }
- (void)initializeTextureMemory:(void *)memory { if (memory) memset(memory, 0, (size_t)_tl.size); }
- (void)finalizeTextureMemory:(void *)memory {}
- (void)x9nmv2_copy:(BOOL)toTexture linear:(void *)linear linearOffset:(NSUInteger)lo linearBytesPerRow:(NSUInteger)lbpr
    linearBytesPerImage:(NSUInteger)lbpi texture:(void *)texture slice:(NSUInteger)slice level:(NSUInteger)level region:(MTLRegion)region {
    if (!linear || !texture || level >= _tl.level_count) return;
    NSUInteger lw = MAX(_width >> level, (NSUInteger)1), lh = MAX(_height >> level, (NSUInteger)1);
    if (region.origin.x + region.size.width > lw || region.origin.y + region.size.height > lh) return;
    if (region.origin.x % _tl.block_width || region.origin.y % _tl.block_height) return;
    NSUInteger rows = (region.size.height + _tl.block_height - 1) / _tl.block_height;
    NSUInteger rowLen = (region.size.width + _tl.block_width - 1) / _tl.block_width * _tl.block_bytes;
    uint8_t *texBase = (uint8_t *)texture + slice * _tl.array_stride + _tl.level_offset[level]
        + (region.origin.y / _tl.block_height) * _tl.level_row_stride[level]
        + (region.origin.x / _tl.block_width) * _tl.block_bytes;
    uint8_t *linBase = (uint8_t *)linear + lo;
    for (NSUInteger z = 0; z < MAX(region.size.depth, (NSUInteger)1); ++z)
        for (NSUInteger y = 0; y < rows; ++y) {
            uint8_t *t = texBase + z * _tl.level_surface_stride[level] + y * _tl.level_row_stride[level];
            uint8_t *l = linBase + z * lbpi + y * lbpr;
            if (toTexture) memcpy(t, l, rowLen); else memcpy(l, t, rowLen);
        }
}
- (void)copyFromLinearBytes:(const void *)bytes linearOffset:(NSUInteger)lo linearBytesPerRow:(NSUInteger)lbpr
    linearBytesPerImage:(NSUInteger)lbpi toTextureMemory:(void *)texture textureSlice:(NSUInteger)slice
    textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region {
    [self x9nmv2_copy:YES linear:(void *)bytes linearOffset:lo linearBytesPerRow:lbpr linearBytesPerImage:lbpi
              texture:texture slice:slice level:level region:region];
}
- (void)copyFromTextureMemory:(const void *)texture textureSlice:(NSUInteger)slice textureLevel:(NSUInteger)level
    textureRegion:(MTLRegion)region toLinearBytes:(void *)bytes linearOffset:(NSUInteger)lo
    linearBytesPerRow:(NSUInteger)lbpr linearBytesPerImage:(NSUInteger)lbpi {
    [self x9nmv2_copy:NO linear:bytes linearOffset:lo linearBytesPerRow:lbpr linearBytesPerImage:lbpi
              texture:(void *)texture slice:slice level:level region:region];
}
@end

@implementation X9NMV2DeviceMethods (ResourcesSPI)
- (uint64_t)dedicatedMemorySize { return 0; }   // unified memory
- (uint64_t)sharedMemorySize { X9NMV2State *st = x9nmv2_state(self); return st ? st->_info.max_client_bytes : 0; }
- (NSUInteger)linearTextureAlignmentBytes { return 64; }
- (NSUInteger)deviceLinearTextureAlignmentBytes { return 64; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return 64; }
- (NSUInteger)linearTextureArrayAlignmentBytes { return 64; }
- (NSUInteger)linearTextureArrayAlignmentSlice { return 1; }
- (NSUInteger)defaultTextureWriteRoundingMode { return 0; }   // MTLTextureWriteRoundingModeNatural
- (BOOL)bufferRobustnessSupport { return NO; }                // no robust buffer access on this path
- (NSUInteger)requiredLinearTextureBytesPerRowForDescriptor:(MTLTextureDescriptor *)desc {
    BOOL ok = NO;
    X9nmTextureLayout tl = x9nmv2_linear_layout(desc, 0, &ok);
    return ok ? (NSUInteger)tl.level_row_stride[0] : 0;
}
- (id<MTLBuffer>)_newOwnedBufferWithLength:(NSUInteger)length initialBytes:(const void *)bytes options:(MTLResourceOptions)options {
    return bytes ? [(id)self newBufferWithBytes:bytes length:length options:options] : [(id)self newBufferWithLength:length options:options];
}
- (id<MTLBuffer>)newBufferWithDescriptor:(id)desc {
    NSUInteger length = [desc respondsToSelector:@selector(length)] ? [desc length] : 0;
    MTLResourceOptions options = [desc respondsToSelector:@selector(resourceOptions)] ? [desc resourceOptions] : 0;
    return length ? [(id)self newBufferWithLength:length options:options] : nil;
}
// Linear texture with explicit strides in its own allocation (SPI used by CoreImage / QuartzCore).
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage {
    BOOL ok = NO;
    X9nmTextureLayout tl = x9nmv2_linear_layout(desc, bytesPerRow, &ok);
    if (!ok || offset % 64) return nil;
    NSUInteger rows = (desc.height + tl.block_height - 1) / tl.block_height;
    NSUInteger bytes = offset + MAX(bytesPerImage, bytesPerRow * rows) * MAX(desc.depth, (NSUInteger)1);
    id<MTLBuffer> b = [(id)self newBufferWithLength:bytes options:desc.resourceOptions];
    return [b newTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow];
}
// Client pages imported without copy; the texture is linear over them.
- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)desc deallocator:(void (^)(void *, NSUInteger))deallocator {
    BOOL ok = NO;
    X9nmTextureLayout tl = x9nmv2_linear_layout(desc, 0, &ok);
    if (!ok || tl.size > length) return nil;
    id<MTLBuffer> b = [(id)self newBufferWithBytesNoCopy:bytes length:length options:desc.resourceOptions deallocator:deallocator];
    return [b newTextureWithDescriptor:desc offset:0 bytesPerRow:(NSUInteger)tl.level_row_stride[0]];
}
// Texture layout object for CG/ImageIO temp-buffer sizing (see X9NMV2TextureLayout above).
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)desc isHeapOrBufferBacked:(BOOL)backed {
    BOOL ok = NO;
    X9nmTextureLayout tl = x9nmv2_linear_layout(desc, 0, &ok);
    if (!ok) {
        x9nmv2_log("newTextureLayout refused: format=%lu %lux%lu levels=%lu", (unsigned long)desc.pixelFormat,
                   (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.mipmapLevelCount);
        return nil;
    }
    X9NMV2TextureLayout *l = [X9NMV2TextureLayout new];
    l->_tl = tl; l->_width = desc.width; l->_height = desc.height; l->_depth = desc.depth;
    return l;
}
// "Tiled" on this backend is the linear layout above: client bytes filled through
// X9NMV2TextureLayout (or ImageIO's untwiddle into a linear temp buffer) are linear, so
// copy them into a linear texture instead of refusing. Bytes still in Apple twiddle
// order are the caller's watermark problem, exactly as on AGX.
- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr {
    BOOL ok = NO;
    X9nmTextureLayout tl = x9nmv2_linear_layout(desc, bpr, &ok);
    if (!bytes || !ok || offset > length || tl.size > length - offset) {
        x9nmv2_log("newTiledTexture refused: format=%lu %lux%lu length=%lu offset=%lu bpr=%lu",
                   (unsigned long)desc.pixelFormat, (unsigned long)desc.width, (unsigned long)desc.height,
                   (unsigned long)length, (unsigned long)offset, (unsigned long)bpr);
        return nil;
    }
    MTLTextureDescriptor *shared = [desc copy];
    shared.storageMode = MTLStorageModeShared;   // linear + CPU-visible so the copy below lands
    id<MTLTexture> t = [(id)self newTextureWithDescriptor:shared];
    X9NMV2Texture *tex = (X9NMV2Texture *)t;
    if (!tex || !tex->_cpu || tex->_layout != X9NM_IMAGE_LAYOUT_LINEAR) return nil;
    // Row-copy honouring the caller's pitch; destination pitch is our linear stride.
    const uint8_t *src = (const uint8_t *)bytes + offset;
    NSUInteger srcPitch = bpr ?: (NSUInteger)tl.level_row_stride[0];
    for (NSUInteger level = 0; level < tl.level_count; ++level) {
        NSUInteger lh = MAX(desc.height >> level, (NSUInteger)1);
        NSUInteger rows = (lh + tl.block_height - 1) / tl.block_height;
        NSUInteger rowLen = MIN(srcPitch, (NSUInteger)tl.level_row_stride[level]);
        for (NSUInteger y = 0; y < rows; ++y)
            memcpy(tex->_cpu + tl.level_offset[level] + y * tl.level_row_stride[level],
                   src + tl.level_offset[level] + y * srcPitch, rowLen);
    }
    X9nmDevice *d = x9nmv2_dev(self);
    if (d && tex->_id) x9nm_resource_did_modify(d, tex->_id, 0, tl.size);
    return t;
}
- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length deallocator:(id)deallocator descriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr {
    id<MTLTexture> t = [self newTiledTextureWithBytesNoCopy:bytes length:length descriptor:desc offset:offset bytesPerRow:bpr];
    if (t && deallocator) {
        void (^block)(void *, NSUInteger) = (void (^)(void *, NSUInteger))deallocator;
        block(bytes, length);   // bytes were copied above; ownership ends here
    }
    return t;
}
@end

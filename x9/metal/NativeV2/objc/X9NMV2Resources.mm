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

static inline X9nmDevice *x9nmv2_dev(id device) {
    X9NMV2State *st = x9nmv2_state(device);
    return st ? st->_dev : NULL;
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
    if (!d || !_import.shadow.id) return;
    uint32_t copied = 0;
    if (x9nm_iosurface_writeback(d, _import.root.id, &copied) == X9NM_OK && copied) {
        // The CPU wrote the pixels: the next GPU use must not re-upload stale shadow contents.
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

@implementation X9NMV2Texture
// This backend has no per-task attribution channel.
- (void)setResponsibleProcess:(pid_t)pid { (void)pid; }
- (void)dealloc {
    if (_iosurface) CFRelease(_iosurface);
}
// NSDiscardableContent (544: MobileSlideShow): NativeMetal textures are never purged behind the client.
- (BOOL)beginContentAccess { return YES; }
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
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _gpuVA; return r; }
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
    X9nmTextureDesc probe = {(uint32_t)f, 1, 1, 1, 1, 1, 1, X9NM_IMAGE_LAYOUT_LINEAR, 0};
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
    if (desc.storageMode == MTLStorageModePrivate && desc.textureType != MTLTextureType1D && desc.textureType != MTLTextureType1DArray)
        return X9NM_IMAGE_LAYOUT_U_INTERLEAVED_16X16;
    return X9NM_IMAGE_LAYOUT_LINEAR;
}

static BOOL x9nmv2_texture_layout(MTLTextureDescriptor *desc, X9nmTextureLayout *tl, uint32_t layout) {
    X9nmTextureDesc td = {(uint32_t)desc.pixelFormat, (uint32_t)desc.width, (uint32_t)desc.height, (uint32_t)desc.depth,
                          (uint32_t)x9nmv2_layer_count(desc.textureType, desc.arrayLength), (uint32_t)desc.mipmapLevelCount,
                          (uint32_t)desc.sampleCount, layout, 0};
    return x9nm_texture_layout(&td, tl) == X9NM_OK;
}

extern "C" id<MTLTexture> x9nmv2_new_texture(id device, MTLTextureDescriptor *desc, X9NMV2Heap *heap, uint64_t heapOffset) {
    X9nmDevice *d = x9nmv2_dev(device);
    if (!d || !desc) return nil;
    uint32_t layout = x9nmv2_choose_layout(desc);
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
        int32_t r = heap ? x9nm_heap_alloc(d, heap->_id, tl.size, tl.align, heapOffset, X9NM_RESOURCE_KIND_TEXTURE, &i)
                         : x9nm_buffer_create(d, tl.size, &i);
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
        t->_heap = heap;
    }
    t->_type = desc.textureType;
    t->_format = desc.pixelFormat;
    t->_width = desc.width; t->_height = desc.height; t->_depth = desc.depth;
    t->_levels = desc.mipmapLevelCount; t->_samples = desc.sampleCount; t->_arrayLength = desc.arrayLength;
    t->_usage = desc.usage;
    t->_swizzle = desc.swizzle;
    t->_gpuOptimized = desc.allowGPUOptimizedContents;
    t->_layout = layout;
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
    // Private 4:2:0 formats describe both planes. Reject before importing a
    // root BO until the view can preserve their sampling and usage semantics.
    constexpr MTLPixelFormat ycbcr8_420_2p = (MTLPixelFormat)500;
    constexpr MTLPixelFormat rgb8_420_2p = (MTLPixelFormat)540;
    MTLPixelFormat format = desc.pixelFormat;
    if (surface && (format == ycbcr8_420_2p || format == rgb8_420_2p)) {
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
        x9nmv2_log("IOSurface texture refused: format=%lu plane=%lu", (unsigned long)desc.pixelFormat, (unsigned long)plane);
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
    X9nmTextureDesc td = {(uint32_t)desc.pixelFormat, (uint32_t)desc.width, (uint32_t)desc.height, (uint32_t)desc.depth, 1, 1, 1, X9NM_IMAGE_LAYOUT_LINEAR, rowBytes};
    *ok = desc.mipmapLevelCount == 1 && desc.sampleCount == 1 && x9nm_texture_layout(&td, &tl) == X9NM_OK;
    return tl;
}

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
// Apple GPU twiddled layouts of client bytes do not exist on Mali: honest nil.
- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr { return nil; }
- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length deallocator:(id)deallocator descriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr { return nil; }
@end

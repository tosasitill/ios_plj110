// SPDX-License-Identifier: MIT
// X9 NativeMetal V2, Phase 4: MTLRenderCommandEncoder / MTLComputeCommandEncoder / MTLBlitCommandEncoder
// and MTLFence, recording into the command buffer's X9nmRecorder (objc/x9nm_record.h: header-only,
// no FFI per call). The whole recording crosses into Rust once, at commit, through
// x9nm_batch_commit_recorded (contract docs/p4-p6-contract.md sections 1-2).
//
// Rules kept here:
//  - Encoders are never nil. Something this line cannot do (tessellation, mesh/object, tile shading,
//    imageblocks, ray tracing, function pointers, counters, indirect command buffers, vertex
//    amplification > 1) is an honest refusal: the command buffer completes with an error naming it
//    (counted, logged), it is never dropped silently.
//  - Events and MTLFence updates/waits live in the same command stream as the passes, so Metal
//    ordering (signal after the work before it, wait before the work after it) is the stream order.
//  - IOSurface-backed textures get their seed sync before commit and their write-back after a
//    successful completion (X9NMV2SurfaceRoot, Phase 2).
//
// UNCOMPILED: written against the iOS 16 Metal headers without an SDK on the Linux host.
#import "X9NMV2Internal.h"
#include "x9nm_record.h"
#include "X9NMV2OXCore.h"
#include <math.h>
#include <string.h>

// Implemented by the OX visible-function-table object: the buffer the table's entries live in.
@protocol X9NMV2FunctionTableBacking
- (id<MTLBuffer>)x9nmv2_tableBuffer;
@end

static std::atomic<uint64_t> g_oe_refusals{0}, g_oe_encoders{0}, g_oe_recorded_commits{0};
static std::atomic<uint32_t> g_oe_fence_ids{0}, g_oe_pass_ids{0};

// X9nmBindPayload.stage takes X9nmBindStage values (command_batch: 1 vertex, 2 fragment, 4 compute).
static const uint32_t kX9StageVertex = X9NM_BIND_STAGE_VERTEX;
static const uint32_t kX9StageFragment = X9NM_BIND_STAGE_FRAGMENT;
static const uint32_t kX9StageCompute = X9NM_BIND_STAGE_COMPUTE;
static const uint32_t kX9StageBlit = X9NM_STAGE_MASK_BLIT;

struct X9NMV2Recording {
    X9nmRecorder rec;
    uint32_t flags = 0;
    __weak id openEncoder;
    NSMutableSet *keep = [NSMutableSet set];           // objects whose GPU handles the recording names
    NSHashTable *roots = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
    NSHashTable *writtenRoots = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
    X9NMV2Recording() { x9nm_rec_init(&rec); }
    ~X9NMV2Recording() { x9nm_rec_free(&rec); }
};

static X9NMV2Recording *x9nmv2_recording(X9NMV2CommandBuffer *cb) {
    std::lock_guard<std::mutex> g(cb->_lock);
    if (!cb->_recording) cb->_recording = new X9NMV2Recording();
    return cb->_recording;
}

extern "C" void x9nmv2_cb_refuse(X9NMV2CommandBuffer *cb, NSString *why) {
    uint64_t n = ++g_oe_refusals;
    if (n <= 16 || n % 256 == 0) x9nmv2_log("encoder refusal total=%llu: %s", (unsigned long long)n, why.UTF8String);
    std::lock_guard<std::mutex> g(cb->_lock);
    if (!cb->_refusal) cb->_refusal = why;
}

extern "C" void x9nmv2_cb_keep(X9NMV2CommandBuffer *cb, id object) {
    if (object) [x9nmv2_recording(cb)->keep addObject:object];
}

extern "C" X9nmResourceToken x9nmv2_token(id resource) {
    X9nmResourceToken t;
    memset(&t, 0, sizeof t);
    id<MTLDevice> device = nil;
    if ([resource isKindOfClass:[X9NMV2Resource class]]) {
        X9NMV2Resource *r = (X9NMV2Resource *)resource;
        device = r->_device;
        t.id = [r x9nmv2_resourceID];
        t.kind = X9NM_RESOURCE_KIND_BUFFER;
        if ([resource isKindOfClass:[X9NMV2Texture class]]) {
            X9NMV2Texture *tex = (X9NMV2Texture *)resource;
            while (tex->_parent && [(id)tex->_parent isKindOfClass:[X9NMV2Texture class]]) tex = (X9NMV2Texture *)tex->_parent;
            t.kind = tex->_root ? X9NM_RESOURCE_KIND_IOSURFACE_ROOT : tex->_buffer ? X9NM_RESOURCE_KIND_BUFFER : X9NM_RESOURCE_KIND_TEXTURE;
        }
    } else if ([resource isKindOfClass:[X9NMV2Heap class]]) {
        X9NMV2Heap *h = (X9NMV2Heap *)resource;
        device = h->_device;
        t.id = h->_id;
        t.kind = X9NM_RESOURCE_KIND_HEAP;
    }
    X9NMV2State *st = device ? x9nmv2_state(device) : nil;
    if (!st) t.id = 0;
    else t.generation = (uint32_t)st->_info.address_space_generation;
    return t;
}

static X9NMV2SurfaceRoot *x9nmv2_root_of(id resource) {
    if (![resource isKindOfClass:[X9NMV2Texture class]]) return nil;
    X9NMV2Texture *tex = (X9NMV2Texture *)resource;
    while (tex->_parent && [(id)tex->_parent isKindOfClass:[X9NMV2Texture class]]) tex = (X9NMV2Texture *)tex->_parent;
    return tex->_root;
}

static uint32_t x9nmv2_render_stages(MTLRenderStages s) {
    uint32_t m = 0;
    if (s & MTLRenderStageVertex) m |= X9NM_STAGE_MASK_VERTEX;
    if (s & MTLRenderStageFragment) m |= X9NM_STAGE_MASK_FRAGMENT;
    if (s & MTLRenderStageTile) m |= X9NM_STAGE_MASK_TILE;
    return m ?: (X9NM_STAGE_MASK_VERTEX | X9NM_STAGE_MASK_FRAGMENT);
}

static uint32_t x9nmv2_usage_access(MTLResourceUsage u) {
    uint32_t a = 0;
    if (u & (MTLResourceUsageRead | MTLResourceUsageSample)) a |= X9NM_ACCESS_READ;
    if (u & MTLResourceUsageWrite) a |= X9NM_ACCESS_WRITE;
    return a ?: X9NM_ACCESS_READ;
}

static bool x9nmv2_push_fence(X9NMV2Recording *r, id device, uint32_t id_, uint64_t value, uint32_t op, uint32_t stages, bool signal) {
    X9NMV2State *st = x9nmv2_state(device);
    if (!st) return false;
    X9nmFencePayload p;
    memset(&p, 0, sizeof p);
    p.dependency.token.backend_kind = X9NM_BACKEND_KIND_KERNEL_V1;
    p.dependency.token.queue_id = id_;
    p.dependency.token.generation = st->_info.address_space_generation;
    p.dependency.token.value = value;
    p.dependency.op_kind = op;
    p.dependency.stage_mask = stages;
    return x9nm_rec_push(&r->rec, signal ? X9NM_OPCODE_SIGNAL_FENCE : X9NM_OPCODE_WAIT_FENCE, &p, sizeof p) != NULL;
}

// ---------------------------------------------------------------------------------------------
// Command buffer hooks (called from X9NativeMetalV2.mm).

extern "C" bool x9nmv2_cb_event(X9NMV2CommandBuffer *cb, uint32_t event, uint64_t value, bool signal) {
    X9NMV2Recording *r = x9nmv2_recording(cb);
    if (r->openEncoder) { x9nmv2_cb_refuse(cb, @"encode event while an encoder is open"); return false; }
    return x9nmv2_push_fence(r, cb->_device, event, value, signal ? X9NM_FENCE_OP_KIND_EVENT_SIGNAL : X9NM_FENCE_OP_KIND_EVENT_WAIT,
                             X9NM_STAGE_MASK_ALL, signal);
}

extern "C" void x9nmv2_cb_will_commit(X9NMV2CommandBuffer *cb) {
    X9NMV2Recording *r = cb->_recording;
    if (!r) return;
    if (r->openEncoder) x9nmv2_cb_refuse(cb, @"commit while an encoder is still open (missing endEncoding)");
    for (X9NMV2SurfaceRoot *root in r->roots) [root prepareForGPU];
}

extern "C" int32_t x9nmv2_cb_commit(X9NMV2CommandBuffer *cb, X9nmBatch *batch, X9nmFenceToken *out_fence) {
    X9NMV2Recording *r = cb->_recording;
    if (!r || r->rec.cmd_count == 0) return x9nm_batch_commit(batch, out_fence);
    x9nm_batch_destroy(batch);   // the sync-only batch is empty: events went into the recorder
    if (r->rec.error != X9NM_OK) {
        x9nmv2_log("recording failed r=%d cmds=%u payload=%u", r->rec.error, r->rec.cmd_count, r->rec.payload_bytes);
        return r->rec.error;
    }
    if (r->writtenRoots.count) {
        NSArray *written = r->writtenRoots.allObjects;
        MTLCommandBufferHandler writeback = ^(id<MTLCommandBuffer> b) {
            if (b.status != MTLCommandBufferStatusCompleted) return;   // a failed frame is never published
            for (X9NMV2SurfaceRoot *root in written) [root didCompleteGPUWrite];
        };
        std::lock_guard<std::mutex> g(cb->_lock);
        [cb->_completed insertObject:[writeback copy] atIndex:0];   // before the client's handlers read the surface
    }
    X9NMV2State *st = x9nmv2_state(cb->_device);
    ++g_oe_recorded_commits;
    return x9nm_batch_commit_recorded(st->_dev, cb->_queue->_queue, &r->rec, NULL, 0, r->flags, out_fence);
}

extern "C" void x9nmv2_cb_dealloc(X9NMV2CommandBuffer *cb) {
    delete cb->_recording;
    cb->_recording = NULL;
}

// Parallel render encoders (OX, X9NMV2ParallelDeferred.mm): splices the body of a child command
// buffer's single render pass into the parent's open pass, and merges its keep-alive set, IOSurface
// roots and batch flags. false: the child is not exactly one balanced render pass (nothing spliced
// is committed: the caller refuses the command buffer).
extern "C" __attribute__((visibility("default"))) bool x9nmv2_cb_adopt_child(X9NMV2CommandBuffer *parent, X9NMV2CommandBuffer *child) {
    if (!parent || !child || parent == child) return false;
    X9NMV2Recording *src = child->_recording;
    if (!src) return false;
    if (src->openEncoder) return false;
    X9NMV2Recording *dst = x9nmv2_recording(parent);
    int n = x9nmv2::splice_pass_body(&dst->rec, &src->rec, (uint16_t)X9NM_OPCODE_BEGIN_RENDER_PASS, (uint16_t)X9NM_OPCODE_END_RENDER_PASS,
        [](X9nmRecorder *r, uint16_t op, const void *p, uint32_t bytes) { return x9nm_rec_push(r, op, p, bytes); },
        [](X9nmRecorder *r, X9nmResourceToken t) { x9nm_rec_use(r, t); },
        [](X9nmRecorder *r, X9nmPhysRange pr) { x9nm_rec_range(r, pr); });
    if (n < 0) return false;
    [dst->keep unionSet:src->keep];
    [dst->keep addObject:child];
    for (id root in src->roots) [dst->roots addObject:root];
    for (id root in src->writtenRoots) [dst->writtenRoots addObject:root];
    dst->flags |= src->flags;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Fence (MTLFence with MTLRenderStages): an id in the command stream; the planner orders a WAIT
// after the matching UPDATE on any queue (FENCE_UPDATE / FENCE_WAIT op kinds, stage masks kept).

@implementation X9NMV2Fence
@end

@implementation X9NMV2DeviceMethods (OEFence)
- (id<MTLFence>)newFence {
    if (!x9nmv2_state(self)) return nil;
    X9NMV2Fence *f = [X9NMV2Fence new];
    f->_device = (id<MTLDevice>)self;
    f->_fence = ++g_oe_fence_ids;
    return f;
}
@end

// ---------------------------------------------------------------------------------------------
// Encoder base.

@interface X9NMV2Encoder : X9NMV2Object {
@public
    X9NMV2CommandBuffer *_cb;
    X9NMV2Recording *_r;
    BOOL _ended;
    uint32_t _fenceStages;
    uint64_t _bufLen[3][31];     // per stage (vertex, fragment, compute): bound buffer length for offset-only rebinds
}
@end

@implementation X9NMV2Encoder
- (instancetype)initWithCommandBuffer:(X9NMV2CommandBuffer *)cb {
    if (!(self = [super init])) return nil;
    _cb = cb;
    _device = cb->_device;
    _r = x9nmv2_recording(cb);
    ++g_oe_encoders;
    return self;
}
- (void)refuse:(NSString *)why { x9nmv2_cb_refuse(_cb, why); }
- (bool)push:(uint16_t)op payload:(const void *)p bytes:(uint32_t)n {
    if (_ended) { [self refuse:@"command recorded after endEncoding"]; return false; }
    return x9nm_rec_push(&_r->rec, op, p, n) != NULL;
}
- (void)keep:(id)object { if (object) [_r->keep addObject:object]; }
// Names a resource in the batch (residency + lifetime) and tracks IOSurface roots.
- (X9nmResourceToken)use:(id)resource access:(uint32_t)access {
    X9nmResourceToken t = x9nmv2_token(resource);
    if (!resource) return t;
    if (!t.id) {
        if ([resource isKindOfClass:[X9NMV2Texture class]] && [(id<MTLTexture>)resource storageMode] == MTLStorageModeMemoryless)
            return t;   // memoryless: tile memory only, nothing to name
        if (![resource isKindOfClass:[X9NMV2Resource class]] && ![resource isKindOfClass:[X9NMV2Heap class]])
            [self refuse:[NSString stringWithFormat:@"foreign resource %s", class_getName([resource class])]];
        return t;
    }
    x9nm_rec_use(&_r->rec, t);
    if (_cb->_retainedReferences || [resource conformsToProtocol:@protocol(MTLTexture)]) [self keep:resource];
    if (X9NMV2SurfaceRoot *root = x9nmv2_root_of(resource)) {
        [_r->roots addObject:root];
        if (access & X9NM_ACCESS_WRITE) [_r->writtenRoots addObject:root];
    }
    return t;
}
- (uint64_t)view:(id<MTLTexture>)texture access:(uint32_t)access {
    if (!texture) return 0;
    [self use:texture access:access];
    uint64_t v = x9nmv2_texture_view(texture, MTLPixelFormatInvalid, NULL, NULL);
    if (!v) [self refuse:[NSString stringWithFormat:@"no texture view for %s format %lu", class_getName([(id)texture class]), (unsigned long)texture.pixelFormat]];
    return v;
}
- (id<MTLDevice>)device { return _device; }
- (void)endEncoding {
    if (_ended) return;
    [self endPass];
    _ended = YES;
    if (_r->openEncoder == self) _r->openEncoder = nil;
}
- (void)endPass {}
- (void)insertDebugSignpost:(NSString *)string {}   // no capture tooling on this device: nothing consumes markers
- (void)pushDebugGroup:(NSString *)string {}
- (void)popDebugGroup {}

// Bindings shared by render (vertex/fragment) and compute.
- (int)slot:(uint32_t)stage { return stage == kX9StageVertex ? 0 : stage == kX9StageFragment ? 1 : 2; }
- (void)bindBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {
    if (index >= 31) { [self refuse:@"buffer index >= 31"]; return; }
    X9nmBindPayload p;
    memset(&p, 0, sizeof p);
    p.stage = stage;
    p.kind = X9NM_BIND_KIND_BUFFER;
    p.index = (uint32_t)index;
    p.resource = [self use:buffer access:X9NM_ACCESS_READ | X9NM_ACCESS_WRITE];
    p.offset = offset;
    uint64_t len = buffer ? buffer.length : 0;
    _bufLen[[self slot:stage]][index] = len;
    p.length = len > offset ? len - offset : 0;
    p.lod_min = NAN;
    p.lod_max = NAN;
    [self push:X9NM_OPCODE_SET_BINDINGS payload:&p bytes:sizeof p];
}
- (void)bindBufferOffset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {
    if (index >= 31) { [self refuse:@"buffer index >= 31"]; return; }
    X9nmBindPayload p;
    memset(&p, 0, sizeof p);
    p.stage = stage;
    p.kind = X9NM_BIND_KIND_BUFFER_OFFSET;
    p.index = (uint32_t)index;
    p.offset = offset;
    uint64_t len = _bufLen[[self slot:stage]][index];
    if (offset > len) {
        // 528 (chronod): the planner refused a batch with "buffer offset past the buffer"; name the binding.
        x9nmv2_log("setBufferOffset past the bound buffer: stage=%u index=%lu offset=%lu bound_len=%llu",
                   stage, (unsigned long)index, (unsigned long)offset, (unsigned long long)len);
    }
    p.length = len > offset ? len - offset : 0;
    p.lod_min = NAN;
    p.lod_max = NAN;
    [self push:X9NM_OPCODE_SET_BINDINGS payload:&p bytes:sizeof p];
}
- (void)bindBytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(uint32_t)stage {
    if (index >= 31) { [self refuse:@"buffer index >= 31"]; return; }
    if (length > 4096 || (length && !bytes)) { [self refuse:@"setBytes: more than 4 KiB"]; return; }
    if (_ended) { [self refuse:@"command recorded after endEncoding"]; return; }
    X9nmBindPayload p;
    memset(&p, 0, sizeof p);
    p.stage = stage;
    p.kind = X9NM_BIND_KIND_BYTES;
    p.index = (uint32_t)index;
    p.tail_bytes = (uint32_t)length;
    p.length = length;
    p.lod_min = NAN;
    p.lod_max = NAN;
    _bufLen[[self slot:stage]][index] = length;
    x9nm_rec_push_inline(&_r->rec, X9NM_OPCODE_SET_BINDINGS, &p, sizeof p, bytes, (uint32_t)length);
}
- (void)bindTexture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(uint32_t)stage access:(uint32_t)access {
    if (index >= 128) { [self refuse:@"texture index >= 128"]; return; }
    X9nmBindPayload p;
    memset(&p, 0, sizeof p);
    p.stage = stage;
    p.kind = X9NM_BIND_KIND_TEXTURE;
    p.index = (uint32_t)index;
    p.handle = [self view:texture access:access];
    p.lod_min = NAN;
    p.lod_max = NAN;
    [self push:X9NM_OPCODE_SET_BINDINGS payload:&p bytes:sizeof p];
}
- (void)bindSampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index stage:(uint32_t)stage lodMin:(float)lodMin lodMax:(float)lodMax {
    if (index >= 16) { [self refuse:@"sampler index >= 16"]; return; }
    if (sampler && ![(id)sampler isKindOfClass:[X9NMV2SamplerState class]]) { [self refuse:@"foreign sampler state"]; return; }
    X9nmBindPayload p;
    memset(&p, 0, sizeof p);
    p.stage = stage;
    p.kind = X9NM_BIND_KIND_SAMPLER;
    p.index = (uint32_t)index;
    p.handle = sampler ? ((X9NMV2SamplerState *)sampler)->_handle : 0;
    p.lod_min = lodMin;
    p.lod_max = lodMax;
    [self keep:sampler];
    [self push:X9NM_OPCODE_SET_BINDINGS payload:&p bytes:sizeof p];
}
- (void)barrierBefore:(uint32_t)before after:(uint32_t)after {
    X9nmBarrierPayload p = {before, after};
    [self push:X9NM_OPCODE_BARRIER payload:&p bytes:sizeof p];
}
- (void)useResourceObject:(id)resource usage:(MTLResourceUsage)usage stages:(uint32_t)stages {
    X9nmResourceToken t = [self use:resource access:x9nmv2_usage_access(usage)];
    if (!t.id) return;
    X9nmUseResourcePayload p;
    memset(&p, 0, sizeof p);
    p.resource = t;
    p.access = x9nmv2_usage_access(usage);
    p.stages = stages;
    [self push:X9NM_OPCODE_USE_RESOURCE payload:&p bytes:sizeof p];
}
- (void)fence:(id<MTLFence>)fence update:(bool)update stages:(uint32_t)stages {
    if (![(id)fence isKindOfClass:[X9NMV2Fence class]]) { [self refuse:@"foreign or nil MTLFence"]; return; }
    if (_ended) { [self refuse:@"fence after endEncoding"]; return; }
    [self keep:fence];
    if (!x9nmv2_push_fence(_r, _device, ((X9NMV2Fence *)fence)->_fence, 0,
                           update ? X9NM_FENCE_OP_KIND_FENCE_UPDATE : X9NM_FENCE_OP_KIND_FENCE_WAIT, stages, update))
        [self refuse:@"fence record failed"];
}
- (void)updateFence:(id<MTLFence>)fence { [self fence:fence update:true stages:_fenceStages]; }
- (void)waitForFence:(id<MTLFence>)fence { [self fence:fence update:false stages:_fenceStages]; }
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)b atSampleIndex:(NSUInteger)i withBarrier:(BOOL)barrier {
    [self refuse:@"counter sampling is not supported"];
}
@end

static bool x9nmv2_begin_encoder(X9NMV2CommandBuffer *cb, X9NMV2Encoder *e) {
    X9NMV2Recording *r = e->_r;
    if (cb->_status.load() >= MTLCommandBufferStatusCommitted) { x9nmv2_cb_refuse(cb, @"encoder on a committed command buffer"); return false; }
    if (r->openEncoder) x9nmv2_cb_refuse(cb, @"new encoder while another encoder is open");
    r->openEncoder = e;
    r->rec.pass_id = ++g_oe_pass_ids;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Render encoder.

@interface X9NMV2RenderEncoder : X9NMV2Encoder <MTLRenderCommandEncoder> {
@public
    uint32_t _passOffset;        // BEGIN_RENDER_PASS payload offset in the recorder (store actions patched there)
    BOOL _passValid;
    X9NMV2RenderPipelineState *_pipeline;
    X9NMV2DepthStencilState *_dss;
    uint32_t _frontRef, _backRef;
    X9nmRasterPayload _raster;
    NSUInteger _tileWidth, _tileHeight;
}
@end

// `plane` names the view a depth or stencil slot takes of a combined Depth32Float_Stencil8 texture: the Z32 plane
// (Depth32Float) for the depth slot, the S8 plane (Stencil8) for the stencil slot. Mali has no combined format, so the
// planner gets the two plane views (X9NMV2Resources: newTextureViewWithPixelFormat; planner: zs_plane).
static void x9nmv2_attachment(X9NMV2RenderEncoder *e, MTLRenderPassAttachmentDescriptor *a, MTLPixelFormat plane, X9nmAttachment *out) {
    memset(out, 0, sizeof *out);
    if (!a.texture) return;
    bool writes = a.storeAction != MTLStoreActionDontCare;
    id<MTLTexture> t = a.texture;
    if (plane != MTLPixelFormatInvalid && t.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
        t = [t newTextureViewWithPixelFormat:plane];
        if (!t) { [e refuse:@"combined Depth32Float_Stencil8 plane view could not be created"]; return; }
    }
    out->view = [e view:t access:X9NM_ACCESS_READ | (writes ? X9NM_ACCESS_WRITE : 0)];
    out->level = (uint32_t)a.level;
    out->slice = (uint32_t)a.slice;
    out->depth_plane = (uint32_t)a.depthPlane;
    if (a.resolveTexture) {
        out->resolve_view = [e view:a.resolveTexture access:X9NM_ACCESS_WRITE];
        out->resolve_level = (uint32_t)a.resolveLevel;
        out->resolve_slice = (uint32_t)a.resolveSlice;
        out->resolve_depth_plane = (uint32_t)a.resolveDepthPlane;
    }
    out->load_action = (uint32_t)a.loadAction;
    out->store_action = (uint32_t)a.storeAction;
}

extern "C" id x9nmv2_cb_render_encoder(X9NMV2CommandBuffer *cb, MTLRenderPassDescriptor *d) {
    X9NMV2RenderEncoder *e = [[X9NMV2RenderEncoder alloc] initWithCommandBuffer:cb];
    if (!e) return nil;
    e->_fenceStages = X9NM_STAGE_MASK_VERTEX | X9NM_STAGE_MASK_FRAGMENT;
    e->_raster.cull_mode = MTLCullModeNone;
    e->_raster.front_winding = MTLWindingClockwise;
    e->_raster.fill_mode = MTLTriangleFillModeFill;
    e->_raster.depth_clip_mode = MTLDepthClipModeClip;
    if (!x9nmv2_begin_encoder(cb, e)) { e->_ended = YES; return e; }
    if (!d) { [e refuse:@"render pass descriptor is nil"]; return e; }
    X9nmRenderPassPayload p;
    memset(&p, 0, sizeof p);
    id<MTLTexture> sizing = nil;
    NSUInteger sizingLevel = 0;
    for (uint32_t i = 0; i < 8; ++i) {
        MTLRenderPassColorAttachmentDescriptor *a = d.colorAttachments[i];
        if (!a.texture) continue;
        x9nmv2_attachment(e, a, MTLPixelFormatInvalid, &p.color[i]);
        MTLClearColor c = a.clearColor;
        p.color[i].clear[0] = c.red; p.color[i].clear[1] = c.green; p.color[i].clear[2] = c.blue; p.color[i].clear[3] = c.alpha;
        p.color_count = i + 1;
        if (!sizing) { sizing = a.texture; sizingLevel = a.level; }
    }
    MTLRenderPassDepthAttachmentDescriptor *da = d.depthAttachment;
    if (da.texture) {
        x9nmv2_attachment(e, da, MTLPixelFormatDepth32Float, &p.depth);
        p.depth.clear[0] = da.clearDepth;
        if (da.depthResolveFilter != MTLMultisampleDepthResolveFilterSample0 && da.resolveTexture)
            [e refuse:@"depth resolve filter min/max is not supported"];
        if (!sizing) { sizing = da.texture; sizingLevel = da.level; }
    }
    MTLRenderPassStencilAttachmentDescriptor *sa = d.stencilAttachment;
    if (sa.texture) {
        x9nmv2_attachment(e, sa, MTLPixelFormatStencil8, &p.stencil);
        p.stencil.clear[0] = (double)sa.clearStencil;
        if (!sizing) { sizing = sa.texture; sizingLevel = sa.level; }
    }
    p.width = (uint32_t)d.renderTargetWidth;
    p.height = (uint32_t)d.renderTargetHeight;
    if ((!p.width || !p.height) && sizing) {
        p.width = (uint32_t)MAX(sizing.width >> sizingLevel, (NSUInteger)1);
        p.height = (uint32_t)MAX(sizing.height >> sizingLevel, (NSUInteger)1);
        p.flags |= X9NM_RENDER_PASS_FLAGS_DEFAULT_RASTER_SIZE;
    }
    p.layers = (uint32_t)d.renderTargetArrayLength;
    p.sample_count = (uint32_t)(sizing ? sizing.sampleCount : d.defaultRasterSampleCount);
    if (!p.sample_count) p.sample_count = 1;
    if (d.visibilityResultBuffer) p.visibility_buffer = [e use:d.visibilityResultBuffer access:X9NM_ACCESS_WRITE];
    p.tile_width = (uint32_t)d.tileWidth;
    p.tile_height = (uint32_t)d.tileHeight;
    e->_tileWidth = d.tileWidth;
    e->_tileHeight = d.tileHeight;
    if (d.threadgroupMemoryLength || d.imageblockSampleLength) [e refuse:@"tile shading / imageblocks are not supported"];
    if (d.rasterizationRateMap) [e refuse:@"rasterization rate maps are not supported"];
    for (NSUInteger i = 0; i < 4; ++i)
        if (d.sampleBufferAttachments[i].sampleBuffer) [e refuse:@"counter sample buffers are not supported"];
    if (!p.width || !p.height) [e refuse:@"render pass without attachments needs renderTargetWidth/Height"];
    void *copied = x9nm_rec_push(&e->_r->rec, X9NM_OPCODE_BEGIN_RENDER_PASS, &p, sizeof p);
    if (copied) {
        e->_passOffset = (uint32_t)((uint8_t *)copied - e->_r->rec.payload);
        e->_passValid = YES;
    }
    e->_r->flags |= X9NM_BATCH_FLAGS_NEEDS_TILER | X9NM_BATCH_FLAGS_NEEDS_FRAGMENT;
    return e;
}

@implementation X9NMV2RenderEncoder
- (void)endPass { [self push:X9NM_OPCODE_END_RENDER_PASS payload:NULL bytes:0]; }
- (X9nmRenderPassPayload *)pass {
    if (!_passValid || _ended) return NULL;
    return (X9nmRenderPassPayload *)(_r->rec.payload + _passOffset);   // re-derived: the arena may have moved
}
- (void)pushRaster { [self push:X9NM_OPCODE_SET_RASTER payload:&_raster bytes:sizeof _raster]; }
- (void)pushDepthStencil {
    X9nmDepthStencilPayload p;
    memset(&p, 0, sizeof p);
    p.state = _dss ? _dss->_handle : 0;
    p.front_ref = _frontRef;
    p.back_ref = _backRef;
    [self push:X9NM_OPCODE_SET_DEPTH_STENCIL_STATE payload:&p bytes:sizeof p];
}
- (bool)ready {
    if (!_pipeline) { [self refuse:@"draw without a render pipeline state"]; return false; }
    return true;
}

// Pipeline and fixed-function state.
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {
    if (![(id)state isKindOfClass:[X9NMV2RenderPipelineState class]]) { [self refuse:@"foreign or nil render pipeline state"]; return; }
    _pipeline = (X9NMV2RenderPipelineState *)state;
    [self keep:state];
    X9nmBindPipelinePayload p = {_pipeline->_pipeline};
    [self push:X9NM_OPCODE_BIND_RENDER_PIPELINE payload:&p bytes:sizeof p];
}
- (void)setViewport:(MTLViewport)v { [self setViewports:&v count:1]; }
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)count {
    // Only viewport 0 is addressable: shaders writing [[viewport_array_index]] are refused by the compiler.
    if (!count || !v) return;
    X9nmViewportScissorPayload p;
    memset(&p, 0, sizeof p);
    p.viewport[0] = (float)v[0].originX; p.viewport[1] = (float)v[0].originY;
    p.viewport[2] = (float)v[0].width; p.viewport[3] = (float)v[0].height;
    p.viewport[4] = (float)v[0].znear; p.viewport[5] = (float)v[0].zfar;
    p.flags = 1;
    [self push:X9NM_OPCODE_SET_VIEWPORT_SCISSOR payload:&p bytes:sizeof p];
}
- (void)setScissorRect:(MTLScissorRect)r { [self setScissorRects:&r count:1]; }
- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)count {
    if (!count || !r) return;
    X9nmViewportScissorPayload p;
    memset(&p, 0, sizeof p);
    p.scissor[0] = (uint32_t)r[0].x; p.scissor[1] = (uint32_t)r[0].y;
    p.scissor[2] = (uint32_t)r[0].width; p.scissor[3] = (uint32_t)r[0].height;
    p.flags = 2;
    [self push:X9NM_OPCODE_SET_VIEWPORT_SCISSOR payload:&p bytes:sizeof p];
}
- (void)setFrontFacingWinding:(MTLWinding)w { _raster.front_winding = (uint32_t)w; [self pushRaster]; }
- (void)setCullMode:(MTLCullMode)m { _raster.cull_mode = (uint32_t)m; [self pushRaster]; }
- (void)setTriangleFillMode:(MTLTriangleFillMode)m { _raster.fill_mode = (uint32_t)m; [self pushRaster]; }
- (void)setDepthClipMode:(MTLDepthClipMode)m { _raster.depth_clip_mode = (uint32_t)m; [self pushRaster]; }
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp {
    X9nmDepthBiasPayload p;
    memset(&p, 0, sizeof p);
    p.bias = bias; p.slope = slope; p.clamp = clamp;
    [self push:X9NM_OPCODE_SET_DEPTH_BIAS payload:&p bytes:sizeof p];
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {
    if (state && ![(id)state isKindOfClass:[X9NMV2DepthStencilState class]]) { [self refuse:@"foreign depth-stencil state"]; return; }
    _dss = (X9NMV2DepthStencilState *)state;
    [self keep:state];
    [self pushDepthStencil];
}
- (void)setStencilReferenceValue:(uint32_t)v { _frontRef = _backRef = v; [self pushDepthStencil]; }
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b { _frontRef = f; _backRef = b; [self pushDepthStencil]; }
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    X9nmBlendColorPayload p = {{r, g, b, a}};
    [self push:X9NM_OPCODE_SET_BLEND_COLOR payload:&p bytes:sizeof p];
}
// sampleMask: the DCD sample mask of the draws that follow (the planner keeps 16 bits; 0xffff is all samples).
- (void)setSampleMask:(NSUInteger)mask {
    X9nmSampleMaskPayload p = {(uint32_t)mask};
    [self push:X9NM_OPCODE_SET_SAMPLE_MASK payload:&p bytes:sizeof p];
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    X9nmVisibilityPayload p;
    memset(&p, 0, sizeof p);
    p.mode = (uint32_t)mode;
    p.offset = offset;
    [self push:X9NM_OPCODE_SET_VISIBILITY_RESULT payload:&p bytes:sizeof p];
}
- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)i {
    if (X9nmRenderPassPayload *p = [self pass]) { if (i < 8) p->color[i].store_action = (uint32_t)a; }
}
- (void)setDepthStoreAction:(MTLStoreAction)a { if (X9nmRenderPassPayload *p = [self pass]) p->depth.store_action = (uint32_t)a; }
- (void)setStencilStoreAction:(MTLStoreAction)a { if (X9nmRenderPassPayload *p = [self pass]) p->stencil.store_action = (uint32_t)a; }
// Only MTLStoreActionOptionCustomSamplePositions exists; programmable sample positions are reported unsupported.
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)o atIndex:(NSUInteger)i { if (o) [self refuse:@"custom sample positions are not supported"]; }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)o { if (o) [self refuse:@"custom sample positions are not supported"]; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)o { if (o) [self refuse:@"custom sample positions are not supported"]; }
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping *)mappings {
    if (count > 1) [self refuse:@"vertex amplification is not supported"];
}
- (NSUInteger)tileWidth { return _tileWidth; }
- (NSUInteger)tileHeight { return _tileHeight; }

// Vertex / fragment resources.
- (void)setVertexBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { [self bindBytes:b length:l index:i stage:kX9StageVertex]; }
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:kX9StageVertex]; }
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBufferOffset:o index:i stage:kX9StageVertex]; }
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindBuffer:b[k] offset:o ? o[k] : 0 index:r.location + k stage:kX9StageVertex];
}
- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self bindTexture:t index:i stage:kX9StageVertex access:X9NM_ACCESS_READ]; }
- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained *)t withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindTexture:t[k] index:r.location + k stage:kX9StageVertex access:X9NM_ACCESS_READ];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self bindSampler:s index:i stage:kX9StageVertex lodMin:NAN lodMax:NAN]; }
- (void)setVertexSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)mn lodMaxClamp:(float)mx atIndex:(NSUInteger)i {
    [self bindSampler:s index:i stage:kX9StageVertex lodMin:mn lodMax:mx];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kX9StageVertex lodMin:NAN lodMax:NAN];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s lodMinClamps:(const float *)mn lodMaxClamps:(const float *)mx withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kX9StageVertex lodMin:mn[k] lodMax:mx[k]];
}
- (void)setFragmentBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { [self bindBytes:b length:l index:i stage:kX9StageFragment]; }
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:kX9StageFragment]; }
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBufferOffset:o index:i stage:kX9StageFragment]; }
- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindBuffer:b[k] offset:o ? o[k] : 0 index:r.location + k stage:kX9StageFragment];
}
- (void)setFragmentTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self bindTexture:t index:i stage:kX9StageFragment access:X9NM_ACCESS_READ]; }
- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained *)t withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindTexture:t[k] index:r.location + k stage:kX9StageFragment access:X9NM_ACCESS_READ];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self bindSampler:s index:i stage:kX9StageFragment lodMin:NAN lodMax:NAN]; }
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)mn lodMaxClamp:(float)mx atIndex:(NSUInteger)i {
    [self bindSampler:s index:i stage:kX9StageFragment lodMin:mn lodMax:mx];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kX9StageFragment lodMin:NAN lodMax:NAN];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s lodMinClamps:(const float *)mn lodMaxClamps:(const float *)mx withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kX9StageFragment lodMin:mn[k] lodMax:mx[k]];
}

// Draws.
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)n baseInstance:(NSUInteger)b {
    if (![self ready] || !c || !n) return;
    X9nmDrawPayload p;
    memset(&p, 0, sizeof p);
    p.primitive = (uint32_t)t; p.vertex_start = (uint32_t)s; p.vertex_count = (uint32_t)c;
    p.instance_count = (uint32_t)n; p.base_instance = (uint32_t)b;
    [self push:X9NM_OPCODE_DRAW payload:&p bytes:sizeof p];
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)n {
    [self drawPrimitives:t vertexStart:s vertexCount:c instanceCount:n baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c {
    [self drawPrimitives:t vertexStart:s vertexCount:c instanceCount:1 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)c indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib
            indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)n baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
    if (![self ready] || !c || !n) return;
    if (!ib) { [self refuse:@"indexed draw without an index buffer"]; return; }
    X9nmDrawIndexedPayload p;
    memset(&p, 0, sizeof p);
    p.primitive = (uint32_t)t; p.index_type = (uint32_t)it;
    p.index_buffer = [self use:ib access:X9NM_ACCESS_READ];
    p.index_offset = o; p.index_count = (uint32_t)c; p.instance_count = (uint32_t)n;
    p.base_vertex = (int32_t)bv; p.base_instance = (uint32_t)bi;
    [self push:X9NM_OPCODE_DRAW_INDEXED payload:&p bytes:sizeof p];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)c indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib
            indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)n {
    [self drawIndexedPrimitives:t indexCount:c indexType:it indexBuffer:ib indexBufferOffset:o instanceCount:n baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)c indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib
            indexBufferOffset:(NSUInteger)o {
    [self drawIndexedPrimitives:t indexCount:c indexType:it indexBuffer:ib indexBufferOffset:o instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)t indirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)o {
    if (![self ready]) return;
    if (!b) { [self refuse:@"indirect draw without a buffer"]; return; }
    X9nmDrawIndirectPayload p;
    memset(&p, 0, sizeof p);
    p.primitive = (uint32_t)t;
    p.indirect = [self use:b access:X9NM_ACCESS_READ];
    p.indirect_offset = o;
    [self push:X9NM_OPCODE_DRAW_INDIRECT payload:&p bytes:sizeof p];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)o
               indirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)io {
    if (![self ready]) return;
    if (!ib || !b) { [self refuse:@"indexed indirect draw without index or indirect buffer"]; return; }
    X9nmDrawIndexedIndirectPayload p;
    memset(&p, 0, sizeof p);
    p.primitive = (uint32_t)t; p.index_type = (uint32_t)it;
    p.index_buffer = [self use:ib access:X9NM_ACCESS_READ];
    p.index_offset = o;
    p.indirect = [self use:b access:X9NM_ACCESS_READ];
    p.indirect_offset = io;
    [self push:X9NM_OPCODE_DRAW_INDEXED_INDIRECT payload:&p bytes:sizeof p];
}

// Barriers, residency, fences.
- (void)textureBarrier { [self barrierBefore:X9NM_STAGE_MASK_FRAGMENT after:X9NM_STAGE_MASK_FRAGMENT]; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    [self barrierBefore:x9nmv2_render_stages(after) after:x9nmv2_render_stages(before)];
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained *)r count:(NSUInteger)n afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    for (NSUInteger i = 0; i < n; ++i) [self use:r[i] access:X9NM_ACCESS_READ | X9NM_ACCESS_WRITE];
    [self barrierBefore:x9nmv2_render_stages(after) after:x9nmv2_render_stages(before)];
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u { [self useResourceObject:r usage:u stages:X9NM_STAGE_MASK_VERTEX | X9NM_STAGE_MASK_FRAGMENT]; }
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(MTLRenderStages)s { [self useResourceObject:r usage:u stages:x9nmv2_render_stages(s)]; }
- (void)useResources:(const id<MTLResource> __unsafe_unretained *)r count:(NSUInteger)n usage:(MTLResourceUsage)u {
    for (NSUInteger i = 0; i < n; ++i) [self useResource:r[i] usage:u];
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained *)r count:(NSUInteger)n usage:(MTLResourceUsage)u stages:(MTLRenderStages)s {
    for (NSUInteger i = 0; i < n; ++i) [self useResource:r[i] usage:u stages:s];
}
- (void)useHeap:(id<MTLHeap>)h { [self useResourceObject:h usage:MTLResourceUsageRead stages:X9NM_STAGE_MASK_VERTEX | X9NM_STAGE_MASK_FRAGMENT]; }
- (void)useHeap:(id<MTLHeap>)h stages:(MTLRenderStages)s { [self useResourceObject:h usage:MTLResourceUsageRead stages:x9nmv2_render_stages(s)]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained *)h count:(NSUInteger)n { for (NSUInteger i = 0; i < n; ++i) [self useHeap:h[i]]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained *)h count:(NSUInteger)n stages:(MTLRenderStages)s { for (NSUInteger i = 0; i < n; ++i) [self useHeap:h[i] stages:s]; }
- (void)updateFence:(id<MTLFence>)f afterStages:(MTLRenderStages)s { [self fence:f update:true stages:x9nmv2_render_stages(s)]; }
- (void)waitForFence:(id<MTLFence>)f beforeStages:(MTLRenderStages)s { [self fence:f update:false stages:x9nmv2_render_stages(s)]; }

// Honest refusals: tessellation, tile shading, mesh/object, function pointers / ray tracing in render, ICBs.
- (void)setTessellationFactorBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o instanceStride:(NSUInteger)s { [self refuse:@"tessellation is not supported"]; }
- (void)setTessellationFactorScale:(float)scale { [self refuse:@"tessellation is not supported"]; }
- (void)drawPatches:(NSUInteger)n patchStart:(NSUInteger)s patchCount:(NSUInteger)c patchIndexBuffer:(id<MTLBuffer>)pib patchIndexBufferOffset:(NSUInteger)po
    instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi { [self refuse:@"tessellation is not supported"]; }
- (void)drawPatches:(NSUInteger)n patchIndexBuffer:(id<MTLBuffer>)pib patchIndexBufferOffset:(NSUInteger)po indirectBuffer:(id<MTLBuffer>)b
    indirectBufferOffset:(NSUInteger)o { [self refuse:@"tessellation is not supported"]; }
- (void)drawIndexedPatches:(NSUInteger)n patchStart:(NSUInteger)s patchCount:(NSUInteger)c patchIndexBuffer:(id<MTLBuffer>)pib
    patchIndexBufferOffset:(NSUInteger)po controlPointIndexBuffer:(id<MTLBuffer>)cib controlPointIndexBufferOffset:(NSUInteger)co
    instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi { [self refuse:@"tessellation is not supported"]; }
- (void)drawIndexedPatches:(NSUInteger)n patchIndexBuffer:(id<MTLBuffer>)pib patchIndexBufferOffset:(NSUInteger)po
    controlPointIndexBuffer:(id<MTLBuffer>)cib controlPointIndexBufferOffset:(NSUInteger)co indirectBuffer:(id<MTLBuffer>)b
    indirectBufferOffset:(NSUInteger)o { [self refuse:@"tessellation is not supported"]; }
- (void)setTileBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { [self refuse:@"tile shading is not supported"]; }
- (void)setTileBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self refuse:@"tile shading is not supported"]; }
- (void)setTileBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self refuse:@"tile shading is not supported"]; }
- (void)setTileBuffers:(const id<MTLBuffer> __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r { [self refuse:@"tile shading is not supported"]; }
- (void)setTileTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self refuse:@"tile shading is not supported"]; }
- (void)setTileTextures:(const id<MTLTexture> __unsafe_unretained *)t withRange:(NSRange)r { [self refuse:@"tile shading is not supported"]; }
- (void)setTileSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self refuse:@"tile shading is not supported"]; }
- (void)setTileSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i { [self refuse:@"tile shading is not supported"]; }
- (void)setTileSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s withRange:(NSRange)r { [self refuse:@"tile shading is not supported"]; }
- (void)setTileSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s lodMinClamps:(const float *)a lodMaxClamps:(const float *)b withRange:(NSRange)r {
    [self refuse:@"tile shading is not supported"];
}
- (void)setTileVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self refuse:@"tile shading is not supported"]; }
- (void)setTileIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self refuse:@"tile shading is not supported"]; }
- (void)setTileAccelerationStructure:(id)a atBufferIndex:(NSUInteger)i { [self refuse:@"tile shading is not supported"]; }
- (void)dispatchThreadsPerTile:(MTLSize)s { [self refuse:@"tile shading is not supported"]; }
- (void)setThreadgroupMemoryLength:(NSUInteger)l offset:(NSUInteger)o atIndex:(NSUInteger)i { [self refuse:@"tile shading is not supported"]; }
- (void)setObjectBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setObjectBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setObjectBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setObjectBuffers:(const id<MTLBuffer> __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setObjectTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setObjectTextures:(const id<MTLTexture> __unsafe_unretained *)t withRange:(NSRange)r { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setObjectSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setObjectSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setObjectSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s withRange:(NSRange)r { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setObjectSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s lodMinClamps:(const float *)a lodMaxClamps:(const float *)b withRange:(NSRange)r {
    [self refuse:@"mesh/object shaders are not supported"];
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)l atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setMeshBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setMeshBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setMeshBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setMeshBuffers:(const id<MTLBuffer> __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setMeshTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setMeshTextures:(const id<MTLTexture> __unsafe_unretained *)t withRange:(NSRange)r { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setMeshSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setMeshSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setMeshSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s withRange:(NSRange)r { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setMeshSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s lodMinClamps:(const float *)a lodMaxClamps:(const float *)b withRange:(NSRange)r {
    [self refuse:@"mesh/object shaders are not supported"];
}
- (void)drawMeshThreadgroups:(MTLSize)g threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)drawMeshThreads:(MTLSize)t threadsPerObjectThreadgroup:(MTLSize)o threadsPerMeshThreadgroup:(MTLSize)m { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)off threadsPerObjectThreadgroup:(MTLSize)o
    threadsPerMeshThreadgroup:(MTLSize)m { [self refuse:@"mesh/object shaders are not supported"]; }
- (void)setVertexVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self refuse:@"function pointers in render are not supported"]; }
- (void)setVertexVisibleFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r { [self refuse:@"function pointers in render are not supported"]; }
- (void)setFragmentVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self refuse:@"function pointers in render are not supported"]; }
- (void)setFragmentVisibleFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r { [self refuse:@"function pointers in render are not supported"]; }
- (void)setVertexIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (void)setVertexIntersectionFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r { [self refuse:@"ray tracing is not supported"]; }
- (void)setFragmentIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (void)setFragmentIntersectionFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r { [self refuse:@"ray tracing is not supported"]; }
- (void)setVertexAccelerationStructure:(id)a atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (void)setFragmentAccelerationStructure:(id)a atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)r { [self refuse:@"indirect command buffers are not supported on the new line"]; }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb indirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)o {
    [self refuse:@"indirect command buffers are not supported on the new line"];
}
@end

// ---------------------------------------------------------------------------------------------
// Compute encoder.

@interface X9NMV2ComputeEncoder : X9NMV2Encoder <MTLComputeCommandEncoder> {
@public
    MTLDispatchType _dispatchType;
    X9NMV2ComputePipelineState *_pipeline;
    BOOL _dispatched;
}
@end

extern "C" id x9nmv2_cb_compute_encoder(X9NMV2CommandBuffer *cb, MTLDispatchType type, MTLComputePassDescriptor *d) {
    X9NMV2ComputeEncoder *e = [[X9NMV2ComputeEncoder alloc] initWithCommandBuffer:cb];
    if (!e) return nil;
    e->_fenceStages = X9NM_STAGE_MASK_COMPUTE;
    e->_dispatchType = d ? d.dispatchType : type;
    if (!x9nmv2_begin_encoder(cb, e)) { e->_ended = YES; return e; }
    if (d) for (NSUInteger i = 0; i < 4; ++i)
        if (d.sampleBufferAttachments[i].sampleBuffer) [e refuse:@"counter sample buffers are not supported"];
    [e push:X9NM_OPCODE_BEGIN_COMPUTE_PASS payload:NULL bytes:0];
    e->_r->flags |= X9NM_BATCH_FLAGS_NEEDS_COMPUTE;
    return e;
}

@implementation X9NMV2ComputeEncoder
- (void)endPass { [self push:X9NM_OPCODE_END_COMPUTE_PASS payload:NULL bytes:0]; }
- (MTLDispatchType)dispatchType { return _dispatchType; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
    if (![(id)state isKindOfClass:[X9NMV2ComputePipelineState class]]) { [self refuse:@"foreign or nil compute pipeline state"]; return; }
    _pipeline = (X9NMV2ComputePipelineState *)state;
    [self keep:state];
    X9nmBindPipelinePayload p = {_pipeline->_pipeline};
    [self push:X9NM_OPCODE_BIND_COMPUTE_PIPELINE payload:&p bytes:sizeof p];
}
- (void)setBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { [self bindBytes:b length:l index:i stage:kX9StageCompute]; }
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:kX9StageCompute]; }
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBufferOffset:o index:i stage:kX9StageCompute]; }
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindBuffer:b[k] offset:o ? o[k] : 0 index:r.location + k stage:kX9StageCompute];
}
- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self bindTexture:t index:i stage:kX9StageCompute access:X9NM_ACCESS_READ | X9NM_ACCESS_WRITE]; }
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained *)t withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindTexture:t[k] index:r.location + k stage:kX9StageCompute access:X9NM_ACCESS_READ | X9NM_ACCESS_WRITE];
}
- (void)setSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self bindSampler:s index:i stage:kX9StageCompute lodMin:NAN lodMax:NAN]; }
- (void)setSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)mn lodMaxClamp:(float)mx atIndex:(NSUInteger)i {
    [self bindSampler:s index:i stage:kX9StageCompute lodMin:mn lodMax:mx];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kX9StageCompute lodMin:NAN lodMax:NAN];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s lodMinClamps:(const float *)mn lodMaxClamps:(const float *)mx withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kX9StageCompute lodMin:mn[k] lodMax:mx[k]];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= 31) { [self refuse:@"threadgroup memory index >= 31"]; return; }
    X9nmThreadgroupMemoryPayload p = {(uint32_t)index, (uint32_t)((length + 15) & ~(NSUInteger)15)};   // Metal: multiple of 16
    [self push:X9NM_OPCODE_SET_THREADGROUP_MEMORY payload:&p bytes:sizeof p];
}
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h { if (w || h) [self refuse:@"imageblocks are not supported"]; }
- (void)setStageInRegion:(MTLRegion)region { [self refuse:@"compute stage-in is not supported"]; }
- (void)setStageInRegionWithIndirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)o { [self refuse:@"compute stage-in is not supported"]; }
// A visible function table bound as a buffer: the OX function-table object exposes its backing buffer.
- (void)setVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)i {
    if (!table) { [self bindBuffer:nil offset:0 index:i stage:kX9StageCompute]; return; }
    if (![table respondsToSelector:@selector(x9nmv2_tableBuffer)]) { [self refuse:@"foreign visible function table"]; return; }
    [self keep:table];
    id<MTLBuffer> backing = ((id (*)(id, SEL))objc_msgSend)(table, @selector(x9nmv2_tableBuffer));
    [self bindBuffer:backing offset:0 index:i stage:kX9StageCompute];
}
- (void)setVisibleFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self setVisibleFunctionTable:t[k] atBufferIndex:r.location + k];
}
- (void)setIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (void)setIntersectionFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r { [self refuse:@"ray tracing is not supported"]; }
- (void)setAccelerationStructure:(id)a atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (bool)ready {
    if (!_pipeline) { [self refuse:@"dispatch without a compute pipeline state"]; return false; }
    if (_dispatched && _dispatchType == MTLDispatchTypeSerial) [self barrierBefore:X9NM_STAGE_MASK_COMPUTE after:X9NM_STAGE_MASK_COMPUTE];
    _dispatched = YES;
    return true;
}
- (bool)checkGroup:(MTLSize)tg {
    NSUInteger n = tg.width * tg.height * tg.depth;
    if (!n || n > _pipeline->_maxThreads) {
        [self refuse:[NSString stringWithFormat:@"threadsPerThreadgroup %lux%lux%lu exceeds maxTotalThreadsPerThreadgroup %lu",
                      (unsigned long)tg.width, (unsigned long)tg.height, (unsigned long)tg.depth, (unsigned long)_pipeline->_maxThreads]];
        return false;
    }
    return true;
}
- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)tg {
    if (![self ready] || ![self checkGroup:tg]) return;
    if (!groups.width || !groups.height || !groups.depth) return;
    X9nmDispatchPayload p;
    memset(&p, 0, sizeof p);
    p.groups[0] = (uint32_t)groups.width; p.groups[1] = (uint32_t)groups.height; p.groups[2] = (uint32_t)groups.depth;
    p.group_size[0] = (uint32_t)tg.width; p.group_size[1] = (uint32_t)tg.height; p.group_size[2] = (uint32_t)tg.depth;
    [self push:X9NM_OPCODE_DISPATCH payload:&p bytes:sizeof p];
}
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg {
    if (![self ready] || ![self checkGroup:tg]) return;
    if (!threads.width || !threads.height || !threads.depth) return;
    X9nmDispatchPayload p;
    memset(&p, 0, sizeof p);
    p.group_size[0] = (uint32_t)tg.width; p.group_size[1] = (uint32_t)tg.height; p.group_size[2] = (uint32_t)tg.depth;
    p.grid[0] = (uint32_t)threads.width; p.grid[1] = (uint32_t)threads.height; p.grid[2] = (uint32_t)threads.depth;
    for (int i = 0; i < 3; ++i) p.groups[i] = (p.grid[i] + p.group_size[i] - 1) / p.group_size[i];
    [self push:X9NM_OPCODE_DISPATCH payload:&p bytes:sizeof p];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)o threadsPerThreadgroup:(MTLSize)tg {
    if (![self ready] || ![self checkGroup:tg]) return;
    if (!b) { [self refuse:@"indirect dispatch without a buffer"]; return; }
    X9nmDispatchIndirectPayload p;
    memset(&p, 0, sizeof p);
    p.buffer = [self use:b access:X9NM_ACCESS_READ];
    p.offset = o;
    p.group_size[0] = (uint32_t)tg.width; p.group_size[1] = (uint32_t)tg.height; p.group_size[2] = (uint32_t)tg.depth;
    [self push:X9NM_OPCODE_DISPATCH_INDIRECT payload:&p bytes:sizeof p];
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope { [self barrierBefore:X9NM_STAGE_MASK_COMPUTE after:X9NM_STAGE_MASK_COMPUTE]; }
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained *)r count:(NSUInteger)n {
    for (NSUInteger i = 0; i < n; ++i) [self use:r[i] access:X9NM_ACCESS_READ | X9NM_ACCESS_WRITE];
    [self barrierBefore:X9NM_STAGE_MASK_COMPUTE after:X9NM_STAGE_MASK_COMPUTE];
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u { [self useResourceObject:r usage:u stages:X9NM_STAGE_MASK_COMPUTE]; }
- (void)useResources:(const id<MTLResource> __unsafe_unretained *)r count:(NSUInteger)n usage:(MTLResourceUsage)u {
    for (NSUInteger i = 0; i < n; ++i) [self useResource:r[i] usage:u];
}
- (void)useHeap:(id<MTLHeap>)h { [self useResourceObject:h usage:MTLResourceUsageRead stages:X9NM_STAGE_MASK_COMPUTE]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained *)h count:(NSUInteger)n { for (NSUInteger i = 0; i < n; ++i) [self useHeap:h[i]]; }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)r { [self refuse:@"indirect command buffers are not supported on the new line"]; }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb indirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)o {
    [self refuse:@"indirect command buffers are not supported on the new line"];
}
@end

// ---------------------------------------------------------------------------------------------
// Blit encoder. Copies/fills/mipmaps are lowered by the planner with meta compute shaders
// (contract section 4).

@interface X9NMV2BlitEncoder : X9NMV2Encoder <MTLBlitCommandEncoder>
@end

extern "C" id x9nmv2_cb_blit_encoder(X9NMV2CommandBuffer *cb, MTLBlitPassDescriptor *d) {
    X9NMV2BlitEncoder *e = [[X9NMV2BlitEncoder alloc] initWithCommandBuffer:cb];
    if (!e) return nil;
    e->_fenceStages = kX9StageBlit;
    if (!x9nmv2_begin_encoder(cb, e)) { e->_ended = YES; return e; }
    if (d) for (NSUInteger i = 0; i < 4; ++i)
        if (d.sampleBufferAttachments[i].sampleBuffer) [e refuse:@"counter sample buffers are not supported"];
    [e push:X9NM_OPCODE_BEGIN_BLIT_PASS payload:NULL bytes:0];
    e->_r->flags |= X9NM_BATCH_FLAGS_NEEDS_COMPUTE;
    return e;
}

@implementation X9NMV2BlitEncoder
- (void)endPass { [self push:X9NM_OPCODE_END_BLIT_PASS payload:NULL bytes:0]; }
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dof size:(NSUInteger)size {
    if (!size) return;
    if (!src || !dst || so + size > src.length || dof + size > dst.length) { [self refuse:@"copyFromBuffer out of range"]; return; }
    X9nmCopyBufferPayload p;
    memset(&p, 0, sizeof p);
    p.src = [self use:src access:X9NM_ACCESS_READ];
    p.dst = [self use:dst access:X9NM_ACCESS_WRITE];
    p.src_offset = so; p.dst_offset = dof; p.bytes = size;
    [self push:X9NM_OPCODE_BLIT_COPY_BUFFER payload:&p bytes:sizeof p];
}
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    if (!range.length) return;
    if (!buffer || range.location + range.length > buffer.length) { [self refuse:@"fillBuffer out of range"]; return; }
    X9nmFillBufferPayload p;
    memset(&p, 0, sizeof p);
    p.dst = [self use:buffer access:X9NM_ACCESS_WRITE];
    p.offset = range.location; p.bytes = range.length;
    p.value = 0x01010101u * value;
    [self push:X9NM_OPCODE_BLIT_FILL_BUFFER payload:&p bytes:sizeof p];
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin options:(MTLBlitOption)options {
    if (!src || !dst) { [self refuse:@"copyFromBuffer:toTexture: nil resource"]; return; }
    X9nmCopyBufferTexturePayload p;
    memset(&p, 0, sizeof p);
    p.buffer = [self use:src access:X9NM_ACCESS_READ];
    p.buffer_offset = so; p.bytes_per_row = bpr; p.bytes_per_image = bpi;
    p.texture = [self view:dst access:X9NM_ACCESS_WRITE];
    p.level = (uint32_t)level; p.slice = (uint32_t)slice;
    p.origin[0] = (uint32_t)origin.x; p.origin[1] = (uint32_t)origin.y; p.origin[2] = (uint32_t)origin.z;
    p.size[0] = (uint32_t)size.width; p.size[1] = (uint32_t)size.height; p.size[2] = (uint32_t)size.depth;
    p.options = (uint32_t)options;
    [self push:X9NM_OPCODE_BLIT_COPY_BUFFER_TO_TEXTURE payload:&p bytes:sizeof p];
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin {
    [self copyFromBuffer:src sourceOffset:so sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:size toTexture:dst
        destinationSlice:slice destinationLevel:level destinationOrigin:origin options:MTLBlitOptionNone];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)origin
             sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dof destinationBytesPerRow:(NSUInteger)bpr
destinationBytesPerImage:(NSUInteger)bpi options:(MTLBlitOption)options {
    if (!src || !dst) { [self refuse:@"copyFromTexture:toBuffer: nil resource"]; return; }
    X9nmCopyBufferTexturePayload p;
    memset(&p, 0, sizeof p);
    p.buffer = [self use:dst access:X9NM_ACCESS_WRITE];
    p.buffer_offset = dof; p.bytes_per_row = bpr; p.bytes_per_image = bpi;
    p.texture = [self view:src access:X9NM_ACCESS_READ];
    p.level = (uint32_t)level; p.slice = (uint32_t)slice;
    p.origin[0] = (uint32_t)origin.x; p.origin[1] = (uint32_t)origin.y; p.origin[2] = (uint32_t)origin.z;
    p.size[0] = (uint32_t)size.width; p.size[1] = (uint32_t)size.height; p.size[2] = (uint32_t)size.depth;
    p.options = (uint32_t)options;
    [self push:X9NM_OPCODE_BLIT_COPY_TEXTURE_TO_BUFFER payload:&p bytes:sizeof p];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)origin
             sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dof destinationBytesPerRow:(NSUInteger)bpr
destinationBytesPerImage:(NSUInteger)bpi {
    [self copyFromTexture:src sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size toBuffer:dst destinationOffset:dof
   destinationBytesPerRow:bpr destinationBytesPerImage:bpi options:MTLBlitOptionNone];
}
- (void)copyTexture:(id<MTLTexture>)src slice:(NSUInteger)ss level:(NSUInteger)sl origin:(MTLOrigin)so to:(id<MTLTexture>)dst slice:(NSUInteger)ds
              level:(NSUInteger)dl origin:(MTLOrigin)dorg size:(MTLSize)size slices:(NSUInteger)slices levels:(NSUInteger)levels {
    if (!src || !dst) { [self refuse:@"copyFromTexture:toTexture: nil texture"]; return; }
    if (src.sampleCount != dst.sampleCount) { [self refuse:@"texture copy between different sample counts"]; return; }
    X9nmCopyTexturePayload p;
    memset(&p, 0, sizeof p);
    p.src = [self view:src access:X9NM_ACCESS_READ];
    p.dst = [self view:dst access:X9NM_ACCESS_WRITE];
    p.src_level = (uint32_t)sl; p.src_slice = (uint32_t)ss; p.dst_level = (uint32_t)dl; p.dst_slice = (uint32_t)ds;
    p.src_origin[0] = (uint32_t)so.x; p.src_origin[1] = (uint32_t)so.y; p.src_origin[2] = (uint32_t)so.z;
    p.dst_origin[0] = (uint32_t)dorg.x; p.dst_origin[1] = (uint32_t)dorg.y; p.dst_origin[2] = (uint32_t)dorg.z;
    p.size[0] = (uint32_t)size.width; p.size[1] = (uint32_t)size.height; p.size[2] = (uint32_t)size.depth;
    p.slice_count = (uint32_t)slices; p.level_count = (uint32_t)levels;
    [self push:X9NM_OPCODE_BLIT_COPY_TEXTURE payload:&p bytes:sizeof p];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)size
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dorg {
    [self copyTexture:src slice:ss level:sl origin:so to:dst slice:ds level:dl origin:dorg size:size slices:1 levels:1];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)slices levelCount:(NSUInteger)levels {
    if (!src) { [self refuse:@"copyFromTexture:toTexture: nil texture"]; return; }
    MTLSize size = MTLSizeMake(MAX(src.width >> sl, (NSUInteger)1), MAX(src.height >> sl, (NSUInteger)1),
                               src.textureType == MTLTextureType3D ? MAX(src.depth >> sl, (NSUInteger)1) : 1);
    [self copyTexture:src slice:ss level:sl origin:MTLOriginMake(0, 0, 0) to:dst slice:ds level:dl origin:MTLOriginMake(0, 0, 0)
                 size:size slices:slices levels:levels];
}
- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    if (!src || !dst) { [self refuse:@"copyFromTexture:toTexture: nil texture"]; return; }
    NSUInteger srcSlices = src.textureType == MTLTextureType3D ? 1 : src.arrayLength * (src.textureType == MTLTextureTypeCube || src.textureType == MTLTextureTypeCubeArray ? 6 : 1);
    NSUInteger dstSlices = dst.textureType == MTLTextureType3D ? 1 : dst.arrayLength * (dst.textureType == MTLTextureTypeCube || dst.textureType == MTLTextureTypeCubeArray ? 6 : 1);
    [self copyFromTexture:src sourceSlice:0 sourceLevel:0 toTexture:dst destinationSlice:0 destinationLevel:0
               sliceCount:MIN(srcSlices, dstSlices) levelCount:MIN(src.mipmapLevelCount, dst.mipmapLevelCount)];
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    if (!texture || texture.mipmapLevelCount < 2) return;
    X9nmMipmapPayload p = {[self view:texture access:X9NM_ACCESS_READ | X9NM_ACCESS_WRITE]};
    [self push:X9NM_OPCODE_BLIT_GENERATE_MIPMAPS payload:&p bytes:sizeof p];
}
// Real no-ops: storage is unified and CPU-visible storage is linear, kept coherent by the per-commit
// range maintenance; Private textures are never CPU-visible, so there is no layout to convert.
- (void)synchronizeResource:(id<MTLResource>)resource { [self use:resource access:X9NM_ACCESS_READ]; }
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level { [self use:texture access:X9NM_ACCESS_READ]; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture {}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture {}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {}
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)b withRange:(NSRange)r { [self refuse:@"indirect command buffers are not supported on the new line"]; }
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)s sourceRange:(NSRange)r destination:(id<MTLIndirectCommandBuffer>)d destinationIndex:(NSUInteger)i {
    [self refuse:@"indirect command buffers are not supported on the new line"];
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)b withRange:(NSRange)r { [self refuse:@"indirect command buffers are not supported on the new line"]; }
- (void)getTextureAccessCounters:(id<MTLTexture>)t region:(MTLRegion)r mipLevel:(NSUInteger)l slice:(NSUInteger)s resetCounters:(BOOL)reset
                  countersBuffer:(id<MTLBuffer>)b countersBufferOffset:(NSUInteger)o { [self refuse:@"sparse textures are not supported"]; }
- (void)resetTextureAccessCounters:(id<MTLTexture>)t region:(MTLRegion)r mipLevel:(NSUInteger)l slice:(NSUInteger)s { [self refuse:@"sparse textures are not supported"]; }
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)b inRange:(NSRange)r destinationBuffer:(id<MTLBuffer>)d destinationOffset:(NSUInteger)o {
    [self refuse:@"counter sampling is not supported"];
}
@end

extern "C" size_t x9nmv2_encoders_status(char *out, size_t size) {
    return (size_t)snprintf(out, size, "encoders=%llu recorded_commits=%llu encoder_refusals=%llu",
                            (unsigned long long)g_oe_encoders.load(), (unsigned long long)g_oe_recorded_commits.load(),
                            (unsigned long long)g_oe_refusals.load());
}

// KP (Phase 5): resolve of a presented drawable into a scan-out (X9NMV2Present.mm). Recorded into the
// buffer's own blit pass before commit, so it is part of the buffer's final submission.
extern "C" bool x9nmv2_cb_resolve_to_scanout(X9NMV2CommandBuffer *cb, id<MTLTexture> src, uint64_t scanout, uint32_t width, uint32_t height) {
    if (!src || scanout == 0) return false;
    X9NMV2BlitEncoder *e = (X9NMV2BlitEncoder *)x9nmv2_cb_blit_encoder(cb, nil);
    if (!e || e->_ended) return false;
    X9nmCopyTexturePayload p;
    memset(&p, 0, sizeof p);
    p.src = [e view:src access:X9NM_ACCESS_READ];
    p.dst = scanout;
    p.size[0] = width; p.size[1] = height; p.size[2] = 1;
    p.slice_count = 1; p.level_count = 1;
    if (p.src == 0) { [e endEncoding]; return false; }
    [e push:X9NM_OPCODE_BLIT_COPY_TEXTURE payload:&p bytes:sizeof p];
    [e endEncoding];
    return true;
}

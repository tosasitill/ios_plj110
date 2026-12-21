// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2, Phase 4: MTLRenderCommandEncoder / MTLComputeCommandEncoder / MTLBlitCommandEncoder
// and MTLFence, recording into the command buffer's PLJ110NmRecorder (objc/plj110nm_record.h: header-only,
// no FFI per call). The whole recording crosses into Rust once, at commit, through
// plj110nm_batch_commit_recorded (contract docs/p4-p6-contract.md sections 1-2).
//
// Rules kept here:
//  - Encoders are never nil. Something this line cannot do (tessellation, mesh/object, tile shading,
//    imageblocks, ray tracing, function pointers, GPU-encoded indirect command buffers,
//    vertex amplification > 1) is an honest refusal: the command buffer completes with an error
//    naming it (counted, logged), it is never dropped silently. CPU-encoded indirect command
//    buffers are real (PLJ110NMV2Indirect.mm): execute splices pre-recorded fragments into the
//    pass, then the encoder restores the bindings the splice overwrote.
//  - Events and MTLFence updates/waits live in the same command stream as the passes, so Metal
//    ordering (signal after the work before it, wait before the work after it) is the stream order.
//  - IOSurface-backed textures get their seed sync before commit and their write-back after a
//    successful completion (PLJ110NMV2SurfaceRoot, Phase 2).
//
// UNCOMPILED: written against the iOS 16 Metal headers without an SDK on the Linux host.
#import "PLJ110NMV2Internal.h"
#include <functional>
#include "PLJ110NMV2Completion.h"
#include "PLJ110NMV2OXCore.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// Implemented by the OX visible-function-table object: the buffer the table's entries live in.
@protocol PLJ110NMV2FunctionTableBacking
- (id<MTLBuffer>)plj110nmv2_tableBuffer;
@end

static std::atomic<uint64_t> g_oe_refusals{0}, g_oe_encoders{0}, g_oe_recorded_commits{0};
static std::atomic<uint32_t> g_oe_fence_ids{0}, g_oe_pass_ids{0};

// PLJ110NmBindPayload.stage takes PLJ110NmBindStage values (command_batch: 1 vertex, 2 fragment, 4 compute).
static const uint32_t kPLJ110StageVertex = PLJ110NM_BIND_STAGE_VERTEX;
static const uint32_t kPLJ110StageFragment = PLJ110NM_BIND_STAGE_FRAGMENT;
static const uint32_t kPLJ110StageCompute = PLJ110NM_BIND_STAGE_COMPUTE;
static const uint32_t kPLJ110StageBlit = PLJ110NM_STAGE_MASK_BLIT;

static std::mutex g_rec_pool_lock;
static std::vector<PLJ110NMV2Recording *> g_rec_pool;

static PLJ110NMV2Recording *plj110nmv2_recording(PLJ110NMV2CommandBuffer *cb) {
    std::lock_guard<std::mutex> g(cb->_lock);
    if (!cb->_recording) {
        PLJ110NMV2Recording *rec = nullptr;
        {
            std::lock_guard<std::mutex> pg(g_rec_pool_lock);
            if (!g_rec_pool.empty()) {
                rec = g_rec_pool.back();
                g_rec_pool.pop_back();
            }
        }
        cb->_recording = rec ? rec : new PLJ110NMV2Recording();
    }
    return cb->_recording;
}

extern "C" void plj110nmv2_cb_refuse(PLJ110NMV2CommandBuffer *cb, NSString *why) {
    uint64_t n = ++g_oe_refusals;
    if (n <= 16 || n % 256 == 0) plj110nmv2_log("encoder refusal total=%llu: %s", (unsigned long long)n, why.UTF8String);
    std::lock_guard<std::mutex> g(cb->_lock);
    if (!cb->_refusal) cb->_refusal = why;
}

extern "C" void plj110nmv2_cb_keep(PLJ110NMV2CommandBuffer *cb, id object) {
    if (object) [plj110nmv2_recording(cb)->keep addObject:object];
}

extern "C" PLJ110NmResourceToken plj110nmv2_token(id resource) {
    PLJ110NmResourceToken t;
    memset(&t, 0, sizeof t);
    id<MTLDevice> device = nil;
    if ([resource isKindOfClass:[PLJ110NMV2Resource class]]) {
        PLJ110NMV2Resource *r = (PLJ110NMV2Resource *)resource;
        device = r->_device;
        t.id = [r plj110nmv2_resourceID];
        t.kind = PLJ110NM_RESOURCE_KIND_BUFFER;
        if ([resource isKindOfClass:[PLJ110NMV2Texture class]]) {
            PLJ110NMV2Texture *tex = (PLJ110NMV2Texture *)resource;
            while (tex->_parent && [(id)tex->_parent isKindOfClass:[PLJ110NMV2Texture class]]) tex = (PLJ110NMV2Texture *)tex->_parent;
            t.kind = tex->_root ? tex->_info.kind : tex->_buffer ? PLJ110NM_RESOURCE_KIND_BUFFER : PLJ110NM_RESOURCE_KIND_TEXTURE;
        }
    } else if ([resource isKindOfClass:[PLJ110NMV2Heap class]]) {
        PLJ110NMV2Heap *h = (PLJ110NMV2Heap *)resource;
        device = h->_device;
        t.id = h->_id;
        t.kind = PLJ110NM_RESOURCE_KIND_HEAP;
    }
    PLJ110NMV2State *st = device ? plj110nmv2_state(device) : nil;
    if (!st) t.id = 0;
    else t.generation = (uint32_t)st->_info.address_space_generation;
    return t;
}

static PLJ110NMV2SurfaceRoot *plj110nmv2_root_of(id resource) {
    if (![resource isKindOfClass:[PLJ110NMV2Texture class]]) return nil;
    PLJ110NMV2Texture *tex = (PLJ110NMV2Texture *)resource;
    while (tex->_parent && [(id)tex->_parent isKindOfClass:[PLJ110NMV2Texture class]]) tex = (PLJ110NMV2Texture *)tex->_parent;
    return tex->_root;
}

static uint32_t plj110nmv2_render_stages(MTLRenderStages s) {
    uint32_t m = 0;
    if (s & MTLRenderStageVertex) m |= PLJ110NM_STAGE_MASK_VERTEX;
    if (s & MTLRenderStageFragment) m |= PLJ110NM_STAGE_MASK_FRAGMENT;
    if (s & MTLRenderStageTile) m |= PLJ110NM_STAGE_MASK_TILE;
    return m ?: (PLJ110NM_STAGE_MASK_VERTEX | PLJ110NM_STAGE_MASK_FRAGMENT);
}

static uint32_t plj110nmv2_usage_access(MTLResourceUsage u) {
    uint32_t a = 0;
    if (u & (MTLResourceUsageRead | MTLResourceUsageSample)) a |= PLJ110NM_ACCESS_READ;
    if (u & MTLResourceUsageWrite) a |= PLJ110NM_ACCESS_WRITE;
    return a ?: PLJ110NM_ACCESS_READ;
}

static bool plj110nmv2_push_fence(PLJ110NMV2Recording *r, id device, uint32_t id_, uint64_t value, uint32_t op, uint32_t stages, bool signal) {
    PLJ110NMV2State *st = plj110nmv2_state(device);
    if (!st) return false;
    PLJ110NmFencePayload p;
    memset(&p, 0, sizeof p);
    p.dependency.token.backend_kind = PLJ110NM_BACKEND_KIND_KERNEL_V1;
    p.dependency.token.queue_id = id_;
    p.dependency.token.generation = st->_info.address_space_generation;
    p.dependency.token.value = value;
    p.dependency.op_kind = op;
    p.dependency.stage_mask = stages;
    return plj110nm_rec_push(&r->rec, signal ? PLJ110NM_OPCODE_SIGNAL_FENCE : PLJ110NM_OPCODE_WAIT_FENCE, &p, sizeof p) != NULL;
}

// ---------------------------------------------------------------------------------------------
// Command buffer hooks (called from PLJ110NativeMetalV2.mm).

extern "C" bool plj110nmv2_cb_event(PLJ110NMV2CommandBuffer *cb, uint32_t event, uint64_t value, bool signal) {
    PLJ110NMV2Recording *r = plj110nmv2_recording(cb);
    if (r->openEncoder) { plj110nmv2_cb_refuse(cb, @"encode event while an encoder is open"); return false; }
    return plj110nmv2_push_fence(r, cb->_device, event, value, signal ? PLJ110NM_FENCE_OP_KIND_EVENT_SIGNAL : PLJ110NM_FENCE_OP_KIND_EVENT_WAIT,
                             PLJ110NM_STAGE_MASK_ALL, signal);
}

extern "C" void plj110nmv2_cb_will_commit(PLJ110NMV2CommandBuffer *cb) {
    PLJ110NMV2Recording *r = cb->_recording;
    if (!r) return;
    // Upstream f00ab65: a commit racing another thread's still-open encoder waits (bounded)
    // for its endEncoding instead of refusing the whole buffer; the owner thread itself
    // committing with its encoder open is a client bug and refuses at once, as before.
    if (r->openEncoder && !(r->openEncoderOwnerValid && pthread_equal(r->openEncoderOwner, pthread_self()))) {
        const uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 250ull * 1000 * 1000;
        while (r->openEncoder && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline) usleep(100);
        if (!r->openEncoder) plj110nmv2_log("commit waited for cross-thread encoder endEncoding");
    }
    if (r->openEncoder) plj110nmv2_cb_refuse(cb, @"commit while an encoder is still open (missing endEncoding)");
    for (PLJ110NMV2SurfaceRoot *root in r->roots) [root prepareForGPU];
}

// Acquire PLJ110RenderScope entries for all host-imported BOs (IOSurface roots and no-copy buffers)
// referenced by this command buffer before submission; released at confirmed completion.
static void plj110nmv2_scope_acquire(PLJ110NMV2Recording *r) {
    if (!r || !plj110nmv2_cache_scope) return;
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    bool holdAll = false;
    for (PLJ110NMV2SurfaceRoot *root in r->roots) {
        if (root->_scopeBytes) ranges.emplace_back(root->_scopeBase, root->_scopeBytes);
        else holdAll = true;
    }
    // ICB execute nests its keep-alive objects as one NSArray entry (unioning them
    // per execute would cost more than the splice saves); flatten one level here.
    for (id obj in r->keep) {
        NSArray *nested = [obj isKindOfClass:[NSArray class]] ? obj : nil;
        for (id inner in nested ?: @[obj]) {
            if ([inner isKindOfClass:[PLJ110NMV2Resource class]]) {
                PLJ110NMV2Resource *res = (PLJ110NMV2Resource *)inner;
                if (res->_scopeBytes) ranges.emplace_back(res->_scopeBase, res->_scopeBytes);
                else if (res->_scopeImported) holdAll = true;
            }
        }
    }
    if (!ranges.empty()) {
        std::sort(ranges.begin(), ranges.end());
        ranges.erase(std::unique(ranges.begin(), ranges.end()), ranges.end());
        r->scopeRanges.reserve(ranges.size());
        for (const auto &v : ranges) {
            if (plj110nmv2_cache_scope(kPLJ110ScopeAcquire, v.first, v.second)) r->scopeRanges.push_back(v);
            else holdAll = true;
        }
    }
    if (holdAll) r->scopeHoldAll = plj110nmv2_cache_scope(kPLJ110ScopeHoldAll, 0, 0);
}

extern "C" int32_t plj110nmv2_cb_commit(PLJ110NMV2CommandBuffer *cb, PLJ110NmBatch *batch, PLJ110NmFenceToken *out_fence) {
    PLJ110NMV2Recording *r = cb->_recording;
    if (!r || r->rec.cmd_count == 0) return plj110nm_batch_commit(batch, out_fence);
    plj110nm_batch_destroy(batch);   // the sync-only batch is empty: events went into the recorder
    if (r->rec.error != PLJ110NM_OK) {
        plj110nmv2_log("recording failed r=%d cmds=%u payload=%u", r->rec.error, r->rec.cmd_count, r->rec.payload_bytes);
        return r->rec.error;
    }
    if (r->writtenRoots.count) {
        NSArray *written = r->writtenRoots.allObjects;
        MTLCommandBufferHandler writeback = ^(id<MTLCommandBuffer> b) {
            if (b.status != MTLCommandBufferStatusCompleted) return;   // a failed frame is never published
            for (PLJ110NMV2SurfaceRoot *root in written) [root didCompleteGPUWrite];
        };
        std::lock_guard<std::mutex> g(cb->_lock);
        plj110nmv2_add_handler(cb->_completed, writeback, true);   // before the client's handlers read the surface
    }
    PLJ110NMV2State *st = plj110nmv2_state(cb->_device);
    ++g_oe_recorded_commits;
    plj110nmv2_scope_acquire(r);
    int32_t rc = plj110nm_batch_commit_recorded(st->_dev, cb->_queue->_queue, &r->rec, NULL, 0, r->flags, out_fence);
    if (rc != PLJ110NM_OK) plj110nmv2_scope_release(r);
    return rc;
}

extern "C" void plj110nmv2_cb_dealloc(PLJ110NMV2CommandBuffer *cb) {
    PLJ110NMV2Recording *rec = cb->_recording;
    cb->_recording = NULL;
    if (!rec) return;
    plj110nmv2_scope_release(rec);
    if (rec->rec.payload_cap <= (256u << 10) && rec->rec.cmd_cap <= 4096u) {
        plj110nm_rec_reset(&rec->rec);
        rec->flags = 0;
        rec->openEncoder = nil;
        [rec->keep removeAllObjects];
        [rec->roots removeAllObjects];
        [rec->writtenRoots removeAllObjects];
        memset(rec->kept_fast, 0, sizeof rec->kept_fast);
        memset(rec->used_tokens, 0, sizeof rec->used_tokens);
        std::lock_guard<std::mutex> pg(g_rec_pool_lock);
        if (g_rec_pool.size() < 8) {
            g_rec_pool.push_back(rec);
            return;
        }
    }
    delete rec;
}

// Parallel render encoders (OX, PLJ110NMV2ParallelDeferred.mm): splices the body of a child command
// buffer's single render pass into the parent's open pass, and merges its keep-alive set, IOSurface
// roots and batch flags. false: the child is not exactly one balanced render pass (nothing spliced
// is committed: the caller refuses the command buffer).
extern "C" __attribute__((visibility("default"))) bool plj110nmv2_cb_adopt_child(PLJ110NMV2CommandBuffer *parent, PLJ110NMV2CommandBuffer *child) {
    if (!parent || !child || parent == child) return false;
    PLJ110NMV2Recording *src = child->_recording;
    if (!src) return false;
    if (src->openEncoder) return false;
    PLJ110NMV2Recording *dst = plj110nmv2_recording(parent);
    int n = plj110nmv2::splice_pass_body(&dst->rec, &src->rec, (uint16_t)PLJ110NM_OPCODE_BEGIN_RENDER_PASS, (uint16_t)PLJ110NM_OPCODE_END_RENDER_PASS,
        [](PLJ110NmRecorder *r, uint16_t op, const void *p, uint32_t bytes) { return plj110nm_rec_push(r, op, p, bytes); },
        [](PLJ110NmRecorder *r, PLJ110NmResourceToken t) { plj110nm_rec_use(r, t); },
        [](PLJ110NmRecorder *r, PLJ110NmPhysRange pr) { plj110nm_rec_range(r, pr); });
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

@implementation PLJ110NMV2Fence
@end

@implementation PLJ110NMV2DeviceMethods (OEFence)
- (id<MTLFence>)newFence {
    if (!plj110nmv2_state(self)) return nil;
    PLJ110NMV2Fence *f = [PLJ110NMV2Fence new];
    f->_device = (id<MTLDevice>)self;
    f->_fence = ++g_oe_fence_ids;
    return f;
}
@end

// ---------------------------------------------------------------------------------------------
// Encoder base.

@interface PLJ110NMV2Encoder : PLJ110NMV2Object {
@public
    PLJ110NMV2CommandBuffer *_cb;
    PLJ110NMV2Recording *_r;
    BOOL _ended;
    uint32_t _fenceStages;
    uint64_t _fragmentBase0, _fragmentOffset0;
    BOOL _fragmentInline0;
    uint64_t _bufLen[3][31];     // per stage (vertex, fragment, compute): bound buffer length for offset-only rebinds
    const void *_boundBuf[3][31];
    uint64_t _boundBufOff[3][31];
    uint32_t _boundBufValid[3];
    NSData *_boundBytes[3][31];  // retained setBytes: copies, re-bound after an ICB execute overwrites the slot
    const void *_boundTex[3][32];
    uint32_t _boundTexValid[3];
    const void *_boundSmp[3][16];
    uint32_t _boundSmpLodMin[3][16];
    uint32_t _boundSmpLodMax[3][16];
    uint16_t _boundSmpValid[3];
    // Stage-boundary counter samples taken at endEncoding (pass descriptor attachments):
    // up to 4 attachments x (end of vertex + end of fragment).
    id _counterEndBuffer[8];
    NSUInteger _counterEndIndex[8];
    uint16_t _counterEndFlags[8];
    int _counterEndCount;
}
@end

@implementation PLJ110NMV2Encoder
- (instancetype)initWithCommandBuffer:(PLJ110NMV2CommandBuffer *)cb {
    if (!(self = [super init])) return nil;
    _cb = cb;
    _device = cb->_device;
    _r = plj110nmv2_recording(cb);
    ++g_oe_encoders;
    return self;
}
- (void)refuse:(NSString *)why { plj110nmv2_cb_refuse(_cb, why); }
- (bool)push:(uint16_t)op payload:(const void *)p bytes:(uint32_t)n {
    if (_ended) { [self refuse:@"command recorded after endEncoding"]; return false; }
    return plj110nm_rec_push(&_r->rec, op, p, n) != NULL;
}
- (void)keep:(id)object {
    if (!object) return;
    const void *ptr = (__bridge const void *)object;
    size_t idx = (((uintptr_t)ptr) >> 4) & 63u;
    if (_r->kept_fast[idx] == ptr) return;
    _r->kept_fast[idx] = ptr;
    [_r->keep addObject:object];
}
// Names a resource in the batch (residency + lifetime) and tracks IOSurface roots.
- (PLJ110NmResourceToken)use:(id)resource access:(uint32_t)access {
    PLJ110NmResourceToken t = plj110nmv2_token(resource);
    if (!resource) return t;
    if (!t.id) {
        if ([resource isKindOfClass:[PLJ110NMV2Texture class]] && [(id<MTLTexture>)resource storageMode] == MTLStorageModeMemoryless)
            return t;   // memoryless: tile memory only, nothing to name
        if (![resource isKindOfClass:[PLJ110NMV2Resource class]] && ![resource isKindOfClass:[PLJ110NMV2Heap class]])
            [self refuse:[NSString stringWithFormat:@"foreign resource %s", class_getName([resource class])]];
        return t;
    }
    if ([resource isKindOfClass:[PLJ110NMV2Texture class]]) {
        PLJ110NMV2Texture *tex = (PLJ110NMV2Texture *)resource;
        while (tex->_parent && [(id)tex->_parent isKindOfClass:[PLJ110NMV2Texture class]]) tex = (PLJ110NMV2Texture *)tex->_parent;
        if (tex->_ycbcrConverted && (access & PLJ110NM_ACCESS_WRITE) &&
            ((_fenceStages == kPLJ110StageBlit) || (tex->_usage & MTLTextureUsageShaderWrite))) {
            static std::atomic<unsigned> convertedBindings{0};
            if (convertedBindings.fetch_add(1, std::memory_order_relaxed) < 8)
                plj110nmv2_log("YCBCR converted binding id=%u fmt=%lu usage=%lx stages=%x",
                           IOSurfaceGetID(tex->_iosurface), (unsigned long)tex->_format,
                           (unsigned long)tex->_usage, _fenceStages);
        }
        [tex plj110nmv2_refreshYcbcr];
    }
    const void *ptr = (__bridge const void *)resource;
    size_t kidx = (((uintptr_t)ptr) >> 4) & 63u;
    size_t tidx = (size_t)(t.id & 63u);
    bool already_used = (_r->used_tokens[tidx] == t.id && _r->kept_fast[kidx] == ptr);
    if (!already_used) {
        _r->used_tokens[tidx] = t.id;
        plj110nm_rec_use(&_r->rec, t);
        // Always held to completion, even for unretained-reference command buffers: tokens are resolved at commit,
        // not at encode as on Apple GPUs, and clients (544: MobileSlideShow, 282 batches) drop buffers between
        // encode and commit, which made the whole batch "unknown or released resource".
        _r->kept_fast[kidx] = ptr;
        [_r->keep addObject:resource];
        if (PLJ110NMV2SurfaceRoot *root = plj110nmv2_root_of(resource)) {
            [_r->roots addObject:root];
            if (access & PLJ110NM_ACCESS_WRITE) [_r->writtenRoots addObject:root];
        }
    } else if (access & PLJ110NM_ACCESS_WRITE) {
        if (PLJ110NMV2SurfaceRoot *root = plj110nmv2_root_of(resource)) {
            [_r->writtenRoots addObject:root];
        }
    }
    return t;
}
- (uint64_t)view:(id<MTLTexture>)texture access:(uint32_t)access {
    if (!texture) return 0;
    PLJ110NmResourceToken token = [self use:texture access:access];
    // The recorder's token list carries no write bit. Compute and blit have
    // no endPass store actions, so record shadow destinations here.
    if (token.id && token.kind == PLJ110NM_RESOURCE_KIND_IOSURFACE_SHADOW &&
        (access & PLJ110NM_ACCESS_WRITE) && (_fenceStages == PLJ110NM_STAGE_MASK_COMPUTE || _fenceStages == kPLJ110StageBlit)) {
        PLJ110NmUseResourcePayload use = {};
        use.resource = token;
        use.access = access;
        use.stages = _fenceStages;
        [self push:PLJ110NM_OPCODE_USE_RESOURCE payload:&use bytes:sizeof use];
    }
    uint64_t v = plj110nmv2_texture_view(texture, MTLPixelFormatInvalid, NULL, NULL);
    if (!v) [self refuse:[NSString stringWithFormat:@"no texture view for %s format %lu", class_getName([(id)texture class]), (unsigned long)texture.pixelFormat]];
    return v;
}
- (id<MTLDevice>)device { return _device; }
- (void)endEncoding {
    if (_ended) return;
    [self endPass];
    _ended = YES;
    if (_r->openEncoder == self) { _r->openEncoder = nil; _r->openEncoderOwnerValid = false; }
}
- (void)endPass {}
- (void)insertDebugSignpost:(NSString *)string {}   // no capture tooling on this device: nothing consumes markers
- (void)pushDebugGroup:(NSString *)string {}
- (void)popDebugGroup {}

// Bindings shared by render (vertex/fragment) and compute.
- (int)slot:(uint32_t)stage { return stage == kPLJ110StageVertex ? 0 : stage == kPLJ110StageFragment ? 1 : 2; }
- (void)bindBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {
    if (index >= 31) { [self refuse:@"buffer index >= 31"]; return; }
    int sl = [self slot:stage];
    const void *bptr = (__bridge const void *)buffer;
    uint32_t bit = 1u << index;
    if ((_boundBufValid[sl] & bit) && _boundBuf[sl][index] == bptr && _boundBufOff[sl][index] == offset) return;
    _boundBufValid[sl] |= bit;
    _boundBytes[sl][index] = nil;
    _boundBuf[sl][index] = bptr;
    _boundBufOff[sl][index] = offset;
    PLJ110NmBindPayload p;
    memset(&p, 0, sizeof p);
    p.stage = stage;
    p.kind = PLJ110NM_BIND_KIND_BUFFER;
    p.index = (uint32_t)index;
    p.resource = [self use:buffer access:PLJ110NM_ACCESS_READ | PLJ110NM_ACCESS_WRITE];
    p.offset = offset;
    uint64_t len = buffer ? buffer.length : 0;
    if (stage == kPLJ110StageFragment && index == 0) {
        _fragmentBase0 = [(id)buffer isKindOfClass:[PLJ110NMV2Resource class]] ? ((PLJ110NMV2Resource *)buffer)->_gpuVA : 0;
        _fragmentOffset0 = offset;
        _fragmentInline0 = NO;
    }
    _bufLen[sl][index] = len;
    p.length = len > offset ? len - offset : 0;
    p.lod_min = NAN;
    p.lod_max = NAN;
    [self push:PLJ110NM_OPCODE_SET_BINDINGS payload:&p bytes:sizeof p];
}
- (void)bindBufferOffset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {
    if (index >= 31) { [self refuse:@"buffer index >= 31"]; return; }
    int sl = [self slot:stage];
    uint32_t bit = 1u << index;
    if ((_boundBufValid[sl] & bit) && _boundBufOff[sl][index] == offset) return;
    _boundBufOff[sl][index] = offset;
    PLJ110NmBindPayload p;
    memset(&p, 0, sizeof p);
    p.stage = stage;
    p.kind = PLJ110NM_BIND_KIND_BUFFER_OFFSET;
    p.index = (uint32_t)index;
    p.offset = offset;
    if (stage == kPLJ110StageFragment && index == 0) _fragmentOffset0 = offset;
    uint64_t len = _bufLen[sl][index];
    if (offset > len) {
        // 528 (chronod): the planner refused a batch with "buffer offset past the buffer"; name the binding.
        plj110nmv2_log("setBufferOffset past the bound buffer: stage=%u index=%lu offset=%lu bound_len=%llu",
                   stage, (unsigned long)index, (unsigned long)offset, (unsigned long long)len);
    }
    p.length = len > offset ? len - offset : 0;
    p.lod_min = NAN;
    p.lod_max = NAN;
    [self push:PLJ110NM_OPCODE_SET_BINDINGS payload:&p bytes:sizeof p];
}
- (void)bindBytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(uint32_t)stage {
    if (index >= 31) { [self refuse:@"buffer index >= 31"]; return; }
    if (length > 4096 || (length && !bytes)) { [self refuse:@"setBytes: more than 4 KiB"]; return; }
    if (_ended) { [self refuse:@"command recorded after endEncoding"]; return; }
    int sl = [self slot:stage];
    _boundBufValid[sl] &= ~(1u << index);
    _boundBytes[sl][index] = length ? [NSData dataWithBytes:bytes length:length] : [NSData data];
    PLJ110NmBindPayload p;
    memset(&p, 0, sizeof p);
    p.stage = stage;
    p.kind = PLJ110NM_BIND_KIND_BYTES;
    p.index = (uint32_t)index;
    p.tail_bytes = (uint32_t)length;
    p.length = length;
    p.lod_min = NAN;
    p.lod_max = NAN;
    if (stage == kPLJ110StageFragment && index == 0) {
        _fragmentBase0 = _fragmentOffset0 = 0;
        _fragmentInline0 = YES;
    }
    _bufLen[sl][index] = length;
    plj110nm_rec_push_inline(&_r->rec, PLJ110NM_OPCODE_SET_BINDINGS, &p, sizeof p, bytes, (uint32_t)length);
}
- (void)bindTexture:(id<MTLTexture>)texture index:(NSUInteger)index stage:(uint32_t)stage access:(uint32_t)access {
    if (index >= 128) { [self refuse:@"texture index >= 128"]; return; }
    int sl = [self slot:stage];
    if (index < 32 && !(access & PLJ110NM_ACCESS_WRITE)) {
        const void *tptr = (__bridge const void *)texture;
        uint32_t bit = 1u << index;
        if ((_boundTexValid[sl] & bit) && _boundTex[sl][index] == tptr) return;
        _boundTexValid[sl] |= bit;
        _boundTex[sl][index] = tptr;
    } else if (index < 32) {
        _boundTexValid[sl] &= ~(1u << index);
    }
    PLJ110NmBindPayload p;
    memset(&p, 0, sizeof p);
    p.stage = stage;
    p.kind = PLJ110NM_BIND_KIND_TEXTURE;
    p.index = (uint32_t)index;
    p.handle = [self view:texture access:access];
    p.lod_min = NAN;
    p.lod_max = NAN;
    [self push:PLJ110NM_OPCODE_SET_BINDINGS payload:&p bytes:sizeof p];
}
- (void)bindSampler:(id<MTLSamplerState>)sampler index:(NSUInteger)index stage:(uint32_t)stage lodMin:(float)lodMin lodMax:(float)lodMax {
    if (index >= 16) { [self refuse:@"sampler index >= 16"]; return; }
    if (sampler && ![(id)sampler isKindOfClass:[PLJ110NMV2SamplerState class]]) { [self refuse:@"foreign sampler state"]; return; }
    int sl = [self slot:stage];
    const void *sptr = (__bridge const void *)sampler;
    uint32_t mnBits = 0, mxBits = 0;
    memcpy(&mnBits, &lodMin, 4);
    memcpy(&mxBits, &lodMax, 4);
    uint16_t bit = (uint16_t)(1u << index);
    if ((_boundSmpValid[sl] & bit) && _boundSmp[sl][index] == sptr &&
        _boundSmpLodMin[sl][index] == mnBits && _boundSmpLodMax[sl][index] == mxBits) return;
    _boundSmpValid[sl] |= bit;
    _boundSmp[sl][index] = sptr;
    _boundSmpLodMin[sl][index] = mnBits;
    _boundSmpLodMax[sl][index] = mxBits;
    PLJ110NmBindPayload p;
    memset(&p, 0, sizeof p);
    p.stage = stage;
    p.kind = PLJ110NM_BIND_KIND_SAMPLER;
    p.index = (uint32_t)index;
    p.handle = sampler ? ((PLJ110NMV2SamplerState *)sampler)->_handle : 0;
    p.lod_min = lodMin;
    p.lod_max = lodMax;
    [self keep:sampler];
    [self push:PLJ110NM_OPCODE_SET_BINDINGS payload:&p bytes:sizeof p];
}
- (void)barrierBefore:(uint32_t)before after:(uint32_t)after {
    PLJ110NmBarrierPayload p = {before, after};
    [self push:PLJ110NM_OPCODE_BARRIER payload:&p bytes:sizeof p];
}
// After an ICB execute spliced its own buffer bindings into the stream, re-bind the
// encoder's (Metal: execute does not change encoder state). Slots the encoder never
// bound are unbound again; setBytes: slots re-bind their retained copy. Textures and
// samplers need no restore: indirect commands cannot bind them.
- (void)restoreBuffersAfterICB:(const PLJ110NMV2ICBDisturbance *)d {
    const uint32_t masks[3] = {d->vertex_mask, d->fragment_mask, d->kernel_mask};
    const uint32_t stages[3] = {kPLJ110StageVertex, kPLJ110StageFragment, kPLJ110StageCompute};
    for (int sl = 0; sl < 3; ++sl) {
        if (!masks[sl]) continue;
        for (uint32_t i = 0; i < 31; ++i) {
            if (!(masks[sl] & (1u << i))) continue;
            if (_boundBytes[sl][i]) {
                NSData *bytes = _boundBytes[sl][i];
                [self bindBytes:bytes.bytes length:bytes.length index:i stage:stages[sl]];
            } else {
                const void *ptr = (_boundBufValid[sl] & (1u << i)) ? _boundBuf[sl][i] : NULL;
                uint64_t off = ptr ? _boundBufOff[sl][i] : 0;
                _boundBufValid[sl] &= ~(1u << i);
                [self bindBuffer:(__bridge id<MTLBuffer>)ptr offset:(NSUInteger)off index:i stage:stages[sl]];
            }
        }
    }
}
- (void)useResourceObject:(id)resource usage:(MTLResourceUsage)usage stages:(uint32_t)stages {
    PLJ110NmResourceToken t = [self use:resource access:plj110nmv2_usage_access(usage)];
    if (!t.id) return;
    PLJ110NmUseResourcePayload p;
    memset(&p, 0, sizeof p);
    p.resource = t;
    p.access = plj110nmv2_usage_access(usage);
    p.stages = stages;
    [self push:PLJ110NM_OPCODE_USE_RESOURCE payload:&p bytes:sizeof p];
}
- (void)fence:(id<MTLFence>)fence update:(bool)update stages:(uint32_t)stages {
    if (![(id)fence isKindOfClass:[PLJ110NMV2Fence class]]) { [self refuse:@"foreign or nil MTLFence"]; return; }
    if (_ended) { [self refuse:@"fence after endEncoding"]; return; }
    [self keep:fence];
    if (!plj110nmv2_push_fence(_r, _device, ((PLJ110NMV2Fence *)fence)->_fence, 0,
                           update ? PLJ110NM_FENCE_OP_KIND_FENCE_UPDATE : PLJ110NM_FENCE_OP_KIND_FENCE_WAIT, stages, update))
        [self refuse:@"fence record failed"];
}
- (void)updateFence:(id<MTLFence>)fence { [self fence:fence update:true stages:_fenceStages]; }
- (void)waitForFence:(id<MTLFence>)fence { [self fence:fence update:false stages:_fenceStages]; }
// Counter timestamp sample (PLJ110NMV2Counters.mm): WRITE_TIMESTAMP into the sample buffer's
// backing buffer. Flags: bit 0 barrier, bits 1..2 stream (0 auto, 1 fragment start,
// 2 fragment end) -- the planner's Lower::write_timestamp contract.
- (void)sampleCounter:(id<MTLCounterSampleBuffer>)b index:(NSUInteger)i flags:(uint16_t)flags {
    NSUInteger sampleCount = 0;
    id<MTLBuffer> backing = plj110nmv2_counter_backing(b, &sampleCount);
    if (!backing || i >= sampleCount) { [self refuse:@"invalid counter sample target"]; return; }
    if (_ended) { [self refuse:@"command recorded after endEncoding"]; return; }
    [self keep:b];
    PLJ110NmTimestampPayload p;
    memset(&p, 0, sizeof p);
    p.dst = [self use:backing access:PLJ110NM_ACCESS_WRITE];
    p.offset = i * sizeof(uint64_t);
    if (!p.dst.id) { [self refuse:@"counter sample buffer has no GPU backing"]; return; }
    if (![self push:PLJ110NM_OPCODE_WRITE_TIMESTAMP payload:&p bytes:sizeof p]) {
        [self refuse:@"counter sample record failed"];
        return;
    }
    _r->rec.cmds[_r->rec.cmd_count - 1].flags = flags;
}
- (void)recordCounterEnd:(id<MTLCounterSampleBuffer>)b index:(NSUInteger)i flags:(uint16_t)flags {
    if (!b || i == MTLCounterDontSample) return;
    if (_counterEndCount >= 8) { [self refuse:@"too many counter sample attachments"]; return; }
    _counterEndBuffer[_counterEndCount] = b;
    _counterEndIndex[_counterEndCount] = i;
    _counterEndFlags[_counterEndCount] = flags;
    ++_counterEndCount;
}
- (void)emitCounterEnds {
    for (int k = 0; k < _counterEndCount; ++k)
        [self sampleCounter:_counterEndBuffer[k] index:_counterEndIndex[k] flags:_counterEndFlags[k]];
    _counterEndCount = 0;
}
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)b atSampleIndex:(NSUInteger)i withBarrier:(BOOL)barrier {
    [self sampleCounter:b index:i flags:barrier ? 1 : 0];
}
@end

static bool plj110nmv2_begin_encoder(PLJ110NMV2CommandBuffer *cb, PLJ110NMV2Encoder *e) {
    PLJ110NMV2Recording *r = e->_r;
    if (cb->_status.load() >= MTLCommandBufferStatusCommitted) { plj110nmv2_cb_refuse(cb, @"encoder on a committed command buffer"); return false; }
    if (r->openEncoder) plj110nmv2_cb_refuse(cb, @"new encoder while another encoder is open");
    r->openEncoder = e;
    r->openEncoderOwner = pthread_self();
    r->openEncoderOwnerValid = true;
    r->rec.pass_id = ++g_oe_pass_ids;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Render encoder.

@interface PLJ110NMV2RenderEncoder : PLJ110NMV2Encoder <MTLRenderCommandEncoder> {
@public
    uint32_t _passOffset;        // BEGIN_RENDER_PASS payload offset in the recorder (store actions patched there)
    BOOL _passValid;
    BOOL _iconCoverageCandidate;
    int _iconDiag;               // r2065 ICONDIAG pass ordinal (0 = not logged)
    uint32_t _iconDraws;
    // Eight colour slots, then depth and stencil. Track both shadow copies and direct multi-plane seed updates.
    PLJ110NMV2Texture *_storeSurface[10];
    PLJ110NMV2Texture *_resolveSurface[10];
    PLJ110NMV2RenderPipelineState *_pipeline;
    PLJ110NMV2DepthStencilState *_dss;
    uint32_t _frontRef, _backRef;
    PLJ110NmRasterPayload _raster;
    BOOL _vpValid, _scValid, _rasterPushed, _dssPushed, _blendValid;
    BOOL _depthBiasValid, _sampleMaskValid;
    float _lastVP[6];
    uint32_t _lastSc[4];
    float _lastBlend[4];
    float _lastDepthBias[3];
    uint32_t _lastSampleMask;
    NSUInteger _tileWidth, _tileHeight;
    // Tile shading state: attachments captured for seed/writeback binding.
    id<MTLTexture> _colorTex[8];
    NSUInteger _colorLevel[8], _colorSlice[8];
    PLJ110NMV2RenderPipelineState *_tilePipeline;
    NSUInteger _passWidth, _passHeight, _passLayers, _passSamples;
    NSUInteger _imageblockSampleLength;
    // 529 black-screen diagnostics (first passes of each process): what the pass targets and draws.
    int _dbg;                    // -1: not sampled
    uint32_t _dbgDraws, _dbgPrim, _dbgVerts, _dbgLoad, _dbgStore, _dbgW, _dbgH;
    float _dbgVP[6];
    uint32_t _dbgSc[4];
    BOOL _dbgVPSet, _dbgScSet;
    double _dbgClear[4];
    NSString *_dbgVS, *_dbgFS;
    id<MTLTexture> _dbgTex;
}
@end

// ---------------------------------------------------------------------------------------------
// 529 black-screen diagnostics. No NMV2 round has ever shown a frame (not even the boot logo) while the
// GPU reports no fault. These lines name what each early render pass targets and draws, then read the
// colour attachment back on the CPU after completion (IOSurface through a read-only lock, which runs the
// kernel's plj110lc acquire), so one round shows whether draws write pixels at all.

static std::atomic<uint32_t> g_dbg_passes{0};

struct PLJ110NMV2DbgSample { uint32_t center, quarter, nonzero, opaque, hash, match; };

static PLJ110NMV2DbgSample plj110nmv2_dbg_sample(const uint8_t *base, size_t bpr, uint32_t w, uint32_t h, uint32_t expect, bool rgba16 = false) {
    PLJ110NMV2DbgSample s = {};
    const size_t stride = rgba16 ? 8 : 4;
    if (!base || !w || !h || bpr < (size_t)w * stride) return s;
    auto px = [&](uint32_t x, uint32_t y) {
        const uint8_t *p = base + (size_t)y * bpr + (size_t)x * stride;
        uint32_t v = 0;
        if (!rgba16) { memcpy(&v, p, 4); return v; }
        // Quantize only the diagnostic sample. Never write into the IOSurface.
        __fp16 channels[4];
        memcpy(channels, p, sizeof channels);
        for (unsigned c = 0; c < 4; ++c) {
            float f = channels[c];
            unsigned u = !(f > 0) ? 0 : f >= 1 ? 255 : (unsigned)(f * 255 + 0.5f);
            v |= u << (c * 8);
        }
        return v;
    };
    s.center = px(w / 2, h / 2);
    s.quarter = px(w / 4, h / 4);
    for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 16; ++x) {
            uint32_t v = px(x * (w - 1) / 15, y * (h - 1) / 15);
            if (v & 0x00ffffffu) s.nonzero++;
            if (v >> 24) s.opaque++;
            if (v == expect) s.match++;
            s.hash = (s.hash * 16777619u) ^ v;
        }
    return s;
}

// CPU view of a linear colour texture after the GPU wrote it; false: no CPU-readable linear view.
static bool plj110nmv2_dbg_read(id<MTLTexture> tex, uint32_t expect, PLJ110NMV2DbgSample *out, const char **how) {
    if (![(id)tex isKindOfClass:[PLJ110NMV2Texture class]]) { *how = "foreign"; return false; }
    PLJ110NMV2Texture *t = (PLJ110NMV2Texture *)tex;
    MTLPixelFormat f = t->_format;
    const bool rgba16 = f == MTLPixelFormatRGBA16Float && t->_iosurface;
    if (!rgba16 && f != MTLPixelFormatBGRA8Unorm && f != MTLPixelFormatBGRA8Unorm_sRGB && f != MTLPixelFormatRGBA8Unorm &&
        f != MTLPixelFormatRGBA8Unorm_sRGB && f != MTLPixelFormatBGR10A2Unorm && f != MTLPixelFormatRGB10A2Unorm) { *how = "format"; return false; }
    uint32_t w = (uint32_t)t->_width, h = (uint32_t)t->_height;
    if (t->_iosurface) {
        IOSurfaceRef surf = t->_iosurface;
        if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) != 0) { *how = "lock"; return false; }
        size_t planes = IOSurfaceGetPlaneCount(surf);
        const uint8_t *b = (const uint8_t *)(planes ? IOSurfaceGetBaseAddressOfPlane(surf, t->_plane) : IOSurfaceGetBaseAddress(surf));
        size_t bpr = planes ? IOSurfaceGetBytesPerRowOfPlane(surf, t->_plane) : IOSurfaceGetBytesPerRow(surf);
        const bool valid = b && w && h && bpr >= (size_t)w * (rgba16 ? 8 : 4) &&
            (!rgba16 || (!planes && IOSurfaceGetBytesPerElement(surf) == 8 &&
                         w <= IOSurfaceGetWidth(surf) && h <= IOSurfaceGetHeight(surf) &&
                         h <= IOSurfaceGetAllocSize(surf) / bpr));
        if (valid) *out = plj110nmv2_dbg_sample(b, bpr, w, h, expect, rgba16);
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
        *how = valid ? (rgba16 ? "iosurface-rgba16f" : "iosurface") : "bounds";
        return valid;
    }
    if (t->_buffer) {
        *out = plj110nmv2_dbg_sample((const uint8_t *)t->_buffer.contents + t->_bufferOffset, t->_bufferBytesPerRow, w, h, expect);
        *how = "buffer";
        return true;
    }
    *how = t->_layout == PLJ110NM_IMAGE_LAYOUT_LINEAR ? "linear-no-cpu" : "tiled";
    return false;
}

// r65 icon diagnostics: copy a private (no CPU view) colour target to a shared buffer in the same command buffer,
// right after its pass, and sample it on completion. Answers whether the icon chain's offscreen passes (RGBA16F /
// BGRA8, U-interleaved, 194x194) hold pixels before later passes sample them. Untouched bytes stay 0x5a.
static void plj110nmv2_dbg_gpu_readback(id<MTLCommandBuffer> cb, id<MTLTexture> tex, int idx) {
    if (strcmp(getprogname(), "iconservicesagent") || ![(id)tex isKindOfClass:[PLJ110NMV2Texture class]]) return;
    PLJ110NMV2Texture *t = (PLJ110NMV2Texture *)tex;
    if (t->_iosurface || t->_buffer || tex.storageMode != MTLStorageModePrivate) return;
    const MTLPixelFormat f = t->_format;
    const bool rgba16 = f == MTLPixelFormatRGBA16Float;
    if (!rgba16 && f != MTLPixelFormatBGRA8Unorm && f != MTLPixelFormatBGRA8Unorm_sRGB && f != MTLPixelFormatRGBA8Unorm &&
        f != MTLPixelFormatRGBA8Unorm_sRGB && f != MTLPixelFormatBGR10A2Unorm && f != MTLPixelFormatRGB10A2Unorm) {
        plj110nmv2_log("DBG pass#%d gpu-readback skipped fmt=%lu", idx, (unsigned long)f);
        return;
    }
    const NSUInteger w = tex.width, h = tex.height, bpp = rgba16 ? 8 : 4, bpr = (w * bpp + 255) & ~(NSUInteger)255;
    id<MTLBuffer> out = [cb.device newBufferWithLength:bpr * h options:MTLResourceStorageModeShared];
    if (!out) { plj110nmv2_log("DBG pass#%d gpu-readback: no buffer", idx); return; }
    memset(out.contents, 0x5a, bpr * h);
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    if (!bl) { plj110nmv2_log("DBG pass#%d gpu-readback: no blit encoder", idx); return; }
    [bl copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
               toBuffer:out destinationOffset:0 destinationBytesPerRow:bpr destinationBytesPerImage:bpr * h];
    [bl endEncoding];
    const unsigned layout = t->_layout;
    const unsigned long long va = t->_gpuVA;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
        const uint8_t *base = (const uint8_t *)out.contents;
        PLJ110NMV2DbgSample smp = plj110nmv2_dbg_sample(base, bpr, (uint32_t)w, (uint32_t)h, 0, rgba16);
        uint32_t c[4], q0[2];
        memcpy(c, base + (h / 2) * bpr + (w / 2) * bpp, sizeof c);
        memcpy(q0, base, sizeof q0);
        plj110nmv2_log("DBG pass#%d gpu-readback status=%ld err=%s fmt=%lu %lux%lu layout=%u va=%llx center=%08x quarter=%08x nonzero=%u/256 "
                   "opaque=%u hash=%08x raw-center=%08x %08x %08x %08x raw-origin=%08x %08x",
                   idx, (long)b.status, b.error ? b.error.localizedDescription.UTF8String : "-", (unsigned long)f, (unsigned long)w,
                   (unsigned long)h, layout, va, smp.center, smp.quarter, smp.nonzero, smp.opaque, smp.hash, c[0], c[1], c[2], c[3], q0[0], q0[1]);
    }];
}

// `plane` names the view a depth or stencil slot takes of a combined Depth32Float_Stencil8 texture: the Z32 plane
// (Depth32Float) for the depth slot, the S8 plane (Stencil8) for the stencil slot. Mali has no combined format, so the
// planner gets the two plane views (PLJ110NMV2Resources: newTextureViewWithPixelFormat; planner: zs_plane).
static PLJ110NMV2Texture *plj110nmv2_attachment_surface(id<MTLTexture> texture) {
    if (![(id)texture isKindOfClass:[PLJ110NMV2Texture class]]) return nil;
    PLJ110NMV2Texture *t = (PLJ110NMV2Texture *)texture;
    if (t->_info.kind == PLJ110NM_RESOURCE_KIND_IOSURFACE_SHADOW) return t;
    // Direct planes need no copy, but a store must still invalidate consumers' seed caches.
    return t->_root && t->_root->_import.plane_count > 1 ? t : nil;
}

static void plj110nmv2_attachment(PLJ110NMV2RenderEncoder *e, MTLRenderPassAttachmentDescriptor *a,
                              MTLPixelFormat plane, unsigned slot, PLJ110NmAttachment *out) {
    memset(out, 0, sizeof *out);
    if (!a.texture) return;
    id<MTLTexture> t = a.texture;
    if (plane != MTLPixelFormatInvalid && t.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
        t = [t newTextureViewWithPixelFormat:plane];
        if (!t) { [e refuse:@"combined Depth32Float_Stencil8 plane view could not be created"]; return; }
    }
    out->view = [e view:t access:PLJ110NM_ACCESS_READ];
    e->_storeSurface[slot] = plj110nmv2_attachment_surface(t);
    out->level = (uint32_t)a.level;
    out->slice = (uint32_t)a.slice;
    out->depth_plane = (uint32_t)a.depthPlane;
    if (a.resolveTexture) {
        out->resolve_view = [e view:a.resolveTexture access:PLJ110NM_ACCESS_READ];
        e->_resolveSurface[slot] = plj110nmv2_attachment_surface(a.resolveTexture);
        out->resolve_level = (uint32_t)a.resolveLevel;
        out->resolve_slice = (uint32_t)a.resolveSlice;
        out->resolve_depth_plane = (uint32_t)a.resolveDepthPlane;
    }
    out->load_action = (uint32_t)a.loadAction;
    out->store_action = (uint32_t)a.storeAction;
}

extern "C" id plj110nmv2_cb_render_encoder(PLJ110NMV2CommandBuffer *cb, MTLRenderPassDescriptor *d) {
    PLJ110NMV2RenderEncoder *e = [[PLJ110NMV2RenderEncoder alloc] initWithCommandBuffer:cb];
    if (!e) return nil;
    e->_dbg = -1;
    e->_fenceStages = PLJ110NM_STAGE_MASK_VERTEX | PLJ110NM_STAGE_MASK_FRAGMENT;
    e->_raster.cull_mode = MTLCullModeNone;
    e->_raster.front_winding = MTLWindingClockwise;
    e->_raster.fill_mode = MTLTriangleFillModeFill;
    e->_raster.depth_clip_mode = MTLDepthClipModeClip;
    if (!plj110nmv2_begin_encoder(cb, e)) { e->_ended = YES; return e; }
    if (!d) { [e refuse:@"render pass descriptor is nil"]; return e; }
    PLJ110NmRenderPassPayload p;
    memset(&p, 0, sizeof p);
    id<MTLTexture> sizing = nil;
    NSUInteger sizingLevel = 0;
    for (uint32_t i = 0; i < 8; ++i) {
        MTLRenderPassColorAttachmentDescriptor *a = d.colorAttachments[i];
        if (!a.texture) continue;
        plj110nmv2_attachment(e, a, MTLPixelFormatInvalid, i, &p.color[i]);
        e->_colorTex[i] = a.texture;
        e->_colorLevel[i] = a.level;
        e->_colorSlice[i] = a.slice;
        MTLClearColor c = a.clearColor;
        p.color[i].clear[0] = c.red; p.color[i].clear[1] = c.green; p.color[i].clear[2] = c.blue; p.color[i].clear[3] = c.alpha;
        p.color_count = i + 1;
        if (!sizing) { sizing = a.texture; sizingLevel = a.level; }
    }
    MTLRenderPassDepthAttachmentDescriptor *da = d.depthAttachment;
    if (da.texture) {
        plj110nmv2_attachment(e, da, MTLPixelFormatDepth32Float, 8, &p.depth);
        p.depth.clear[0] = da.clearDepth;
        if (da.depthResolveFilter != MTLMultisampleDepthResolveFilterSample0 && da.resolveTexture)
            [e refuse:@"depth resolve filter min/max is not supported"];
        if (!sizing) { sizing = da.texture; sizingLevel = da.level; }
    }
    MTLRenderPassStencilAttachmentDescriptor *sa = d.stencilAttachment;
    if (sa.texture) {
        plj110nmv2_attachment(e, sa, MTLPixelFormatStencil8, 9, &p.stencil);
        p.stencil.clear[0] = (double)sa.clearStencil;
        if (!sizing) { sizing = sa.texture; sizingLevel = sa.level; }
    }
    p.width = (uint32_t)d.renderTargetWidth;
    p.height = (uint32_t)d.renderTargetHeight;
    if ((!p.width || !p.height) && sizing) {
        p.width = (uint32_t)MAX(sizing.width >> sizingLevel, (NSUInteger)1);
        p.height = (uint32_t)MAX(sizing.height >> sizingLevel, (NSUInteger)1);
        p.flags |= PLJ110NM_RENDER_PASS_FLAGS_DEFAULT_RASTER_SIZE;
    }
    p.layers = (uint32_t)d.renderTargetArrayLength;
    p.sample_count = (uint32_t)(sizing ? sizing.sampleCount : d.defaultRasterSampleCount);
    if (!p.sample_count) p.sample_count = 1;
    if (d.visibilityResultBuffer) p.visibility_buffer = [e use:d.visibilityResultBuffer access:PLJ110NM_ACCESS_WRITE];
    p.tile_width = (uint32_t)d.tileWidth;
    p.tile_height = (uint32_t)d.tileHeight;
    e->_tileWidth = d.tileWidth;
    e->_tileHeight = d.tileHeight;
    e->_passWidth = p.width;
    e->_passHeight = p.height;
    e->_passLayers = p.layers ? p.layers : 1;
    e->_passSamples = p.sample_count;
    e->_imageblockSampleLength = d.imageblockSampleLength;
    if (d.imageblockSampleLength > 32768) [e refuse:@"imageblock sample length exceeds tile memory"];
    if (d.rasterizationRateMap) [e refuse:@"rasterization rate maps are not supported"];
    // Stage-boundary counter samples: start of vertex is taken on the compute stream before
    // the pass begins (the sync counters order the pass after it); the rest are recorded
    // after BEGIN_RENDER_PASS below.
    for (NSUInteger i = 0; i < 4; ++i) {
        MTLRenderPassSampleBufferAttachmentDescriptor *att = d.sampleBufferAttachments[i];
        if (att.sampleBuffer && att.startOfVertexSampleIndex != MTLCounterDontSample)
            [e sampleCounter:att.sampleBuffer index:att.startOfVertexSampleIndex flags:1];
    }
    if (!p.width || !p.height) [e refuse:@"render pass without attachments needs renderTargetWidth/Height"];
    void *copied = plj110nm_rec_push(&e->_r->rec, PLJ110NM_OPCODE_BEGIN_RENDER_PASS, &p, sizeof p);
    if (copied) {
        e->_passOffset = (uint32_t)((uint8_t *)copied - e->_r->rec.payload);
        e->_passValid = YES;
    }
    for (NSUInteger i = 0; i < 4; ++i) {
        MTLRenderPassSampleBufferAttachmentDescriptor *att = d.sampleBufferAttachments[i];
        if (!att.sampleBuffer) continue;
        if (att.startOfFragmentSampleIndex != MTLCounterDontSample)
            [e sampleCounter:att.sampleBuffer index:att.startOfFragmentSampleIndex flags:1 | (1 << 1)];
        [e recordCounterEnd:att.sampleBuffer index:att.endOfVertexSampleIndex flags:1];
        [e recordCounterEnd:att.sampleBuffer index:att.endOfFragmentSampleIndex flags:1 | (2 << 1)];
    }
    e->_r->flags |= PLJ110NM_BATCH_FLAGS_NEEDS_TILER | PLJ110NM_BATCH_FLAGS_NEEDS_FRAGMENT;
    // r48/r49: this icon pass leaves fragment scoreboard 3 pending until
    // timeout. Match the target and shader sequence independently of logging.
    if (p.width == 56 && p.height == 56 && !strcmp(getprogname(), "iconservicesagent")) {
        MTLRenderPassColorAttachmentDescriptor *a = d.colorAttachments[0];
        e->_iconCoverageCandidate = a.texture.pixelFormat == MTLPixelFormatRGBA16Float &&
            a.texture.iosurface && a.loadAction == MTLLoadActionClear;
        // r2065: read-only description of the stalled icon pass (first few per process).
        static std::atomic<uint32_t> s_iconDiag{0};
        if (e->_iconCoverageCandidate && plj110nmv2_diagnostics()) {
            uint32_t pass = s_iconDiag.fetch_add(1, std::memory_order_relaxed);
            if (pass < 3) e->_iconDiag = (int)pass + 1;
        }
        if (e->_iconDiag) {
            for (NSUInteger i = 0; i < 8; ++i) {
                MTLRenderPassColorAttachmentDescriptor *c = d.colorAttachments[i];
                id<MTLTexture> t = c.texture;
                if (!t) continue;
                plj110nmv2_log("ICONDIAG pass=%d color%lu fmt=%lu storage=%lu %lux%lu samples=%lu usage=%lx type=%lu iosurf=%d load=%lu store=%lu clear=%.2f,%.2f,%.2f,%.2f resolve=%d level=%lu slice=%lu",
                           e->_iconDiag, (unsigned long)i, (unsigned long)t.pixelFormat, (unsigned long)t.storageMode,
                           (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.sampleCount, (unsigned long)t.usage,
                           (unsigned long)t.textureType, t.iosurface ? 1 : 0, (unsigned long)c.loadAction, (unsigned long)c.storeAction,
                           c.clearColor.red, c.clearColor.green, c.clearColor.blue, c.clearColor.alpha, c.resolveTexture ? 1 : 0,
                           (unsigned long)c.level, (unsigned long)c.slice);
            }
            MTLRenderPassDepthAttachmentDescriptor *z = d.depthAttachment;
            MTLRenderPassStencilAttachmentDescriptor *st = d.stencilAttachment;
            plj110nmv2_log("ICONDIAG pass=%d depth fmt=%lu storage=%lu samples=%lu load=%lu store=%lu clear=%.3f stencil fmt=%lu storage=%lu load=%lu store=%lu clear=%u same=%d raster=%lux%lu samples=%lu",
                       e->_iconDiag, z.texture ? (unsigned long)z.texture.pixelFormat : 0ul, z.texture ? (unsigned long)z.texture.storageMode : 0ul,
                       z.texture ? (unsigned long)z.texture.sampleCount : 0ul, (unsigned long)z.loadAction, (unsigned long)z.storeAction, z.clearDepth,
                       st.texture ? (unsigned long)st.texture.pixelFormat : 0ul, st.texture ? (unsigned long)st.texture.storageMode : 0ul,
                       (unsigned long)st.loadAction, (unsigned long)st.storeAction, (unsigned)st.clearStencil,
                       z.texture && z.texture == st.texture ? 1 : 0, (unsigned long)d.renderTargetWidth, (unsigned long)d.renderTargetHeight,
                       (unsigned long)d.defaultRasterSampleCount);
        }
    }
    // Keep the 56x56 timeout guard above independent of instrumentation.
    if (!plj110nmv2_diagnostics()) return e;
    uint32_t n = g_dbg_passes.fetch_add(1, std::memory_order_relaxed);
    if (n < 40 || n == 64 || n == 128 || n == 256 || n == 512) {
        e->_dbg = (int)n;
        MTLRenderPassColorAttachmentDescriptor *a0 = d.colorAttachments[0];
        e->_dbgTex = a0.texture;
        e->_dbgLoad = (uint32_t)a0.loadAction;
        e->_dbgClear[0] = a0.clearColor.red; e->_dbgClear[1] = a0.clearColor.green;
        e->_dbgClear[2] = a0.clearColor.blue; e->_dbgClear[3] = a0.clearColor.alpha;
        e->_dbgW = p.width; e->_dbgH = p.height;
    }
    return e;
}

@implementation PLJ110NMV2RenderEncoder
- (void)endEncoding {
    if (_ended) return;
    const int idx = _dbg;
    id<MTLTexture> tex = _dbgTex;
    [super endEncoding];
    if (idx >= 0 && tex) plj110nmv2_dbg_gpu_readback((id<MTLCommandBuffer>)_cb, tex, idx);
}
- (void)endPass {
    if (const PLJ110NmRenderPassPayload *p = [self pass]) {
        // The encoder can override store actions after BEGIN_RENDER_PASS. Snapshot the
        // final actions before appending commands, which can reallocate the payload arena.
        uint32_t actions[10];
        for (unsigned i = 0; i < 8; ++i) actions[i] = p->color[i].store_action;
        actions[8] = p->depth.store_action;
        actions[9] = p->stencil.store_action;
        _dbgStore = actions[0];
        if (_iconCoverageCandidate && _iconDraws == 10 && actions[0] == MTLStoreActionStore) {
            [self refuse:@"unsupported 56x56 RGBA16F icon coverage pass (fragment timeout)"];
        }
        // The recorder's resource table tracks lifetime. USE_RESOURCE is what tells the
        // shadow tracker the GPU writes also need a copy back to the IOSurface.
        for (unsigned i = 0; i < 10; ++i) {
            uint32_t action = actions[i];
            if (_storeSurface[i] && (action == MTLStoreActionStore || action == MTLStoreActionStoreAndMultisampleResolve))
                [self useResourceObject:_storeSurface[i] usage:MTLResourceUsageWrite stages:PLJ110NM_STAGE_MASK_FRAGMENT];
            if (_resolveSurface[i] && (action == MTLStoreActionMultisampleResolve || action == MTLStoreActionStoreAndMultisampleResolve))
                [self useResourceObject:_resolveSurface[i] usage:MTLResourceUsageWrite stages:PLJ110NM_STAGE_MASK_FRAGMENT];
        }
    }
    [self emitCounterEnds];
    [self push:PLJ110NM_OPCODE_END_RENDER_PASS payload:NULL bytes:0];
    if (_dbg < 0) return;
    id<MTLTexture> tex = _dbgTex;
    PLJ110NMV2Texture *t = [(id)tex isKindOfClass:[PLJ110NMV2Texture class]] ? (PLJ110NMV2Texture *)tex : nil;
    plj110nmv2_log("DBG pass#%d cb=%p tex=%lux%lu fmt=%lu surf=%u shadow=%u layout=%u va=%llx pass=%ux%u load=%u store=%u clear=%.2f,%.2f,%.2f,%.2f "
               "draws=%u prim=%u verts=%u vs=%s fs=%s vp=%s%.0f,%.0f,%.0f,%.0f,%.2f,%.2f sc=%s%u,%u,%u,%u",
               _dbg, (__bridge void *)_cb, tex ? (unsigned long)tex.width : 0ul, tex ? (unsigned long)tex.height : 0ul,
               tex ? (unsigned long)tex.pixelFormat : 0ul, t && t->_iosurface ? IOSurfaceGetID(t->_iosurface) : 0u,
               t && t->_info.kind == PLJ110NM_RESOURCE_KIND_IOSURFACE_SHADOW ? 1u : 0u,
               t ? t->_layout : 0u, t ? (unsigned long long)t->_gpuVA : 0ull, _dbgW, _dbgH, _dbgLoad, _dbgStore,
               _dbgClear[0], _dbgClear[1], _dbgClear[2], _dbgClear[3], _dbgDraws, _dbgPrim, _dbgVerts,
               _dbgVS ? _dbgVS.UTF8String : "-", _dbgFS ? _dbgFS.UTF8String : "-",
               _dbgVPSet ? "" : "unset:", _dbgVP[0], _dbgVP[1], _dbgVP[2], _dbgVP[3], _dbgVP[4], _dbgVP[5],
               _dbgScSet ? "" : "unset:", _dbgSc[0], _dbgSc[1], _dbgSc[2], _dbgSc[3]);
    if (!tex) return;
    int idx = _dbg;
    [_cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
        PLJ110NMV2DbgSample smp = {};
        const char *how = "?";
        bool ok = plj110nmv2_dbg_read(tex, 0, &smp, &how);
        plj110nmv2_log("DBG pass#%d readback status=%ld err=%s via=%s ok=%d center=%08x quarter=%08x nonzero=%u/256 opaque=%u hash=%08x",
                   idx, (long)b.status, b.error ? b.error.localizedDescription.UTF8String : "-", how, ok ? 1 : 0,
                   smp.center, smp.quarter, smp.nonzero, smp.opaque, smp.hash);
    }];
}
- (void)recordDraw:(uint32_t)prim count:(uint32_t)count {
    if (_iconDiag && _iconDraws < 10 && _pipeline) {
        PLJ110NMV2Shader *fs = _pipeline->_fs;
        const PLJ110NmReflection *r = fs ? &fs->_result.reflection : NULL;
        uint32_t written = 0;
        if (r) for (unsigned i = 0; i < 8; ++i) if (r->color[i].written) written |= 1u << i;
        const uint8_t *h = r ? r->binary_sha256 : NULL;
        plj110nmv2_log("ICONDIAG pass=%d draw=%u prim=%u count=%u fs=%s bin=%u sha=%02x%02x%02x%02x%02x%02x%02x%02x flags=%x fetch=%x outputs_read=%x written=%x "
                   "pso_color=%u,%u,%u,%u depth=%u stencil=%u samples=%u dss=%llx",
                   _iconDiag, _iconDraws + 1, prim, count, fs ? fs->_name.UTF8String : "-", r ? r->binary_size : 0,
                   h ? h[0] : 0, h ? h[1] : 0, h ? h[2] : 0, h ? h[3] : 0, h ? h[4] : 0, h ? h[5] : 0, h ? h[6] : 0, h ? h[7] : 0,
                   r ? r->flags : 0, r ? r->fb_fetch_mask : 0, r ? r->outputs_read : 0, written,
                   _pipeline->_colorFormats[0], _pipeline->_colorFormats[1], _pipeline->_colorFormats[2], _pipeline->_colorFormats[3],
                   _pipeline->_depthFormat, _pipeline->_stencilFormat, _pipeline->_sampleCount,
                   (unsigned long long)(_dss ? _dss->_handle : 0));
    }
    if (_iconCoverageCandidate && ++_iconDraws <= 4) {
        static NSString *const names[] = {@"path_exterior_fragment", @"accumulator_coverage_fragment_depth",
                                          @"primitive_color_fragment", @"path_exterior_fragment"};
        PLJ110NMV2Shader *fs = _pipeline ? _pipeline->_fs : nil;
        _iconCoverageCandidate = fs && [fs->_name isEqualToString:names[_iconDraws - 1]] &&
            fs->_result.reflection.fb_fetch_mask == ((_iconDraws == 2 || _iconDraws == 3) ? 2u : 0u) &&
            (_iconDraws != 1 || (prim == MTLPrimitiveTypeTriangleStrip && count == 64));
    }
    if (_dbg < 0) return;
    if (_dbgDraws < 8 && _dbgTex.pixelFormat == MTLPixelFormatRGBA16Float &&
        _dbgLoad == MTLLoadActionLoad && !strcmp(getprogname(), "iconservicesagent")) {
        PLJ110NMV2Shader *fs = _pipeline ? _pipeline->_fs : nil;
        plj110nmv2_log("ICONDIAG pass=%d draw=%u fs=%s fragment0 inline=%u base=%llx offset=%llu total=%llu",
                   _dbg, _dbgDraws + 1, fs ? fs->_name.UTF8String : "-", (unsigned)_fragmentInline0,
                   (unsigned long long)_fragmentBase0, (unsigned long long)_fragmentOffset0,
                   (unsigned long long)_bufLen[1][0]);
    }
    if (!_dbgDraws) {
        _dbgPrim = prim;
        _dbgVerts = count;
        _dbgVS = _pipeline && _pipeline->_vs ? _pipeline->_vs->_name : nil;
        _dbgFS = _pipeline && _pipeline->_fs ? _pipeline->_fs->_name : nil;
    }
    _dbgDraws++;
    if (_dbgDraws <= 4 && _dbgTex.iosurface && _pipeline && _pipeline->_fs) {
        PLJ110NMV2Shader *fs = _pipeline->_fs;
        const auto &r = fs->_result.reflection;
        plj110nmv2_log("DBG pass#%d draw=%u fs=%s fetch=%x tex=%u smp=%u inline=%u vary=%u flags=%x",
                   _dbg, _dbgDraws, fs->_name.UTF8String ?: "-", r.fb_fetch_mask, r.texture_count,
                   r.sampler_count, r.inline_sampler_count, r.varying_count, r.flags);
    }
}
- (PLJ110NmRenderPassPayload *)pass {
    if (!_passValid || _ended) return NULL;
    return (PLJ110NmRenderPassPayload *)(_r->rec.payload + _passOffset);   // re-derived: the arena may have moved
}
- (void)pushRaster { [self push:PLJ110NM_OPCODE_SET_RASTER payload:&_raster bytes:sizeof _raster]; }
- (void)pushDepthStencil {
    PLJ110NmDepthStencilPayload p;
    memset(&p, 0, sizeof p);
    p.state = _dss ? _dss->_handle : 0;
    p.front_ref = _frontRef;
    p.back_ref = _backRef;
    [self push:PLJ110NM_OPCODE_SET_DEPTH_STENCIL_STATE payload:&p bytes:sizeof p];
}
- (bool)ready {
    if (!_pipeline || _pipeline->_isTile) { [self refuse:@"draw without a render pipeline state"]; return false; }
    return true;
}

// Pipeline and fixed-function state.
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {
    if (![(id)state isKindOfClass:[PLJ110NMV2RenderPipelineState class]]) { [self refuse:@"foreign or nil render pipeline state"]; return; }
    PLJ110NMV2RenderPipelineState *ps = (PLJ110NMV2RenderPipelineState *)state;
    [self keep:state];
    if (ps->_isTile) {
        // Tile PSO: no BIND_RENDER_PIPELINE; dispatchThreadsPerTile compiles a
        // seed/writeback variant and records DISPATCH_TILE.
        _tilePipeline = ps;
        for (int i = 0; i < 8; ++i) {
            if (ps->_colorFormats[i] && _colorTex[i] &&
                ps->_colorFormats[i] != (uint32_t)_colorTex[i].pixelFormat)
                [self refuse:[NSString stringWithFormat:@"tile pipeline colour %d format %u != attachment format %lu",
                              i, ps->_colorFormats[i], (unsigned long)_colorTex[i].pixelFormat]];
        }
        if (ps->_sampleCount && _passSamples && ps->_sampleCount != _passSamples)
            [self refuse:[NSString stringWithFormat:@"tile pipeline rasterSampleCount %u != pass sample count %lu",
                          ps->_sampleCount, (unsigned long)_passSamples]];
        return;
    }
    if (_pipeline == ps) return;
    _pipeline = ps;
    PLJ110NmBindPipelinePayload p = {_pipeline->_pipeline};
    [self push:PLJ110NM_OPCODE_BIND_RENDER_PIPELINE payload:&p bytes:sizeof p];
}
- (void)setViewport:(MTLViewport)v { [self setViewports:&v count:1]; }
- (void)setViewports:(const MTLViewport *)v count:(NSUInteger)count {
    // Only viewport 0 is addressable: shaders writing [[viewport_array_index]] are refused by the compiler.
    if (!count || !v) return;
    PLJ110NmViewportScissorPayload p;
    memset(&p, 0, sizeof p);
    p.viewport[0] = (float)v[0].originX; p.viewport[1] = (float)v[0].originY;
    p.viewport[2] = (float)v[0].width; p.viewport[3] = (float)v[0].height;
    p.viewport[4] = (float)v[0].znear; p.viewport[5] = (float)v[0].zfar;
    p.flags = 1;
    if (_vpValid && memcmp(_lastVP, p.viewport, sizeof _lastVP) == 0) return;
    memcpy(_lastVP, p.viewport, sizeof _lastVP);
    _vpValid = YES;
    if (_dbg >= 0 && !_dbgVPSet) { memcpy(_dbgVP, p.viewport, sizeof _dbgVP); _dbgVPSet = YES; }
    [self push:PLJ110NM_OPCODE_SET_VIEWPORT_SCISSOR payload:&p bytes:sizeof p];
}
- (void)setScissorRect:(MTLScissorRect)r { [self setScissorRects:&r count:1]; }
- (void)setScissorRects:(const MTLScissorRect *)r count:(NSUInteger)count {
    if (!count || !r) return;
    PLJ110NmViewportScissorPayload p;
    memset(&p, 0, sizeof p);
    p.scissor[0] = (uint32_t)r[0].x; p.scissor[1] = (uint32_t)r[0].y;
    p.scissor[2] = (uint32_t)r[0].width; p.scissor[3] = (uint32_t)r[0].height;
    p.flags = 2;
    if (_scValid && memcmp(_lastSc, p.scissor, sizeof _lastSc) == 0) return;
    memcpy(_lastSc, p.scissor, sizeof _lastSc);
    _scValid = YES;
    if (_dbg >= 0 && !_dbgScSet) { memcpy(_dbgSc, p.scissor, sizeof _dbgSc); _dbgScSet = YES; }
    [self push:PLJ110NM_OPCODE_SET_VIEWPORT_SCISSOR payload:&p bytes:sizeof p];
}
- (void)setFrontFacingWinding:(MTLWinding)w {
    if (_rasterPushed && _raster.front_winding == (uint32_t)w) return;
    _raster.front_winding = (uint32_t)w; _rasterPushed = YES; [self pushRaster];
}
- (void)setCullMode:(MTLCullMode)m {
    if (_rasterPushed && _raster.cull_mode == (uint32_t)m) return;
    _raster.cull_mode = (uint32_t)m; _rasterPushed = YES; [self pushRaster];
}
- (void)setTriangleFillMode:(MTLTriangleFillMode)m {
    if (_rasterPushed && _raster.fill_mode == (uint32_t)m) return;
    _raster.fill_mode = (uint32_t)m; _rasterPushed = YES; [self pushRaster];
}
- (void)setDepthClipMode:(MTLDepthClipMode)m {
    if (_rasterPushed && _raster.depth_clip_mode == (uint32_t)m) return;
    _raster.depth_clip_mode = (uint32_t)m; _rasterPushed = YES; [self pushRaster];
}
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp {
    float cur[3] = {bias, slope, clamp};
    if (_depthBiasValid && memcmp(_lastDepthBias, cur, sizeof cur) == 0) return;
    memcpy(_lastDepthBias, cur, sizeof cur);
    _depthBiasValid = YES;
    PLJ110NmDepthBiasPayload p = {bias, slope, clamp, 0};
    [self push:PLJ110NM_OPCODE_SET_DEPTH_BIAS payload:&p bytes:sizeof p];
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {
    if (state && ![(id)state isKindOfClass:[PLJ110NMV2DepthStencilState class]]) { [self refuse:@"foreign depth-stencil state"]; return; }
    if (_dssPushed && _dss == (PLJ110NMV2DepthStencilState *)state) return;
    _dss = (PLJ110NMV2DepthStencilState *)state;
    _dssPushed = YES;
    [self keep:state];
    [self pushDepthStencil];
}
- (void)setStencilReferenceValue:(uint32_t)v {
    if (_dssPushed && _frontRef == v && _backRef == v) return;
    _frontRef = _backRef = v; _dssPushed = YES; [self pushDepthStencil];
}
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {
    if (_dssPushed && _frontRef == f && _backRef == b) return;
    _frontRef = f; _backRef = b; _dssPushed = YES; [self pushDepthStencil];
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    PLJ110NmBlendColorPayload p = {{r, g, b, a}};
    if (_blendValid && memcmp(_lastBlend, p.rgba, sizeof _lastBlend) == 0) return;
    memcpy(_lastBlend, p.rgba, sizeof _lastBlend);
    _blendValid = YES;
    [self push:PLJ110NM_OPCODE_SET_BLEND_COLOR payload:&p bytes:sizeof p];
}
// sampleMask: the DCD sample mask of the draws that follow (the planner keeps 16 bits; 0xffff is all samples).
- (void)setSampleMask:(NSUInteger)mask {
    uint32_t m = (uint32_t)mask;
    if (_sampleMaskValid && _lastSampleMask == m) return;
    _lastSampleMask = m;
    _sampleMaskValid = YES;
    PLJ110NmSampleMaskPayload p = {m};
    [self push:PLJ110NM_OPCODE_SET_SAMPLE_MASK payload:&p bytes:sizeof p];
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    PLJ110NmVisibilityPayload p;
    memset(&p, 0, sizeof p);
    p.mode = (uint32_t)mode;
    p.offset = offset;
    [self push:PLJ110NM_OPCODE_SET_VISIBILITY_RESULT payload:&p bytes:sizeof p];
}
- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)i {
    if (PLJ110NmRenderPassPayload *p = [self pass]) { if (i < 8) p->color[i].store_action = (uint32_t)a; }
}
- (void)setDepthStoreAction:(MTLStoreAction)a { if (PLJ110NmRenderPassPayload *p = [self pass]) p->depth.store_action = (uint32_t)a; }
- (void)setStencilStoreAction:(MTLStoreAction)a { if (PLJ110NmRenderPassPayload *p = [self pass]) p->stencil.store_action = (uint32_t)a; }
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
- (void)setVertexBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { [self bindBytes:b length:l index:i stage:kPLJ110StageVertex]; }
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:kPLJ110StageVertex]; }
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBufferOffset:o index:i stage:kPLJ110StageVertex]; }
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindBuffer:b[k] offset:o ? o[k] : 0 index:r.location + k stage:kPLJ110StageVertex];
}
- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self bindTexture:t index:i stage:kPLJ110StageVertex access:PLJ110NM_ACCESS_READ]; }
- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained *)t withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindTexture:t[k] index:r.location + k stage:kPLJ110StageVertex access:PLJ110NM_ACCESS_READ];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self bindSampler:s index:i stage:kPLJ110StageVertex lodMin:NAN lodMax:NAN]; }
- (void)setVertexSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)mn lodMaxClamp:(float)mx atIndex:(NSUInteger)i {
    [self bindSampler:s index:i stage:kPLJ110StageVertex lodMin:mn lodMax:mx];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kPLJ110StageVertex lodMin:NAN lodMax:NAN];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s lodMinClamps:(const float *)mn lodMaxClamps:(const float *)mx withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kPLJ110StageVertex lodMin:mn[k] lodMax:mx[k]];
}
- (void)setFragmentBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { [self bindBytes:b length:l index:i stage:kPLJ110StageFragment]; }
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:kPLJ110StageFragment]; }
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBufferOffset:o index:i stage:kPLJ110StageFragment]; }
- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindBuffer:b[k] offset:o ? o[k] : 0 index:r.location + k stage:kPLJ110StageFragment];
}
- (void)setFragmentTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self bindTexture:t index:i stage:kPLJ110StageFragment access:PLJ110NM_ACCESS_READ]; }
- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained *)t withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindTexture:t[k] index:r.location + k stage:kPLJ110StageFragment access:PLJ110NM_ACCESS_READ];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self bindSampler:s index:i stage:kPLJ110StageFragment lodMin:NAN lodMax:NAN]; }
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)mn lodMaxClamp:(float)mx atIndex:(NSUInteger)i {
    [self bindSampler:s index:i stage:kPLJ110StageFragment lodMin:mn lodMax:mx];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kPLJ110StageFragment lodMin:NAN lodMax:NAN];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s lodMinClamps:(const float *)mn lodMaxClamps:(const float *)mx withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kPLJ110StageFragment lodMin:mn[k] lodMax:mx[k]];
}
// Private combined binds (544: MobileSlideShow drew black photos through the unimplemented fragment one).
- (void)setVertexTexture:(id<MTLTexture>)t atTextureIndex:(NSUInteger)ti samplerState:(id<MTLSamplerState>)s atSamplerIndex:(NSUInteger)si {
    [self setVertexTexture:t atIndex:ti];
    [self setVertexSamplerState:s atIndex:si];
}
- (void)setFragmentTexture:(id<MTLTexture>)t atTextureIndex:(NSUInteger)ti samplerState:(id<MTLSamplerState>)s atSamplerIndex:(NSUInteger)si {
    [self setFragmentTexture:t atIndex:ti];
    [self setFragmentSamplerState:s atIndex:si];
}

// Draws.
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)n baseInstance:(NSUInteger)b {
    if (![self ready] || !c || !n) return;
    PLJ110NmDrawPayload p;
    memset(&p, 0, sizeof p);
    p.primitive = (uint32_t)t; p.vertex_start = (uint32_t)s; p.vertex_count = (uint32_t)c;
    p.instance_count = (uint32_t)n; p.base_instance = (uint32_t)b;
    [self recordDraw:(uint32_t)t count:(uint32_t)c];
    [self push:PLJ110NM_OPCODE_DRAW payload:&p bytes:sizeof p];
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
    PLJ110NmDrawIndexedPayload p;
    memset(&p, 0, sizeof p);
    p.primitive = (uint32_t)t; p.index_type = (uint32_t)it;
    p.index_buffer = [self use:ib access:PLJ110NM_ACCESS_READ];
    p.index_offset = o; p.index_count = (uint32_t)c; p.instance_count = (uint32_t)n;
    p.base_vertex = (int32_t)bv; p.base_instance = (uint32_t)bi;
    [self recordDraw:(uint32_t)t count:(uint32_t)c];
    [self push:PLJ110NM_OPCODE_DRAW_INDEXED payload:&p bytes:sizeof p];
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
    PLJ110NmDrawIndirectPayload p;
    memset(&p, 0, sizeof p);
    p.primitive = (uint32_t)t;
    p.indirect = [self use:b access:PLJ110NM_ACCESS_READ];
    p.indirect_offset = o;
    [self push:PLJ110NM_OPCODE_DRAW_INDIRECT payload:&p bytes:sizeof p];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)o
               indirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)io {
    if (![self ready]) return;
    if (!ib || !b) { [self refuse:@"indexed indirect draw without index or indirect buffer"]; return; }
    PLJ110NmDrawIndexedIndirectPayload p;
    memset(&p, 0, sizeof p);
    p.primitive = (uint32_t)t; p.index_type = (uint32_t)it;
    p.index_buffer = [self use:ib access:PLJ110NM_ACCESS_READ];
    p.index_offset = o;
    p.indirect = [self use:b access:PLJ110NM_ACCESS_READ];
    p.indirect_offset = io;
    [self push:PLJ110NM_OPCODE_DRAW_INDEXED_INDIRECT payload:&p bytes:sizeof p];
}

// Barriers, residency, fences.
- (void)textureBarrier { [self barrierBefore:PLJ110NM_STAGE_MASK_FRAGMENT after:PLJ110NM_STAGE_MASK_FRAGMENT]; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    [self barrierBefore:plj110nmv2_render_stages(after) after:plj110nmv2_render_stages(before)];
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained *)r count:(NSUInteger)n afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    for (NSUInteger i = 0; i < n; ++i) [self use:r[i] access:PLJ110NM_ACCESS_READ | PLJ110NM_ACCESS_WRITE];
    [self barrierBefore:plj110nmv2_render_stages(after) after:plj110nmv2_render_stages(before)];
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u { [self useResourceObject:r usage:u stages:PLJ110NM_STAGE_MASK_VERTEX | PLJ110NM_STAGE_MASK_FRAGMENT]; }
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(MTLRenderStages)s { [self useResourceObject:r usage:u stages:plj110nmv2_render_stages(s)]; }
- (void)useResources:(const id<MTLResource> __unsafe_unretained *)r count:(NSUInteger)n usage:(MTLResourceUsage)u {
    for (NSUInteger i = 0; i < n; ++i) [self useResource:r[i] usage:u];
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained *)r count:(NSUInteger)n usage:(MTLResourceUsage)u stages:(MTLRenderStages)s {
    for (NSUInteger i = 0; i < n; ++i) [self useResource:r[i] usage:u stages:s];
}
- (void)useHeap:(id<MTLHeap>)h { [self useResourceObject:h usage:MTLResourceUsageRead stages:PLJ110NM_STAGE_MASK_VERTEX | PLJ110NM_STAGE_MASK_FRAGMENT]; }
- (void)useHeap:(id<MTLHeap>)h stages:(MTLRenderStages)s { [self useResourceObject:h usage:MTLResourceUsageRead stages:plj110nmv2_render_stages(s)]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained *)h count:(NSUInteger)n { for (NSUInteger i = 0; i < n; ++i) [self useHeap:h[i]]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained *)h count:(NSUInteger)n stages:(MTLRenderStages)s { for (NSUInteger i = 0; i < n; ++i) [self useHeap:h[i] stages:s]; }
- (void)updateFence:(id<MTLFence>)f afterStages:(MTLRenderStages)s { [self fence:f update:true stages:plj110nmv2_render_stages(s)]; }
- (void)waitForFence:(id<MTLFence>)f beforeStages:(MTLRenderStages)s { [self fence:f update:false stages:plj110nmv2_render_stages(s)]; }

// Honest refusals: tessellation, mesh/object, ray tracing in render. Tile shading is implemented below.
// (Indirect command buffers are implemented below; only the GPU-encoded range form refuses.)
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
// Tile shading: bindings ride the compute stage (the planner only consumes
// them at DISPATCH_TILE, which splits the pass around the kernel).
- (void)setTileBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { [self bindBytes:b length:l index:i stage:kPLJ110StageCompute]; }
- (void)setTileBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:kPLJ110StageCompute]; }
- (void)setTileBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBufferOffset:o index:i stage:kPLJ110StageCompute]; }
- (void)setTileBuffers:(const id<MTLBuffer> __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindBuffer:b[k] offset:o ? o[k] : 0 index:r.location + k stage:kPLJ110StageCompute];
}
- (void)setTileTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {
    if (i >= 120) { [self refuse:@"tile texture index >= 120 (reserved for imageblock attachments)"]; return; }
    [self bindTexture:t index:i stage:kPLJ110StageCompute access:PLJ110NM_ACCESS_READ | PLJ110NM_ACCESS_WRITE];
}
- (void)setTileTextures:(const id<MTLTexture> __unsafe_unretained *)t withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self setTileTexture:t[k] atIndex:r.location + k];
}
- (void)setTileSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self bindSampler:s index:i stage:kPLJ110StageCompute lodMin:NAN lodMax:NAN]; }
- (void)setTileSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)a lodMaxClamp:(float)b atIndex:(NSUInteger)i {
    [self bindSampler:s index:i stage:kPLJ110StageCompute lodMin:a lodMax:b];
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kPLJ110StageCompute lodMin:NAN lodMax:NAN];
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s lodMinClamps:(const float *)a lodMaxClamps:(const float *)b withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kPLJ110StageCompute lodMin:a[k] lodMax:b[k]];
}
- (void)setTileVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self bindVisibleFunctionTable:t atBufferIndex:i stage:kPLJ110StageCompute]; }
- (void)setTileIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (void)setTileAccelerationStructure:(id)a atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (void)setThreadgroupMemoryLength:(NSUInteger)l offset:(NSUInteger)o atIndex:(NSUInteger)i {
    if (o) { [self refuse:@"tile threadgroup memory with a non-zero offset is not lowered"]; return; }
    if (i >= 31) { [self refuse:@"threadgroup memory index >= 31"]; return; }
    PLJ110NmThreadgroupMemoryPayload p = {(uint32_t)i, (uint32_t)((l + 15) & ~(NSUInteger)15)};
    [self push:PLJ110NM_OPCODE_SET_THREADGROUP_MEMORY payload:&p bytes:sizeof p];
}
- (void)dispatchThreadsPerTile:(MTLSize)threads {
    if (_ended) { [self refuse:@"tile dispatch after endEncoding"]; return; }
    if (!_tilePipeline) { [self refuse:@"dispatchThreadsPerTile without a tile pipeline state"]; return; }
    if (!threads.width || !threads.height || threads.depth != 1 ||
        threads.width * threads.height > _tilePipeline->_tileMaxThreads) {
        [self refuse:[NSString stringWithFormat:@"threadsPerTile %lux%lux%lu exceeds maxTotalThreadsPerThreadgroup %lu",
                      (unsigned long)threads.width, (unsigned long)threads.height,
                      (unsigned long)threads.depth, (unsigned long)_tilePipeline->_tileMaxThreads]];
        return;
    }
    NSUInteger tw = _tileWidth, th = _tileHeight;
    if (!tw || !th) {
        if (_tilePipeline->_tileThreadgroupMatches) { tw = threads.width; th = threads.height; }
        else { tw = 16; th = 16; }
    }
    if (_tilePipeline->_tileThreadgroupMatches && (threads.width != tw || threads.height != th)) {
        [self refuse:@"threadgroupSizeMatchesTileSize pipeline dispatched with threadsPerTile != tile size"];
        return;
    }
    if (!_passWidth || !_passHeight) { [self refuse:@"tile dispatch in a pass without dimensions"]; return; }
    // Bind colour attachments at the reserved TEXTURE entries, raw (non-sRGB)
    // views so seed/writeback move tile-memory values unconverted.
    for (int i = 0; i < 8; ++i) {
        if (!_tilePipeline->_colorFormats[i]) continue;
        id<MTLTexture> tex = _colorTex[i];
        if (!tex) { [self refuse:[NSString stringWithFormat:@"tile pipeline colour %d has no attachment in this pass", i]]; return; }
        if (tex.storageMode == MTLStorageModeMemoryless) {
            [self refuse:@"tile seed/writeback of a memoryless attachment is not lowered (no backing store)"];
            return;
        }
        MTLPixelFormat raw = tex.pixelFormat;
        switch (raw) {
            case MTLPixelFormatRGBA8Unorm_sRGB: raw = MTLPixelFormatRGBA8Unorm; break;
            case MTLPixelFormatBGRA8Unorm_sRGB: raw = MTLPixelFormatBGRA8Unorm; break;
            default: break;
        }
        MTLTextureType type = tex.textureType;
        if (_passLayers > 1 && type == MTLTextureType2D) type = MTLTextureType2DArray;
        id<MTLTexture> view = tex;
        if (raw != tex.pixelFormat || _colorLevel[i] || _colorSlice[i] || type != tex.textureType ||
            tex.mipmapLevelCount > 1 || tex.arrayLength > _passLayers) {
            view = [tex newTextureViewWithPixelFormat:raw textureType:type
                                               levels:NSMakeRange(_colorLevel[i], 1)
                                               slices:NSMakeRange(_colorSlice[i], _passLayers)];
            if (!view) { [self refuse:@"tile attachment view could not be created"]; return; }
        }
        [self keep:view];
        [self bindTexture:view index:120 + i stage:kPLJ110StageCompute
                   access:PLJ110NM_ACCESS_READ | PLJ110NM_ACCESS_WRITE];
        [self useResourceObject:tex usage:MTLResourceUsageRead | MTLResourceUsageWrite
                         stages:PLJ110NM_STAGE_MASK_TILE];
    }
    PLJ110NMV2Shader *shader = nil;
    NSString *why = nil;
    uint64_t handle = plj110nmv2_tile_variant(_device, _tilePipeline, tw, th,
                                              threads.width, threads.height,
                                              _passWidth, _passHeight, _passLayers,
                                              &shader, &why);
    if (!handle) {
        [self refuse:[NSString stringWithFormat:@"tile variant %lux%lu threads %lux%lu failed: %@",
                      (unsigned long)tw, (unsigned long)th, (unsigned long)threads.width,
                      (unsigned long)threads.height, why]];
        return;
    }
    if (_imageblockSampleLength && shader &&
        shader->_result.reflection.imageblock_stride > _imageblockSampleLength)
        plj110nmv2_log("PLJ110 NMV2 TILE: imageblock stride %u exceeds pass imageblockSampleLength %lu",
                       shader->_result.reflection.imageblock_stride,
                       (unsigned long)_imageblockSampleLength);
    _r->flags |= PLJ110NM_BATCH_FLAGS_NEEDS_COMPUTE;
    PLJ110NmDispatchTilePayload p;
    memset(&p, 0, sizeof p);
    p.pipeline = handle;
    p.groups[0] = (uint32_t)((_passWidth + tw - 1) / tw);
    p.groups[1] = (uint32_t)((_passHeight + th - 1) / th);
    p.groups[2] = (uint32_t)_passLayers;
    p.group_size[0] = (uint32_t)threads.width;
    p.group_size[1] = (uint32_t)threads.height;
    p.group_size[2] = 1;
    [self push:PLJ110NM_OPCODE_DISPATCH_TILE payload:&p bytes:sizeof p];
    plj110nmv2_log("PLJ110 NMV2 TILE: dispatch tile=%lux%lu threads=%lux%lu groups=%ux%ux%u pass=%lux%lu samples=%lu",
                   (unsigned long)tw, (unsigned long)th, (unsigned long)threads.width,
                   (unsigned long)threads.height, p.groups[0], p.groups[1], p.groups[2],
                   (unsigned long)_passWidth, (unsigned long)_passHeight,
                   (unsigned long)_passSamples);
}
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
// A visible function table bound as a buffer, as in compute: the table object exposes
// its backing entry buffer and the shader loads the function id out of it.
- (void)bindVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)i stage:(uint32_t)stage {
    if (!table) { [self bindBuffer:nil offset:0 index:i stage:stage]; return; }
    if (![table respondsToSelector:@selector(plj110nmv2_tableBuffer)]) { [self refuse:@"foreign visible function table"]; return; }
    [self keep:table];
    id<MTLBuffer> backing = ((id (*)(id, SEL))objc_msgSend)(table, @selector(plj110nmv2_tableBuffer));
    [self bindBuffer:backing offset:0 index:i stage:stage];
}
- (void)setVertexVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self bindVisibleFunctionTable:t atBufferIndex:i stage:kPLJ110StageVertex]; }
- (void)setVertexVisibleFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self setVertexVisibleFunctionTable:t[k] atBufferIndex:r.location + k];
}
- (void)setFragmentVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self bindVisibleFunctionTable:t atBufferIndex:i stage:kPLJ110StageFragment]; }
- (void)setFragmentVisibleFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self setFragmentVisibleFunctionTable:t[k] atBufferIndex:r.location + k];
}
- (void)setVertexIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (void)setVertexIntersectionFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r { [self refuse:@"ray tracing is not supported"]; }
- (void)setFragmentIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (void)setFragmentIntersectionFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r { [self refuse:@"ray tracing is not supported"]; }
- (void)setVertexAccelerationStructure:(id)a atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (void)setFragmentAccelerationStructure:(id)a atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)r {
    if (_ended) { [self refuse:@"command recorded after endEncoding"]; return; }
    PLJ110NMV2ICBDisturbance d;
    NSString *why = nil;
    if (!plj110nmv2_icb_execute(_cb, _r, icb, r, false, &d, &why)) {
        [self refuse:why ?: @"indirect command buffer execute failed"];
        return;
    }
    if (d.pipeline && _pipeline) {
        PLJ110NmBindPipelinePayload p = {_pipeline->_pipeline};
        [self push:PLJ110NM_OPCODE_BIND_RENDER_PIPELINE payload:&p bytes:sizeof p];
    }
    [self restoreBuffersAfterICB:&d];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb indirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)o {
    [self refuse:@"GPU-encoded indirect command buffer execution range is not supported (use executeCommandsInBuffer:withRange:)"];
}
@end

// ---------------------------------------------------------------------------------------------
// Compute encoder.

@interface PLJ110NMV2ComputeEncoder : PLJ110NMV2Encoder <MTLComputeCommandEncoder> {
@public
    MTLDispatchType _dispatchType;
    PLJ110NMV2ComputePipelineState *_pipeline;
    BOOL _dispatched;
    NSUInteger _imageblockWidth, _imageblockHeight;
    uint64_t _imageblockVariantHandle;  // last deferred variant bound (ICB execute restore)
    uint32_t _tgMemLength[31];
    uint32_t _tgMemValid;
}
@end

extern "C" id plj110nmv2_cb_compute_encoder(PLJ110NMV2CommandBuffer *cb, MTLDispatchType type, MTLComputePassDescriptor *d) {
    PLJ110NMV2ComputeEncoder *e = [[PLJ110NMV2ComputeEncoder alloc] initWithCommandBuffer:cb];
    if (!e) return nil;
    e->_fenceStages = PLJ110NM_STAGE_MASK_COMPUTE;
    e->_dispatchType = d ? d.dispatchType : type;
    if (!plj110nmv2_begin_encoder(cb, e)) { e->_ended = YES; return e; }
    [e push:PLJ110NM_OPCODE_BEGIN_COMPUTE_PASS payload:NULL bytes:0];
    if (d) for (NSUInteger i = 0; i < 4; ++i) {
        MTLComputePassSampleBufferAttachmentDescriptor *att = d.sampleBufferAttachments[i];
        if (!att.sampleBuffer) continue;
        if (att.startOfEncoderSampleIndex != MTLCounterDontSample)
            [e sampleCounter:att.sampleBuffer index:att.startOfEncoderSampleIndex flags:1];
        [e recordCounterEnd:att.sampleBuffer index:att.endOfEncoderSampleIndex flags:1];
    }
    e->_r->flags |= PLJ110NM_BATCH_FLAGS_NEEDS_COMPUTE;
    return e;
}

@implementation PLJ110NMV2ComputeEncoder
- (void)endPass { [self emitCounterEnds]; [self push:PLJ110NM_OPCODE_END_COMPUTE_PASS payload:NULL bytes:0]; }
- (MTLDispatchType)dispatchType { return _dispatchType; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
    if (![(id)state isKindOfClass:[PLJ110NMV2ComputePipelineState class]]) { [self refuse:@"foreign or nil compute pipeline state"]; return; }
    _pipeline = (PLJ110NMV2ComputePipelineState *)state;
    [self keep:state];
    if (_pipeline->_imageblockDeferred) return; // variant bound at dispatch, once dimensions are known
    PLJ110NmBindPipelinePayload p = {_pipeline->_pipeline};
    [self push:PLJ110NM_OPCODE_BIND_COMPUTE_PIPELINE payload:&p bytes:sizeof p];
}
- (void)setBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { [self bindBytes:b length:l index:i stage:kPLJ110StageCompute]; }
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:kPLJ110StageCompute]; }
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBufferOffset:o index:i stage:kPLJ110StageCompute]; }
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained *)b offsets:(const NSUInteger *)o withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindBuffer:b[k] offset:o ? o[k] : 0 index:r.location + k stage:kPLJ110StageCompute];
}
- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { [self bindTexture:t index:i stage:kPLJ110StageCompute access:PLJ110NM_ACCESS_READ | PLJ110NM_ACCESS_WRITE]; }
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained *)t withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindTexture:t[k] index:r.location + k stage:kPLJ110StageCompute access:PLJ110NM_ACCESS_READ | PLJ110NM_ACCESS_WRITE];
}
- (void)setSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { [self bindSampler:s index:i stage:kPLJ110StageCompute lodMin:NAN lodMax:NAN]; }
- (void)setTexture:(id<MTLTexture>)t atTextureIndex:(NSUInteger)ti samplerState:(id<MTLSamplerState>)s atSamplerIndex:(NSUInteger)si {
    [self setTexture:t atIndex:ti];
    [self setSamplerState:s atIndex:si];
}
- (void)setSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)mn lodMaxClamp:(float)mx atIndex:(NSUInteger)i {
    [self bindSampler:s index:i stage:kPLJ110StageCompute lodMin:mn lodMax:mx];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kPLJ110StageCompute lodMin:NAN lodMax:NAN];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained *)s lodMinClamps:(const float *)mn lodMaxClamps:(const float *)mx withRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self bindSampler:s[k] index:r.location + k stage:kPLJ110StageCompute lodMin:mn[k] lodMax:mx[k]];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= 31) { [self refuse:@"threadgroup memory index >= 31"]; return; }
    PLJ110NmThreadgroupMemoryPayload p = {(uint32_t)index, (uint32_t)((length + 15) & ~(NSUInteger)15)};   // Metal: multiple of 16
    _tgMemLength[index] = p.bytes;
    _tgMemValid |= 1u << index;
    [self push:PLJ110NM_OPCODE_SET_THREADGROUP_MEMORY payload:&p bytes:sizeof p];
}
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h {
    if (w > 1024 || h > 1024 || ((w==0) != (h==0))) { [self refuse:@"invalid imageblock dimensions"]; return; }
    _imageblockWidth = w; _imageblockHeight = h;
}
- (void)setStageInRegion:(MTLRegion)region { [self refuse:@"compute stage-in is not supported"]; }
- (void)setStageInRegionWithIndirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)o { [self refuse:@"compute stage-in is not supported"]; }
// A visible function table bound as a buffer: the OX function-table object exposes its backing buffer.
- (void)setVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)i {
    if (!table) { [self bindBuffer:nil offset:0 index:i stage:kPLJ110StageCompute]; return; }
    if (![table respondsToSelector:@selector(plj110nmv2_tableBuffer)]) { [self refuse:@"foreign visible function table"]; return; }
    [self keep:table];
    id<MTLBuffer> backing = ((id (*)(id, SEL))objc_msgSend)(table, @selector(plj110nmv2_tableBuffer));
    [self bindBuffer:backing offset:0 index:i stage:kPLJ110StageCompute];
}
- (void)setVisibleFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r {
    for (NSUInteger k = 0; k < r.length; ++k) [self setVisibleFunctionTable:t[k] atBufferIndex:r.location + k];
}
- (void)setIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (void)setIntersectionFunctionTables:(const id __unsafe_unretained *)t withBufferRange:(NSRange)r { [self refuse:@"ray tracing is not supported"]; }
- (void)setAccelerationStructure:(id)a atBufferIndex:(NSUInteger)i { [self refuse:@"ray tracing is not supported"]; }
- (bool)ready {
    if (!_pipeline) { [self refuse:@"dispatch without a compute pipeline state"]; return false; }
    if (_dispatched && _dispatchType == MTLDispatchTypeSerial) [self barrierBefore:PLJ110NM_STAGE_MASK_COMPUTE after:PLJ110NM_STAGE_MASK_COMPUTE];
    _dispatched = YES;
    return true;
}
- (bool)ensureImageblockVariant:(MTLSize)tg {
    if (!_pipeline->_imageblockDeferred) return true;
    NSUInteger w = _imageblockWidth ?: tg.width, h = _imageblockHeight ?: tg.height;
    if (!w || !h) { [self refuse:@"imageblock dispatch without setImageblockWidth:height:"]; return false; }
    NSString *why = nil;
    uint64_t handle = plj110nmv2_imageblock_variant(_pipeline->_device, _pipeline, w, h, tg.width, tg.height, &why);
    if (!handle) { [self refuse:[NSString stringWithFormat:@"imageblock variant %lux%lu failed: %@", (unsigned long)w, (unsigned long)h, why]]; return false; }
    _imageblockVariantHandle = handle;
    PLJ110NmBindPipelinePayload p = {handle};
    [self push:PLJ110NM_OPCODE_BIND_COMPUTE_PIPELINE payload:&p bytes:sizeof p];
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
    if (![self ready] || ![self checkGroup:tg] || ![self ensureImageblockVariant:tg]) return;
    if (!groups.width || !groups.height || !groups.depth) return;
    PLJ110NmDispatchPayload p;
    memset(&p, 0, sizeof p);
    p.groups[0] = (uint32_t)groups.width; p.groups[1] = (uint32_t)groups.height; p.groups[2] = (uint32_t)groups.depth;
    p.group_size[0] = (uint32_t)tg.width; p.group_size[1] = (uint32_t)tg.height; p.group_size[2] = (uint32_t)tg.depth;
    [self push:PLJ110NM_OPCODE_DISPATCH payload:&p bytes:sizeof p];
}
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg {
    if (![self ready] || ![self checkGroup:tg] || ![self ensureImageblockVariant:tg]) return;
    if (!threads.width || !threads.height || !threads.depth) return;
    PLJ110NmDispatchPayload p;
    memset(&p, 0, sizeof p);
    p.group_size[0] = (uint32_t)tg.width; p.group_size[1] = (uint32_t)tg.height; p.group_size[2] = (uint32_t)tg.depth;
    p.grid[0] = (uint32_t)threads.width; p.grid[1] = (uint32_t)threads.height; p.grid[2] = (uint32_t)threads.depth;
    for (int i = 0; i < 3; ++i) p.groups[i] = (p.grid[i] + p.group_size[i] - 1) / p.group_size[i];
    [self push:PLJ110NM_OPCODE_DISPATCH payload:&p bytes:sizeof p];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)o threadsPerThreadgroup:(MTLSize)tg {
    if (![self ready] || ![self checkGroup:tg] || ![self ensureImageblockVariant:tg]) return;
    if (!b) { [self refuse:@"indirect dispatch without a buffer"]; return; }
    PLJ110NmDispatchIndirectPayload p;
    memset(&p, 0, sizeof p);
    p.buffer = [self use:b access:PLJ110NM_ACCESS_READ];
    p.offset = o;
    p.group_size[0] = (uint32_t)tg.width; p.group_size[1] = (uint32_t)tg.height; p.group_size[2] = (uint32_t)tg.depth;
    [self push:PLJ110NM_OPCODE_DISPATCH_INDIRECT payload:&p bytes:sizeof p];
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope { [self barrierBefore:PLJ110NM_STAGE_MASK_COMPUTE after:PLJ110NM_STAGE_MASK_COMPUTE]; }
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained *)r count:(NSUInteger)n {
    for (NSUInteger i = 0; i < n; ++i) [self use:r[i] access:PLJ110NM_ACCESS_READ | PLJ110NM_ACCESS_WRITE];
    [self barrierBefore:PLJ110NM_STAGE_MASK_COMPUTE after:PLJ110NM_STAGE_MASK_COMPUTE];
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u { [self useResourceObject:r usage:u stages:PLJ110NM_STAGE_MASK_COMPUTE]; }
- (void)useResources:(const id<MTLResource> __unsafe_unretained *)r count:(NSUInteger)n usage:(MTLResourceUsage)u {
    for (NSUInteger i = 0; i < n; ++i) [self useResource:r[i] usage:u];
}
- (void)useHeap:(id<MTLHeap>)h { [self useResourceObject:h usage:MTLResourceUsageRead stages:PLJ110NM_STAGE_MASK_COMPUTE]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained *)h count:(NSUInteger)n { for (NSUInteger i = 0; i < n; ++i) [self useHeap:h[i]]; }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)r {
    if (_ended) { [self refuse:@"command recorded after endEncoding"]; return; }
    PLJ110NMV2ICBDisturbance d;
    NSString *why = nil;
    if (!plj110nmv2_icb_execute(_cb, _r, icb, r, true, &d, &why)) {
        [self refuse:why ?: @"indirect command buffer execute failed"];
        return;
    }
    if (d.pipeline && _pipeline) {
        uint64_t handle = _pipeline->_imageblockDeferred ? _imageblockVariantHandle : _pipeline->_pipeline;
        if (handle) {
            PLJ110NmBindPipelinePayload p = {handle};
            [self push:PLJ110NM_OPCODE_BIND_COMPUTE_PIPELINE payload:&p bytes:sizeof p];
        }
    }
    [self restoreBuffersAfterICB:&d];
    for (uint32_t i = 0; i < 31; ++i) {
        if (!(d.tgmem_mask & (1u << i))) continue;
        PLJ110NmThreadgroupMemoryPayload p = {i, (_tgMemValid & (1u << i)) ? _tgMemLength[i] : 0};
        [self push:PLJ110NM_OPCODE_SET_THREADGROUP_MEMORY payload:&p bytes:sizeof p];
    }
    _dispatched = YES;  // serial dispatchers barrier after ICB work as after a dispatch
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb indirectBuffer:(id<MTLBuffer>)b indirectBufferOffset:(NSUInteger)o {
    [self refuse:@"GPU-encoded indirect command buffer execution range is not supported (use executeCommandsInBuffer:withRange:)"];
}
@end

// ---------------------------------------------------------------------------------------------
// Blit encoder. Copies/fills/mipmaps are lowered by the planner with meta compute shaders
// (contract section 4).

@interface PLJ110NMV2BlitEncoder : PLJ110NMV2Encoder <MTLBlitCommandEncoder>
@end

extern "C" id plj110nmv2_cb_blit_encoder(PLJ110NMV2CommandBuffer *cb, MTLBlitPassDescriptor *d) {
    PLJ110NMV2BlitEncoder *e = [[PLJ110NMV2BlitEncoder alloc] initWithCommandBuffer:cb];
    if (!e) return nil;
    e->_fenceStages = kPLJ110StageBlit;
    if (!plj110nmv2_begin_encoder(cb, e)) { e->_ended = YES; return e; }
    [e push:PLJ110NM_OPCODE_BEGIN_BLIT_PASS payload:NULL bytes:0];
    if (d) for (NSUInteger i = 0; i < 4; ++i) {
        MTLBlitPassSampleBufferAttachmentDescriptor *att = d.sampleBufferAttachments[i];
        if (!att.sampleBuffer) continue;
        if (att.startOfEncoderSampleIndex != MTLCounterDontSample)
            [e sampleCounter:att.sampleBuffer index:att.startOfEncoderSampleIndex flags:1];
        [e recordCounterEnd:att.sampleBuffer index:att.endOfEncoderSampleIndex flags:1];
    }
    e->_r->flags |= PLJ110NM_BATCH_FLAGS_NEEDS_COMPUTE;
    return e;
}

@implementation PLJ110NMV2BlitEncoder
- (void)endPass { [self emitCounterEnds]; [self push:PLJ110NM_OPCODE_END_BLIT_PASS payload:NULL bytes:0]; }
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dof size:(NSUInteger)size {
    if (!size) return;
    if (!src || !dst || so + size > src.length || dof + size > dst.length) { [self refuse:@"copyFromBuffer out of range"]; return; }
    PLJ110NmCopyBufferPayload p;
    memset(&p, 0, sizeof p);
    p.src = [self use:src access:PLJ110NM_ACCESS_READ];
    p.dst = [self use:dst access:PLJ110NM_ACCESS_WRITE];
    p.src_offset = so; p.dst_offset = dof; p.bytes = size;
    [self push:PLJ110NM_OPCODE_BLIT_COPY_BUFFER payload:&p bytes:sizeof p];
}
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    if (!range.length) return;
    if (!buffer || range.location + range.length > buffer.length) { [self refuse:@"fillBuffer out of range"]; return; }
    PLJ110NmFillBufferPayload p;
    memset(&p, 0, sizeof p);
    p.dst = [self use:buffer access:PLJ110NM_ACCESS_WRITE];
    p.offset = range.location; p.bytes = range.length;
    p.value = 0x01010101u * value;
    [self push:PLJ110NM_OPCODE_BLIT_FILL_BUFFER payload:&p bytes:sizeof p];
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin options:(MTLBlitOption)options {
    if (!src || !dst) { [self refuse:@"copyFromBuffer:toTexture: nil resource"]; return; }
    PLJ110NmCopyBufferTexturePayload p;
    memset(&p, 0, sizeof p);
    p.buffer = [self use:src access:PLJ110NM_ACCESS_READ];
    p.buffer_offset = so; p.bytes_per_row = bpr; p.bytes_per_image = bpi;
    p.texture = [self view:dst access:PLJ110NM_ACCESS_WRITE];
    p.level = (uint32_t)level; p.slice = (uint32_t)slice;
    p.origin[0] = (uint32_t)origin.x; p.origin[1] = (uint32_t)origin.y; p.origin[2] = (uint32_t)origin.z;
    p.size[0] = (uint32_t)size.width; p.size[1] = (uint32_t)size.height; p.size[2] = (uint32_t)size.depth;
    p.options = (uint32_t)options;
    [self push:PLJ110NM_OPCODE_BLIT_COPY_BUFFER_TO_TEXTURE payload:&p bytes:sizeof p];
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
    PLJ110NmCopyBufferTexturePayload p;
    memset(&p, 0, sizeof p);
    p.buffer = [self use:dst access:PLJ110NM_ACCESS_WRITE];
    p.buffer_offset = dof; p.bytes_per_row = bpr; p.bytes_per_image = bpi;
    p.texture = [self view:src access:PLJ110NM_ACCESS_READ];
    p.level = (uint32_t)level; p.slice = (uint32_t)slice;
    p.origin[0] = (uint32_t)origin.x; p.origin[1] = (uint32_t)origin.y; p.origin[2] = (uint32_t)origin.z;
    p.size[0] = (uint32_t)size.width; p.size[1] = (uint32_t)size.height; p.size[2] = (uint32_t)size.depth;
    p.options = (uint32_t)options;
    [self push:PLJ110NM_OPCODE_BLIT_COPY_TEXTURE_TO_BUFFER payload:&p bytes:sizeof p];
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
    PLJ110NmCopyTexturePayload p;
    memset(&p, 0, sizeof p);
    p.src = [self view:src access:PLJ110NM_ACCESS_READ];
    p.dst = [self view:dst access:PLJ110NM_ACCESS_WRITE];
    p.src_level = (uint32_t)sl; p.src_slice = (uint32_t)ss; p.dst_level = (uint32_t)dl; p.dst_slice = (uint32_t)ds;
    p.src_origin[0] = (uint32_t)so.x; p.src_origin[1] = (uint32_t)so.y; p.src_origin[2] = (uint32_t)so.z;
    p.dst_origin[0] = (uint32_t)dorg.x; p.dst_origin[1] = (uint32_t)dorg.y; p.dst_origin[2] = (uint32_t)dorg.z;
    p.size[0] = (uint32_t)size.width; p.size[1] = (uint32_t)size.height; p.size[2] = (uint32_t)size.depth;
    p.slice_count = (uint32_t)slices; p.level_count = (uint32_t)levels;
    [self push:PLJ110NM_OPCODE_BLIT_COPY_TEXTURE payload:&p bytes:sizeof p];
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
    PLJ110NmMipmapPayload p = {[self view:texture access:PLJ110NM_ACCESS_READ | PLJ110NM_ACCESS_WRITE]};
    [self push:PLJ110NM_OPCODE_BLIT_GENERATE_MIPMAPS payload:&p bytes:sizeof p];
}
// Real no-ops: storage is unified and CPU-visible storage is linear, kept coherent by the per-commit
// range maintenance; Private textures are never CPU-visible, so there is no layout to convert.
- (void)synchronizeResource:(id<MTLResource>)resource { [self use:resource access:PLJ110NM_ACCESS_READ]; }
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level { [self use:texture access:PLJ110NM_ACCESS_READ]; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture {}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture {}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {}
// ICB reset/copy/optimize apply at encode time (fragments are CPU-resident; see
// PLJ110NMV2Indirect.mm). The ICB is kept alive by this command buffer.
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)b withRange:(NSRange)r {
    if (_ended) { [self refuse:@"command recorded after endEncoding"]; return; }
    NSString *why = nil;
    if (!plj110nmv2_icb_reset(b, r, &why)) [self refuse:why ?: @"resetCommandsInBuffer: failed"];
    else [self keep:b];
}
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)s sourceRange:(NSRange)r destination:(id<MTLIndirectCommandBuffer>)d destinationIndex:(NSUInteger)i {
    if (_ended) { [self refuse:@"command recorded after endEncoding"]; return; }
    NSString *why = nil;
    if (!plj110nmv2_icb_copy(s, r, d, i, &why)) [self refuse:why ?: @"copyIndirectCommandBuffer: failed"];
    else { [self keep:s]; [self keep:d]; }
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)b withRange:(NSRange)r {
    if (_ended) { [self refuse:@"command recorded after endEncoding"]; return; }
    NSString *why = nil;
    if (!plj110nmv2_icb_optimize(b, r, &why)) [self refuse:why ?: @"optimizeIndirectCommandBuffer: failed"];
    else [self keep:b];
}
- (void)getTextureAccessCounters:(id<MTLTexture>)t region:(MTLRegion)r mipLevel:(NSUInteger)l slice:(NSUInteger)s resetCounters:(BOOL)reset
                  countersBuffer:(id<MTLBuffer>)b countersBufferOffset:(NSUInteger)o { [self refuse:@"sparse textures are not supported"]; }
- (void)resetTextureAccessCounters:(id<MTLTexture>)t region:(MTLRegion)r mipLevel:(NSUInteger)l slice:(NSUInteger)s { [self refuse:@"sparse textures are not supported"]; }
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)b inRange:(NSRange)r destinationBuffer:(id<MTLBuffer>)d destinationOffset:(NSUInteger)o {
    NSUInteger sampleCount = 0;
    id<MTLBuffer> backing = plj110nmv2_counter_backing(b, &sampleCount);
    if (!backing || !d || r.location > sampleCount || r.length > sampleCount - r.location ||
        o > d.length || r.length * sizeof(uint64_t) > d.length - o) {
        [self refuse:@"invalid counter resolve range or destination"];
        return;
    }
    if (!r.length) return;
    [self keep:b];
    // GPU copy of the raw tick slots (the planner barriers it against a same-batch sample
    // store). Ticks become Metal nanoseconds on the CPU at completion when the destination
    // is CPU-visible; a private destination keeps raw ticks (logged, see Counters.mm).
    [self copyFromBuffer:backing sourceOffset:r.location * sizeof(uint64_t)
                toBuffer:d destinationOffset:o size:r.length * sizeof(uint64_t)];
    if (d.storageMode == MTLStorageModeShared) {
        id<MTLDevice> device = _device;
        NSUInteger count = r.length;
        [_cb addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            if (cb.status != MTLCommandBufferStatusCompleted) return;
            plj110nmv2_counter_convert_in_place(device, (uint64_t *)((uint8_t *)d.contents + o), count);
        }];
    } else {
        static std::atomic<uint64_t> warned{0};
        if (warned.fetch_add(1) < 4)
            plj110nmv2_log("resolveCounters into a private buffer: raw Mali timestamp ticks, no ns conversion");
    }
}
@end

extern "C" size_t plj110nmv2_encoders_status(char *out, size_t size) {
    return (size_t)snprintf(out, size, "encoders=%llu recorded_commits=%llu encoder_refusals=%llu",
                            (unsigned long long)g_oe_encoders.load(), (unsigned long long)g_oe_recorded_commits.load(),
                            (unsigned long long)g_oe_refusals.load());
}

// KP (Phase 5): resolve of a presented drawable into a scan-out (PLJ110NMV2Present.mm). Recorded into the
// buffer's own blit pass before commit, so it is part of the buffer's final submission.
extern "C" bool plj110nmv2_cb_resolve_to_scanout(PLJ110NMV2CommandBuffer *cb, id<MTLTexture> src, uint64_t scanout, uint32_t width, uint32_t height) {
    if (!src || scanout == 0) return false;
    PLJ110NMV2BlitEncoder *e = (PLJ110NMV2BlitEncoder *)plj110nmv2_cb_blit_encoder(cb, nil);
    if (!e || e->_ended) return false;
    PLJ110NmCopyTexturePayload p;
    memset(&p, 0, sizeof p);
    p.src = [e view:src access:PLJ110NM_ACCESS_READ];
    p.dst = scanout;
    p.size[0] = width; p.size[1] = height; p.size[2] = 1;
    p.slice_count = 1; p.level_count = 1;
    if (p.src == 0) { [e endEncoding]; return false; }
    [e push:PLJ110NM_OPCODE_BLIT_COPY_TEXTURE payload:&p bytes:sizeof p];
    [e endEncoding];
    return true;
}


// ---------------------------------------------------------------------------------------------
// 529 draw self-test (backboardd, once after publish). Five tiny passes into 64x64 BGRA8 targets, each read back
// on the CPU: clear only, a full-screen triangle with constant colour, the same with vertex/fragment setBytes
// (FAU/buffer path), the triangle into an IOSurface texture (CA's target kind), and into a plain texture copied to
// a buffer by a blit. Expected values: red clear 0xffff0000, green 0xff00ff00, yellow 0xffffff00 (BGRA in memory).

static NSString *const kPLJ110DbgShaders =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct V { float4 p [[position]]; };\n"
     "vertex V st_vs(uint vid [[vertex_id]]) { float2 q[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) }; V o; o.p = float4(q[vid], 0.0, 1.0); return o; }\n"
     "vertex V st_vsb(uint vid [[vertex_id]], const device float2 *q [[buffer(0)]]) { V o; o.p = float4(q[vid], 0.0, 1.0); return o; }\n"
     "fragment float4 st_fs() { return float4(0.0, 1.0, 0.0, 1.0); }\n"
     "fragment float4 st_fsb(constant float4 &c [[buffer(0)]]) { return c; }\n"
     "[[early_fragment_tests]] fragment float4 st_fse() { return float4(0.0, 1.0, 0.0, 1.0); }\n"
     // 532: CA frames binned but came out RGB 0. Varyings and texture sampling were never self-tested.
     "struct VC { float4 p [[position]]; float4 c; float2 uv; };\n"
     "vertex VC st_vsv(uint vid [[vertex_id]]) { float2 q[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) }; VC o; o.p = float4(q[vid], 0.0, 1.0); o.c = float4(0.0, 1.0, 0.0, 1.0); o.uv = q[vid] * 0.25 + 0.5; return o; }\n"
     "fragment float4 st_fsv(VC in [[stage_in]]) { return in.c; }\n"
     "fragment float4 st_fst(VC in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, float2(0.5, 0.5)); }\n"
     "fragment float4 st_fsr(VC in [[stage_in]], texture2d<float> t [[texture(0)]]) { return t.read(uint2(32, 32)); }\n"
     "fragment float4 st_fstv(VC in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, in.uv); }\n"
     // r65: shader-written depth (iconservicesagent pass#37 coverage draw).
     "struct FD { float4 c [[color(0)]]; float d [[depth(any)]]; };\n"
     "fragment FD st_fsd() { FD o; o.c = float4(1.0, 0.0, 0.0, 1.0); o.d = 0.75; return o; }\n";

static void plj110nmv2_dbg_selftest_one(id<MTLDevice> dev, id<MTLCommandQueue> q, const char *name, id<MTLTexture> target,
                                    id<MTLRenderPipelineState> pso, bool bytes, id<MTLBuffer> blitTo, uint32_t expect,
                                    id<MTLTexture> src = nil, id<MTLSamplerState> smp = nil, id<MTLBuffer> positions = nil) {
    if (!target) { plj110nmv2_log("DBG selftest %s: no target texture", name); return; }
    if (positions) {
        memset(positions.contents, 0xa5, positions.length);
        [(PLJ110NMV2Buffer *)positions plj110nmv2_didModifyRange:NSMakeRange(0, positions.length)];
    }
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    if (pso) {
        [e setRenderPipelineState:pso];
        if (bytes) {
            const float tri[6] = {-1, -1, 3, -1, -1, 3};
            // 530: blue matched the R/B-swapped red clear and passed falsely; yellow differs from both.
            const float yellow[4] = {1, 1, 0, 1};
            [e setVertexBytes:tri length:sizeof tri atIndex:0];
            [e setFragmentBytes:yellow length:sizeof yellow atIndex:0];
        }
        if (positions) [e setVertexBuffer:positions offset:0 atIndex:0];
        if (src) [e setFragmentTexture:src atIndex:0];
        if (smp) [e setFragmentSamplerState:smp atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [e endEncoding];
    if (blitTo) {
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1)
                   toBuffer:blitTo destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256 * 64];
        [bl endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    PLJ110NMV2DbgSample s = {};
    const char *how = "blit-buffer";
    bool ok = true;
    if (blitTo) s = plj110nmv2_dbg_sample((const uint8_t *)blitTo.contents, 256, 64, 64, expect);
    else ok = plj110nmv2_dbg_read(target, expect, &s, &how);
    plj110nmv2_log("DBG selftest %s %s status=%ld err=%s via=%s ok=%d expect=%08x match=%u/256 center=%08x quarter=%08x nonzero=%u opaque=%u",
               name, ok && s.match == 256 ? "PASS" : "FAIL", (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "-",
               how, ok ? 1 : 0, expect, s.match, s.center, s.quarter, s.nonzero, s.opaque);
    if (positions && cb.status == MTLCommandBufferStatusCompleted) {
        const auto *words = static_cast<const uint32_t *>(positions.contents);
        for (unsigned i = 0; i < 3; ++i) {
            const auto *v = words + 4 * i;
            plj110nmv2_log("DBG position %s vertex=%u xyzw=%08x %08x %08x %08x", name, i, v[0], v[1], v[2], v[3]);
        }
    }
}

// r65 icon-chain selftests (backboardd). iconservicesagent renders into private RGBA16F / BGRA8 targets (194x194, not a
// 16-pixel multiple), samples them in later passes, and finishes with a shader-depth coverage draw followed by a
// depth-tested image draw into an RGBA16F IOSurface. The 529-532 selftests cover none of that: each case below
// isolates one step. Expected colours as read: BGRA8 green ff00ff00; RGBA16F quantized R|G<<8|B<<16|A<<24, so green
// ff00ff00, red ff0000ff, blue ffff0000 (BGRA8 red ffff0000, blue ff0000ff).
static void plj110nmv2_selftest_icon_chain(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                                       const std::function<id<MTLTexture>()> &bufTex) {
    auto pipe = [&](NSString *vs, NSString *fs, MTLPixelFormat cf, MTLPixelFormat df) -> id<MTLRenderPipelineState> {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:vs];
        d.fragmentFunction = [lib newFunctionWithName:fs];
        d.colorAttachments[0].pixelFormat = cf;
        d.depthAttachmentPixelFormat = df;
        NSError *e2 = nil;
        id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e2];
        if (!p) plj110nmv2_log("DBG selftest: pipeline %s/%s fmt=%lu failed: %s", vs.UTF8String, fs.UTF8String, (unsigned long)cf,
                           e2.localizedDescription.UTF8String);
        return p;
    };
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
    id<MTLRenderPipelineState> pSample = pipe(@"st_vsv", @"st_fst", MTLPixelFormatBGRA8Unorm, MTLPixelFormatInvalid);
    const MTLPixelFormat fmts[2] = {MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA16Float};
    const NSUInteger sizes[2] = {64, 194};
    for (MTLPixelFormat f : fmts) {
        id<MTLRenderPipelineState> pf = pipe(@"st_vs", @"st_fs", f, MTLPixelFormatInvalid);
        if (!pf) continue;
        const bool f16 = f == MTLPixelFormatRGBA16Float;
        for (NSUInteger n : sizes) {
            char name[64];
            MTLTextureDescriptor *pd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:n height:n mipmapped:NO];
            pd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            pd.storageMode = MTLStorageModePrivate;
            id<MTLTexture> priv = [dev newTextureWithDescriptor:pd];
            const NSUInteger bpr = (n * (f16 ? 8 : 4) + 255) & ~(NSUInteger)255;
            id<MTLBuffer> out = [dev newBufferWithLength:bpr * n options:MTLResourceStorageModeShared];
            if (!priv || !out) {
                plj110nmv2_log("DBG selftest rt-private fmt=%lu %lu: allocation failed", (unsigned long)f, (unsigned long)n);
                continue;
            }
            memset(out.contents, 0x5a, bpr * n);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = priv;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pf];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:priv sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(n, n, 1)
                       toBuffer:out destinationOffset:0 destinationBytesPerRow:bpr destinationBytesPerImage:bpr * n];
            [bl endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            PLJ110NMV2DbgSample s = plj110nmv2_dbg_sample((const uint8_t *)out.contents, bpr, (uint32_t)n, (uint32_t)n, 0xff00ff00u, f16);
            snprintf(name, sizeof name, "rt-private-%s-%lu-blit", f16 ? "rgba16f" : "bgra8", (unsigned long)n);
            plj110nmv2_log("DBG selftest %s %s status=%ld err=%s match=%u/256 center=%08x quarter=%08x nonzero=%u opaque=%u",
                       name, s.match == 256 ? "PASS" : "FAIL", (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "-",
                       s.match, s.center, s.quarter, s.nonzero, s.opaque);
            snprintf(name, sizeof name, "rt-private-%s-%lu-sample", f16 ? "rgba16f" : "bgra8", (unsigned long)n);
            if (pSample) plj110nmv2_dbg_selftest_one(dev, q, name, bufTex(), pSample, false, nil, 0xff00ff00u, priv, smp);
        }
    }
    // RGBA16F IOSurface targets (pass#37: 'RGhA', 8 bytes per pixel).
    NSDictionary *hp = @{(id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @64, (id)kIOSurfaceBytesPerElement: @8,
                         (id)kIOSurfaceBytesPerRow: @512, (id)kIOSurfacePixelFormat: @((uint32_t)'RGhA')};
    MTLTextureDescriptor *hd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:64 height:64 mipmapped:NO];
    hd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    auto halfSurface = [&]() -> id<MTLTexture> {
        IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)hp);
        if (!surf) { plj110nmv2_log("DBG selftest: RGhA IOSurfaceCreate failed"); return nil; }
        id<MTLTexture> t = [dev newTextureWithDescriptor:hd iosurface:surf plane:0];
        CFRelease(surf);
        return t;
    };
    id<MTLRenderPipelineState> pH = pipe(@"st_vs", @"st_fs", MTLPixelFormatRGBA16Float, MTLPixelFormatInvalid);
    plj110nmv2_dbg_selftest_one(dev, q, "clear-iosurface-rgba16f", halfSurface(), nil, false, nil, 0xff0000ffu);
    if (pH) plj110nmv2_dbg_selftest_one(dev, q, "draw-iosurface-rgba16f", halfSurface(), pH, false, nil, 0xff00ff00u);
    // Shader depth, then a depth-tested colour draw (pass#37 coverage -> image). Depth clears to 0, colour to blue.
    // Draw 1 writes red and depth 0.75 from the shader (ALWAYS, write). Draw 2 writes green at z=0 with LESS.
    // Green: the shader depth reached the depth buffer. Red: it did not (0 < 0 fails). Blue: neither draw wrote colour.
    MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
    dw.depthCompareFunction = MTLCompareFunctionAlways;
    dw.depthWriteEnabled = YES;
    MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
    dt.depthCompareFunction = MTLCompareFunctionLess;
    dt.depthWriteEnabled = NO;
    id<MTLDepthStencilState> sW = [dev newDepthStencilStateWithDescriptor:dw];
    id<MTLDepthStencilState> sT = [dev newDepthStencilStateWithDescriptor:dt];
    MTLTextureDescriptor *zd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
    zd.usage = MTLTextureUsageRenderTarget;
    zd.storageMode = MTLStorageModePrivate;
    for (int half = 0; half < 2; ++half) {
        const MTLPixelFormat cf = half ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> p1 = pipe(@"st_vs", @"st_fsd", cf, MTLPixelFormatDepth32Float);
        id<MTLRenderPipelineState> p2 = pipe(@"st_vs", @"st_fs", cf, MTLPixelFormatDepth32Float);
        id<MTLTexture> target = half ? halfSurface() : bufTex();
        id<MTLTexture> z = [dev newTextureWithDescriptor:zd];
        if (!p1 || !p2 || !target || !z || !sW || !sT) {
            plj110nmv2_log("DBG selftest shader-depth setup failed half=%d", half);
            continue;
        }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
        rp.depthAttachment.texture = z;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 0.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:p1];
        [e setDepthStencilState:sW];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e setRenderPipelineState:p2];
        [e setDepthStencilState:sT];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        PLJ110NMV2DbgSample s = {};
        const char *how = "?";
        const bool ok = plj110nmv2_dbg_read(target, 0xff00ff00u, &s, &how);
        plj110nmv2_log("DBG selftest shader-depth-%s %s status=%ld err=%s via=%s ok=%d match=%u/256 center=%08x quarter=%08x nonzero=%u",
                   half ? "iosurface-rgba16f" : "bgra8", ok && s.match == 256 ? "PASS" : "FAIL", (long)cb.status,
                   cb.error ? cb.error.localizedDescription.UTF8String : "-", how, ok ? 1 : 0, s.match, s.center, s.quarter, s.nonzero);
    }
}

extern "C" void plj110nmv2_selftest_draw(id<MTLDevice> dev) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kPLJ110DbgShaders options:nil error:&err];
    if (!lib) { plj110nmv2_log("DBG selftest: library failed: %s", err.localizedDescription.UTF8String); }
    id<MTLRenderPipelineState> pso = nil, psoB = nil, psoE = nil;
    if (lib) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"st_vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"st_fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pso) plj110nmv2_log("DBG selftest: pipeline st_vs/st_fs failed: %s", err.localizedDescription.UTF8String);
        pd.vertexFunction = [lib newFunctionWithName:@"st_vsb"];
        pd.fragmentFunction = [lib newFunctionWithName:@"st_fsb"];
        psoB = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!psoB) plj110nmv2_log("DBG selftest: pipeline st_vsb/st_fsb failed: %s", err.localizedDescription.UTF8String);
        pd.vertexFunction = [lib newFunctionWithName:@"st_vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"st_fse"];
        psoE = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!psoE) plj110nmv2_log("DBG selftest: pipeline st_vs/st_fse failed: %s", err.localizedDescription.UTF8String);
    }
    id<MTLCommandQueue> q = [dev newCommandQueue];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    auto bufTex = [&]() -> id<MTLTexture> {
        id<MTLBuffer> b = [dev newBufferWithLength:256 * 64 options:MTLResourceStorageModeShared];
        memset(b.contents, 0x5a, 256 * 64);
        return [b newTextureWithDescriptor:td offset:0 bytesPerRow:256];
    };
    plj110nmv2_dbg_selftest_one(dev, q, "clear", bufTex(), nil, false, nil, 0xffff0000u);
    id<MTLTexture> drawTarget = bufTex();
    if (pso) plj110nmv2_dbg_selftest_one(dev, q, "draw", drawTarget, pso, false, nil, 0xff00ff00u);
    if (psoB) plj110nmv2_dbg_selftest_one(dev, q, "draw-bytes", bufTex(), psoB, true, nil, 0xffffff00u);
    if (psoE) plj110nmv2_dbg_selftest_one(dev, q, "draw-early", drawTarget, psoE, false, nil, 0xff00ff00u);
    if (pso && psoE) {
        // Repeat in reverse order on the same target so a first-use result is visible in the serial log.
        plj110nmv2_dbg_selftest_one(dev, q, "draw-early-repeat", drawTarget, psoE, false, nil, 0xff00ff00u);
        plj110nmv2_dbg_selftest_one(dev, q, "draw-repeat", drawTarget, pso, false, nil, 0xff00ff00u);
        auto *a = ((PLJ110NMV2RenderPipelineState *)pso)->_fs;
        auto *b = ((PLJ110NMV2RenderPipelineState *)psoE)->_fs;
        PLJ110NMV2State *st = plj110nmv2_state(dev);
        int32_t rc = plj110nm_debug_fragment_pc_swap(st->_dev, a->_handle, b->_handle, 1);
        plj110nmv2_log("DBG selftest fragment-PC exchange rc=%d %s", rc, rc == PLJ110NM_OK ? "" : plj110nmv2_last_error(st).UTF8String);
        if (rc == PLJ110NM_OK) {
            plj110nmv2_dbg_selftest_one(dev, q, "draw-spd-a-code-b", drawTarget, pso, false, nil, 0xff00ff00u);
            plj110nmv2_dbg_selftest_one(dev, q, "draw-spd-b-code-a", drawTarget, psoE, false, nil, 0xff00ff00u);
            rc = plj110nm_debug_fragment_pc_swap(st->_dev, a->_handle, b->_handle, 0);
            plj110nmv2_log("DBG selftest fragment-PC restore rc=%d %s", rc, rc == PLJ110NM_OK ? "" : plj110nmv2_last_error(st).UTF8String);
            if (rc != PLJ110NM_OK) return;
            plj110nmv2_dbg_selftest_one(dev, q, "draw-spd-a-code-a-restored", drawTarget, pso, false, nil, 0xff00ff00u);
            plj110nmv2_dbg_selftest_one(dev, q, "draw-spd-b-code-b-restored", drawTarget, psoE, false, nil, 0xff00ff00u);
        }

        // A separate VS writes the same clip-space values to a shared probe before returning them to IDVS.
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct V { float4 p [[position]]; };\n"
            "vertex V st_vsp(uint vid [[vertex_id]], device float4 *probe [[buffer(0)]]) { "
            "float2 q[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) }; "
            "uint i = min(vid, 2u); V o; o.p = float4(q[i], 0.0, 1.0); probe[i] = o.p; return o; }\n";
        id<MTLLibrary> probeLib = [dev newLibraryWithSource:source options:nil error:&err];
        id<MTLFunction> positionVS = [probeLib newFunctionWithName:@"st_vsp"];
        id<MTLBuffer> positions = [dev newBufferWithLength:48 options:MTLResourceStorageModeShared];
        if (positionVS && positions.contents) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = positionVS;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            for (NSString *fragment in @[@"st_fs", @"st_fse"]) {
                pd.fragmentFunction = [lib newFunctionWithName:fragment];
                id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
                const char *name = [fragment isEqualToString:@"st_fs"] ? "draw-position-a" : "draw-position-b";
                if (p) plj110nmv2_dbg_selftest_one(dev, q, name, drawTarget, p, false, nil, 0xff00ff00u, nil, nil, positions);
                else plj110nmv2_log("DBG selftest %s pipeline failed: %s", name, err.localizedDescription.UTF8String);
            }
        } else {
            plj110nmv2_log("DBG selftest position probe setup failed: %s", err.localizedDescription.UTF8String);
        }
    }
    if (lib) {
        // Varyings and texture sources. Sources hold green (BGRA 0xff00ff00) everywhere, so any texel is right.
        auto mk = [&](NSString *fs) -> id<MTLRenderPipelineState> {
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = [lib newFunctionWithName:@"st_vsv"];
            d.fragmentFunction = [lib newFunctionWithName:fs];
            d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            NSError *e2 = nil;
            id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&e2];
            if (!p) plj110nmv2_log("DBG selftest: pipeline st_vsv/%s failed: %s", fs.UTF8String, e2.localizedDescription.UTF8String);
            return p;
        };
        id<MTLRenderPipelineState> pV = mk(@"st_fsv"), pT = mk(@"st_fst"), pR = mk(@"st_fsr"), pTV = mk(@"st_fstv");
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        MTLTextureDescriptor *sdsc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        sdsc.usage = MTLTextureUsageShaderRead;
        sdsc.storageMode = MTLStorageModeShared;
        id<MTLBuffer> gb = [dev newBufferWithLength:256 * 64 options:MTLResourceStorageModeShared];
        for (unsigned i = 0; i < 64 * 64; i++) ((uint32_t *)gb.contents)[i] = 0xff00ff00u;
        id<MTLTexture> srcBuf = [gb newTextureWithDescriptor:sdsc offset:0 bytesPerRow:256];
        id<MTLTexture> srcShared = [dev newTextureWithDescriptor:sdsc];
        [srcShared replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:gb.contents bytesPerRow:256];
        MTLTextureDescriptor *pdsc = [sdsc copy];
        pdsc.storageMode = MTLStorageModePrivate;
        id<MTLTexture> srcPriv = [dev newTextureWithDescriptor:pdsc];
        {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromBuffer:gb sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:256 * 64 sourceSize:MTLSizeMake(64, 64, 1)
                     toTexture:srcPriv destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [bl endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            plj110nmv2_log("DBG selftest: private source upload status=%ld", (long)cb.status);
        }
        NSDictionary *sp = @{(id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @64, (id)kIOSurfaceBytesPerElement: @4,
                             (id)kIOSurfaceBytesPerRow: @256, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')};
        IOSurfaceRef ss = IOSurfaceCreate((__bridge CFDictionaryRef)sp);
        id<MTLTexture> srcSurf = nil;
        if (ss) {
            IOSurfaceLock(ss, 0, NULL);
            uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(ss);
            size_t bpr = IOSurfaceGetBytesPerRow(ss);
            for (unsigned y = 0; y < 64; y++) for (unsigned x = 0; x < 64; x++) ((uint32_t *)(base + y * bpr))[x] = 0xff00ff00u;
            IOSurfaceUnlock(ss, 0, NULL);
            srcSurf = [dev newTextureWithDescriptor:sdsc iosurface:ss plane:0];
        }
        if (pV) plj110nmv2_dbg_selftest_one(dev, q, "varying", bufTex(), pV, false, nil, 0xff00ff00u);
        if (pT) plj110nmv2_dbg_selftest_one(dev, q, "tex-buffer", bufTex(), pT, false, nil, 0xff00ff00u, srcBuf, smp);
        if (pR) plj110nmv2_dbg_selftest_one(dev, q, "read-buffer", bufTex(), pR, false, nil, 0xff00ff00u, srcBuf, nil);
        if (pTV) plj110nmv2_dbg_selftest_one(dev, q, "tex-buffer-uv", bufTex(), pTV, false, nil, 0xff00ff00u, srcBuf, smp);
        if (pT) plj110nmv2_dbg_selftest_one(dev, q, "tex-shared", bufTex(), pT, false, nil, 0xff00ff00u, srcShared, smp);
        if (pT) plj110nmv2_dbg_selftest_one(dev, q, "tex-private", bufTex(), pT, false, nil, 0xff00ff00u, srcPriv, smp);
        if (pR) plj110nmv2_dbg_selftest_one(dev, q, "read-private", bufTex(), pR, false, nil, 0xff00ff00u, srcPriv, nil);
        if (pT && srcSurf) plj110nmv2_dbg_selftest_one(dev, q, "tex-iosurface", bufTex(), pT, false, nil, 0xff00ff00u, srcSurf, smp);
        if (pTV && srcSurf) plj110nmv2_dbg_selftest_one(dev, q, "tex-iosurface-uv", bufTex(), pTV, false, nil, 0xff00ff00u, srcSurf, smp);
        if (ss) CFRelease(ss);
    }
    if (pso) {
        // The private-texture blit runs before the IOSurface draw, which lost the device in 530.
        MTLTextureDescriptor *pd2 = [td copy];
        pd2.storageMode = MTLStorageModePrivate;
        id<MTLTexture> priv = [dev newTextureWithDescriptor:pd2];
        id<MTLBuffer> out = [dev newBufferWithLength:256 * 64 options:MTLResourceStorageModeShared];
        memset(out.contents, 0x5a, 256 * 64);
        plj110nmv2_dbg_selftest_one(dev, q, "draw-private-blit", priv, pso, false, out, 0xff00ff00u);
        NSDictionary *props = @{(id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @64, (id)kIOSurfaceBytesPerElement: @4,
                                (id)kIOSurfaceBytesPerRow: @256, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')};
        IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        id<MTLTexture> st = surf ? [dev newTextureWithDescriptor:td iosurface:surf plane:0] : nil;
        if (!surf) plj110nmv2_log("DBG selftest: IOSurfaceCreate failed");
        plj110nmv2_dbg_selftest_one(dev, q, "draw-iosurface", st, pso, false, nil, 0xff00ff00u);
        if (surf) CFRelease(surf);
    }
    if (lib) plj110nmv2_selftest_icon_chain(dev, q, lib, bufTex);
}

// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2: indirect command buffers (MTLIndirectCommandBuffer).
//
// Real implementation, CPU-encoded form: each indirect command is materialized once
// at encode time into a fragment of the command_batch wire format (the same
// commands/payloads/tokens the direct encoders record; core in
// PLJ110NMV2IndirectCore.h, host-tested by tools/tests/test_icb_host.cpp).
// executeCommandsInBuffer:withRange: splices the range's fragments into the
// executing pass in slot order, so the planner and GPU run exactly the stream
// direct encoding would have produced, while the per-frame CPU cost drops from
// re-encoding every setter/draw to a memcpy-class splice (quantified by
// test_icb_host --bench). optimizeIndirectCommandBuffer:withRange: pre-merges a
// range into one blob fragment (payloads concatenated, resource tokens deduped)
// so repeated executes of that range are a single bulk append.
//
// Honest limits (counted refusals, never silent drops):
//  - GPU-encoded ICBs are not supported: a kernel writing commands through an
//    argument buffer (setIndirectCommandBuffer:atIndex: refuses in
//    PLJ110NMV2ArgumentEncoder.mm) and executeCommandsInBuffer:indirectBuffer:
//    (execution range read from GPU memory) refuse. Mali CSF has no
//    GPU-interpreted Metal command stream on this line; claiming it would fake it.
//  - Tessellation patch commands, stage-in regions, dynamic attribute stride and
//    ray-tracing ICBs refuse, matching the rest of the line.
//  - Blit reset/copy/optimize apply at encode time, not in GPU stream order.
//    Metal already forbids modifying an ICB while a command buffer using it is in
//    flight, so encode-time application is indistinguishable for valid programs.
#import "PLJ110NMV2Internal.h"
#include "PLJ110NMV2Completion.h"
#include "PLJ110NMV2IndirectCore.h"
#include <atomic>
#include <math.h>
#include <memory>
#include <mutex>
#include <string.h>
#include <vector>

static_assert(sizeof(plj110nmv2::ICBCmd) == sizeof(PLJ110NmCommand), "ICBCmd layout");
static_assert(offsetof(plj110nmv2::ICBCmd, payload_offset) == offsetof(PLJ110NmCommand, payload_offset), "ICBCmd layout");
static_assert(sizeof(plj110nmv2::ICBToken) == sizeof(PLJ110NmResourceToken), "ICBToken layout");
static_assert(offsetof(plj110nmv2::ICBToken, kind) == offsetof(PLJ110NmResourceToken, kind), "ICBToken layout");

static std::atomic<uint64_t> g_icb_created{0}, g_icb_refused{0}, g_icb_executes{0}, g_icb_commands{0},
    g_icb_blob_executes{0}, g_icb_optimizes{0}, g_icb_encode_errors{0};
static std::atomic<uint64_t> g_icb_gpu_ids{0x4943420000000000ull};  // "ICB" tag + counter

static void plj110nmv2_icb_refuse_log(const char *what) {
    uint64_t n = ++g_icb_refused;
    if (n <= 16 || n % 256 == 0) plj110nmv2_log("indirect command buffer refusal total=%llu: %s", (unsigned long long)n, what);
}

// ---------------------------------------------------------------------------------------------
// Slot: one indirect command. The fragment is immutable once materialized and shared
// (copy shares it); keep holds every object the fragment names, so referenced
// pipelines/buffers stay alive while the ICB can still execute them.

@interface PLJ110NMV2ICBSlot : NSObject {
@public
    std::shared_ptr<const plj110nmv2::ICBFragment> _fragment;  // nil: empty / reset
    NSMutableSet *_keep;
    NSString *_error;   // encode error, surfaced (and counted) at execute
    __weak id _command;  // cached indirect command object (weak: it retains the ICB)
}
@end
@implementation PLJ110NMV2ICBSlot
@end

@interface PLJ110NMV2IndirectCommandBuffer : PLJ110NMV2Object <MTLIndirectCommandBuffer> {
@public
    MTLIndirectCommandBufferDescriptor *_desc;  // copied at creation
    NSUInteger _maxCount;
    MTLResourceOptions _options;
    uint64_t _gpuID;
    BOOL _compute;  // commandTypes are dispatch types (vs draw types)
    std::mutex _lock;
    NSMutableArray<PLJ110NMV2ICBSlot *> *_slots;
    uint64_t _generation;  // bumped on any slot change; invalidates the blob cache
    std::shared_ptr<const plj110nmv2::ICBFragment> _blob;
    NSArray *_blobKeep;  // unique objects the blob names; nested into a recording's keep set as one entry
    NSRange _blobRange;
    uint64_t _blobGeneration;
}
- (BOOL)plj110nmv2_rangeValid:(NSRange)range;
@end

// Materializes a scratch recording into a fragment. The recorder's tokens become the
// fragment's; masks/pipeline flag are filled by the caller.
static std::shared_ptr<const plj110nmv2::ICBFragment> plj110nmv2_icb_fragment(PLJ110NmRecorder *r, plj110nmv2::ICBFragment &&meta) {
    auto f = std::make_shared<plj110nmv2::ICBFragment>(std::move(meta));
    f->cmds.assign((const plj110nmv2::ICBCmd *)r->cmds, (const plj110nmv2::ICBCmd *)r->cmds + r->cmd_count);
    f->payload.assign(r->payload, r->payload + r->payload_bytes);
    f->tokens.assign((const plj110nmv2::ICBToken *)r->resources, (const plj110nmv2::ICBToken *)r->resources + r->resource_count);
    return f;
}

// Records one buffer binding exactly as the direct encoders do (bindBuffer in
// PLJ110NMV2Encoders.mm). False: foreign/memoryless buffer (no token to name).
static bool plj110nmv2_icb_bind_buffer(PLJ110NmRecorder *r, id<MTLBuffer> buffer, NSUInteger offset,
                                       NSUInteger index, uint32_t stage, NSMutableSet *keep) {
    PLJ110NmBindPayload p;
    memset(&p, 0, sizeof p);
    p.stage = stage;
    p.kind = PLJ110NM_BIND_KIND_BUFFER;
    p.index = (uint32_t)index;
    p.resource = plj110nmv2_token(buffer);
    if (buffer && !p.resource.id) return false;
    p.offset = offset;
    uint64_t len = buffer ? buffer.length : 0;
    p.length = len > offset ? len - offset : 0;
    p.lod_min = NAN;
    p.lod_max = NAN;
    if (p.resource.id) plj110nm_rec_use(r, p.resource);
    if (buffer) [keep addObject:buffer];
    return plj110nm_rec_push(r, PLJ110NM_OPCODE_SET_BINDINGS, &p, sizeof p) != NULL;
}

// ---------------------------------------------------------------------------------------------
// Indirect render command: pending state in the command object, materialized into the
// slot on each draw (last draw wins, as in Metal).

@interface PLJ110NMV2IndirectRenderCommand : NSObject <MTLIndirectRenderCommand> {
@public
    PLJ110NMV2IndirectCommandBuffer *_icb;  // retained: the command keeps its ICB alive
    NSUInteger _index;
    PLJ110NMV2RenderPipelineState *_pipeline;
    id<MTLBuffer> _vertexBuffers[31];
    NSUInteger _vertexOffsets[31];
    uint32_t _vertexSet;
    id<MTLBuffer> _fragmentBuffers[31];
    NSUInteger _fragmentOffsets[31];
    uint32_t _fragmentSet;
    NSString *_error;
}
@end

@interface PLJ110NMV2IndirectRenderCommand ()
- (void)fail:(NSString *)why;
- (void)clearSlot;
- (void)materialize:(void (^)(PLJ110NmRecorder *r, NSMutableSet *keep))appendDraw;
@end

@implementation PLJ110NMV2IndirectRenderCommand
- (void)fail:(NSString *)why {
    if (!_error) {
        _error = why;
        ++g_icb_encode_errors;
        plj110nmv2_log("indirect render command encode error: %s", why.UTF8String);
    }
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {
    if (_icb->_desc.inheritPipelineState) { [self fail:@"setRenderPipelineState: on an inheritPipelineState ICB"]; return; }
    if (![(id)state isKindOfClass:[PLJ110NMV2RenderPipelineState class]]) { [self fail:@"foreign or nil render pipeline state in ICB"]; return; }
    _pipeline = (PLJ110NMV2RenderPipelineState *)state;
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index vertex:(BOOL)vertex {
    if (_icb->_desc.inheritBuffers) { [self fail:@"setVertex/FragmentBuffer: on an inheritBuffers ICB"]; return; }
    NSUInteger maxBind = vertex ? _icb->_desc.maxVertexBufferBindCount : _icb->_desc.maxFragmentBufferBindCount;
    if (index >= 31 || (maxBind && index >= maxBind)) {
        [self fail:[NSString stringWithFormat:@"ICB buffer index %lu past max%@BufferBindCount %lu",
                    (unsigned long)index, vertex ? @"Vertex" : @"Fragment", (unsigned long)maxBind]];
        return;
    }
    if (buffer && ![(id)buffer isKindOfClass:[PLJ110NMV2Buffer class]]) { [self fail:@"foreign buffer in ICB"]; return; }
    if (vertex) {
        _vertexBuffers[index] = buffer;
        _vertexOffsets[index] = offset;
        _vertexSet |= 1u << index;
    } else {
        _fragmentBuffers[index] = buffer;
        _fragmentOffsets[index] = offset;
        _fragmentSet |= 1u << index;
    }
}
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self setBuffer:b offset:o atIndex:i vertex:YES]; }
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self setBuffer:b offset:o atIndex:i vertex:NO]; }
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)s atIndex:(NSUInteger)i {
    [self fail:@"dynamic attribute stride in ICB is not supported"];
}
- (void)drawPatches:(NSUInteger)n patchStart:(NSUInteger)s patchCount:(NSUInteger)c patchIndexBuffer:(id<MTLBuffer>)pib
    patchIndexBufferOffset:(NSUInteger)po instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi
    tessellationFactorBuffer:(id<MTLBuffer>)b tessellationFactorBufferOffset:(NSUInteger)o
    tessellationFactorBufferInstanceStride:(NSUInteger)is {
    [self fail:@"tessellation in ICB is not supported"];
}
- (void)drawIndexedPatches:(NSUInteger)n patchStart:(NSUInteger)s patchCount:(NSUInteger)c patchIndexBuffer:(id<MTLBuffer>)pib
    patchIndexBufferOffset:(NSUInteger)po controlPointIndexBuffer:(id<MTLBuffer>)cib controlPointIndexBufferOffset:(NSUInteger)co
    instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi tessellationFactorBuffer:(id<MTLBuffer>)b
    tessellationFactorBufferOffset:(NSUInteger)o tessellationFactorBufferInstanceStride:(NSUInteger)is {
    [self fail:@"tessellation in ICB is not supported"];
}
// Shared materialization for draw / drawIndexed. drawPayload is appended last.
- (void)materialize:(void (^)(PLJ110NmRecorder *r, NSMutableSet *keep))appendDraw {
    PLJ110NMV2IndirectCommandBuffer *icb = _icb;
    std::lock_guard<std::mutex> g(icb->_lock);
    PLJ110NMV2ICBSlot *slot = icb->_slots[_index];
    slot->_fragment = nullptr;
    slot->_keep = nil;
    slot->_error = _error;
    icb->_generation++;
    if (_error) return;
    if (!_icb->_desc.inheritPipelineState && !_pipeline) {
        slot->_error = @"indirect draw without a render pipeline state";
        ++g_icb_encode_errors;
        return;
    }
    PLJ110NmRecorder r;
    plj110nm_rec_init(&r);
    NSMutableSet *keep = [NSMutableSet set];
    plj110nmv2::ICBFragment meta;
    bool ok = true;
    if (_pipeline && !_icb->_desc.inheritPipelineState) {
        PLJ110NmBindPipelinePayload p = {_pipeline->_pipeline};
        ok = plj110nm_rec_push(&r, PLJ110NM_OPCODE_BIND_RENDER_PIPELINE, &p, sizeof p) != NULL;
        meta.pipeline_bound = true;
        [keep addObject:_pipeline];
    }
    for (uint32_t i = 0; ok && i < 31; ++i) {
        if (_vertexSet & (1u << i)) {
            ok = plj110nmv2_icb_bind_buffer(&r, _vertexBuffers[i], _vertexOffsets[i], i, PLJ110NM_BIND_STAGE_VERTEX, keep);
            meta.vertex_mask |= 1u << i;
        }
        if (ok && (_fragmentSet & (1u << i))) {
            ok = plj110nmv2_icb_bind_buffer(&r, _fragmentBuffers[i], _fragmentOffsets[i], i, PLJ110NM_BIND_STAGE_FRAGMENT, keep);
            meta.fragment_mask |= 1u << i;
        }
    }
    if (ok) appendDraw(&r, keep);
    if (!ok || r.error != PLJ110NM_OK) {
        slot->_error = @"indirect draw could not be recorded (foreign resource or recorder limit)";
        ++g_icb_encode_errors;
    } else {
        slot->_fragment = plj110nmv2_icb_fragment(&r, std::move(meta));
        slot->_keep = keep;
    }
    plj110nm_rec_free(&r);
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c
         instanceCount:(NSUInteger)n baseInstance:(NSUInteger)b {
    if (!(_icb->_desc.commandTypes & MTLIndirectCommandTypeDraw)) { [self fail:@"drawPrimitives: on an ICB without MTLIndirectCommandTypeDraw"]; }
    if (!c || !n) { [self clearSlot]; return; }  // zero-count draw: empty command, pending state kept
    [self materialize:^(PLJ110NmRecorder *r, NSMutableSet *keep) {
        PLJ110NmDrawPayload p;
        memset(&p, 0, sizeof p);
        p.primitive = (uint32_t)t;
        p.vertex_start = (uint32_t)s;
        p.vertex_count = (uint32_t)c;
        p.instance_count = (uint32_t)n;
        p.base_instance = (uint32_t)b;
        plj110nm_rec_push(r, PLJ110NM_OPCODE_DRAW, &p, sizeof p);
    }];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)c indexType:(MTLIndexType)it
                  indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)n
                   baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
    if (!(_icb->_desc.commandTypes & MTLIndirectCommandTypeDrawIndexed)) { [self fail:@"drawIndexedPrimitives: on an ICB without MTLIndirectCommandTypeDrawIndexed"]; }
    if (!c || !n) { [self clearSlot]; return; }
    if (!ib || ![(id)ib isKindOfClass:[PLJ110NMV2Buffer class]]) { [self fail:@"indexed indirect draw without a valid index buffer"]; }
    [self materialize:^(PLJ110NmRecorder *r, NSMutableSet *keep) {
        PLJ110NmDrawIndexedPayload p;
        memset(&p, 0, sizeof p);
        p.primitive = (uint32_t)t;
        p.index_type = (uint32_t)it;
        p.index_buffer = plj110nmv2_token(ib);
        p.index_offset = o;
        p.index_count = (uint32_t)c;
        p.instance_count = (uint32_t)n;
        p.base_vertex = (int32_t)bv;
        p.base_instance = (uint32_t)bi;
        if (p.index_buffer.id) plj110nm_rec_use(r, p.index_buffer);
        [keep addObject:ib];
        plj110nm_rec_push(r, PLJ110NM_OPCODE_DRAW_INDEXED, &p, sizeof p);
    }];
}
- (void)clearSlot {
    std::lock_guard<std::mutex> g(_icb->_lock);
    PLJ110NMV2ICBSlot *slot = _icb->_slots[_index];
    slot->_fragment = nullptr;
    slot->_keep = nil;
    slot->_error = _error;
    _icb->_generation++;
}
- (void)reset {
    _pipeline = nil;
    _vertexSet = _fragmentSet = 0;
    for (int i = 0; i < 31; ++i) _vertexBuffers[i] = _fragmentBuffers[i] = nil;
    _error = nil;
    std::lock_guard<std::mutex> g(_icb->_lock);
    PLJ110NMV2ICBSlot *slot = _icb->_slots[_index];
    slot->_fragment = nullptr;
    slot->_keep = nil;
    slot->_error = nil;
    _icb->_generation++;
}
@end

// ---------------------------------------------------------------------------------------------
// Indirect compute command.

@interface PLJ110NMV2IndirectComputeCommand : NSObject <MTLIndirectComputeCommand> {
@public
    PLJ110NMV2IndirectCommandBuffer *_icb;
    NSUInteger _index;
    PLJ110NMV2ComputePipelineState *_pipeline;
    id<MTLBuffer> _kernelBuffers[31];
    NSUInteger _kernelOffsets[31];
    uint32_t _kernelSet;
    uint32_t _tgMemLength[31];
    uint32_t _tgMemSet;
    BOOL _barrier;
    NSUInteger _imageblockWidth, _imageblockHeight;
    NSString *_error;
}
@end

@interface PLJ110NMV2IndirectComputeCommand ()
- (void)fail:(NSString *)why;
- (void)dispatch:(MTLSize)groups threads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg threaded:(BOOL)threaded;
@end

@implementation PLJ110NMV2IndirectComputeCommand
- (void)fail:(NSString *)why {
    if (!_error) {
        _error = why;
        ++g_icb_encode_errors;
        plj110nmv2_log("indirect compute command encode error: %s", why.UTF8String);
    }
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
    if (_icb->_desc.inheritPipelineState) { [self fail:@"setComputePipelineState: on an inheritPipelineState ICB"]; return; }
    if (![(id)state isKindOfClass:[PLJ110NMV2ComputePipelineState class]]) { [self fail:@"foreign or nil compute pipeline state in ICB"]; return; }
    _pipeline = (PLJ110NMV2ComputePipelineState *)state;
}
- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_icb->_desc.inheritBuffers) { [self fail:@"setKernelBuffer: on an inheritBuffers ICB"]; return; }
    NSUInteger maxBind = _icb->_desc.maxKernelBufferBindCount;
    if (index >= 31 || (maxBind && index >= maxBind)) {
        [self fail:[NSString stringWithFormat:@"ICB kernel buffer index %lu past maxKernelBufferBindCount %lu",
                    (unsigned long)index, (unsigned long)maxBind]];
        return;
    }
    if (buffer && ![(id)buffer isKindOfClass:[PLJ110NMV2Buffer class]]) { [self fail:@"foreign buffer in ICB"]; return; }
    _kernelBuffers[index] = buffer;
    _kernelOffsets[index] = offset;
    _kernelSet |= 1u << index;
}
- (void)setKernelBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)s atIndex:(NSUInteger)i {
    [self fail:@"dynamic attribute stride in ICB is not supported"];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    NSUInteger maxBind = [_icb->_desc respondsToSelector:@selector(maxKernelThreadgroupMemoryBindCount)]
        ? ((NSUInteger (*)(id, SEL))objc_msgSend)(_icb->_desc, @selector(maxKernelThreadgroupMemoryBindCount)) : 31;
    if (index >= 31 || (maxBind && index >= maxBind)) { [self fail:@"ICB threadgroup memory index past maxKernelThreadgroupMemoryBindCount"]; return; }
    _tgMemLength[index] = (uint32_t)((length + 15) & ~(NSUInteger)15);  // Metal: multiple of 16
    _tgMemSet |= 1u << index;
}
- (void)setBarrier { _barrier = YES; }
- (void)clearBarrier { _barrier = NO; }
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h {
    if (w > 1024 || h > 1024 || ((w == 0) != (h == 0))) { [self fail:@"invalid imageblock dimensions in ICB"]; return; }
    _imageblockWidth = w;
    _imageblockHeight = h;
}
- (void)setStageInRegion:(MTLRegion)region { [self fail:@"compute stage-in in ICB is not supported"]; }
- (void)dispatch:(MTLSize)groups threads:(MTLSize)grid threadsPerThreadgroup:(MTLSize)tg threaded:(BOOL)threaded {
    MTLIndirectCommandType need = threaded ? MTLIndirectCommandTypeConcurrentDispatchThreads
                                           : MTLIndirectCommandTypeConcurrentDispatch;
    if (!(_icb->_desc.commandTypes & need)) {
        [self fail:threaded ? @"concurrentDispatchThreads: on an ICB without MTLIndirectCommandTypeConcurrentDispatchThreads"
                            : @"concurrentDispatchThreadgroups: on an ICB without MTLIndirectCommandTypeConcurrentDispatch"];
    }
    if (!_icb->_desc.inheritPipelineState && !_pipeline) [self fail:@"indirect dispatch without a compute pipeline state"];
    if (_pipeline) {
        NSUInteger n = tg.width * tg.height * tg.depth;
        if (!n || n > _pipeline->_maxThreads)
            [self fail:[NSString stringWithFormat:@"ICB threadsPerThreadgroup %lux%lux%lu exceeds maxTotalThreadsPerThreadgroup %lu",
                        (unsigned long)tg.width, (unsigned long)tg.height, (unsigned long)tg.depth,
                        (unsigned long)_pipeline->_maxThreads]];
    }
    PLJ110NMV2IndirectCommandBuffer *icb = _icb;
    std::lock_guard<std::mutex> g(icb->_lock);
    PLJ110NMV2ICBSlot *slot = icb->_slots[_index];
    slot->_fragment = nullptr;
    slot->_keep = nil;
    slot->_error = _error;
    icb->_generation++;
    if (_error) return;
    if (!groups.width || !groups.height || !groups.depth) return;  // zero dispatch: empty command
    PLJ110NmRecorder r;
    plj110nm_rec_init(&r);
    NSMutableSet *keep = [NSMutableSet set];
    plj110nmv2::ICBFragment meta;
    bool ok = true;
    if (_barrier) {
        PLJ110NmBarrierPayload p = {PLJ110NM_STAGE_MASK_COMPUTE, PLJ110NM_STAGE_MASK_COMPUTE};
        ok = plj110nm_rec_push(&r, PLJ110NM_OPCODE_BARRIER, &p, sizeof p) != NULL;
    }
    if (ok && _pipeline && !_icb->_desc.inheritPipelineState) {
        uint64_t handle = _pipeline->_pipeline;
        if (_pipeline->_imageblockDeferred) {
            // Same deferred-variant path as the direct compute encoder: dimensions
            // are known at ICB encode time, so the variant binds into the fragment.
            NSUInteger w = _imageblockWidth ?: tg.width, h = _imageblockHeight ?: tg.height;
            NSString *why = nil;
            handle = plj110nmv2_imageblock_variant(_pipeline->_device, _pipeline, w, h, tg.width, tg.height, &why);
            if (!handle) {
                slot->_error = [NSString stringWithFormat:@"ICB imageblock variant %lux%lu failed: %@",
                                (unsigned long)w, (unsigned long)h, why];
                ++g_icb_encode_errors;
                plj110nm_rec_free(&r);
                return;
            }
        }
        PLJ110NmBindPipelinePayload p = {handle};
        ok = plj110nm_rec_push(&r, PLJ110NM_OPCODE_BIND_COMPUTE_PIPELINE, &p, sizeof p) != NULL;
        meta.pipeline_bound = true;
        [keep addObject:_pipeline];
    }
    for (uint32_t i = 0; ok && i < 31; ++i) {
        if (_kernelSet & (1u << i)) {
            ok = plj110nmv2_icb_bind_buffer(&r, _kernelBuffers[i], _kernelOffsets[i], i, PLJ110NM_BIND_STAGE_COMPUTE, keep);
            meta.kernel_mask |= 1u << i;
        }
        if (ok && (_tgMemSet & (1u << i))) {
            PLJ110NmThreadgroupMemoryPayload p = {i, _tgMemLength[i]};
            ok = plj110nm_rec_push(&r, PLJ110NM_OPCODE_SET_THREADGROUP_MEMORY, &p, sizeof p) != NULL;
            meta.tgmem_mask |= 1u << i;
        }
    }
    if (ok) {
        PLJ110NmDispatchPayload p;
        memset(&p, 0, sizeof p);
        p.groups[0] = (uint32_t)groups.width;
        p.groups[1] = (uint32_t)groups.height;
        p.groups[2] = (uint32_t)groups.depth;
        p.group_size[0] = (uint32_t)tg.width;
        p.group_size[1] = (uint32_t)tg.height;
        p.group_size[2] = (uint32_t)tg.depth;
        if (threaded) {
            p.grid[0] = (uint32_t)grid.width;
            p.grid[1] = (uint32_t)grid.height;
            p.grid[2] = (uint32_t)grid.depth;
        }
        ok = plj110nm_rec_push(&r, PLJ110NM_OPCODE_DISPATCH, &p, sizeof p) != NULL;
    }
    if (!ok || r.error != PLJ110NM_OK) {
        slot->_error = @"indirect dispatch could not be recorded (foreign resource or recorder limit)";
        ++g_icb_encode_errors;
    } else {
        slot->_fragment = plj110nmv2_icb_fragment(&r, std::move(meta));
        slot->_keep = keep;
    }
    plj110nm_rec_free(&r);
}
- (void)concurrentDispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)tg {
    [self dispatch:groups threads:MTLSizeMake(0, 0, 0) threadsPerThreadgroup:tg threaded:NO];
}
- (void)concurrentDispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tg {
    MTLSize groups = MTLSizeMake(
        tg.width ? (threads.width + tg.width - 1) / tg.width : 0,
        tg.height ? (threads.height + tg.height - 1) / tg.height : 0,
        tg.depth ? (threads.depth + tg.depth - 1) / tg.depth : 0);
    [self dispatch:groups threads:threads threadsPerThreadgroup:tg threaded:YES];
}
- (void)reset {
    _pipeline = nil;
    _kernelSet = _tgMemSet = 0;
    for (int i = 0; i < 31; ++i) _kernelBuffers[i] = nil;
    _barrier = NO;
    _imageblockWidth = _imageblockHeight = 0;
    _error = nil;
    std::lock_guard<std::mutex> g(_icb->_lock);
    PLJ110NMV2ICBSlot *slot = _icb->_slots[_index];
    slot->_fragment = nullptr;
    slot->_keep = nil;
    slot->_error = nil;
    _icb->_generation++;
}
@end

// ---------------------------------------------------------------------------------------------
// The ICB object (MTLResource + MTLIndirectCommandBuffer). No GPU allocation backs it:
// fragments live on the CPU and splice into the executing batch, whose resource tokens
// carry residency/lifetime. size reports the materialized fragment bytes.

@implementation PLJ110NMV2IndirectCommandBuffer
- (BOOL)plj110nmv2_rangeValid:(NSRange)range {
    return range.location <= _maxCount && range.length <= _maxCount - range.location;
}
- (NSUInteger)size {
    std::lock_guard<std::mutex> g(_lock);
    NSUInteger total = 0;
    for (PLJ110NMV2ICBSlot *slot in _slots)
        if (slot->_fragment) total += slot->_fragment->payload.size() + slot->_fragment->cmds.size() * sizeof(plj110nmv2::ICBCmd);
    return total;
}
- (NSUInteger)allocatedSize { return self.size; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _gpuID; return r; }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((_options >> MTLResourceCPUCacheModeShift) & 0xf); }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options >> MTLResourceStorageModeShift) & 0xf); }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)((_options >> MTLResourceHazardTrackingModeShift) & 0x3); }
- (MTLResourceOptions)resourceOptions { return _options; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (void)resetWithRange:(NSRange)range {
    NSString *why = nil;
    if (!plj110nmv2_icb_reset(self, range, &why)) plj110nmv2_icb_refuse_log(why.UTF8String);
}
- (id<MTLIndirectRenderCommand>)indirectRenderCommandAtIndex:(NSUInteger)index {
    if (_compute || index >= _maxCount) {
        plj110nmv2_icb_refuse_log(_compute ? "indirectRenderCommandAtIndex: on a compute ICB"
                                           : "indirectRenderCommandAtIndex: past maxCommandCount");
        return nil;
    }
    std::lock_guard<std::mutex> g(_lock);
    PLJ110NMV2ICBSlot *slot = _slots[index];
    if (!slot->_command) {
        PLJ110NMV2IndirectRenderCommand *c = [PLJ110NMV2IndirectRenderCommand new];
        c->_icb = self;
        c->_index = index;
        slot->_command = c;
    }
    return slot->_command;
}
- (id<MTLIndirectComputeCommand>)indirectComputeCommandAtIndex:(NSUInteger)index {
    if (!_compute || index >= _maxCount) {
        plj110nmv2_icb_refuse_log(!_compute ? "indirectComputeCommandAtIndex: on a render ICB"
                                            : "indirectComputeCommandAtIndex: past maxCommandCount");
        return nil;
    }
    std::lock_guard<std::mutex> g(_lock);
    PLJ110NMV2ICBSlot *slot = _slots[index];
    if (!slot->_command) {
        PLJ110NMV2IndirectComputeCommand *c = [PLJ110NMV2IndirectComputeCommand new];
        c->_icb = self;
        c->_index = index;
        slot->_command = c;
    }
    return slot->_command;
}
@end

// ---------------------------------------------------------------------------------------------
// Device methods (copied onto the dynamic device class with the rest of the template).

@implementation PLJ110NMV2DeviceMethods (IndirectCommandBuffer)
- (BOOL)supportsGFXIndirectCommandBuffers { return YES; }  // CPU-encoded draw/drawIndexed ICBs
- (BOOL)supportsCMPIndirectCommandBuffers { return YES; }  // CPU-encoded concurrent-dispatch ICBs
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)desc
                                                      maxCommandCount:(NSUInteger)maxCount
                                                              options:(MTLResourceOptions)options {
    if (!plj110nmv2_state(self) || !desc || !maxCount || maxCount > (1u << 20)) {
        plj110nmv2_icb_refuse_log("newIndirectCommandBuffer: nil descriptor or maxCommandCount out of range");
        return nil;
    }
    MTLIndirectCommandType types = desc.commandTypes;
    BOOL draw = (types & (MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed)) != 0;
    BOOL dispatch = (types & (MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads)) != 0;
    BOOL patches = (types & (MTLIndirectCommandTypeDrawPatches | MTLIndirectCommandTypeDrawIndexedPatches)) != 0;
    if (patches || !types || (draw && dispatch) || (types & ~(MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed |
            MTLIndirectCommandTypeDrawPatches | MTLIndirectCommandTypeDrawIndexedPatches |
            MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads))) {
        plj110nmv2_icb_refuse_log(patches ? "newIndirectCommandBuffer: tessellation patch commands are not supported"
                                          : "newIndirectCommandBuffer: commandTypes mixes draw and dispatch or is empty");
        return nil;
    }
    if ([desc respondsToSelector:@selector(supportRayTracing)] && desc.supportRayTracing) {
        plj110nmv2_icb_refuse_log("newIndirectCommandBuffer: ray tracing ICBs are not supported");
        return nil;
    }
    if ([desc respondsToSelector:@selector(supportDynamicAttributeStride)] &&
        ((BOOL (*)(id, SEL))objc_msgSend)(desc, @selector(supportDynamicAttributeStride))) {
        plj110nmv2_icb_refuse_log("newIndirectCommandBuffer: dynamic attribute stride is not supported");
        return nil;
    }
    PLJ110NMV2IndirectCommandBuffer *icb = [PLJ110NMV2IndirectCommandBuffer new];
    icb->_device = (id<MTLDevice>)self;
    icb->_desc = [desc copy];
    icb->_maxCount = maxCount;
    icb->_options = options;
    icb->_gpuID = ++g_icb_gpu_ids;
    icb->_compute = dispatch;
    icb->_slots = [NSMutableArray arrayWithCapacity:maxCount];
    for (NSUInteger i = 0; i < maxCount; ++i) [icb->_slots addObject:[PLJ110NMV2ICBSlot new]];
    ++g_icb_created;
    return icb;
}
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)desc
                                                              maxCount:(NSUInteger)maxCount
                                                               options:(MTLResourceOptions)options {
    return [self newIndirectCommandBufferWithDescriptor:desc maxCommandCount:maxCount options:options];
}
@end

// ---------------------------------------------------------------------------------------------
// Encoder entry points (declared in PLJ110NMV2Internal.h).

static PLJ110NMV2IndirectCommandBuffer *plj110nmv2_icb_checked(id icb, NSString **why) {
    if (![icb isKindOfClass:[PLJ110NMV2IndirectCommandBuffer class]]) {
        if (why) *why = @"foreign or nil indirect command buffer";
        return nil;
    }
    return icb;
}

// Names a fragment token in the executing batch, deduped through the recording's
// token cache exactly as the direct encoders dedupe repeated bindings.
static void plj110nmv2_icb_use(PLJ110NMV2Recording *r, const plj110nmv2::ICBToken &t) {
    size_t tidx = (size_t)(t.id & 63u);
    if (r->used_tokens[tidx] == t.id) return;
    r->used_tokens[tidx] = t.id;
    PLJ110NmResourceToken tok;
    memcpy(&tok, &t, sizeof tok);
    plj110nm_rec_use(&r->rec, tok);
}

extern "C" bool plj110nmv2_icb_execute(PLJ110NMV2CommandBuffer *cb, PLJ110NMV2Recording *r, id icbObject,
                                       NSRange range, bool compute, PLJ110NMV2ICBDisturbance *disturb, NSString **why) {
    PLJ110NMV2IndirectCommandBuffer *icb = plj110nmv2_icb_checked(icbObject, why);
    if (!icb) { plj110nmv2_icb_refuse_log("executeCommandsInBuffer: foreign or nil ICB"); return false; }
    if (icb->_device != cb->_device) {
        if (why) *why = @"indirect command buffer from another device";
        plj110nmv2_icb_refuse_log("executeCommandsInBuffer: ICB from another device");
        return false;
    }
    if (icb->_compute != (BOOL)compute) {
        if (why) *why = compute ? @"render ICB executed in a compute encoder" : @"compute ICB executed in a render encoder";
        plj110nmv2_icb_refuse_log("executeCommandsInBuffer: ICB kind does not match the encoder");
        return false;
    }
    if (![icb plj110nmv2_rangeValid:range]) {
        if (why) *why = [NSString stringWithFormat:@"executeCommandsInBuffer: range %lu+%lu past maxCommandCount %lu",
                         (unsigned long)range.location, (unsigned long)range.length, (unsigned long)icb->_maxCount];
        plj110nmv2_icb_refuse_log("executeCommandsInBuffer: range past maxCommandCount");
        return false;
    }
    if (disturb) memset(disturb, 0, sizeof *disturb);
    if (!range.length) return true;
    // Snapshot under the ICB lock; splice unlocked (fragments are immutable).
    std::vector<std::shared_ptr<const plj110nmv2::ICBFragment>> snaps;
    NSMutableArray *snapKeeps = [NSMutableArray array];  // parallel to snaps (NSNull: none)
    std::shared_ptr<const plj110nmv2::ICBFragment> blob;
    NSArray *blobKeep = nil;
    uint64_t snapshotGeneration = 0;
    {
        std::lock_guard<std::mutex> g(icb->_lock);
        snapshotGeneration = icb->_generation;
        if (icb->_blob && icb->_blobGeneration == icb->_generation && NSEqualRanges(icb->_blobRange, range)) {
            blob = icb->_blob;
            blobKeep = icb->_blobKeep;
        } else {
            snaps.reserve(range.length);
            for (NSUInteger i = 0; i < range.length; ++i) {
                PLJ110NMV2ICBSlot *slot = icb->_slots[range.location + i];
                if (slot->_error) {
                    if (why) *why = [NSString stringWithFormat:@"indirect command %lu: %@",
                                     (unsigned long)(range.location + i), slot->_error];
                    plj110nmv2_icb_refuse_log("executeCommandsInBuffer: slot encode error");
                    return false;
                }
                snaps.push_back(slot->_fragment);
                [snapKeeps addObject:slot->_keep ?: [NSNull null]];
            }
        }
    }
    // Repeated execute of a range is the ICB use case, and the per-fragment splice
    // is not cheaper than direct recording (test_icb_host --bench): build the blob
    // on first execute of a non-trivial range and reuse it while the ICB is
    // unchanged, exactly as optimizeIndirectCommandBuffer:withRange: would.
    if (!blob && range.length >= 8) {
        std::vector<const plj110nmv2::ICBFragment *> frags;
        frags.reserve(snaps.size());
        NSMutableSet *keepSet = [NSMutableSet set];
        for (NSUInteger i = 0; i < snaps.size(); ++i) {
            frags.push_back(snaps[i] ? snaps[i].get() : nullptr);
            if (snapKeeps[i] != [NSNull null]) [keepSet unionSet:snapKeeps[i]];
        }
        auto built = std::make_shared<plj110nmv2::ICBFragment>();
        if (plj110nmv2::icb_build_blob(frags.data(), frags.size(), *built)) {
            blob = built;
            blobKeep = keepSet.allObjects;
            std::lock_guard<std::mutex> g(icb->_lock);
            if (icb->_generation == snapshotGeneration) {
                icb->_blob = blob;
                icb->_blobKeep = blobKeep;
                icb->_blobRange = range;
                icb->_blobGeneration = snapshotGeneration;
            }
        }
    }
    // Batch limits are checked before splicing anything, so a refusal never leaves
    // a half-executed range in the recording.
    uint64_t totalCmds = 0, totalPayload = 0, totalTokens = 0;
    if (blob) {
        totalCmds = blob->cmds.size();
        totalPayload = blob->payload.size();
        totalTokens = blob->tokens.size();
    } else {
        for (const auto &f : snaps) {
            if (!f) continue;
            totalCmds += f->cmds.size();
            totalPayload += (f->payload.size() + 7u) & ~(uint64_t)7u;
            totalTokens += f->tokens.size();
        }
    }
    if ((uint64_t)r->rec.cmd_count + totalCmds > PLJ110NM_BATCH_MAX_COMMANDS ||
        (uint64_t)r->rec.payload_bytes + totalPayload > PLJ110NM_BATCH_MAX_BYTES / 2 ||
        (uint64_t)r->rec.resource_count + totalTokens > PLJ110NM_BATCH_MAX_RESOURCES) {
        if (why) *why = @"executeCommandsInBuffer: range does not fit the command batch limits";
        plj110nmv2_icb_refuse_log("executeCommandsInBuffer: batch limits");
        return false;
    }
    [r->keep addObject:icb];
    auto note_disturb = [&](const plj110nmv2::ICBFragment &f) {
        if (!disturb) return;
        disturb->vertex_mask |= f.vertex_mask;
        disturb->fragment_mask |= f.fragment_mask;
        disturb->kernel_mask |= f.kernel_mask;
        disturb->tgmem_mask |= f.tgmem_mask;
        disturb->pipeline = disturb->pipeline || f.pipeline_bound;
    };
    if (blob) {
        int n = plj110nmv2::icb_append_blob(&r->rec, *blob, PLJ110NM_BATCH_MAX_COMMANDS,
                                            PLJ110NM_BATCH_MAX_BYTES / 2,
                                            [&](PLJ110NmRecorder *, const plj110nmv2::ICBToken &t) { plj110nmv2_icb_use(r, t); });
        if (n < 0) {
            if (why) *why = @"executeCommandsInBuffer: optimized blob splice failed";
            plj110nmv2_icb_refuse_log("executeCommandsInBuffer: blob splice failed");
            return false;
        }
        // One nested entry retains every object the blob names; unioning them into
        // the keep set per execute would cost more than the splice saves.
        // plj110nmv2_scope_acquire flattens one level of nesting.
        if (blobKeep.count) [r->keep addObject:blobKeep];
        note_disturb(*blob);
        ++g_icb_blob_executes;
        g_icb_commands += (uint64_t)n;
    } else {
        for (NSUInteger i = 0; i < snaps.size(); ++i) {
            const auto &fragment = snaps[i];
            if (!fragment || fragment->empty()) continue;  // reset slot: no-op
            int n = plj110nmv2::icb_splice(&r->rec, *fragment,
                                           [](PLJ110NmRecorder *rec, uint16_t op, const void *p, uint32_t bytes) {
                                               return plj110nm_rec_push(rec, op, p, bytes);
                                           },
                                           [&](PLJ110NmRecorder *, const plj110nmv2::ICBToken &t) { plj110nmv2_icb_use(r, t); });
            if (n < 0) {
                if (why) *why = @"executeCommandsInBuffer: fragment splice failed";
                plj110nmv2_icb_refuse_log("executeCommandsInBuffer: fragment splice failed");
                return false;
            }
            if (snapKeeps[i] != [NSNull null]) [r->keep unionSet:snapKeeps[i]];
            note_disturb(*fragment);
            g_icb_commands += (uint64_t)n;
        }
    }
    ++g_icb_executes;
    return true;
}

extern "C" bool plj110nmv2_icb_reset(id icbObject, NSRange range, NSString **why) {
    PLJ110NMV2IndirectCommandBuffer *icb = plj110nmv2_icb_checked(icbObject, why);
    if (!icb) return false;
    if (![icb plj110nmv2_rangeValid:range]) {
        if (why) *why = @"resetCommandsInBuffer: range past maxCommandCount";
        plj110nmv2_icb_refuse_log("resetCommandsInBuffer: range past maxCommandCount");
        return false;
    }
    std::lock_guard<std::mutex> g(icb->_lock);
    for (NSUInteger i = 0; i < range.length; ++i) {
        PLJ110NMV2ICBSlot *slot = icb->_slots[range.location + i];
        slot->_fragment = nullptr;
        slot->_keep = nil;
        slot->_error = nil;
    }
    icb->_generation++;
    return true;
}

extern "C" bool plj110nmv2_icb_copy(id srcObject, NSRange range, id dstObject, NSUInteger dstIndex, NSString **why) {
    PLJ110NMV2IndirectCommandBuffer *src = plj110nmv2_icb_checked(srcObject, why);
    PLJ110NMV2IndirectCommandBuffer *dst = plj110nmv2_icb_checked(dstObject, why);
    if (!src || !dst) return false;
    if (src->_device != dst->_device || src->_compute != dst->_compute) {
        if (why) *why = @"copyIndirectCommandBuffer: source and destination kinds differ";
        plj110nmv2_icb_refuse_log("copyIndirectCommandBuffer: kind mismatch");
        return false;
    }
    if (![src plj110nmv2_rangeValid:range] ||
        ![dst plj110nmv2_rangeValid:NSMakeRange(dstIndex, range.length)]) {
        if (why) *why = @"copyIndirectCommandBuffer: range past maxCommandCount";
        plj110nmv2_icb_refuse_log("copyIndirectCommandBuffer: range past maxCommandCount");
        return false;
    }
    // Snapshot first so a self-copy with overlapping ranges copies the old contents.
    std::vector<std::shared_ptr<const plj110nmv2::ICBFragment>> snaps;
    NSMutableArray *snapKeeps = [NSMutableArray array];
    NSMutableArray *snapErrors = [NSMutableArray array];
    snaps.reserve(range.length);
    {
        std::lock_guard<std::mutex> g(src->_lock);
        for (NSUInteger i = 0; i < range.length; ++i) {
            PLJ110NMV2ICBSlot *slot = src->_slots[range.location + i];
            snaps.push_back(slot->_fragment);
            [snapKeeps addObject:slot->_keep ? [slot->_keep mutableCopy] : [NSNull null]];
            [snapErrors addObject:slot->_error ?: [NSNull null]];
        }
    }
    std::lock_guard<std::mutex> g(dst->_lock);
    for (NSUInteger i = 0; i < range.length; ++i) {
        PLJ110NMV2ICBSlot *slot = dst->_slots[dstIndex + i];
        slot->_fragment = snaps[i];
        slot->_keep = snapKeeps[i] != [NSNull null] ? snapKeeps[i] : nil;
        slot->_error = snapErrors[i] != [NSNull null] ? snapErrors[i] : nil;
    }
    dst->_generation++;
    return true;
}

extern "C" bool plj110nmv2_icb_optimize(id icbObject, NSRange range, NSString **why) {
    PLJ110NMV2IndirectCommandBuffer *icb = plj110nmv2_icb_checked(icbObject, why);
    if (!icb) return false;
    if (![icb plj110nmv2_rangeValid:range]) {
        if (why) *why = @"optimizeIndirectCommandBuffer: range past maxCommandCount";
        plj110nmv2_icb_refuse_log("optimizeIndirectCommandBuffer: range past maxCommandCount");
        return false;
    }
    std::lock_guard<std::mutex> g(icb->_lock);
    std::vector<const plj110nmv2::ICBFragment *> frags;
    frags.reserve(range.length);
    NSMutableSet *keep = [NSMutableSet set];
    for (NSUInteger i = 0; i < range.length; ++i) {
        PLJ110NMV2ICBSlot *slot = icb->_slots[range.location + i];
        if (slot->_error) {
            if (why) *why = [NSString stringWithFormat:@"indirect command %lu: %@",
                             (unsigned long)(range.location + i), slot->_error];
            plj110nmv2_icb_refuse_log("optimizeIndirectCommandBuffer: slot encode error");
            return false;
        }
        frags.push_back(slot->_fragment ? slot->_fragment.get() : nullptr);
        if (slot->_keep) [keep unionSet:slot->_keep];
    }
    auto blob = std::make_shared<plj110nmv2::ICBFragment>();
    if (!plj110nmv2::icb_build_blob(frags.data(), frags.size(), *blob)) {
        if (why) *why = @"optimizeIndirectCommandBuffer: blob build failed";
        plj110nmv2_icb_refuse_log("optimizeIndirectCommandBuffer: blob build failed");
        return false;
    }
    icb->_blob = blob;
    icb->_blobKeep = keep.allObjects;
    icb->_blobRange = range;
    icb->_blobGeneration = icb->_generation;
    ++g_icb_optimizes;
    return true;
}

extern "C" size_t plj110nmv2_icb_status(char *out, size_t size) {
    return (size_t)snprintf(out, size,
                            " icb_created=%llu icb_executes=%llu icb_blob_executes=%llu icb_commands=%llu "
                            "icb_optimizes=%llu icb_encode_errors=%llu icb_refused=%llu",
                            (unsigned long long)g_icb_created.load(), (unsigned long long)g_icb_executes.load(),
                            (unsigned long long)g_icb_blob_executes.load(), (unsigned long long)g_icb_commands.load(),
                            (unsigned long long)g_icb_optimizes.load(), (unsigned long long)g_icb_encode_errors.load(),
                            (unsigned long long)g_icb_refused.load());
}

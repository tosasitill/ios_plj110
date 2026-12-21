// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2, Phase 6 (owner OX): MTLArgumentEncoder, Tier 2.
//
// The shader reads an argument buffer as plain memory through its GPU address
// (docs/binding-model.md). The encoder writes, at the layout's byte offsets:
//   buffer                  64-bit GPU address (+ offset)
//   texture / sampler       64-bit MTLResourceID of the Mali descriptor heap
//                           (plj110nm_texture_view_resource_id / plj110nm_sampler_resource_id via
//                           plj110nmv2_texture_gpu_resource_id and PLJ110NMV2SamplerState->_resourceID)
//   visible function table  GPU address of the table's entry array (its gpuResourceID)
//   render/compute pipeline plj110nm pipeline handle
//   constants               inline bytes (constantDataAtIndex:)
// Indirect command buffers, acceleration structures and intersection function tables are refused
// honestly (counted, nothing written). Layout math lives in PLJ110NMV2OXCore.h (host-tested).
// Not compiled yet: no iOS SDK on the Linux host.

#import "PLJ110NMV2Internal.h"
#include "PLJ110NMV2OXCore.h"
#include "../cpp/air-to-nir/include/air_to_nir/air_to_nir_cabi.h"
#include <memory>
#include <string.h>

using plj110nmv2::ArgDecl;
using plj110nmv2::ArgLayout;
using plj110nmv2::ArgSlot;
using plj110nmv2::ArgTable;
using plj110nmv2::ArgType;

// Implemented by the OX visible function table (PLJ110NMV2FunctionTables.mm); same declaration as in
// PLJ110NMV2Encoders.mm, which binds a table as a buffer through it.
@protocol PLJ110NMV2FunctionTableBacking
- (id<MTLBuffer>)plj110nmv2_tableBuffer;
@end

// ---------------------------------------------------------------------------------------------
// Counted refusals of the OX surfaces (shared by the three OX files).

static std::atomic<uint64_t> g_ox_refusals{0}, g_ox_arg_encoders{0}, g_ox_arg_writes{0};

extern "C" void plj110nmv2_ox_refuse(const char *what) {
    uint64_t n = ++g_ox_refusals;
    if (n <= 16 || n % 256 == 0) plj110nmv2_log("refused total=%llu: %s", (unsigned long long)n, what ? what : "?");
}

extern "C" size_t plj110nmv2_ox_status(char *out, size_t size) {
    return (size_t)snprintf(out, size, "ox_refusals=%llu arg_encoders=%llu arg_writes=%llu",
                            (unsigned long long)g_ox_refusals.load(), (unsigned long long)g_ox_arg_encoders.load(),
                            (unsigned long long)g_ox_arg_writes.load());
}

// ---------------------------------------------------------------------------------------------
// MTLDataType -> layout type.

static bool plj110nmv2_arg_type(MTLDataType dt, ArgType *out) {
    using namespace plj110nmv2;
    switch (dt) {
    case MTLDataTypePointer: *out = arg_handle(ARG_BUFFER); return true;
    case MTLDataTypeTexture: *out = arg_handle(ARG_TEXTURE); return true;
    case MTLDataTypeSampler: *out = arg_handle(ARG_SAMPLER); return true;
    case MTLDataTypeVisibleFunctionTable: *out = arg_handle(ARG_FUNCTION_TABLE); return true;
    case MTLDataTypeRenderPipeline: *out = arg_handle(ARG_RENDER_PIPELINE); return true;
    case MTLDataTypeComputePipeline: *out = arg_handle(ARG_COMPUTE_PIPELINE); return true;
    case MTLDataTypeIndirectCommandBuffer: *out = arg_handle(ARG_INDIRECT_COMMAND_BUFFER); return true;
    case MTLDataTypeIntersectionFunctionTable:
    case MTLDataTypePrimitiveAccelerationStructure:
    case MTLDataTypeInstanceAccelerationStructure: *out = arg_handle(ARG_UNSUPPORTED); return true;
    case MTLDataTypeFloat: *out = arg_vector(4, 1, 1); return true;
    case MTLDataTypeFloat2: *out = arg_vector(4, 2, 1); return true;
    case MTLDataTypeFloat3: *out = arg_vector(4, 3, 1); return true;
    case MTLDataTypeFloat4: *out = arg_vector(4, 4, 1); return true;
    case MTLDataTypeFloat2x2: *out = arg_vector(4, 2, 2); return true;
    case MTLDataTypeFloat2x3: *out = arg_vector(4, 3, 2); return true;
    case MTLDataTypeFloat2x4: *out = arg_vector(4, 4, 2); return true;
    case MTLDataTypeFloat3x2: *out = arg_vector(4, 2, 3); return true;
    case MTLDataTypeFloat3x3: *out = arg_vector(4, 3, 3); return true;
    case MTLDataTypeFloat3x4: *out = arg_vector(4, 4, 3); return true;
    case MTLDataTypeFloat4x2: *out = arg_vector(4, 2, 4); return true;
    case MTLDataTypeFloat4x3: *out = arg_vector(4, 3, 4); return true;
    case MTLDataTypeFloat4x4: *out = arg_vector(4, 4, 4); return true;
    case MTLDataTypeHalf: *out = arg_vector(2, 1, 1); return true;
    case MTLDataTypeHalf2: *out = arg_vector(2, 2, 1); return true;
    case MTLDataTypeHalf3: *out = arg_vector(2, 3, 1); return true;
    case MTLDataTypeHalf4: *out = arg_vector(2, 4, 1); return true;
    case MTLDataTypeHalf2x2: *out = arg_vector(2, 2, 2); return true;
    case MTLDataTypeHalf2x3: *out = arg_vector(2, 3, 2); return true;
    case MTLDataTypeHalf2x4: *out = arg_vector(2, 4, 2); return true;
    case MTLDataTypeHalf3x2: *out = arg_vector(2, 2, 3); return true;
    case MTLDataTypeHalf3x3: *out = arg_vector(2, 3, 3); return true;
    case MTLDataTypeHalf3x4: *out = arg_vector(2, 4, 3); return true;
    case MTLDataTypeHalf4x2: *out = arg_vector(2, 2, 4); return true;
    case MTLDataTypeHalf4x3: *out = arg_vector(2, 3, 4); return true;
    case MTLDataTypeHalf4x4: *out = arg_vector(2, 4, 4); return true;
    case MTLDataTypeInt: case MTLDataTypeUInt: *out = arg_vector(4, 1, 1); return true;
    case MTLDataTypeInt2: case MTLDataTypeUInt2: *out = arg_vector(4, 2, 1); return true;
    case MTLDataTypeInt3: case MTLDataTypeUInt3: *out = arg_vector(4, 3, 1); return true;
    case MTLDataTypeInt4: case MTLDataTypeUInt4: *out = arg_vector(4, 4, 1); return true;
    case MTLDataTypeShort: case MTLDataTypeUShort: *out = arg_vector(2, 1, 1); return true;
    case MTLDataTypeShort2: case MTLDataTypeUShort2: *out = arg_vector(2, 2, 1); return true;
    case MTLDataTypeShort3: case MTLDataTypeUShort3: *out = arg_vector(2, 3, 1); return true;
    case MTLDataTypeShort4: case MTLDataTypeUShort4: *out = arg_vector(2, 4, 1); return true;
    case MTLDataTypeChar: case MTLDataTypeUChar: case MTLDataTypeBool: *out = arg_vector(1, 1, 1); return true;
    case MTLDataTypeChar2: case MTLDataTypeUChar2: case MTLDataTypeBool2: *out = arg_vector(1, 2, 1); return true;
    case MTLDataTypeChar3: case MTLDataTypeUChar3: case MTLDataTypeBool3: *out = arg_vector(1, 3, 1); return true;
    case MTLDataTypeChar4: case MTLDataTypeUChar4: case MTLDataTypeBool4: *out = arg_vector(1, 4, 1); return true;
#if __IPHONE_OS_VERSION_MAX_ALLOWED >= 160000
    case MTLDataTypeLong: case MTLDataTypeULong: *out = arg_vector(8, 1, 1); return true;
    case MTLDataTypeLong2: case MTLDataTypeULong2: *out = arg_vector(8, 2, 1); return true;
    case MTLDataTypeLong3: case MTLDataTypeULong3: *out = arg_vector(8, 3, 1); return true;
    case MTLDataTypeLong4: case MTLDataTypeULong4: *out = arg_vector(8, 4, 1); return true;
#endif
    default: return false;   // Struct / Array (reflection walks those), packed formats, none
    }
}

// ---------------------------------------------------------------------------------------------
// Reflection walk: explicit member offsets from the compiler. Nested struct members carry argument
// indices relative to their containing member; array elements advance by argumentIndexStride.

static const int kPLJ110ArgMaxDepth = 8;

static bool plj110nmv2_arg_struct(ArgTable &t, size_t li, MTLStructType *st, uint64_t base, uint64_t bias, int depth);

static bool plj110nmv2_arg_member(ArgTable &t, size_t li, MTLDataType dt, MTLStructType *st, MTLArrayType *at,
                              MTLPointerType *pt, uint64_t offset, uint64_t index, int depth) {
    if (depth > kPLJ110ArgMaxDepth || offset > UINT32_MAX || index > UINT32_MAX) return false;
    if (dt == MTLDataTypeStruct) return st && plj110nmv2_arg_struct(t, li, st, offset, index, depth + 1);
    if (dt == MTLDataTypeArray) {
        if (!at) return false;
        uint64_t stride = at.stride, istride = at.argumentIndexStride ? at.argumentIndexStride : 1;
        for (NSUInteger k = 0; k < at.arrayLength; ++k) {
            if (!plj110nmv2_arg_member(t, li, at.elementType, at.elementStructType, at.elementArrayType, at.elementPointerType,
                                   offset + k * stride, index + k * istride, depth + 1))
                return false;
        }
        return true;
    }
    ArgType ty;
    if (!plj110nmv2_arg_type(dt, &ty)) return false;
    ArgSlot s = {(uint32_t)index, ty.kind, (uint32_t)offset, ty.size, -1};
    if (dt == MTLDataTypePointer && pt && pt.elementIsArgumentBuffer && pt.elementStructType) {
        // A pointer to another argument buffer: its layout is a nested encoder's.
        size_t nested = t.layouts.size();
        t.layouts.emplace_back();
        if (!plj110nmv2_arg_struct(t, nested, pt.elementStructType, 0, 0, depth + 1)) return false;
        if (!plj110nmv2::layout_finalize_explicit(t.layouts[nested], (uint32_t)pt.dataSize, (uint32_t)MAX(pt.alignment, (NSUInteger)1)))
            return false;
        s.nested = (int32_t)nested;
    }
    t.layouts[li].slots.push_back(s);
    return true;
}

static bool plj110nmv2_arg_struct(ArgTable &t, size_t li, MTLStructType *st, uint64_t base, uint64_t bias, int depth) {
    if (depth > kPLJ110ArgMaxDepth) return false;
    for (MTLStructMember *m in st.members) {
        if (!plj110nmv2_arg_member(t, li, m.dataType, m.structType, m.arrayType, m.pointerType, base + m.offset,
                               bias + m.argumentIndex, depth + 1))
            return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// The encoder.

@interface PLJ110NMV2ArgumentEncoder : PLJ110NMV2Object <MTLArgumentEncoder> {
@public
    std::shared_ptr<ArgTable> _table;   // shared with nested encoders
    uint32_t _layout;
    PLJ110NMV2Buffer *_buffer;
    NSUInteger _offset;
    uint8_t *_base;                     // CPU address of the bound window (NULL: unbound)
}
@end

static PLJ110NMV2ArgumentEncoder *plj110nmv2_arg_encoder(id device, std::shared_ptr<ArgTable> table, uint32_t layout) {
    if (!table || layout >= table->layouts.size()) return nil;
    PLJ110NMV2ArgumentEncoder *e = [PLJ110NMV2ArgumentEncoder new];
    e->_device = device;
    e->_table = std::move(table);
    e->_layout = layout;
    ++g_ox_arg_encoders;
    return e;
}

extern "C" id<MTLArgumentEncoder> plj110nmv2_argument_encoder_with_arguments(id device, NSArray<MTLArgumentDescriptor *> *arguments) {
    std::vector<ArgDecl> decls;
    for (MTLArgumentDescriptor *d in arguments) {
        ArgType ty;
        if (!plj110nmv2_arg_type(d.dataType, &ty) || d.index > UINT32_MAX || d.arrayLength > UINT32_MAX || d.constantBlockAlignment > UINT32_MAX) {
            plj110nmv2_log("argument encoder refused: argument index=%lu dataType=%lu", (unsigned long)d.index, (unsigned long)d.dataType);
            plj110nmv2_ox_refuse("argument descriptor with an unsupported data type");
            return nil;
        }
        decls.push_back(ArgDecl{(uint32_t)d.index, ty, (uint32_t)d.arrayLength, (uint32_t)d.constantBlockAlignment});
    }
    auto table = std::make_shared<ArgTable>();
    table->layouts.emplace_back();
    if (!plj110nmv2::layout_from_decls(decls, table->layouts[0])) {
        plj110nmv2_ox_refuse("argument descriptors do not form a layout (empty, duplicate index, bad alignment)");
        return nil;
    }
    return plj110nmv2_arg_encoder(device, table, 0);
}

extern "C" id<MTLArgumentEncoder> plj110nmv2_argument_encoder_with_struct(id device, MTLStructType *type, NSUInteger encodedLength, NSUInteger alignment) {
    if (!type || encodedLength > UINT32_MAX || alignment > UINT32_MAX) return nil;
    auto table = std::make_shared<ArgTable>();
    table->layouts.emplace_back();
    if (!plj110nmv2_arg_struct(*table, 0, type, 0, 0, 0) ||
        !plj110nmv2::layout_finalize_explicit(table->layouts[0], (uint32_t)encodedLength, (uint32_t)MAX(alignment, (NSUInteger)1))) {
        plj110nmv2_ox_refuse("argument buffer struct reflection does not form a layout");
        return nil;
    }
    return plj110nmv2_arg_encoder(device, table, 0);
}

extern "C" id<MTLArgumentEncoder> plj110nmv2_argument_encoder_with_function(PLJ110NMV2Function *fn, NSUInteger bufferIndex) {
    if (![(id)fn isKindOfClass:[PLJ110NMV2Function class]] || !fn->_library || !fn->_library->_metallib.length ||
        !fn->_name.length || bufferIndex > UINT32_MAX) {
        plj110nmv2_ox_refuse("newArgumentEncoderWithBufferIndex: invalid function or buffer index");
        return nil;
    }
    NmAirInspectedArgBuf inspected;
    memset(&inspected, 0, sizeof inspected);
    NmAirStatus st = nm_air_metallib_inspect_argument_buffer(
        (const uint8_t *)fn->_library->_metallib.bytes, fn->_library->_metallib.length,
        fn->_name.UTF8String, (uint32_t)bufferIndex,
        fn->_constants.empty() ? NULL : (const NmAirFuncConstValue *)fn->_constants.data(),
        (uint32_t)fn->_constants.size(), &inspected);
    if (st != NM_AIR_OK || !inspected.layouts || inspected.layout_count == 0) {
        plj110nmv2_log("newArgumentEncoderWithBufferIndex:%lu fn=%s inspect failed status=%d layouts=%u",
                   (unsigned long)bufferIndex, fn->_name.UTF8String, (int)st, inspected.layout_count);
        nm_air_free_inspected_argument_buffer(&inspected);
        plj110nmv2_ox_refuse("newArgumentEncoderWithBufferIndex: AIR argument buffer inspection failed");
        return nil;
    }
    auto table = std::make_shared<ArgTable>();
    table->layouts.resize(inspected.layout_count);
    bool ok = true;
    for (uint32_t li = 0; li < inspected.layout_count && ok; ++li) {
        const NmAirArgBufLayout &L = inspected.layouts[li];
        if (L.slot_start > inspected.slot_count || L.slot_count > inspected.slot_count - L.slot_start) {
            ok = false;
            break;
        }
        ArgLayout &out = table->layouts[li];
        out.slots.reserve(L.slot_count);
        for (uint32_t si = 0; si < L.slot_count; ++si) {
            const NmAirArgBufSlot &S = inspected.slots[L.slot_start + si];
            uint32_t kind = plj110nmv2::ARG_UNSUPPORTED;
            switch (S.kind) {
            case NM_AIR_ARGBUF_CONSTANT: kind = plj110nmv2::ARG_CONSTANT; break;
            case NM_AIR_ARGBUF_BUFFER:   kind = plj110nmv2::ARG_BUFFER; break;
            case NM_AIR_ARGBUF_TEXTURE:  kind = plj110nmv2::ARG_TEXTURE; break;
            case NM_AIR_ARGBUF_SAMPLER:  kind = plj110nmv2::ARG_SAMPLER; break;
            case NM_AIR_ARGBUF_VFT:      kind = plj110nmv2::ARG_FUNCTION_TABLE; break;
            default: ok = false; break;
            }
            if (!ok) break;
            int32_t nested = (S.nested_layout != UINT32_MAX && S.nested_layout < inspected.layout_count)
                                 ? (int32_t)S.nested_layout
                                 : -1;
            out.slots.push_back(ArgSlot{S.argument_index, kind, S.byte_offset, S.byte_size, nested});
        }
        if (ok && !plj110nmv2::layout_finalize_explicit(out, L.encoded_length, L.alignment ? L.alignment : 1))
            ok = false;
    }
    nm_air_free_inspected_argument_buffer(&inspected);
    if (!ok) {
        plj110nmv2_log("newArgumentEncoderWithBufferIndex:%lu fn=%s layout rejected",
                   (unsigned long)bufferIndex, fn->_name.UTF8String);
        plj110nmv2_ox_refuse("newArgumentEncoderWithBufferIndex: AIR argument buffer layout rejected");
        return nil;
    }
    return plj110nmv2_arg_encoder(fn->_device, table, 0);
}

@implementation PLJ110NMV2ArgumentEncoder
- (const ArgLayout &)plj110nmv2_layout { return _table->layouts[_layout]; }
- (NSUInteger)encodedLength { return _table->layouts[_layout].encoded_length; }
- (NSUInteger)alignment { return _table->layouts[_layout].alignment; }

- (void)setArgumentBuffer:(id<MTLBuffer>)argumentBuffer offset:(NSUInteger)offset {
    _buffer = nil;
    _offset = 0;
    _base = NULL;
    if (!argumentBuffer) return;
    if (![(id)argumentBuffer isKindOfClass:[PLJ110NMV2Buffer class]]) { plj110nmv2_ox_refuse("argument buffer is not a buffer of this device"); return; }
    PLJ110NMV2Buffer *b = (PLJ110NMV2Buffer *)argumentBuffer;
    NSUInteger len = [self encodedLength];
    if (!b->_cpu) { plj110nmv2_ox_refuse("argument buffer has no CPU mapping (private storage)"); return; }
    if (offset > b->_length || len > b->_length - offset) { plj110nmv2_ox_refuse("argument buffer window out of range"); return; }
    if (offset % [self alignment]) plj110nmv2_log("argument buffer offset %lu not aligned to %lu", (unsigned long)offset, (unsigned long)[self alignment]);
    _buffer = b;
    _offset = offset;
    _base = b->_cpu + offset;
}

- (void)setArgumentBuffer:(id<MTLBuffer>)argumentBuffer startOffset:(NSUInteger)startOffset arrayElement:(NSUInteger)arrayElement {
    uint64_t off = 0;
    if (!plj110nmv2::element_offset(startOffset, arrayElement, [self encodedLength], &off) || off > NSUIntegerMax) {
        plj110nmv2_ox_refuse("argument buffer array element offset overflows");
        [self setArgumentBuffer:nil offset:0];
        return;
    }
    [self setArgumentBuffer:argumentBuffer offset:(NSUInteger)off];
}

// One 8-byte handle into slot index of the given kind.
- (bool)plj110nmv2_write:(uint64_t)word kind:(uint32_t)kind index:(NSUInteger)index {
    if (!_base) { plj110nmv2_ox_refuse("argument encoder write without an argument buffer"); return false; }
    uint32_t off = 0;
    if (index > UINT32_MAX || !plj110nmv2::handle_slot([self plj110nmv2_layout], (uint32_t)index, kind, [self encodedLength], &off)) {
        plj110nmv2_ox_refuse("argument encoder: no argument of that kind at the index");
        return false;
    }
    memcpy(_base + off, &word, sizeof word);
    [_buffer plj110nmv2_didModifyRange:NSMakeRange(_offset + off, sizeof word)];   // range-level clean at the next commit
    ++g_ox_arg_writes;
    return true;
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!buffer) { [self plj110nmv2_write:0 kind:plj110nmv2::ARG_BUFFER index:index]; return; }
    if (![(id)buffer isKindOfClass:[PLJ110NMV2Buffer class]]) { plj110nmv2_ox_refuse("argument buffer: foreign buffer"); return; }
    PLJ110NMV2Buffer *b = (PLJ110NMV2Buffer *)buffer;
    if (offset > b->_length) { plj110nmv2_ox_refuse("argument buffer: buffer offset past the end"); return; }
    [self plj110nmv2_write:b->_gpuVA + offset kind:plj110nmv2::ARG_BUFFER index:index];
}
- (void)setBuffers:(const id<MTLBuffer> __nullable [])buffers offsets:(const NSUInteger[])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setBuffer:buffers ? buffers[i] : nil offset:offsets ? offsets[i] : 0 atIndex:range.location + i];
}

- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (!texture) { [self plj110nmv2_write:0 kind:plj110nmv2::ARG_TEXTURE index:index]; return; }
    if (![(id)texture isKindOfClass:[PLJ110NMV2Texture class]]) { plj110nmv2_ox_refuse("argument buffer: foreign texture"); return; }
    MTLResourceID rid = plj110nmv2_texture_gpu_resource_id(texture);
    if (!rid._impl) { plj110nmv2_ox_refuse("argument buffer: texture has no descriptor-heap entry"); return; }
    [self plj110nmv2_write:rid._impl kind:plj110nmv2::ARG_TEXTURE index:index];
}
- (void)setTextures:(const id<MTLTexture> __nullable [])textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) [self setTexture:textures ? textures[i] : nil atIndex:range.location + i];
}

- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (!sampler) { [self plj110nmv2_write:0 kind:plj110nmv2::ARG_SAMPLER index:index]; return; }
    if (![(id)sampler isKindOfClass:[PLJ110NMV2SamplerState class]]) { plj110nmv2_ox_refuse("argument buffer: foreign sampler"); return; }
    PLJ110NMV2SamplerState *s = (PLJ110NMV2SamplerState *)sampler;
    if (!s->_resourceID) { plj110nmv2_ox_refuse("argument buffer: sampler has no descriptor-heap entry (supportArgumentBuffers=NO?)"); return; }
    [self plj110nmv2_write:s->_resourceID kind:plj110nmv2::ARG_SAMPLER index:index];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __nullable [])samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) [self setSamplerState:samplers ? samplers[i] : nil atIndex:range.location + i];
}

- (void *)constantDataAtIndex:(NSUInteger)index {
    if (!_base || index > UINT32_MAX) { plj110nmv2_ox_refuse("constantDataAtIndex: without an argument buffer"); return NULL; }
    const ArgSlot *s = plj110nmv2::find_slot([self plj110nmv2_layout], (uint32_t)index);
    if (!s || s->kind != plj110nmv2::ARG_CONSTANT || (uint64_t)s->offset + s->size > [self encodedLength]) {
        plj110nmv2_ox_refuse("constantDataAtIndex: no constant at the index");
        return NULL;
    }
    // The caller writes after this returns; the dirty range is cleaned at the next commit.
    [_buffer plj110nmv2_didModifyRange:NSMakeRange(_offset + s->offset, s->size)];
    return _base + s->offset;
}

- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index {
    const ArgSlot *s = index <= UINT32_MAX ? plj110nmv2::find_slot([self plj110nmv2_layout], (uint32_t)index) : NULL;
    if (!s || s->kind != plj110nmv2::ARG_BUFFER || s->nested < 0) return nil;   // not a pointer to an argument buffer
    PLJ110NMV2ArgumentEncoder *e = plj110nmv2_arg_encoder(_device, _table, (uint32_t)s->nested);
    e.label = self.label;
    return e;
}

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline atIndex:(NSUInteger)index {
    if (!pipeline) { [self plj110nmv2_write:0 kind:plj110nmv2::ARG_RENDER_PIPELINE index:index]; return; }
    if (![(id)pipeline isKindOfClass:[PLJ110NMV2RenderPipelineState class]]) { plj110nmv2_ox_refuse("argument buffer: foreign render pipeline"); return; }
    [self plj110nmv2_write:((PLJ110NMV2RenderPipelineState *)pipeline)->_pipeline kind:plj110nmv2::ARG_RENDER_PIPELINE index:index];
}
- (void)setRenderPipelineStates:(const id<MTLRenderPipelineState> __nullable [])pipelines withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) [self setRenderPipelineState:pipelines ? pipelines[i] : nil atIndex:range.location + i];
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline atIndex:(NSUInteger)index {
    if (!pipeline) { [self plj110nmv2_write:0 kind:plj110nmv2::ARG_COMPUTE_PIPELINE index:index]; return; }
    if (![(id)pipeline isKindOfClass:[PLJ110NMV2ComputePipelineState class]]) { plj110nmv2_ox_refuse("argument buffer: foreign compute pipeline"); return; }
    [self plj110nmv2_write:((PLJ110NMV2ComputePipelineState *)pipeline)->_pipeline kind:plj110nmv2::ARG_COMPUTE_PIPELINE index:index];
}
- (void)setComputePipelineStates:(const id<MTLComputePipelineState> __nullable [])pipelines withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) [self setComputePipelineState:pipelines ? pipelines[i] : nil atIndex:range.location + i];
}

// CPU-encoded indirect command buffers are real (PLJ110NMV2Indirect.mm, executed via
// executeCommandsInBuffer:withRange:), but a shader executing an ICB through an argument
// buffer needs a GPU-interpreted command stream this line does not have. Honest refusal,
// nothing written.
- (void)setIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb atIndex:(NSUInteger)index {
    if (icb) plj110nmv2_ox_refuse("argument buffer: GPU-executed indirect command buffers are not supported");
    else [self plj110nmv2_write:0 kind:plj110nmv2::ARG_INDIRECT_COMMAND_BUFFER index:index];
}
- (void)setIndirectCommandBuffers:(const id<MTLIndirectCommandBuffer> __nullable [])buffers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) [self setIndirectCommandBuffer:buffers ? buffers[i] : nil atIndex:range.location + i];
}

- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)table atIndex:(NSUInteger)index {
    if (!table) { [self plj110nmv2_write:0 kind:plj110nmv2::ARG_FUNCTION_TABLE index:index]; return; }
    if (![(id)table conformsToProtocol:@protocol(PLJ110NMV2FunctionTableBacking)]) { plj110nmv2_ox_refuse("argument buffer: foreign function table"); return; }
    [self plj110nmv2_write:[table gpuResourceID]._impl kind:plj110nmv2::ARG_FUNCTION_TABLE index:index];
}
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [])tables withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) [self setVisibleFunctionTable:tables ? tables[i] : nil atIndex:range.location + i];
}
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)table atBufferIndex:(NSUInteger)index { [self setVisibleFunctionTable:table atIndex:index]; }
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [])tables withBufferRange:(NSRange)range { [self setVisibleFunctionTables:tables withRange:range]; }

// Ray tracing is on the unsupported list.
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)a atIndex:(NSUInteger)index { plj110nmv2_ox_refuse("argument buffer: acceleration structures are not supported"); }
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)t atIndex:(NSUInteger)index { plj110nmv2_ox_refuse("argument buffer: intersection function tables are not supported"); }
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __nullable [])t withRange:(NSRange)range { if (range.length) plj110nmv2_ox_refuse("argument buffer: intersection function tables are not supported"); }
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)t atBufferIndex:(NSUInteger)index { [self setIntersectionFunctionTable:t atIndex:index]; }
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __nullable [])t withBufferRange:(NSRange)range { [self setIntersectionFunctionTables:t withRange:range]; }
@end

// ---------------------------------------------------------------------------------------------
// Device methods.

@interface PLJ110NMV2IndirectArgumentBufferLayout : PLJ110NMV2Object {
@public
    MTLStructType *_structType;
}
@end
@implementation PLJ110NMV2IndirectArgumentBufferLayout
- (void)setStructType:(MTLStructType *)structType withDevice:(id<MTLDevice>)device {
    _structType = structType;
    _device = device;
}
- (id<MTLDevice>)device { return _device; }
- (MTLStructType *)structType { return _structType; }
- (NSUInteger)encodedLength {
    id<MTLArgumentEncoder> e = plj110nmv2_argument_encoder_with_struct(_device, _structType, 0, 8);
    return e ? e.encodedLength : 0;
}
- (NSUInteger)alignment { return 8; }
- (BOOL)bufferLayoutMatchesFrontEndLayout { return YES; }
@end

@implementation PLJ110NMV2DeviceMethods (ArgumentEncoder)
- (id)newIndirectArgumentBufferLayoutWithStructType:(MTLStructType *)structType {
    if (!structType) { plj110nmv2_ox_refuse("newIndirectArgumentBufferLayoutWithStructType: nil struct type"); return nil; }
    PLJ110NMV2IndirectArgumentBufferLayout *l = [PLJ110NMV2IndirectArgumentBufferLayout new];
    l->_device = (id<MTLDevice>)self;
    l->_structType = structType;
    return l;
}
- (id<MTLArgumentEncoder>)newIndirectArgumentEncoderWithLayout:(id)layout {
    if (![layout isKindOfClass:[PLJ110NMV2IndirectArgumentBufferLayout class]]) {
        plj110nmv2_ox_refuse("newIndirectArgumentEncoderWithLayout: foreign layout");
        return nil;
    }
    PLJ110NMV2IndirectArgumentBufferLayout *l = layout;
    return plj110nmv2_argument_encoder_with_struct(self, l->_structType, 0, 8);
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithLayout:(id)layout {
    return [self newIndirectArgumentEncoderWithLayout:layout];
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor *> *)arguments {
    return plj110nmv2_argument_encoder_with_arguments(self, arguments);
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)binding {
    if (!binding || binding.bufferDataType != MTLDataTypeStruct || !binding.bufferStructType) {
        plj110nmv2_ox_refuse("newArgumentEncoderWithBufferBinding: binding is not an argument buffer struct");
        return nil;
    }
    return plj110nmv2_argument_encoder_with_struct(self, binding.bufferStructType, binding.bufferDataSize, binding.bufferAlignment);
}
// Samplers addressable from argument buffers: the capacity of the device's descriptor heap.
- (NSUInteger)maxArgumentBufferSamplerCount {
    PLJ110NMV2State *st = plj110nmv2_state(self);
    uint64_t info[4] = {0, 0, 0, 0};
    if (!st || plj110nm_descriptor_heap_info(st->_dev, info) != PLJ110NM_OK) return 0;
    return (NSUInteger)info[3];
}
@end

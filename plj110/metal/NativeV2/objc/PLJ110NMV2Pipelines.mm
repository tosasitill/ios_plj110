// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2, Phase 4: render / compute pipeline states, pipeline reflection as a real object
// graph (subclasses of Metal's own reflection classes, built from the AIR metadata; no JSON bridge),
// and MTLBinaryArchive backed by the Format-v3 PLJ110NmCache.
//
// Pipelines: each stage is compiled AIR -> NIR -> Mali v14 for the pipeline's render state
// (plj110nmv2_compile_stage, cached per key and deduplicated across pipelines), uploaded with
// plj110nm_shader_create and combined by plj110nm_render_pipeline_create / plj110nm_compute_pipeline_create.
// A stage that fails makes the creation fail with an NSError and is listed in
// plj110nmv2_compiler_failures(); no legacy fallback runs inside the new line.
//
// Binary archives: an archive is a private cache directory (entries added in this process) plus the
// archive file opened as a read-only NMAIRPK1 seed pack. Pipeline creation looks the stage up in
// the descriptor's archives before compiling; MTLPipelineOptionFailOnBinaryArchiveMiss refuses on a
// miss. serializeToURL: writes the added entries as one NMAIRPK1 pack (plj110nm_seed_pack_build_from_dir).
//
// UNCOMPILED: written against the iOS 16 SDK without one on the Linux host.
#import "PLJ110NMV2Internal.h"
#include "../cpp/air-to-nir/include/air_to_nir/air_to_nir_cabi.h"

static_assert(sizeof(PLJ110NmFunctionConstant) == sizeof(NmAirFuncConstValue), "function constant layouts must agree");

static std::atomic<uint64_t> g_pso_render{0}, g_pso_compute{0}, g_pso_failed{0}, g_archives{0};

// Max threads per workgroup: Panfrost pan_compute_max_thread_count with the Mali v14 limits assumed
// below (THREAD_MAX_WORKGROUP_SIZE 1024, 64K registers per core); to be confirmed from the GPU's
// THREAD_FEATURES on the device.
static const NSUInteger kPLJ110MaxThreadsPerGroup = 1024;
static const NSUInteger kPLJ110RegistersPerCore = 65536;
static const NSUInteger kPLJ110WarpWidth = 16;               // Valhall warp
static const NSUInteger kPLJ110MaxThreadgroupMemory = 32768; // WLS per workgroup exposed to Metal

static NSError *plj110nmv2_pso_error(NSString *what) {
    ++g_pso_failed;
    static std::atomic<uint32_t> told{0};
    if (told.fetch_add(1) < 16) plj110nmv2_log("pipeline refused: %s", what.UTF8String);
    return plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, what);
}

// ---------------------------------------------------------------------------------------------
// Reflection object graph.

@interface PLJ110NMV2ReflGraph : NSObject {
@public
    std::vector<NmAirReflTypeNode> _types;
    std::vector<NmAirReflStructMember> _members;
    NSMapTable<NSNumber *, id> *_memo;   // type index -> object (weak: no cycle with the objects' graph refs)
}
- (id)typeAt:(uint32_t)idx;
@end

static NSString *plj110nmv2_cstr(const char *s, size_t cap) {
    return [[NSString alloc] initWithBytes:s length:strnlen(s, cap) encoding:NSUTF8StringEncoding] ?: @"";
}

@interface PLJ110NMV2StructType : MTLStructType { @public PLJ110NMV2ReflGraph *_g; uint32_t _idx; NSArray *_list; BOOL _isIndirectArgumentBuffer; } @end
static BOOL plj110nmv2_struct_has_indirect_resource(MTLStructType *st, uint32_t depth) {
    if (!st || depth >= 16u) return NO;
    for (MTLStructMember *m in st.members) {
        switch ((NSUInteger)m.dataType) {
        case MTLDataTypePointer: case MTLDataTypeTexture: case MTLDataTypeSampler:
        case 78: case 79: case 80: case 115: case 116: case 117: case 118: case 132:
            return YES;   // pipeline / ICB / function-table / AS / depth-stencil handles
        case MTLDataTypeStruct:
            if (plj110nmv2_struct_has_indirect_resource(m.structType, depth + 1u)) return YES;
            break;
        case MTLDataTypeArray: {
            MTLArrayType *at = m.arrayType;
            if (at && at.elementType == MTLDataTypeStruct &&
                plj110nmv2_struct_has_indirect_resource(at.elementStructType, depth + 1u)) return YES;
            break;
        }
        default: break;
        }
    }
    return NO;
}
@interface PLJ110NMV2ArrayType : MTLArrayType { @public PLJ110NMV2ReflGraph *_g; uint32_t _idx; } @end
@interface PLJ110NMV2PointerType : MTLPointerType { @public PLJ110NMV2ReflGraph *_g; uint32_t _idx; } @end
@interface PLJ110NMV2TextureReferenceType : MTLTextureReferenceType { @public PLJ110NMV2ReflGraph *_g; uint32_t _idx; } @end
@interface PLJ110NMV2StructMember : MTLStructMember { @public PLJ110NMV2ReflGraph *_g; uint32_t _idx; } @end

#define PLJ110NODE (_g->_types[_idx])

@implementation PLJ110NMV2TextureReferenceType
- (MTLDataType)dataType { return MTLDataTypeTexture; }
- (MTLDataType)textureDataType { return (MTLDataType)PLJ110NODE.texture_data_type; }
- (MTLTextureType)textureType { return (MTLTextureType)PLJ110NODE.texture_type; }
- (MTLBindingAccess)access { return (MTLBindingAccess)PLJ110NODE.access; }
- (BOOL)isDepthTexture { return PLJ110NODE.is_depth_texture != 0; }
@end

@implementation PLJ110NMV2PointerType
- (MTLDataType)dataType { return MTLDataTypePointer; }
- (MTLDataType)elementType {
    uint32_t e = PLJ110NODE.element_type_idx;
    return e < _g->_types.size() ? (MTLDataType)_g->_types[e].data_type : MTLDataTypeNone;
}
- (MTLBindingAccess)access { return (MTLBindingAccess)PLJ110NODE.access; }
- (NSUInteger)alignment { return PLJ110NODE.alignment; }
- (NSUInteger)dataSize { return PLJ110NODE.data_size; }
- (BOOL)elementIsArgumentBuffer { return PLJ110NODE.is_argument_buffer != 0; }
- (MTLStructType *)elementStructType { id t = [_g typeAt:PLJ110NODE.element_type_idx]; return [t isKindOfClass:[MTLStructType class]] ? t : nil; }
- (MTLArrayType *)elementArrayType { id t = [_g typeAt:PLJ110NODE.element_type_idx]; return [t isKindOfClass:[MTLArrayType class]] ? t : nil; }
@end

@implementation PLJ110NMV2ArrayType
- (MTLDataType)dataType { return MTLDataTypeArray; }
- (MTLDataType)elementType {
    uint32_t e = PLJ110NODE.element_type_idx;
    return e < _g->_types.size() ? (MTLDataType)_g->_types[e].data_type : MTLDataTypeNone;
}
- (NSUInteger)arrayLength { return PLJ110NODE.array_length; }
- (NSUInteger)stride { return PLJ110NODE.array_stride; }
- (NSUInteger)argumentIndexStride { return PLJ110NODE.arg_index_stride; }
- (MTLStructType *)elementStructType { id t = [_g typeAt:PLJ110NODE.element_type_idx]; return [t isKindOfClass:[MTLStructType class]] ? t : nil; }
- (MTLArrayType *)elementArrayType { id t = [_g typeAt:PLJ110NODE.element_type_idx]; return [t isKindOfClass:[MTLArrayType class]] ? t : nil; }
- (MTLPointerType *)elementPointerType { id t = [_g typeAt:PLJ110NODE.element_type_idx]; return [t isKindOfClass:[MTLPointerType class]] ? t : nil; }
- (MTLTextureReferenceType *)elementTextureReferenceType {
    id t = [_g typeAt:PLJ110NODE.element_type_idx];
    return [t isKindOfClass:[MTLTextureReferenceType class]] ? t : nil;
}
@end

@implementation PLJ110NMV2StructMember
- (NSString *)name { return plj110nmv2_cstr(_g->_members[_idx].name, sizeof _g->_members[_idx].name); }
- (NSUInteger)offset { return _g->_members[_idx].offset; }
- (MTLDataType)dataType { return (MTLDataType)_g->_members[_idx].data_type; }
- (NSUInteger)argumentIndex { uint32_t a = _g->_members[_idx].argument_index; return a == UINT32_MAX ? 0 : a; }
- (id)sub { return [_g typeAt:_g->_members[_idx].type_idx]; }
- (MTLStructType *)structType { id t = [self sub]; return [t isKindOfClass:[MTLStructType class]] ? t : nil; }
- (MTLArrayType *)arrayType { id t = [self sub]; return [t isKindOfClass:[MTLArrayType class]] ? t : nil; }
- (MTLPointerType *)pointerType { id t = [self sub]; return [t isKindOfClass:[MTLPointerType class]] ? t : nil; }
- (MTLTextureReferenceType *)textureReferenceType { id t = [self sub]; return [t isKindOfClass:[MTLTextureReferenceType class]] ? t : nil; }
@end

@implementation PLJ110NMV2StructType
- (MTLDataType)dataType { return MTLDataTypeStruct; }
- (NSArray<MTLStructMember *> *)members {
    @synchronized(self) {
        if (!_list) {
            NSMutableArray *a = [NSMutableArray array];
            const NmAirReflTypeNode &n = PLJ110NODE;
            for (uint32_t i = n.member_start; i < n.member_start + n.member_count && i < _g->_members.size(); ++i) {
                PLJ110NMV2StructMember *m = [PLJ110NMV2StructMember new];
                m->_g = _g;
                m->_idx = i;
                [a addObject:m];
            }
            _list = a;   // made once: callers walk members by identity
        }
        return _list;
    }
}
- (MTLStructMember *)memberByName:(NSString *)name {
    for (MTLStructMember *m in self.members) if ([m.name isEqualToString:name]) return m;
    return nil;
}
- (BOOL)isIndirectArgumentBuffer {
    return _isIndirectArgumentBuffer || plj110nmv2_struct_has_indirect_resource(self, 0u);
}
- (void)setIsIndirectArgumentBuffer:(BOOL)flag { _isIndirectArgumentBuffer = flag; }
@end

@implementation PLJ110NMV2ReflGraph
- (id)typeAt:(uint32_t)idx {
    if (idx >= _types.size()) return nil;
    @synchronized(self) {
        id obj = [_memo objectForKey:@(idx)];
        if (obj) return obj;
        switch (_types[idx].data_type) {
        case MTLDataTypeStruct: { PLJ110NMV2StructType *t = [PLJ110NMV2StructType new]; t->_g = self; t->_idx = idx; obj = t; break; }
        case MTLDataTypeArray: { PLJ110NMV2ArrayType *t = [PLJ110NMV2ArrayType new]; t->_g = self; t->_idx = idx; obj = t; break; }
        case MTLDataTypePointer: { PLJ110NMV2PointerType *t = [PLJ110NMV2PointerType new]; t->_g = self; t->_idx = idx; obj = t; break; }
        case MTLDataTypeTexture: { PLJ110NMV2TextureReferenceType *t = [PLJ110NMV2TextureReferenceType new]; t->_g = self; t->_idx = idx; obj = t; break; }
        default: return nil;   // scalars / vectors / matrices carry no type object
        }
        [_memo setObject:obj forKey:@(idx)];
        return obj;
    }
}
@end

// MTLArgument getters, and MTLBinding's (MTLBufferBinding, MTLTextureBinding, MTLThreadgroupBinding):
// their type values are MTLArgumentType's.
@interface PLJ110NMV2Argument : MTLArgument {
@public
    PLJ110NMV2ReflGraph *_g;
    NmAirReflArgument _a;
    id _bufferStruct;
}
@end

@implementation PLJ110NMV2Argument
- (NSString *)name { return plj110nmv2_cstr(_a.name, sizeof _a.name); }
- (MTLArgumentType)type { return (MTLArgumentType)_a.type; }
- (MTLBindingAccess)access { return (MTLBindingAccess)_a.access; }
- (NSUInteger)index { return _a.index; }
- (BOOL)isActive { return _a.active != 0; }
- (BOOL)isUsed { return _a.active != 0; }
- (BOOL)isArgument { return _a.type == MTLArgumentTypeBuffer && _a.pointer_type_idx < _g->_types.size() &&
                            _g->_types[_a.pointer_type_idx].is_argument_buffer; }
- (NSUInteger)bufferAlignment { return _a.buffer_alignment; }
- (NSUInteger)bufferDataSize { return _a.buffer_data_size; }
- (MTLDataType)bufferDataType { return (MTLDataType)_a.buffer_data_type; }
- (MTLStructType *)bufferStructType {
    @synchronized(self) {
        if (!_bufferStruct) { id t = [_g typeAt:_a.buffer_type_idx]; _bufferStruct = [t isKindOfClass:[MTLStructType class]] ? t : [NSNull null]; }
        return _bufferStruct == [NSNull null] ? nil : _bufferStruct;
    }
}
- (MTLPointerType *)bufferPointerType { id t = [_g typeAt:_a.pointer_type_idx]; return [t isKindOfClass:[MTLPointerType class]] ? t : nil; }
- (NSUInteger)threadgroupMemoryAlignment { return _a.threadgroup_alignment; }
- (NSUInteger)threadgroupMemoryDataSize { return _a.threadgroup_data_size; }
- (MTLTextureType)textureType { return (MTLTextureType)_a.texture_type; }
- (MTLDataType)textureDataType { return (MTLDataType)_a.texture_data_type; }
- (BOOL)isDepthTexture { return _a.is_depth_texture != 0; }
- (NSUInteger)arrayLength { return _a.array_length ? _a.array_length : 1; }
- (NSString *)description { return [NSString stringWithFormat:@"<PLJ110NMV2Argument %@ type %lu index %lu>", self.name, (unsigned long)self.type, (unsigned long)self.index]; }
@end

extern "C" NSArray *plj110nmv2_function_arguments(PLJ110NMV2Function *fn, NSError **error) {
    if (![(id)fn isKindOfClass:[PLJ110NMV2Function class]]) return @[];
    NmAirInspectedReflection r;
    memset(&r, 0, sizeof r);
    NmAirStatus s = nm_air_metallib_inspect_reflection((const uint8_t *)fn->_library->_metallib.bytes, fn->_library->_metallib.length,
                                                       fn->_name.UTF8String,
                                                       fn->_constants.empty() ? NULL : (const NmAirFuncConstValue *)fn->_constants.data(),
                                                       (uint32_t)fn->_constants.size(), &r);
    if (s != NM_AIR_OK) {
        if (error) *error = plj110nmv2_pso_error([NSString stringWithFormat:@"%@: reflection metadata (status %d)", fn->_name, s]);
        return nil;
    }
    PLJ110NMV2ReflGraph *g = [PLJ110NMV2ReflGraph new];
    g->_types.assign(r.types, r.types + r.type_count);
    g->_members.assign(r.members, r.members + r.member_count);
    g->_memo = [NSMapTable strongToWeakObjectsMapTable];
    NSMutableArray *args = [NSMutableArray arrayWithCapacity:r.argument_count];
    for (uint32_t i = 0; i < r.argument_count; ++i) {
        PLJ110NMV2Argument *a = [PLJ110NMV2Argument new];
        a->_g = g;
        a->_a = r.arguments[i];
        [args addObject:a];
    }
    nm_air_free_inspected_reflection(&r);
    return args;
}

@interface PLJ110NMV2RenderPipelineReflection : MTLRenderPipelineReflection { @public NSArray *_vertex, *_fragment, *_tile; } @end
@implementation PLJ110NMV2RenderPipelineReflection
- (NSArray *)vertexArguments { return _vertex; }
- (NSArray *)fragmentArguments { return _fragment; }
- (NSArray *)tileArguments { return _tile ?: @[]; }
- (NSArray *)vertexBindings { return _vertex; }
- (NSArray *)fragmentBindings { return _fragment; }
- (NSArray *)tileBindings { return _tile ?: @[]; }
- (NSArray *)objectBindings { return @[]; }
- (NSArray *)meshBindings { return @[]; }
@end

@interface PLJ110NMV2ComputePipelineReflection : MTLComputePipelineReflection { @public NSArray *_args; } @end
@implementation PLJ110NMV2ComputePipelineReflection
- (NSArray *)arguments { return _args; }
- (NSArray *)bindings { return _args; }
@end

static bool plj110nmv2_wants_reflection(MTLPipelineOption o) { return o & (MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo); }

// ---------------------------------------------------------------------------------------------
// Pipeline state objects.

static PLJ110NMV2RenderPipelineState *plj110nmv2_new_render_pipeline(id device, MTLRenderPipelineDescriptor *d,
                                                                     MTLPipelineOption options,
                                                                     MTLRenderPipelineReflection **reflection,
                                                                     NSError **error);
static PLJ110NMV2ComputePipelineState *plj110nmv2_new_compute_pipeline(id device, MTLComputePipelineDescriptor *d,
                                                                       MTLPipelineOption options,
                                                                       MTLComputePipelineReflection **reflection,
                                                                       NSError **error);

// Binary functions are inlined into the dispatch chain like any linked visible
// function, so adding more after creation is a recompile with a wider universe.
static MTLLinkedFunctions *plj110nmv2_linked_adding(MTLLinkedFunctions *lf, NSArray<id<MTLFunction>> *extra) {
    MTLLinkedFunctions *out = lf ? [lf copy] : [MTLLinkedFunctions linkedFunctions];
    NSMutableArray *bin = [NSMutableArray arrayWithArray:out.binaryFunctions ?: @[]];
    for (id f in extra)
        if (![bin containsObject:f]) [bin addObject:f];
    out.binaryFunctions = bin;
    return out;
}

@implementation PLJ110NMV2RenderPipelineState
- (void)dealloc {
    PLJ110NMV2State *st = plj110nmv2_state(_device);
    if (st && st->_dev && _pipeline) plj110nm_pipeline_destroy(st->_dev, _pipeline);
}
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _isTile ? _tileMaxThreads : 0; }
- (BOOL)threadgroupSizeMatchesTileSize { return _isTile && _tileThreadgroupMatches; }
- (NSUInteger)imageblockSampleLength { return _imageblockSampleLength; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)d { return _imageblockSampleLength * d.width * d.height * d.depth * (_sampleCount ?: 1); }
- (BOOL)supportIndirectCommandBuffers { return _supportICB; }
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return 0; }   // mesh/object shaders are not supported
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return 0; }
- (NSUInteger)objectThreadExecutionWidth { return 0; }
- (NSUInteger)meshThreadExecutionWidth { return 0; }
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid { return 0; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _pipeline; return r; }
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)f stage:(MTLRenderStages)s {
    (void)s; // tile handles are the same function-id handles as compute
    return plj110nmv2_function_handle(_device, f, 0);
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)d stage:(MTLRenderStages)s {
    (void)s;
    return plj110nmv2_visible_function_table(_device, d);
}
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)d stage:(MTLRenderStages)s {
    plj110nmv2_ox_refuse("intersection function tables are not supported (no ray tracing)");
    return nil;
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithAdditionalBinaryFunctions:(MTLRenderPipelineFunctionsDescriptor *)d error:(NSError **)error {
    if (!_descriptor) {
        if (error) *error = plj110nmv2_pso_error(@"pipeline state has no retained descriptor for additional binary functions");
        return nil;
    }
    MTLRenderPipelineDescriptor *copy = [_descriptor copy];
    copy.vertexLinkedFunctions = plj110nmv2_linked_adding(copy.vertexLinkedFunctions, d.vertexAdditionalBinaryFunctions);
    copy.fragmentLinkedFunctions = plj110nmv2_linked_adding(copy.fragmentLinkedFunctions, d.fragmentAdditionalBinaryFunctions);
    return plj110nmv2_new_render_pipeline(_device, copy, MTLPipelineOptionNone, NULL, error);
}
@end

@implementation PLJ110NMV2ComputePipelineState
- (void)dealloc {
    PLJ110NMV2State *st = plj110nmv2_state(_device);
    if (st && st->_dev && _pipeline) plj110nm_pipeline_destroy(st->_dev, _pipeline);
}
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _maxThreads; }
- (NSUInteger)threadExecutionWidth { return _executionWidth; }
- (NSUInteger)staticThreadgroupMemoryLength { return _staticThreadgroupMemory; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)d {
    // Deferred imageblock pipeline: stride is known only after a variant compiles.
    return _imageblockStride * d.width * d.height * d.depth;
}
- (BOOL)supportIndirectCommandBuffers { return _supportICB; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _pipeline; return r; }
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)f {
    return plj110nmv2_function_handle(_device, f, 0);
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithAdditionalBinaryFunctions:(NSArray<id<MTLFunction>> *)f error:(NSError **)error {
    if (!_descriptor) {
        if (error) *error = plj110nmv2_pso_error(@"pipeline state has no retained descriptor for additional binary functions");
        return nil;
    }
    MTLComputePipelineDescriptor *copy = [_descriptor copy];
    copy.linkedFunctions = plj110nmv2_linked_adding(copy.linkedFunctions, f);
    return plj110nmv2_new_compute_pipeline(_device, copy, MTLPipelineOptionNone, NULL, error);
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)d {
    return plj110nmv2_visible_function_table(_device, d);
}
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)d {
    plj110nmv2_ox_refuse("intersection function tables are not supported (no ray tracing)");
    return nil;
}
@end

// ---------------------------------------------------------------------------------------------
// Descriptor translation.

static bool plj110nmv2_vertex_descriptor(MTLVertexDescriptor *vd, PLJ110NmVertexDescriptor *out, NSString **why) {
    memset(out, 0, sizeof *out);
    if (!vd) return true;
    for (uint32_t a = 0; a < PLJ110NMC_MAX_VERTEX_ATTRIBS; ++a) {
        MTLVertexAttributeDescriptor *ad = vd.attributes[a];
        if (ad.format == MTLVertexFormatInvalid) continue;
        if (ad.bufferIndex >= PLJ110NMC_MAX_VERTEX_BUFFERS) { *why = [NSString stringWithFormat:@"vertex attribute %u buffer index %lu", a, (unsigned long)ad.bufferIndex]; return false; }
        out->attribute_mask |= 1u << a;
        out->attributes[a].format = (uint32_t)ad.format;
        out->attributes[a].offset = (uint32_t)ad.offset;
        out->attributes[a].buffer_index = (uint32_t)ad.bufferIndex;
    }
    for (uint32_t b = 0; b < PLJ110NMC_MAX_VERTEX_BUFFERS; ++b) {
        MTLVertexBufferLayoutDescriptor *ld = vd.layouts[b];
        if (!(out->attribute_mask)) break;
        bool used = false;
        for (uint32_t a = 0; a < PLJ110NMC_MAX_VERTEX_ATTRIBS; ++a)
            if ((out->attribute_mask & (1u << a)) && out->attributes[a].buffer_index == b) used = true;
        if (!used) continue;
        if (ld.stepFunction == MTLVertexStepFunctionPerPatch || ld.stepFunction == MTLVertexStepFunctionPerPatchControlPoint) {
            *why = @"per-patch vertex step functions need tessellation (not supported)";
            return false;
        }
        out->layout_mask |= 1u << b;
        out->layouts[b].stride = (uint32_t)ld.stride;
        out->layouts[b].step_function = (uint32_t)ld.stepFunction;
        out->layouts[b].step_rate = (uint32_t)ld.stepRate;
    }
    return true;
}

static bool plj110nmv2_linked(MTLLinkedFunctions *lf, NSMutableArray *out, NSString **why) {
    (void)why;
    if (!lf) return true;
    // Every declared visible function joins the dispatch universe: direct linked,
    // private, binary (inlined like the rest) and callsite groups (flattened; the
    // runtime id match makes a superset universe exact, never approximate).
    NSMutableArray *all = [NSMutableArray array];
    [all addObjectsFromArray:lf.functions ?: @[]];
    [all addObjectsFromArray:lf.privateFunctions ?: @[]];
    [all addObjectsFromArray:lf.binaryFunctions ?: @[]];
    for (NSString *key in lf.groups) [all addObjectsFromArray:lf.groups[key] ?: @[]];
    for (id f in all)
        if (![out containsObject:f]) [out addObject:f];
    return true;
}

// Compiles the vertex / fragment stages of a render descriptor. fs is nil for a vertex-only pipeline.
/// Fills the colour targets of a C render descriptor from the Metal descriptor (pd.color, pd.color_count).
static void plj110nmv2_fill_color_targets(PLJ110NmRenderPipelineDesc *pd, MTLRenderPipelineDescriptor *d) {
    for (uint32_t i = 0; i < 8; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *a = d.colorAttachments[i];
        PLJ110NmBlendTarget &t = pd->color[i];
        t.pixel_format = (uint32_t)a.pixelFormat;
        if (a.pixelFormat == MTLPixelFormatInvalid) continue;
        pd->color_count = i + 1;
        t.write_mask = (uint32_t)a.writeMask;
        t.blend_enabled = a.blendingEnabled ? 1 : 0;
        t.rgb_op = (uint32_t)a.rgbBlendOperation;
        t.alpha_op = (uint32_t)a.alphaBlendOperation;
        t.src_rgb = (uint32_t)a.sourceRGBBlendFactor;
        t.dst_rgb = (uint32_t)a.destinationRGBBlendFactor;
        t.src_alpha = (uint32_t)a.sourceAlphaBlendFactor;
        t.dst_alpha = (uint32_t)a.destinationAlphaBlendFactor;
    }
}

/// The fragment compile flags of a render pipeline: PLJ110NMC_FLAG_BLEND_DESCRIPTORS when a colour target needs a blend
/// shader or reads the blend constant (plj110nm_render_needs_blend_shader, the PanVK predicate). The flagged variant is a
/// separate compile (its cache key includes the flag), so the plain fragment function stays as it was.
static uint32_t plj110nmv2_fragment_compile_flags(MTLRenderPipelineDescriptor *d) {
    PLJ110NmRenderPipelineDesc pd;
    memset(&pd, 0, sizeof pd);
    plj110nmv2_fill_color_targets(&pd, d);
    return plj110nm_render_needs_blend_shader(&pd) ? PLJ110NMC_FLAG_BLEND_DESCRIPTORS : 0;
}

static bool plj110nmv2_render_stages(id device, MTLRenderPipelineDescriptor *d, MTLPipelineOption options, id storeArchive,
                                 PLJ110NMV2Shader **vsOut, PLJ110NMV2Shader **fsOut, NSError **error) {
    *vsOut = nil;
    *fsOut = nil;
    id<MTLFunction> vf = d.vertexFunction, ff = d.fragmentFunction;
    if (![(id)vf isKindOfClass:[PLJ110NMV2Function class]] || vf.functionType != MTLFunctionTypeVertex) {
        if (error) *error = plj110nmv2_pso_error(@"render pipeline needs a vertex function of this device");
        return false;
    }
    if (ff && (![(id)ff isKindOfClass:[PLJ110NMV2Function class]] || ff.functionType != MTLFunctionTypeFragment)) {
        if (error) *error = plj110nmv2_pso_error(@"fragment function is foreign or not a fragment function");
        return false;
    }
    if (d.maxVertexAmplificationCount > 1) { if (error) *error = plj110nmv2_pso_error(@"vertex amplification is not supported"); return false; }
    NSString *why = nil;
    PLJ110NmVertexDescriptor vd;
    if (!plj110nmv2_vertex_descriptor(d.vertexDescriptor, &vd, &why)) { if (error) *error = plj110nmv2_pso_error(why); return false; }
    NSMutableArray *vlinked = [NSMutableArray array], *flinked = [NSMutableArray array];
    if (!plj110nmv2_linked(d.vertexLinkedFunctions, vlinked, &why) || !plj110nmv2_linked(d.fragmentLinkedFunctions, flinked, &why)) {
        if (error) *error = plj110nmv2_pso_error(why);
        return false;
    }
    uint32_t samples = (uint32_t)(d.rasterSampleCount ?: 1);
    PLJ110NMV2StageRequest vr = {};
    vr.function = (PLJ110NMV2Function *)vf;
    vr.vertex_descriptor = d.vertexDescriptor ? &vd : NULL;
    vr.sample_count = samples;
    vr.linked = vlinked;
    vr.preloaded = d.vertexPreloadedLibraries;
    vr.archives = d.binaryArchives;
    vr.fail_on_archive_miss = (options & MTLPipelineOptionFailOnBinaryArchiveMiss) != 0;
    vr.store_archive = storeArchive;
    PLJ110NMV2Shader *vs = plj110nmv2_compile_stage(device, &vr, error);
    if (!vs) { ++g_pso_failed; return false; }
    PLJ110NMV2Shader *fs = nil;
    if (ff && d.rasterizationEnabled) {
        PLJ110NMV2StageRequest fr = {};
        fr.function = (PLJ110NMV2Function *)ff;
        fr.compile_flags = plj110nmv2_fragment_compile_flags(d);
        for (int i = 0; i < 8; ++i) fr.color_formats[i] = (uint32_t)d.colorAttachments[i].pixelFormat;
        fr.depth_format = (uint32_t)d.depthAttachmentPixelFormat;
        fr.stencil_format = (uint32_t)d.stencilAttachmentPixelFormat;
        fr.sample_count = samples;
        fr.vs_varying_layout = vs->_result.varying_layout;
        fr.vs_varying_layout_size = vs->_result.varying_layout_size;
        fr.linked = flinked;
        fr.preloaded = d.fragmentPreloadedLibraries;
        fr.archives = d.binaryArchives;
        fr.fail_on_archive_miss = vr.fail_on_archive_miss;
        fr.store_archive = storeArchive;
        fs = plj110nmv2_compile_stage(device, &fr, error);
        if (!fs) { ++g_pso_failed; return false; }
    }
    *vsOut = vs;
    *fsOut = fs;
    return true;
}

static PLJ110NMV2RenderPipelineState *plj110nmv2_new_render_pipeline(id device, MTLRenderPipelineDescriptor *d, MTLPipelineOption options,
                                                             MTLRenderPipelineReflection **reflection, NSError **error) {
    if (reflection) *reflection = nil;
    if (error) *error = nil;
    PLJ110NMV2State *st = plj110nmv2_state(device);
    if (!st || !d) { if (error) *error = plj110nmv2_pso_error(@"no device or descriptor"); return nil; }
    PLJ110NMV2Shader *vs = nil, *fs = nil;
    if (!plj110nmv2_render_stages(device, d, options, nil, &vs, &fs, error)) return nil;
    PLJ110NmRenderPipelineDesc pd;
    memset(&pd, 0, sizeof pd);
    pd.vertex_shader = vs->_handle;
    pd.fragment_shader = fs ? fs->_handle : 0;
    PLJ110NMV2RenderPipelineState *p = [PLJ110NMV2RenderPipelineState new];
    plj110nmv2_fill_color_targets(&pd, d);
    for (uint32_t i = 0; i < 8; ++i) p->_colorFormats[i] = (uint32_t)d.colorAttachments[i].pixelFormat;
    pd.depth_format = (uint32_t)d.depthAttachmentPixelFormat;
    pd.stencil_format = (uint32_t)d.stencilAttachmentPixelFormat;
    pd.sample_count = (uint32_t)(d.rasterSampleCount ?: 1);
    pd.alpha_to_coverage = d.alphaToCoverageEnabled ? 1 : 0;
    pd.alpha_to_one = d.alphaToOneEnabled ? 1 : 0;
    pd.rasterization_enabled = d.rasterizationEnabled ? 1 : 0;
    pd.topology_class = (uint32_t)d.inputPrimitiveTopology;
    int32_t r = plj110nm_render_pipeline_create(st->_dev, &pd, &p->_pipeline);
    if (r != PLJ110NM_OK) {
        if (error) *error = plj110nmv2_pso_error([NSString stringWithFormat:@"plj110nm_render_pipeline_create r=%d color=%u,%u,%u,%u,%u,%u,%u,%u z=%u s=%u samples=%u %@",
            r, p->_colorFormats[0], p->_colorFormats[1], p->_colorFormats[2], p->_colorFormats[3],
            p->_colorFormats[4], p->_colorFormats[5], p->_colorFormats[6], p->_colorFormats[7],
            pd.depth_format, pd.stencil_format, pd.sample_count, plj110nmv2_last_error(st)]);
        return nil;
    }
    p->_device = device;
    p->_vs = vs;
    p->_fs = fs;
    p->_descriptor = [d copy];
    p->_supportICB = d.supportIndirectCommandBuffers;
    p->_depthFormat = pd.depth_format;
    p->_stencilFormat = pd.stencil_format;
    p->_sampleCount = pd.sample_count;
    if (fs && fs->_result.reflection.fb_fetch_mask) { uint32_t bytes=0; for (uint32_t i=0;i<8;++i) if (fs->_result.reflection.fb_fetch_mask & (1u<<i)) bytes += (p->_colorFormats[i]==MTLPixelFormatRGBA16Float||p->_colorFormats[i]==MTLPixelFormatRGBA16Unorm||p->_colorFormats[i]==MTLPixelFormatRGBA16Sint||p->_colorFormats[i]==MTLPixelFormatRGBA16Uint)?8:(p->_colorFormats[i]==MTLPixelFormatRGBA32Float||p->_colorFormats[i]==MTLPixelFormatRGBA32Sint||p->_colorFormats[i]==MTLPixelFormatRGBA32Uint)?16:4; p->_imageblockSampleLength=bytes; }
    p.label = d.label;
    if (reflection && plj110nmv2_wants_reflection(options)) {
        PLJ110NMV2RenderPipelineReflection *refl = [PLJ110NMV2RenderPipelineReflection new];
        refl->_vertex = plj110nmv2_function_arguments((PLJ110NMV2Function *)d.vertexFunction, error);
        refl->_fragment = d.fragmentFunction ? plj110nmv2_function_arguments((PLJ110NMV2Function *)d.fragmentFunction, error) : @[];
        if (!refl->_vertex || !refl->_fragment) return nil;
        *reflection = refl;
    }
    ++g_pso_render;
    return p;
}

static bool plj110nmv2_stage_input_empty(MTLStageInputOutputDescriptor *s) {
    if (!s) return true;
    for (NSUInteger i = 0; i < 31; ++i)
        if (s.attributes[i].format != MTLAttributeFormatInvalid) return false;
    return true;
}

static PLJ110NMV2Shader *plj110nmv2_compute_stage(id device, MTLComputePipelineDescriptor *d, MTLPipelineOption options, id storeArchive, NSError **error, uint32_t ib_w = 0, uint32_t ib_h = 0, uint32_t tg_x = 0, uint32_t tg_y = 0) {
    id<MTLFunction> f = d.computeFunction;
    if (![(id)f isKindOfClass:[PLJ110NMV2Function class]] || f.functionType != MTLFunctionTypeKernel) {
        if (error) *error = plj110nmv2_pso_error(@"compute pipeline needs a kernel function of this device");
        return nil;
    }
    if (!plj110nmv2_stage_input_empty(d.stageInputDescriptor)) { if (error) *error = plj110nmv2_pso_error(@"compute stage-in is not supported"); return nil; }
    NSString *why = nil;
    NSMutableArray *linked = [NSMutableArray array];
    if (!plj110nmv2_linked(d.linkedFunctions, linked, &why)) { if (error) *error = plj110nmv2_pso_error(why); return nil; }
    PLJ110NMV2StageRequest cr = {};
    cr.function = (PLJ110NMV2Function *)f;
    cr.local_size[0] = tg_x ?: ib_w; cr.local_size[1] = tg_y ?: ib_h; cr.local_size[2] = ib_w ? 1 : 0;
    cr.imageblock_width = ib_w; cr.imageblock_height = ib_h;
    cr.linked = linked;
    cr.preloaded = d.preloadedLibraries;
    cr.archives = d.binaryArchives;
    cr.fail_on_archive_miss = (options & MTLPipelineOptionFailOnBinaryArchiveMiss) != 0;
    cr.store_archive = storeArchive;
    PLJ110NMV2Shader *cs = plj110nmv2_compile_stage(device, &cr, error);
    if (!cs) ++g_pso_failed;
    return cs;
}

extern "C" uint64_t plj110nmv2_imageblock_variant(id device, id pipelineObj, NSUInteger w, NSUInteger h, NSUInteger tx, NSUInteger ty, NSString **why) {
    PLJ110NMV2ComputePipelineState *p = (PLJ110NMV2ComputePipelineState *)pipelineObj;
    NSString *key = [NSString stringWithFormat:@"%lux%lu/%lux%lu", (unsigned long)w, (unsigned long)h, (unsigned long)tx, (unsigned long)ty];
    @synchronized (p) {
        NSArray *hit = p->_imageblockVariants[key];
        if (hit) return [hit[0] unsignedLongLongValue];
        NSError *error = nil;
        PLJ110NMV2Shader *cs = plj110nmv2_compute_stage(device, p->_imageblockDescriptor,
                                                        MTLPipelineOptionNone, nil, &error,
                                                        (uint32_t)w, (uint32_t)h, (uint32_t)tx, (uint32_t)ty);
        if (!cs) { if (why) *why = error.localizedDescription; return 0; }
        PLJ110NMV2State *st = plj110nmv2_state(device);
        PLJ110NmComputePipelineDesc pd; memset(&pd, 0, sizeof pd);
        pd.shader = cs->_handle;
        pd.max_threads_per_group = (uint32_t)MIN(kPLJ110MaxThreadsPerGroup, tx * ty);
        uint64_t handle = 0;
        int32_t r = plj110nm_compute_pipeline_create(st->_dev, &pd, &handle);
        if (r != PLJ110NM_OK) { if (why) *why = plj110nmv2_last_error(st); return 0; }
        if (!p->_imageblockVariants) p->_imageblockVariants = [NSMutableDictionary dictionary];
        p->_imageblockVariants[key] = @[@(handle), cs];
        p->_cs = cs;
        p->_staticThreadgroupMemory = cs->_result.reflection.wls_size;
        if (cs->_result.reflection.imageblock_stride) p->_imageblockStride = cs->_result.reflection.imageblock_stride;
        else if (w && h) p->_imageblockStride = cs->_result.reflection.wls_size / (w * h);
        plj110nmv2_log("PLJ110 NMV2 TILE: imageblock variant compiled %lux%lu wls=%u stride~%lu",
                       (unsigned long)w, (unsigned long)h, cs->_result.reflection.wls_size,
                       (unsigned long)p->_imageblockStride);
        return handle;
    }
}

static PLJ110NMV2ComputePipelineState *plj110nmv2_new_compute_pipeline(id device, MTLComputePipelineDescriptor *d, MTLPipelineOption options,
                                                               MTLComputePipelineReflection **reflection, NSError **error) {
    if (reflection) *reflection = nil;
    if (error) *error = nil;
    PLJ110NMV2State *st = plj110nmv2_state(device);
    if (!st || !d) { if (error) *error = plj110nmv2_pso_error(@"no device or descriptor"); return nil; }
    PLJ110NMV2Shader *cs = plj110nmv2_compute_stage(device, d, options, nil, error);
    if (!cs) {
        // Tile-kernel [[imageblock]]: dimensions arrive at encode time, so defer
        // compilation to first dispatch instead of failing creation (the caller
        // has no fallback; supportsTileShaders/supportsImageBlocks answer NO).
        NSString *desc = error && *error ? (*error).localizedDescription : @"";
        if ([desc containsString:@"tile dimensions unknown"]) {
            PLJ110NMV2ComputePipelineState *p = [PLJ110NMV2ComputePipelineState new];
            p->_device = device;
            p->_imageblockDeferred = YES;
            p->_imageblockDescriptor = [d copy];
            p->_maxThreads = d.maxTotalThreadsPerThreadgroup
                ? MIN(kPLJ110MaxThreadsPerGroup, d.maxTotalThreadsPerThreadgroup)
                : kPLJ110MaxThreadsPerGroup;
            p->_executionWidth = kPLJ110WarpWidth;
            p->_supportICB = d.supportIndirectCommandBuffers;
            p.label = d.label;
            if (error) *error = nil;
            plj110nmv2_log("PLJ110 NMV2 TILE: imageblock pipeline deferred function=%s",
                           ((PLJ110NMV2Function *)d.computeFunction)->_name.UTF8String ?: "?");
            ++g_pso_compute;
            return p;
        }
        return nil;
    }
    const PLJ110NmReflection &rf = cs->_result.reflection;
    NSUInteger regs = rf.work_reg_count <= 32 ? 32 : 64;
    NSUInteger maxThreads = MIN(kPLJ110MaxThreadsPerGroup, kPLJ110RegistersPerCore / regs);
    bool fixed = !(rf.flags & PLJ110NMC_REFL_WG_SIZE_VARIABLE) && rf.local_size[0] && rf.local_size[1] && rf.local_size[2];
    if (fixed) maxThreads = MIN(maxThreads, (NSUInteger)rf.local_size[0] * rf.local_size[1] * rf.local_size[2]);
    if (d.maxTotalThreadsPerThreadgroup) maxThreads = MIN(maxThreads, d.maxTotalThreadsPerThreadgroup);
    PLJ110NmComputePipelineDesc pd;
    memset(&pd, 0, sizeof pd);
    pd.shader = cs->_handle;
    pd.max_threads_per_group = (uint32_t)maxThreads;
    PLJ110NMV2ComputePipelineState *p = [PLJ110NMV2ComputePipelineState new];
    int32_t r = plj110nm_compute_pipeline_create(st->_dev, &pd, &p->_pipeline);
    if (r != PLJ110NM_OK) {
        if (error) *error = plj110nmv2_pso_error([NSString stringWithFormat:@"plj110nm_compute_pipeline_create r=%d %@", r, plj110nmv2_last_error(st)]);
        return nil;
    }
    p->_device = device;
    p->_cs = cs;
    p->_descriptor = [d copy];
    p->_maxThreads = maxThreads;
    p->_executionWidth = rf.subgroup_size ? rf.subgroup_size : kPLJ110WarpWidth;
    p->_staticThreadgroupMemory = rf.wls_size;
    p->_supportICB = d.supportIndirectCommandBuffers;
    p.label = d.label;
    if (reflection && plj110nmv2_wants_reflection(options)) {
        PLJ110NMV2ComputePipelineReflection *refl = [PLJ110NMV2ComputePipelineReflection new];
        refl->_args = plj110nmv2_function_arguments((PLJ110NMV2Function *)d.computeFunction, error);
        if (!refl->_args) return nil;
        *reflection = refl;
    }
    ++g_pso_compute;
    return p;
}


// ---------------------------------------------------------------------------------------------
// Tile pipelines. Compilation defers to first dispatch: tile dimensions, pass
// extent and threadsPerTile are encode-time values. The variant is a compute
// pipeline whose prologue/epilogue seed/writeback the colour attachments
// (compiler imageblock masks); the encoder binds attachments at TEXTURE 120+i.

static PLJ110NMV2Shader *plj110nmv2_tile_stage(id device, MTLTileRenderPipelineDescriptor *d,
                                               NSUInteger w, NSUInteger h, NSUInteger tx, NSUInteger ty,
                                               NSUInteger pw, NSUInteger ph, NSUInteger layers,
                                               MTLPipelineOption options, id storeArchive, NSError **error) {
    id<MTLFunction> f = d.tileFunction;
    if (![(id)f isKindOfClass:[PLJ110NMV2Function class]] || f.functionType != MTLFunctionTypeKernel) {
        if (error) *error = plj110nmv2_pso_error(@"tile pipeline needs a kernel function of this device");
        return nil;
    }
    NSString *why = nil;
    NSMutableArray *linked = [NSMutableArray array];
    if (!plj110nmv2_linked(d.linkedFunctions, linked, &why)) {
        if (error) *error = plj110nmv2_pso_error(why);
        return nil;
    }
    PLJ110NMV2StageRequest tr = {};
    tr.function = (PLJ110NMV2Function *)f;
    for (int i = 0; i < 8; ++i) tr.color_formats[i] = (uint32_t)d.colorAttachments[i].pixelFormat;
    tr.sample_count = (uint32_t)(d.rasterSampleCount ?: 1);
    tr.local_size[0] = (uint32_t)tx; tr.local_size[1] = (uint32_t)ty; tr.local_size[2] = 1;
    tr.linked = linked;
    tr.archives = d.binaryArchives;
    tr.fail_on_archive_miss = (options & MTLPipelineOptionFailOnBinaryArchiveMiss) != 0;
    tr.store_archive = storeArchive;
    // Seed + writeback every declared colour attachment; the compiler fails
    // precisely if the kernel has no [[color(i)]] field for one of them.
    uint32_t mask = 0;
    for (int i = 0; i < 8; ++i) if (tr.color_formats[i]) mask |= 1u << i;
    tr.imageblock_seed_mask = mask;
    tr.imageblock_writeback_mask = mask;
    tr.imageblock_extent[0] = (uint32_t)pw;
    tr.imageblock_extent[1] = (uint32_t)ph;
    tr.imageblock_layers = (uint32_t)layers;
    tr.imageblock_width = (uint32_t)w;
    tr.imageblock_height = (uint32_t)h;
    PLJ110NMV2Shader *cs = plj110nmv2_compile_stage(device, &tr, error);
    if (!cs) ++g_pso_failed;
    return cs;
}

extern "C" uint64_t plj110nmv2_tile_variant(id device, id pipelineObj, NSUInteger w, NSUInteger h,
                                            NSUInteger tx, NSUInteger ty, NSUInteger pw, NSUInteger ph,
                                            NSUInteger layers, PLJ110NMV2Shader **shaderOut, NSString **why) {
    PLJ110NMV2RenderPipelineState *p = (PLJ110NMV2RenderPipelineState *)pipelineObj;
    NSString *key = [NSString stringWithFormat:@"%lux%lu/%lux%lu/%lux%lu/%lu",
                     (unsigned long)w, (unsigned long)h, (unsigned long)tx, (unsigned long)ty,
                     (unsigned long)pw, (unsigned long)ph, (unsigned long)layers];
    @synchronized (p) {
        NSArray *hit = p->_tileVariants[key];
        if (hit) {
            if (shaderOut) *shaderOut = hit[1];
            return [hit[0] unsignedLongLongValue];
        }
        NSError *error = nil;
        PLJ110NMV2Shader *cs = plj110nmv2_tile_stage(device, p->_tileDescriptor, w, h, tx, ty, pw, ph,
                                                     layers, MTLPipelineOptionNone, nil, &error);
        if (!cs) { if (why) *why = error.localizedDescription; return 0; }
        PLJ110NMV2State *st = plj110nmv2_state(device);
        PLJ110NmComputePipelineDesc pd; memset(&pd, 0, sizeof pd);
        pd.shader = cs->_handle;
        pd.max_threads_per_group = (uint32_t)MIN(kPLJ110MaxThreadsPerGroup, tx * ty);
        uint64_t handle = 0;
        int32_t r = plj110nm_compute_pipeline_create(st->_dev, &pd, &handle);
        if (r != PLJ110NM_OK) { if (why) *why = plj110nmv2_last_error(st); return 0; }
        if (!p->_tileVariants) p->_tileVariants = [NSMutableDictionary dictionary];
        p->_tileVariants[key] = @[@(handle), cs];
        p->_tileStaticThreadgroupMemory = cs->_result.reflection.wls_size;
        if (cs->_result.reflection.imageblock_stride)
            p->_imageblockSampleLength = cs->_result.reflection.imageblock_stride;
        if (shaderOut) *shaderOut = cs;
        plj110nmv2_log("PLJ110 NMV2 TILE: tile variant compiled tile=%lux%lu threads=%lux%lu pass=%lux%lu layers=%lu wls=%u stride=%u samples=%u color_mask=%x",
                       (unsigned long)w, (unsigned long)h, (unsigned long)tx, (unsigned long)ty,
                       (unsigned long)pw, (unsigned long)ph, (unsigned long)layers,
                       cs->_result.reflection.wls_size, cs->_result.reflection.imageblock_stride,
                       cs->_result.reflection.imageblock_sample_count,
                       cs->_result.reflection.imageblock_color_mask);
        return handle;
    }
}

static PLJ110NMV2RenderPipelineState *plj110nmv2_new_tile_pipeline(id device, MTLTileRenderPipelineDescriptor *d,
                                                                    MTLPipelineOption options,
                                                                    MTLRenderPipelineReflection **reflection,
                                                                    NSError **error) {
    if (reflection) *reflection = nil;
    if (error) *error = nil;
    if (!d || !d.tileFunction) {
        if (error) *error = plj110nmv2_pso_error(@"tile pipeline needs a tile function");
        return nil;
    }
    if (![(id)d.tileFunction isKindOfClass:[PLJ110NMV2Function class]] ||
        d.tileFunction.functionType != MTLFunctionTypeKernel) {
        if (error) *error = plj110nmv2_pso_error(@"tile function is foreign or not a kernel function");
        return nil;
    }
    PLJ110NMV2RenderPipelineState *p = [PLJ110NMV2RenderPipelineState new];
    p->_device = device;
    p->_isTile = YES;
    p->_tileDescriptor = [d copy];
    p->_supportICB = [d respondsToSelector:@selector(supportIndirectCommandBuffers)]
        ? ((BOOL (*)(id, SEL))objc_msgSend)(d, @selector(supportIndirectCommandBuffers)) : NO;
    p->_sampleCount = (uint32_t)(d.rasterSampleCount ?: 1);
    for (int i = 0; i < 8; ++i) p->_colorFormats[i] = (uint32_t)d.colorAttachments[i].pixelFormat;
    p->_tileThreadgroupMatches = d.threadgroupSizeMatchesTileSize;
    p->_tileMaxThreads = d.maxTotalThreadsPerThreadgroup
        ? MIN(kPLJ110MaxThreadsPerGroup, d.maxTotalThreadsPerThreadgroup)
        : kPLJ110MaxThreadsPerGroup;
    // imageblockSampleLength estimate until a variant compiles (stride known then).
    uint32_t bytes = 0;
    for (int i = 0; i < 8; ++i) {
        uint32_t f = p->_colorFormats[i];
        if (!f) continue;
        bytes += (f == MTLPixelFormatRGBA16Float || f == MTLPixelFormatRGBA16Unorm ||
                  f == MTLPixelFormatRGBA16Sint || f == MTLPixelFormatRGBA16Uint ||
                  f == MTLPixelFormatRG32Float || f == MTLPixelFormatRG32Sint ||
                  f == MTLPixelFormatRG32Uint) ? 8
               : (f == MTLPixelFormatRGBA32Float || f == MTLPixelFormatRGBA32Sint ||
                  f == MTLPixelFormatRGBA32Uint) ? 16 : 4;
    }
    p->_imageblockSampleLength = bytes;
    p.label = d.label;
    if (reflection && plj110nmv2_wants_reflection(options)) {
        PLJ110NMV2RenderPipelineReflection *refl = [PLJ110NMV2RenderPipelineReflection new];
        refl->_vertex = @[];
        refl->_fragment = @[];
        refl->_tile = plj110nmv2_function_arguments((PLJ110NMV2Function *)d.tileFunction, error);
        if (!refl->_tile) return nil;
        *reflection = refl;
    }
    plj110nmv2_log("PLJ110 NMV2 TILE: tile pipeline created function=%s samples=%u colors=%u,%u,%u,%u",
                   ((PLJ110NMV2Function *)d.tileFunction)->_name.UTF8String ?: "?",
                   p->_sampleCount, p->_colorFormats[0], p->_colorFormats[1],
                   p->_colorFormats[2], p->_colorFormats[3]);
    ++g_pso_render;
    return p;
}

// ---------------------------------------------------------------------------------------------
// Binary archive.

@implementation PLJ110NMV2BinaryArchive
- (void)dealloc {
    if (_cache) plj110nm_cache_close(_cache);
    if (_dir) [[NSFileManager defaultManager] removeItemAtPath:_dir error:nil];
}
- (NSUInteger)options { return 0; }
- (BOOL)fail:(NSError **)error code:(NSInteger)code what:(NSString *)what {
    if (error) *error = plj110nmv2_error(MTLBinaryArchiveDomain, code, what);
    return NO;
}
- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)error {
    if (error) *error = nil;
    NSError *e = nil;
    if (!plj110nmv2_compute_stage(_device, d, MTLPipelineOptionNone, self, &e))
        return [self fail:error code:MTLBinaryArchiveErrorCompilationFailure what:e.localizedDescription];
    return YES;
}
- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)error {
    if (error) *error = nil;
    NSError *e = nil;
    PLJ110NMV2Shader *vs = nil, *fs = nil;
    if (!plj110nmv2_render_stages(_device, d, MTLPipelineOptionNone, self, &vs, &fs, &e))
        return [self fail:error code:MTLBinaryArchiveErrorCompilationFailure what:e.localizedDescription];
    return YES;
}
- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(MTLTileRenderPipelineDescriptor *)d error:(NSError **)error {
    // No tile dimensions at archive time: compile the canonical 16x16 tile /
    // 16x16 threads / exact-grid variant into the archive. Other dimensions
    // compile on demand at dispatch (archive miss is not a failure there).
    if (error) *error = nil;
    NSError *e = nil;
    if (!plj110nmv2_tile_stage(_device, d, 16, 16, 16, 16, 0, 0, 1, MTLPipelineOptionNone, self, &e))
        return [self fail:error code:MTLBinaryArchiveErrorCompilationFailure what:e.localizedDescription];
    return YES;
}
- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(MTLMeshRenderPipelineDescriptor *)d error:(NSError **)error {
    return [self fail:error code:MTLBinaryArchiveErrorCompilationFailure what:@"mesh shaders are not supported"];
}
- (BOOL)addLibraryWithDescriptor:(MTLStitchedLibraryDescriptor *)d error:(NSError **)error {
    return [self fail:error code:MTLBinaryArchiveErrorCompilationFailure what:@"stitched libraries are not supported"];
}
// A standalone function: kernels compile as for a compute pipeline; vertex/fragment functions with the
// default render state (no vertex descriptor, no attachments).
- (BOOL)addFunctionWithDescriptor:(MTLFunctionDescriptor *)d library:(id<MTLLibrary>)library error:(NSError **)error {
    if (error) *error = nil;
    if (![(id)library isKindOfClass:[PLJ110NMV2Library class]]) return [self fail:error code:MTLBinaryArchiveErrorInvalidFile what:@"foreign library"];
    NSError *e = nil;
    id<MTLFunction> f = [library newFunctionWithDescriptor:d error:&e];
    if (!f) return [self fail:error code:MTLBinaryArchiveErrorCompilationFailure what:e.localizedDescription];
    PLJ110NMV2StageRequest sr = {};
    sr.function = (PLJ110NMV2Function *)f;
    sr.sample_count = 1;
    sr.store_archive = self;
    if (!plj110nmv2_compile_stage(_device, &sr, &e)) return [self fail:error code:MTLBinaryArchiveErrorCompilationFailure what:e.localizedDescription];
    return YES;
}
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {
    if (error) *error = nil;
    if (!url.isFileURL) return [self fail:error code:MTLBinaryArchiveErrorInvalidFile what:@"a file URL is required"];
    uint32_t entries = 0;
    PLJ110NmcStatus s;
    {
        std::lock_guard<std::mutex> g(_lock);
        s = plj110nm_seed_pack_build_from_dir(_dir.fileSystemRepresentation, url.fileSystemRepresentation, &entries);
    }
    if (s != PLJ110NMC_OK)
        return [self fail:error code:MTLBinaryArchiveErrorInvalidFile what:[NSString stringWithFormat:@"archive serialize failed (%s)", plj110nm_status_string(s)]];
    plj110nmv2_log("binary archive serialized entries=%u path=%s", entries, url.fileSystemRepresentation);
    return YES;
}
@end

// ---------------------------------------------------------------------------------------------
// Device methods.

@implementation PLJ110NMV2DeviceMethods (OEPipelines)
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)error {
    return plj110nmv2_new_render_pipeline(self, d, MTLPipelineOptionNone, NULL, error);
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error {
    MTLRenderPipelineReflection *refl = nil;
    id<MTLRenderPipelineState> p = plj110nmv2_new_render_pipeline(self, d, o, reflection ? &refl : NULL, error);
    if (reflection) *reflection = refl;
    return p;
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler {
    MTLRenderPipelineDescriptor *copy = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLRenderPipelineState> p = plj110nmv2_new_render_pipeline(self, copy, MTLPipelineOptionNone, NULL, &error);
        if (handler) handler(p, error);
    });
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    MTLRenderPipelineDescriptor *copy = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        MTLRenderPipelineReflection *refl = nil;
        id<MTLRenderPipelineState> p = plj110nmv2_new_render_pipeline(self, copy, o, &refl, &error);
        if (handler) handler(p, refl, error);
    });
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error {
    MTLRenderPipelineReflection *refl = nil;
    id<MTLRenderPipelineState> p = plj110nmv2_new_tile_pipeline(self, d, o, reflection ? &refl : NULL, error);
    if (reflection) *reflection = refl;
    return p;
}
- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    MTLTileRenderPipelineDescriptor *copy = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        MTLRenderPipelineReflection *refl = nil;
        id<MTLRenderPipelineState> p = plj110nmv2_new_tile_pipeline(self, copy, o, &refl, &error);
        if (handler) handler(p, refl, error);
    });
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error {
    if (reflection) *reflection = nil;
    if (error) *error = plj110nmv2_pso_error(@"mesh shaders are not supported");
    return nil;
}
- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)d options:(MTLPipelineOption)o
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    if (handler) handler(nil, nil, plj110nmv2_pso_error(@"mesh shaders are not supported"));
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)o
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)reflection error:(NSError **)error {
    MTLComputePipelineReflection *refl = nil;
    id<MTLComputePipelineState> p = plj110nmv2_new_compute_pipeline(self, d, o, reflection ? &refl : NULL, error);
    if (reflection) *reflection = refl;
    return p;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)error {
    return plj110nmv2_new_compute_pipeline(self, d, MTLPipelineOptionNone, NULL, error);
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)o
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    MTLComputePipelineDescriptor *copy = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        MTLComputePipelineReflection *refl = nil;
        id<MTLComputePipelineState> p = plj110nmv2_new_compute_pipeline(self, copy, o, &refl, &error);
        if (handler) handler(p, refl, error);
    });
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    MTLComputePipelineDescriptor *copy = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLComputePipelineState> p = plj110nmv2_new_compute_pipeline(self, copy, MTLPipelineOptionNone, NULL, &error);
        if (handler) handler(p, error);
    });
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)f options:(MTLPipelineOption)o
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection error:(NSError **)error {
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = f;
    return [self newComputePipelineStateWithDescriptor:d options:o reflection:reflection error:error];
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)f error:(NSError **)error {
    return [self newComputePipelineStateWithFunction:f options:MTLPipelineOptionNone reflection:NULL error:error];
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)f completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = f;
    [self newComputePipelineStateWithDescriptor:d completionHandler:handler];
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)f options:(MTLPipelineOption)o
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = f;
    [self newComputePipelineStateWithDescriptor:d options:o completionHandler:handler];
}

- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)d error:(NSError **)error {
    if (error) *error = nil;
    NSURL *url = d.url;
    if (url && !url.isFileURL) { if (error) *error = plj110nmv2_error(MTLBinaryArchiveDomain, MTLBinaryArchiveErrorInvalidFile, @"a file URL is required"); return nil; }
    if (url && ![[NSFileManager defaultManager] isReadableFileAtPath:url.path]) {
        if (error) *error = plj110nmv2_error(MTLBinaryArchiveDomain, MTLBinaryArchiveErrorInvalidFile, [NSString stringWithFormat:@"archive %@ not readable", url.path]);
        return nil;
    }
    NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:
                     [NSString stringWithFormat:@"plj110nmv2-archive-%@", [NSUUID UUID].UUIDString]];
    if (![[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil]) {
        if (error) *error = plj110nmv2_error(MTLBinaryArchiveDomain, MTLBinaryArchiveErrorInvalidFile, @"cannot create the archive's working directory");
        return nil;
    }
    const char *pack = url.fileSystemRepresentation;
    PLJ110NmCacheConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.user_dir = dir.fileSystemRepresentation;
    cfg.seed_packs = url ? &pack : NULL;
    cfg.seed_pack_count = url ? 1 : 0;
    PLJ110NMV2BinaryArchive *a = [PLJ110NMV2BinaryArchive new];
    a->_device = (id<MTLDevice>)self;
    a->_dir = dir;
    a->_url = url;
    PLJ110NmcStatus s = plj110nm_cache_open(&cfg, &a->_cache);
    if (s != PLJ110NMC_OK) {
        if (error) *error = plj110nmv2_error(MTLBinaryArchiveDomain, MTLBinaryArchiveErrorInvalidFile, [NSString stringWithFormat:@"archive open failed (%s)", plj110nm_status_string(s)]);
        return nil;   // dealloc removes dir
    }
    ++g_archives;
    return a;
}

- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(kPLJ110MaxThreadsPerGroup, kPLJ110MaxThreadsPerGroup, kPLJ110MaxThreadsPerGroup); }
- (NSUInteger)maxThreadgroupMemoryLength { return kPLJ110MaxThreadgroupMemory; }
@end

extern "C" size_t plj110nmv2_pipelines_status(char *out, size_t size) {
    return (size_t)snprintf(out, size, "pso_render=%llu pso_compute=%llu pso_failed=%llu archives=%llu",
                            (unsigned long long)g_pso_render.load(), (unsigned long long)g_pso_compute.load(),
                            (unsigned long long)g_pso_failed.load(), (unsigned long long)g_archives.load());
}

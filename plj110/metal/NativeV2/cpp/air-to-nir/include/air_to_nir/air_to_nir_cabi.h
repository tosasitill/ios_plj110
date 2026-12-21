/* SPDX-License-Identifier: MIT */
/* Internal frontend C ABI of the AIR -> NIR compiler (vendored from NativeMetal f884d7ea,
 * retargeted from Adreno IR3 to Mali v14 / Panfrost).  The public, stable API of this line is
 * include/plj110nm_compiler.h; this header keeps NativeMetal's metallib inspection helpers and the
 * frontend request struct used by the unit tests.  Zero libLLVM, zero Vulkan runtime linkage. */
#ifndef NATIVE_METAL_AIR_TO_NIR_CABI_H
#define NATIVE_METAL_AIR_TO_NIR_CABI_H

#include <stddef.h>
#include <stdint.h>

#include "plj110nm_compiler.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NM_AIR_GPU_MALI_MT6993      UINT64_C(0xe8800010)
#define NM_AIR_CABI_VERSION         UINT32_C(6) /* v6: Mali v14 retarget (PLJ110NmCompileResult output) */

typedef struct NmAirCompiler NmAirCompiler;

typedef enum NmAirShaderStage {
    NM_AIR_STAGE_VERTEX   = 0,
    NM_AIR_STAGE_FRAGMENT = 1,
    NM_AIR_STAGE_COMPUTE  = 2,
    NM_AIR_STAGE_VISIBLE  = 4,
    NM_AIR_STAGE_UNKNOWN  = 255,
} NmAirShaderStage;

typedef enum NmAirStatus {
    NM_AIR_OK                           = 0,
    NM_AIR_ERR_INVALID_ARGUMENT         = -1,
    NM_AIR_ERR_UNSUPPORTED_CHIP         = -2,
    NM_AIR_ERR_INVALID_MTLB             = -3,
    NM_AIR_ERR_FUNCTION_NOT_FOUND       = -4,
    NM_AIR_ERR_INVALID_BITCODE          = -5,
    NM_AIR_ERR_UNSUPPORTED_STAGE        = -6,
    NM_AIR_ERR_UNSUPPORTED_OPCODE       = -7,
    NM_AIR_ERR_UNSUPPORTED_INTRINSIC    = -8,
    NM_AIR_ERR_MISSING_LINKED_FUNCTION  = -9,
    NM_AIR_ERR_MISSING_REQUIRED_FC      = -10,
    NM_AIR_ERR_NIR_LOWERING_FAILED      = -11,
    NM_AIR_ERR_NIR_VALIDATION_FAILED    = -12,
    NM_AIR_ERR_IR3_COMPILE_FAILED       = -13, /* backend compile failed (name kept for source compat) */
    NM_AIR_ERR_BACKEND_UNAVAILABLE      = -14,
    NM_AIR_ERR_OUT_OF_MEMORY            = -15,
} NmAirStatus;

enum NmAirCompileFlags {
    NM_AIR_FLAG_ALLOW_FP16      = 1u << 0, /* Preserve native 16-bit half ALU */
    NM_AIR_FLAG_BINDLESS        = 1u << 1, /* Ignored on Mali (textures always use resource-table handles) */
    NM_AIR_FLAG_CAPTURE_DISASM  = 1u << 2, /* Capture Valhall disassembly string */
    NM_AIR_FLAG_CAPTURE_NIR     = 1u << 3, /* Capture lowered NIR text */
    NM_AIR_FLAG_VERIFY_MTLB_SHA = 1u << 4, /* Verify MTLB per-module SHA-256 hash */
    NM_AIR_FLAG_FS_DESC_SET_1   = 1u << 5, /* Ignored on Mali (IR3-only) */
    NM_AIR_FLAG_RASTER_SAMPLES_2 = 1u << 6, /* Render pipeline rasterSampleCount == 2 (air.get_num_samples) */
    NM_AIR_FLAG_RASTER_SAMPLES_4 = 1u << 7, /* Render pipeline rasterSampleCount == 4 (air.get_num_samples) */
    NM_AIR_FLAG_SINGLE_SAMPLE    = 1u << 8, /* Lower texture2d_ms/MS fb-fetch/sample queries to 1x 2D */
    NM_AIR_FLAG_TIER2_ARGBUF     = 1u << 9, /* Lower air.indirect_buffer pointers as Tier-2 64-bit GlobalAddr / desc_set 2&3 */
};

typedef enum NmAirBindingKind {
    NM_AIR_BIND_BUFFER_DEVICE      = 1,
    NM_AIR_BIND_BUFFER_CONSTANT    = 2,
    NM_AIR_BIND_BUFFER_THREADGROUP = 3,
    NM_AIR_BIND_TEXTURE            = 4,
    NM_AIR_BIND_SAMPLER            = 5,
    NM_AIR_BIND_INLINE_SAMPLER     = 6,
    NM_AIR_BIND_FRAMEBUFFER_FETCH  = 7,
    NM_AIR_BIND_ARGUMENT_BUFFER    = 8, /* Metal [[buffer(B)]] argument buffer (POD UBO at slot B; resource fields at 256+B*32+id) */
    NM_AIR_BIND_VISIBLE_FN_TABLE   = 9, /* Metal visible_function_table at [[buffer(N)]] */
    NM_AIR_BIND_IMAGEBLOCK_ATTACHMENT = 12, /* tile kernel colour attachment (see PLJ110NMC_BIND_IMAGEBLOCK_ATTACHMENT) */
} NmAirBindingKind;

typedef enum NmAirAccessFlags {
    NM_AIR_ACCESS_READ  = 1u << 0,
    NM_AIR_ACCESS_WRITE = 1u << 1,
} NmAirAccessFlags;

typedef enum NmAirFuncConstType {
    NM_AIR_FC_BOOL   = 1,
    NM_AIR_FC_INT8   = 2,
    NM_AIR_FC_UINT8  = 3,
    NM_AIR_FC_INT16  = 4,
    NM_AIR_FC_UINT16 = 5,
    NM_AIR_FC_INT32  = 6,
    NM_AIR_FC_UINT32 = 7,
    NM_AIR_FC_FLOAT  = 8,
    NM_AIR_FC_HALF   = 9,
    NM_AIR_FC_INT64  = 10,
    NM_AIR_FC_UINT64 = 11,
    NM_AIR_FC_BFLOAT = 12,
} NmAirFuncConstType;

/* Encode/decode optional vector width (2..4) in NmAirFuncConstInfo.type / NmAirFuncConstValue.type
 * while preserving exact scalar values (bits 8..15 == 0 means scalar / 1 component). */
#define NM_AIR_FC_MAKE_TYPE(base, comps) \
    (((uint32_t)(base) & 0xFFu) | (((uint32_t)(comps) > 1u) ? (((uint32_t)(comps) & 0xFFu) << 8) : 0u))
#define NM_AIR_FC_TYPE_BASE(t) \
    ((uint32_t)(t) & 0xFFu)
#define NM_AIR_FC_TYPE_COMPONENTS(t) \
    ((((uint32_t)(t) >> 8) & 0xFFu) ? (((uint32_t)(t) >> 8) & 0xFFu) : 1u)

typedef struct NmAirFuncConstValue {
    uint32_t index;
    uint32_t type;    /* NM_AIR_FC_MAKE_TYPE(NmAirFuncConstType, 1..4) */
    uint32_t size;    /* bytes (1, 2, 4, 8, or up to 32 for 64-bit vector) */
    uint8_t  data[32];
} NmAirFuncConstValue;

typedef struct NmAirLinkedFunction {
    /* Symbol referenced by caller (e.g. "custom_blend" or "custom_blend.MTL_VISIBLE_FN_REF"). */
    const char    *symbol_name;
    /* Provide EITHER metallib_bytes (+ entry_name) OR bitcode_bytes directly
     * (or both NULL when a VFT entry references a NmAirStitchGraph by symbol_name). */
    const uint8_t *metallib_bytes;
    size_t         metallib_size;
    const uint8_t *bitcode_bytes;
    size_t         bitcode_size;
    /* Optional function name inside metallib/bitcode (defaults to symbol_name if NULL/empty). */
    const char    *entry_name;
    /* Optional per-linked-function Metal function constants (zero-init safe). */
    const NmAirFuncConstValue *func_constants;
    uint32_t                   func_constant_count;
} NmAirLinkedFunction;

typedef struct NmAirVisibleFunctionTable {
    uint32_t                   location_index; /* Metal visible_function_table [[buffer(N)]] index */
    const NmAirLinkedFunction *entries;        /* Table slots 0..entry_count-1 */
    uint32_t                   entry_count;
} NmAirVisibleFunctionTable;

/* Flat POD representation of Apple Metal MTLFunctionStitchingGraph (in-process lowering). */
typedef struct NmAirStitchArg {
    uint32_t is_input; /* 1 = stitched graph input param `index`; 0 = output of nodes[index] */
    uint32_t index;
} NmAirStitchArg;

typedef struct NmAirStitchNode {
    const char           *callee_name;
    const NmAirStitchArg *args;
    uint32_t              arg_count;
} NmAirStitchNode;

typedef struct NmAirStitchGraph {
    const char                *symbol_name;
    const NmAirStitchNode     *nodes;
    uint32_t                   node_count;
    uint32_t                   output_node_index;
    const NmAirLinkedFunction *functions;
    uint32_t                   function_count;
} NmAirStitchGraph;

typedef struct NmAirCompileRequest {
    /* Provide EITHER metallib_bytes (+ function_name) OR bitcode_bytes directly
     * (or both NULL with stitched_functions for a standalone stitched entry function). */
    const uint8_t *metallib_bytes;
    size_t         metallib_size;
    const uint8_t *bitcode_bytes;
    size_t         bitcode_size;
    const char    *function_name;  /* Optional if bitcode/stitched_functions has a single entry point */
    uint32_t       flags;          /* NmAirCompileFlags */
    uint32_t       local_size_override[3]; /* Optional CS workgroup size if non-zero */

    const NmAirFuncConstValue *func_constants;
    uint32_t                   func_constant_count;

    const char *const *missing_linked_functions;
    uint32_t           missing_linked_function_count;

    /* Optional MTLLinkedFunctions direct visible function bindings (zero-init safe). */
    const NmAirLinkedFunction       *linked_functions;
    uint32_t                         linked_function_count;

    /* Optional MTLVisibleFunctionTable bindings (zero-init safe). */
    const NmAirVisibleFunctionTable *visible_function_tables;
    uint32_t                         visible_function_table_count;

    /* Optional MTLFunctionStitchingGraph stitched functions (zero-init safe).
     * Supports linked stitched callees (direct or VFT) and standalone stitched entry functions. */
    const NmAirStitchGraph          *stitched_functions;
    uint32_t                         stitched_function_count;

    /* Render-pass tile kernel seed/writeback (see PLJ110NmCompileRequest). */
    uint32_t imageblock_seed_mask;
    uint32_t imageblock_writeback_mask;
    uint32_t imageblock_extent[2];
    uint32_t imageblock_layers;
    uint32_t imageblock_width;
    uint32_t imageblock_height;
} NmAirCompileRequest;

/* Frontend descriptor slot map (internal; mapped to Mali locations by pan_pipeline, see
 * PLJ110NmBinding for the emitter-facing location):
 *   0..30         : direct [[buffer(0..30)]]          -> FAU 64-bit address at 8*b
 *   32..159       : direct [[texture(0..127)]]        -> TEXTURE table entry t
 *   160..175      : direct [[sampler(0..15)]]         -> SAMPLER table entry s
 *   176..191      : inline constexpr samplers         -> SAMPLER table entry 16+k
 *   192..199      : framebuffer fetch [[color(0..7)]] -> tile-buffer read
 *   256 + B*32+F  : argument buffer field             -> textures TEXTURE 128+32B+F, samplers SAMPLER 64+32B+F,
 *                                                        buffers read as 64-bit pointers from argbuf memory */
typedef struct NmAirBinding {
    uint32_t kind;          /* NmAirBindingKind */
    uint32_t metal_index;   /* Metal [[buffer(N)]] / [[texture(N)]] / [[sampler(N)]] */
    uint32_t desc_set;      /* unused on Mali (0) */
    uint32_t desc_slot;     /* frontend slot (see map above) */
    uint32_t access;        /* NmAirAccessFlags */
    uint32_t address_space; /* LLVM addrspace (1=device, 2=constant, 3=threadgroup) */
    uint32_t tex_dim;       /* 1=1D, 2=2D, 3=3D, 4=Cube, 5=Buffer, 6=2DMS */
    uint32_t tex_array;     /* 1 if array texture */
    uint32_t type_size;     /* Element/struct byte size from AIR metadata */
    uint32_t buffer_size;   /* Known buffer byte size (0 if unbounded) */
    char     name[64];
} NmAirBinding;

typedef struct NmAirIoSlot {
    uint32_t location;           /* Metal attribute/varying/color index */
    uint32_t slot;               /* Mesa gl_vert_attrib / gl_varying_slot / gl_frag_result */
    uint32_t regid;              /* unused on Mali */
    uint32_t inloc;              /* unused on Mali */
    uint32_t compmask;           /* Component bitmask (non-zero on all active inputs & outputs) */
    uint32_t half;               /* 1 if 16-bit half register */
    uint32_t sysval;             /* 1 if system value */
    uint32_t interp_mode;        /* 0=smooth, 1=flat, 2=noperspective */
    uint32_t bary;               /* FS input: 1 if fetched varying via bary.f */
    uint32_t flat;               /* FS input: 1 if flat varying */
    uint32_t aliased_components; /* FS output: aliased component mask */
    char     name[64];
} NmAirIoSlot;

typedef struct NmAirInlineSamplerInfo {
    uint32_t desc_slot;           /* frontend slot 176..191 (SAMPLER table 16+k) */
    uint32_t desc_set;            /* 0 */
    uint32_t address_s;           /* 0=clamp_to_border/zero, 1=clamp_to_edge, 2=repeat, 3=mirrored_repeat */
    uint32_t address_t;
    uint32_t address_r;
    uint32_t mag_filter;          /* 0=nearest, 1=linear */
    uint32_t min_filter;          /* 0=nearest, 1=linear */
    uint32_t mip_filter;          /* 0=none, 1=nearest, 2=linear */
    uint32_t unnormalized_coords; /* 0=normalized, 1=pixel */
    uint32_t compare_func;        /* 8=none, 0=never, 1=less, 2=leq, 3=gt, 4=geq, 5=eq, 6=neq, 7=always */
    uint32_t max_anisotropy;      /* 1..16 */
    uint32_t border_color;        /* 0=transparent_black, 1=opaque_black, 2=opaque_white */
    float    lod_min;
    float    lod_max;
    uint64_t raw_state[2];        /* Raw Apple AIR [2 x i64] sampler_state words */
    char     global_name[64];
} NmAirInlineSamplerInfo;

typedef struct NmAirFuncConstInfo {
    uint32_t index;
    uint32_t type;          /* NmAirFuncConstType */
    uint32_t required;      /* 1 if required */
    uint32_t specialized;   /* 1 if value was supplied */
    char     name[64];
} NmAirFuncConstInfo;

typedef struct NmAirFunctionDesc {
    const char *name;       /* full NUL-terminated name, owned by the array (nm_air_metallib_free_functions) */
    uint32_t stage;         /* NmAirShaderStage */
    uint32_t air_major;
    uint32_t air_minor;
    uint32_t lang_major;
    uint32_t lang_minor;
    uint64_t bitcode_size;
    uint8_t  sha256[32];
} NmAirFunctionDesc;

NmAirStatus nm_air_compiler_create(uint64_t gpu_id, NmAirCompiler **out_compiler);
void        nm_air_compiler_destroy(NmAirCompiler *compiler);
int         nm_air_compiler_has_mesa_backend(const NmAirCompiler *compiler);
const char *nm_air_compiler_revision(void);

NmAirStatus nm_air_metallib_list_functions(const uint8_t *metallib_bytes,
                                           size_t metallib_size,
                                           int verify_sha256,
                                           NmAirFunctionDesc **out_funcs,
                                           uint32_t *out_count);
void        nm_air_metallib_free_functions(NmAirFunctionDesc *funcs);

/* Fast metadata-only query of a function's !air.function_constants (index, name, encoded scalar/vector
 * type via NM_AIR_FC_MAKE_TYPE, required). Accepts MTLB/FAT-MTLB or raw/wrapped AIR bitcode. */
NmAirStatus nm_air_metallib_list_function_constants(const uint8_t *metallib_bytes,
                                                    size_t metallib_size,
                                                    const char *function_name,
                                                    NmAirFuncConstInfo **out_fcs,
                                                    uint32_t *out_count);
void        nm_air_metallib_free_function_constants(NmAirFuncConstInfo *fcs);

/* On-demand metadata-only reflection inspection for MTLRenderPipelineReflection /
 * MTLComputePipelineReflection / MTLFunction reflection.
 * Sentinel for absent type/member/argument indices: 0xFFFFFFFFu (UINT32_MAX).
 * All enum fields use Apple Metal's exact numeric values:
 *   MTLArgumentType/MTLBindingType: Buffer=0, ThreadgroupMemory=1, Texture=2, Sampler=3, VisibleFunctionTable=24
 *   MTLBindingAccess: ReadOnly=0, ReadWrite=1, WriteOnly=2
 *   MTLTextureType: 1D=0, 1DArray=1, 2D=2, 2DArray=3, 2DMultisample=4, Cube=5, CubeArray=6, 3D=7,
 *                   2DMultisampleArray=8, TextureBuffer=9
 *   MTLDataType: None=0, Struct=1, Array=2, Float=3..Float4x4=15, Half=16..Half4x4=28,
 *                Int=29..UInt4=36, Short=37..UShort4=44, Char=45..UChar4=52, Bool=53..Bool4=56,
 *                Texture=58, Sampler=59, Pointer=60, Long=103..ULong4=110, VisibleFunctionTable=115 */
typedef struct NmAirReflTypeNode {
    uint32_t data_type;          /* MTLDataType */
    uint32_t element_type_idx;   /* Pointer/Array element node index in types[] (UINT32_MAX if none) */
    uint32_t member_start;       /* Struct: first index in members[] */
    uint32_t member_count;       /* Struct: number of members in members[] */
    uint32_t array_length;       /* Array: element count */
    uint32_t array_stride;       /* Array: byte stride */
    uint32_t arg_index_stride;   /* Array of argument-buffer resources: index stride */
    uint32_t alignment;          /* Pointer: element alignment in bytes */
    uint32_t data_size;          /* Pointer/Struct: byte size */
    uint32_t access;             /* Pointer/Texture: MTLBindingAccess (0=RO, 1=RW, 2=WO) */
    uint32_t is_argument_buffer; /* Pointer: 1 if argument buffer */
    uint32_t texture_type;       /* Texture: MTLTextureType */
    uint32_t texture_data_type;  /* Texture: MTLDataType (Float=3, Half=16, Int=29, UInt=33) */
    uint32_t is_depth_texture;   /* Texture: 1 if depth */
} NmAirReflTypeNode;

typedef struct NmAirReflStructMember {
    char     name[128];
    uint32_t offset;             /* Byte offset within enclosing struct */
    uint32_t data_type;          /* MTLDataType */
    uint32_t type_idx;           /* Node index in types[] for Struct/Array/Pointer/Texture (UINT32_MAX if scalar/vec/mat) */
    uint32_t argument_index;     /* [[id(N)]] index (UINT32_MAX if none) */
} NmAirReflStructMember;

typedef struct NmAirReflArgument {
    char     name[128];
    uint32_t type;               /* MTLArgumentType / MTLBindingType */
    uint32_t access;             /* MTLBindingAccess (0=RO, 1=RW, 2=WO) */
    uint32_t index;              /* [[buffer(N)]] / [[texture(N)]] / [[sampler(N)]] / [[threadgroup(N)]] */
    uint32_t active;             /* 1 if active (not air.arg_unused & FC pred != false), 0 if inactive */
    uint32_t array_length;       /* Resource array length (0 if non-array) */
    uint32_t buffer_alignment;
    uint32_t buffer_data_size;
    uint32_t buffer_data_type;   /* Pointee MTLDataType */
    uint32_t buffer_type_idx;    /* Pointee node in types[] (Struct/Array/etc., UINT32_MAX if none) */
    uint32_t pointer_type_idx;   /* MTLPointerType node in types[] (UINT32_MAX if none) */
    uint32_t threadgroup_alignment;
    uint32_t threadgroup_data_size;
    uint32_t texture_type;       /* MTLTextureType */
    uint32_t texture_data_type;  /* MTLDataType */
    uint32_t is_depth_texture;
    uint32_t is_multisampled;
} NmAirReflArgument;

typedef struct NmAirInspectedReflection {
    uint32_t                stage;        /* NmAirShaderStage */
    NmAirReflArgument      *arguments;
    uint32_t                argument_count;
    NmAirReflTypeNode      *types;
    uint32_t                type_count;
    NmAirReflStructMember  *members;
    uint32_t                member_count;
} NmAirInspectedReflection;

NmAirStatus nm_air_metallib_inspect_reflection(const uint8_t *metallib_bytes,
                                               size_t metallib_size,
                                               const char *function_name,
                                               const NmAirFuncConstValue *func_constants,
                                               uint32_t func_constant_count,
                                               NmAirInspectedReflection *out_refl);
void        nm_air_free_inspected_reflection(NmAirInspectedReflection *refl);

/* On-demand metadata-only argument-buffer layout inspection for
 * -[MTLFunction newArgumentEncoderWithBufferIndex:] and
 * -[MTLArgumentEncoder newArgumentEncoderForBufferAtIndex:]. */
typedef enum NmAirArgBufFieldKind {
    NM_AIR_ARGBUF_CONSTANT = 0,
    NM_AIR_ARGBUF_BUFFER   = 1,
    NM_AIR_ARGBUF_TEXTURE  = 2,
    NM_AIR_ARGBUF_SAMPLER  = 3,
    NM_AIR_ARGBUF_VFT      = 4,
} NmAirArgBufFieldKind;

typedef struct NmAirArgBufSlot {
    uint32_t argument_index;  /* Flattened Metal [[id(N)]] index */
    uint32_t kind;            /* NmAirArgBufFieldKind */
    uint32_t byte_offset;     /* Byte offset from start of this argument buffer */
    uint32_t byte_size;       /* Byte size (8 for resource handles; exact size for constants) */
    uint32_t nested_layout;   /* Index into layouts[] for nested air.indirect_buffer, or UINT32_MAX */
} NmAirArgBufSlot;

typedef struct NmAirArgBufLayout {
    uint32_t encoded_length;
    uint32_t alignment;
    uint32_t slot_start;
    uint32_t slot_count;
} NmAirArgBufLayout;

typedef struct NmAirInspectedArgBuf {
    NmAirArgBufLayout *layouts; /* layouts[0] is the root argument buffer */
    uint32_t           layout_count;
    NmAirArgBufSlot   *slots;
    uint32_t           slot_count;
} NmAirInspectedArgBuf;

NmAirStatus nm_air_metallib_inspect_argument_buffer(const uint8_t *metallib_bytes,
                                                    size_t metallib_size,
                                                    const char *function_name,
                                                    uint32_t buffer_index,
                                                    const NmAirFuncConstValue *func_constants,
                                                    uint32_t func_constant_count,
                                                    NmAirInspectedArgBuf *out_argbuf);
void        nm_air_free_inspected_argument_buffer(NmAirInspectedArgBuf *argbuf);

/* Compile with default Mali render state (no vertex descriptor, no attachments).  The output is
 * the public PLJ110NmCompileResult; free with plj110nm_result_free(). */
NmAirStatus nm_air_compile(NmAirCompiler *compiler,
                           const NmAirCompileRequest *req,
                           PLJ110NmCompileResult *out_shader);

#ifdef __cplusplus
}
#endif

#endif /* NATIVE_METAL_AIR_TO_NIR_CABI_H */

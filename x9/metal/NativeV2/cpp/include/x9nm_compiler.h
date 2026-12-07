/* SPDX-License-Identifier: MIT */
/* NativeMetal V2 shader compiler C ABI: Apple AIR (.metallib / AIR bitcode) -> Mesa NIR ->
 * Panfrost Valhall backend for Mali v14 (MT6993, gpu_id 0xe8800010, CSF).
 *
 * Plain C11, safe for C, C++, ObjC and Rust bindgen.  All structs are POD and zero-init safe.
 * Resource locations follow docs/binding-model.md; every location the emitter needs is
 * reported in X9nmReflection.  Unsupported features never compile silently: they return a
 * non-zero X9nmStatus with an explicit error_detail string. */
#ifndef X9NM_COMPILER_H
#define X9NM_COMPILER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X9NM_ABI_VERSION        UINT32_C(1)
#define X9NM_GPU_ID_MT6993      UINT64_C(0xe8800010)
#define X9NM_MAX_COLOR_TARGETS  8u
#define X9NM_MAX_VERTEX_ATTRIBS 31u
#define X9NM_MAX_VERTEX_BUFFERS 31u

typedef enum X9nmStatus {
    X9NM_OK                          = 0,
    X9NM_ERR_INVALID_ARGUMENT        = -1,
    X9NM_ERR_UNSUPPORTED_GPU         = -2,
    X9NM_ERR_INVALID_METALLIB        = -3,
    X9NM_ERR_FUNCTION_NOT_FOUND      = -4,
    X9NM_ERR_INVALID_BITCODE         = -5,
    X9NM_ERR_UNSUPPORTED_STAGE       = -6,
    X9NM_ERR_UNSUPPORTED_OPCODE      = -7,
    X9NM_ERR_UNSUPPORTED_INTRINSIC   = -8,
    X9NM_ERR_MISSING_LINKED_FUNCTION = -9,
    X9NM_ERR_MISSING_REQUIRED_FC     = -10,
    X9NM_ERR_NIR_LOWERING_FAILED     = -11,
    X9NM_ERR_NIR_VALIDATION_FAILED   = -12,
    X9NM_ERR_BACKEND_COMPILE_FAILED  = -13,
    X9NM_ERR_BACKEND_UNAVAILABLE     = -14,
    X9NM_ERR_OUT_OF_MEMORY           = -15,
    /* Honest-unsupported on this line: raytracing, tessellation, mesh/object, imageblocks /
     * tile shaders, function pointers / visible function tables without a binding, ... */
    X9NM_ERR_UNSUPPORTED_FEATURE     = -16,
    X9NM_ERR_VERTEX_DESCRIPTOR       = -17, /* stage_in vs. vertex descriptor mismatch */
    X9NM_ERR_ATTACHMENT_FORMAT       = -18, /* color output vs. MTLPixelFormat mismatch */
    X9NM_ERR_RESOURCE_LIMIT          = -19, /* FAU / table / shared memory limits */
    X9NM_ERR_CACHE_MISS              = -20, /* cache lookup only */
    X9NM_ERR_IO                      = -21, /* cache / seed pack I/O */
} X9nmStatus;

typedef enum X9nmStage {
    X9NM_STAGE_VERTEX   = 0,
    X9NM_STAGE_FRAGMENT = 1,
    X9NM_STAGE_COMPUTE  = 2,
} X9nmStage;

enum X9nmCompileFlags {
    X9NM_FLAG_CAPTURE_NIR     = 1u << 0, /* fill result.nir_text (frontend NIR + final NIR) */
    X9NM_FLAG_CAPTURE_DISASM  = 1u << 1, /* fill result.disasm_text (Valhall disassembly) */
    X9NM_FLAG_VERIFY_MTLB_SHA = 1u << 2, /* verify per-function SHA-256 in the MTLB */
    X9NM_FLAG_NO_FP16         = 1u << 3, /* promote AIR half ALU to fp32 */
    X9NM_FLAG_TIER2_ARGBUF    = 1u << 4, /* argument-buffer textures/samplers are 64-bit resource IDs
                                            (low 32 bits = TEXTURE/SAMPLER table index) */
    X9NM_FLAG_NO_IDVS         = 1u << 5, /* force a non-IDVS vertex shader */
};

typedef struct X9nmFunctionConstant {
    uint32_t index;
    uint32_t type;    /* NM_AIR_FC_MAKE_TYPE(base, comps), see NmAirFuncConstType */
    uint32_t size;    /* bytes */
    uint8_t  data[32];
} X9nmFunctionConstant;

typedef struct X9nmVertexAttribute {
    uint32_t format;       /* MTLVertexFormat (0 = invalid) */
    uint32_t offset;
    uint32_t buffer_index; /* [[buffer(n)]] slot, address at FAU 8*n */
} X9nmVertexAttribute;

typedef struct X9nmVertexLayout {
    uint32_t stride;
    uint32_t step_function; /* MTLVertexStepFunction: 0 constant, 1 per-vertex, 2 per-instance */
    uint32_t step_rate;
} X9nmVertexLayout;

typedef struct X9nmVertexDescriptor {
    uint32_t            attribute_mask; /* bit a => attributes[a] valid */
    uint32_t            layout_mask;    /* bit n => layouts[n] valid */
    X9nmVertexAttribute attributes[X9NM_MAX_VERTEX_ATTRIBS];
    X9nmVertexLayout    layouts[X9NM_MAX_VERTEX_BUFFERS];
} X9nmVertexDescriptor;

typedef struct X9nmLinkedFunction {
    const char    *symbol_name;   /* e.g. "custom_blend" or "custom_blend.MTL_VISIBLE_FN_REF" */
    const uint8_t *metallib_bytes;
    size_t         metallib_size;
    const uint8_t *bitcode_bytes;
    size_t         bitcode_size;
    const char    *entry_name;    /* optional */
    const X9nmFunctionConstant *function_constants;
    uint32_t                    function_constant_count;
} X9nmLinkedFunction;

typedef struct X9nmCompileRequest {
    /* EITHER metallib_bytes (+ function_name) OR raw / wrapped AIR bitcode. */
    const uint8_t *metallib_bytes;
    size_t         metallib_size;
    const uint8_t *bitcode_bytes;
    size_t         bitcode_size;
    const char    *function_name;

    const X9nmFunctionConstant *function_constants;
    uint32_t                    function_constant_count;

    /* Vertex stage: required when the shader has [[stage_in]] attributes (vertex pulling). */
    const X9nmVertexDescriptor *vertex_descriptor;

    /* Fragment stage render state (all part of the cache key). */
    uint32_t color_formats[X9NM_MAX_COLOR_TARGETS]; /* MTLPixelFormat, 0 = no attachment */
    uint32_t depth_format;                          /* MTLPixelFormat */
    uint32_t stencil_format;                        /* MTLPixelFormat */
    uint32_t sample_count;                          /* rasterSampleCount, 0 treated as 1 */

    uint32_t flags;                   /* X9nmCompileFlags */
    uint32_t local_size_override[3];  /* compute: fixed threadsPerThreadgroup if non-zero */

    const X9nmLinkedFunction *linked_functions;     /* MTLLinkedFunctions */
    uint32_t                  linked_function_count;

    /* Optional: fragment shader linked against this vertex varying layout blob (from
     * X9nmCompileResult.varying_layout of the VS); enables LD_VAR_BUF without descriptors. */
    const uint8_t *vs_varying_layout;
    size_t         vs_varying_layout_size;
} X9nmCompileRequest;

/* ---------------------------------------------------------------- reflection ---- */

typedef enum X9nmBindingKind {
    X9NM_BIND_BUFFER_DEVICE      = 1,
    X9NM_BIND_BUFFER_CONSTANT    = 2,
    X9NM_BIND_BUFFER_THREADGROUP = 3,
    X9NM_BIND_TEXTURE            = 4,
    X9NM_BIND_SAMPLER            = 5,
    X9NM_BIND_INLINE_SAMPLER     = 6,
    X9NM_BIND_FRAMEBUFFER_FETCH  = 7,
    X9NM_BIND_ARGUMENT_BUFFER    = 8,
    X9NM_BIND_VISIBLE_FN_TABLE   = 9,
    X9NM_BIND_VERTEX_BUFFER      = 10, /* buffer read by vertex pulling */
} X9nmBindingKind;

typedef enum X9nmLocationKind {
    X9NM_LOC_NONE          = 0,
    X9NM_LOC_FAU_ADDRESS   = 1, /* 64-bit address at fau_offset (8*b); length at fau_len_offset */
    X9NM_LOC_TEXTURE_TABLE = 2, /* table = texture_table, index = table_index */
    X9NM_LOC_SAMPLER_TABLE = 3, /* table = sampler_table, index = table_index */
    X9NM_LOC_TILE_BUFFER   = 4, /* framebuffer fetch of render target table_index */
    X9NM_LOC_SHARED        = 5, /* threadgroup memory (WLS) */
} X9nmLocationKind;

typedef struct X9nmBinding {
    uint32_t kind;          /* X9nmBindingKind */
    uint32_t metal_index;   /* [[buffer(n)]] / [[texture(n)]] / [[sampler(n)]] / [[id(n)]] */
    uint32_t parent_buffer; /* argument buffer [[buffer(b)]] for argbuf fields, else UINT32_MAX */
    uint32_t access;        /* 1 read, 2 write */
    uint32_t address_space; /* LLVM addrspace (1 device, 2 constant, 3 threadgroup) */
    uint32_t tex_dim;       /* 1=1D 2=2D 3=3D 4=Cube 5=Buffer 6=2DMS */
    uint32_t tex_array;
    uint32_t type_size;
    uint32_t buffer_size;
    uint32_t location;      /* X9nmLocationKind */
    uint32_t table;         /* resource table for TEXTURE/SAMPLER locations */
    uint32_t table_index;
    uint32_t fau_offset;    /* bytes, FAU_ADDRESS */
    uint32_t fau_len_offset;/* bytes, FAU_ADDRESS (UINT32_MAX if length not read) */
    char     name[64];
} X9nmBinding;

typedef struct X9nmSysval {
    uint32_t id;          /* internal sysval id (stable within X9NM_ABI_VERSION) */
    uint32_t fau_offset;  /* bytes */
    uint32_t size;        /* bytes */
    char     name[32];    /* "num_workgroups", "workgroup_size", "base_instance", ... */
} X9nmSysval;

typedef struct X9nmVarying {
    uint32_t slot;          /* Mesa gl_varying_slot */
    uint32_t metal_location;/* user(locnN) / VAR index, UINT32_MAX for builtins */
    uint32_t format;        /* Mesa enum pipe_format of the varying in memory */
    uint32_t alu_type;      /* nir_alu_type of the register value */
    uint32_t ncomps;
    uint32_t section;       /* enum pan_varying_section */
    int32_t  offset;        /* bytes within section, -1 if unknown (FS without VS layout) */
    uint32_t interp;        /* 0 smooth, 1 flat, 2 noperspective */
    char     name[64];
} X9nmVarying;

typedef struct X9nmColorOutput {
    uint32_t written;       /* 1 if [[color(i)]] is written */
    uint32_t alu_type;      /* nir_alu_type of the written value (e.g. float32=160, float16=144) */
    uint32_t ncomps;
    uint32_t format;        /* MTLPixelFormat from the request */
} X9nmColorOutput;

typedef struct X9nmInlineSampler {
    uint32_t sampler_table_index; /* SAMPLER entry 16 + k */
    uint32_t address_s, address_t, address_r; /* 0 clamp_to_zero/border, 1 clamp_to_edge, 2 repeat, 3 mirrored_repeat */
    uint32_t mag_filter, min_filter, mip_filter;
    uint32_t unnormalized_coords;
    uint32_t compare_func;        /* 8 none, 0 never .. 7 always */
    uint32_t max_anisotropy;
    uint32_t border_color;        /* 0 transparent black, 1 opaque black, 2 opaque white */
    float    lod_min, lod_max;
    uint64_t raw_state[2];
} X9nmInlineSampler;

typedef struct X9nmFuncConstInfo {
    uint32_t index;
    uint32_t type;
    uint32_t required;
    uint32_t specialized;
    char     name[64];
} X9nmFuncConstInfo;

enum X9nmReflectionFlags {
    X9NM_REFL_CAN_DISCARD          = 1u << 0,
    X9NM_REFL_WRITES_DEPTH         = 1u << 1,
    X9NM_REFL_WRITES_STENCIL       = 1u << 2,
    X9NM_REFL_WRITES_SAMPLE_MASK   = 1u << 3,
    X9NM_REFL_READS_FRAG_COORD     = 1u << 4,
    X9NM_REFL_READS_FACE           = 1u << 5,
    X9NM_REFL_READS_POINT_COORD    = 1u << 6,
    X9NM_REFL_READS_PRIMITIVE_ID   = 1u << 7,
    X9NM_REFL_SAMPLE_SHADING       = 1u << 8,
    X9NM_REFL_EARLY_FRAGMENT_TESTS = 1u << 9,
    X9NM_REFL_CAN_EARLY_Z          = 1u << 10,
    X9NM_REFL_CAN_FPK              = 1u << 11,
    X9NM_REFL_CONTAINS_BARRIER     = 1u << 12,
    X9NM_REFL_WRITES_GLOBAL        = 1u << 13,
    X9NM_REFL_SIDE_EFFECTS         = 1u << 14,
    X9NM_REFL_USES_FB_FETCH        = 1u << 15,
    X9NM_REFL_IDVS                 = 1u << 16,
    X9NM_REFL_IDVS_SECONDARY       = 1u << 17,
    X9NM_REFL_WRITES_POINT_SIZE    = 1u << 18,
    X9NM_REFL_ALLOW_MERGE_WG       = 1u << 19,
    X9NM_REFL_USES_LD_VAR          = 1u << 20, /* FS needs varying attribute descriptors */
    X9NM_REFL_USES_FLAT_SHADING    = 1u << 21,
    X9NM_REFL_UNTYPED_COLOR_OUT    = 1u << 22,
    X9NM_REFL_USES_FP16            = 1u << 23,
    X9NM_REFL_USES_SUBGROUPS       = 1u << 24,
    X9NM_REFL_WG_SIZE_VARIABLE     = 1u << 25, /* threadsPerThreadgroup supplied at dispatch */
    X9NM_REFL_NEEDS_EXT_FIFO       = 1u << 26,
    X9NM_REFL_FTZ_FP16             = 1u << 27,
    X9NM_REFL_FTZ_FP32             = 1u << 28,
};

typedef struct X9nmReflection {
    uint64_t gpu_id;
    uint32_t arch;
    uint32_t stage;               /* X9nmStage */
    uint32_t flags;               /* X9nmReflectionFlags */
    uint32_t binary_size;
    uint8_t  binary_sha256[32];

    uint32_t work_reg_count;
    uint32_t tls_size;            /* bytes per thread */
    uint32_t wls_size;            /* bytes per workgroup (static threadgroup memory) */
    uint32_t local_size[3];       /* 0,0,0 if variable */
    uint32_t subgroup_size;
    uint64_t preload;             /* preloaded register mask */

    /* Vertex (IDVS) */
    uint32_t secondary_offset;
    uint32_t secondary_work_reg_count;
    uint64_t secondary_preload;
    uint32_t no_psiz_offset;
    uint32_t vertex_attribs_used;  /* stage_in attributes pulled */
    uint32_t vertex_buffers_used;  /* [[buffer(n)]] read as vertex buffers */
    uint32_t varying_generic_size; /* bytes per vertex of the generic varying section */

    /* Fragment */
    uint32_t fb_fetch_mask;
    uint32_t outputs_read;
    uint32_t depth_format, stencil_format, sample_count;
    X9nmColorOutput color[X9NM_MAX_COLOR_TARGETS];

    /* FAU / push uniforms */
    uint32_t fau_words;            /* total 32-bit FAU words the driver must provide */
    uint32_t buffer_addr_mask;     /* [[buffer(b)]] addresses read (FAU 8*b) */
    uint32_t buffer_len_mask;      /* buffer lengths read (FAU 256+4*b) */
    uint32_t fau_const_offset;     /* word offset of promoted immediates (== reserved words) */
    uint32_t fau_const_count;
    uint32_t *fau_consts;          /* promoted immediates: write at FAU word fau_const_offset+i */

    /* Resource tables */
    uint32_t texture_table;
    uint32_t sampler_table;
    uint32_t texture_count;        /* highest used TEXTURE index + 1 */
    uint32_t sampler_count;        /* highest used SAMPLER index + 1 */

    X9nmBinding       *bindings;       uint32_t binding_count;
    X9nmSysval        *sysvals;        uint32_t sysval_count;
    X9nmVarying       *varyings;       uint32_t varying_count;  /* VS outputs / FS inputs */
    X9nmInlineSampler *inline_samplers;uint32_t inline_sampler_count;
    X9nmFuncConstInfo *func_constants; uint32_t func_constant_count;
} X9nmReflection;

typedef struct X9nmCompileResult {
    X9nmStatus     status;
    char          *error_detail;     /* UTF-8, set on error (and for warnings on success) */
    uint8_t       *binary;
    size_t         binary_size;
    X9nmReflection reflection;
    uint8_t       *varying_layout;   /* VS: opaque blob for X9nmCompileRequest.vs_varying_layout */
    size_t         varying_layout_size;
    char          *nir_text;
    char          *disasm_text;
} X9nmCompileResult;

typedef struct X9nmCompiler X9nmCompiler;

const char *x9nm_compiler_revision(void);
X9nmStatus  x9nm_compiler_create(uint64_t gpu_id, X9nmCompiler **out);
void        x9nm_compiler_destroy(X9nmCompiler *c);

/* Compile one function.  result is always initialized; free with x9nm_result_free. */
X9nmStatus  x9nm_compile(X9nmCompiler *c, const X9nmCompileRequest *req, X9nmCompileResult *result);
void        x9nm_result_free(X9nmCompileResult *result);
const char *x9nm_status_string(X9nmStatus st);

/* Disassemble a Mali v14 binary (Panfrost disassembler).  Caller frees with free(). */
char       *x9nm_disassemble(const uint8_t *binary, size_t size, int verbose);

/* ---------------------------------------------------------------- disk cache ---- */
/* Format-v3 cache.  Lookup order: per-user dir, read-only system dir, seed packs (NMAIRPK1).
 * Writes go to the per-user dir only (temp file + fsync + rename). */
typedef struct X9nmCache X9nmCache;

typedef struct X9nmCacheConfig {
    const char        *user_dir;        /* writable; created if missing; NULL disables writes */
    const char        *system_dir;      /* read-only; may be NULL */
    const char *const *seed_packs;      /* read-only NMAIRPK1 files; may be NULL */
    uint32_t           seed_pack_count;
} X9nmCacheConfig;

typedef struct X9nmCacheKey { uint8_t bytes[32]; } X9nmCacheKey;

typedef enum X9nmCacheSource {
    X9NM_CACHE_NONE = 0, X9NM_CACHE_USER = 1, X9NM_CACHE_SYSTEM = 2, X9NM_CACHE_SEED_PACK = 3, X9NM_CACHE_COMPILED = 4,
} X9nmCacheSource;

X9nmStatus x9nm_cache_open(const X9nmCacheConfig *cfg, X9nmCache **out);
void       x9nm_cache_close(X9nmCache *cache);
X9nmStatus x9nm_cache_key(const X9nmCompileRequest *req, X9nmCacheKey *out_key);
X9nmStatus x9nm_cache_lookup(X9nmCache *cache, const X9nmCacheKey *key, X9nmCompileResult *result,
                             X9nmCacheSource *out_source);
X9nmStatus x9nm_cache_store(X9nmCache *cache, const X9nmCacheKey *key, const X9nmCompileResult *result);
/* lookup -> compile on miss -> store.  out_source may be NULL. */
X9nmStatus x9nm_compile_cached(X9nmCompiler *c, X9nmCache *cache, const X9nmCompileRequest *req,
                               X9nmCompileResult *result, X9nmCacheSource *out_source);

/* Seed packs: write every cache entry file found under src_dir into one NMAIRPK1 pack. */
X9nmStatus x9nm_seed_pack_build_from_dir(const char *src_dir, const char *pack_path, uint32_t *out_entries);

#ifdef __cplusplus
}
#endif

#endif /* X9NM_COMPILER_H */

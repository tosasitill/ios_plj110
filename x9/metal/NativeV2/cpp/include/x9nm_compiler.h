/* SPDX-License-Identifier: MIT */
/* NativeMetal V2 shader compiler C ABI: Apple AIR (.metallib / AIR bitcode) -> Mesa NIR ->
 * Panfrost Valhall backend for Mali v14 (MT6993, gpu_id 0xe8800010, CSF).
 *
 * Plain C11, safe for C, C++, ObjC and Rust bindgen.  All structs are POD and zero-init safe.
 * Resource locations follow docs/binding-model.md; every location the emitter needs is
 * reported in X9nmReflection.  Unsupported features never compile silently: they return a
 * non-zero X9nmcStatus with an explicit error_detail string. */
#ifndef X9NMC_COMPILER_H
#define X9NMC_COMPILER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ABI 2: X9NMC_/X9nmc prefix (contract section 0), meta shaders, stats, metallib listing. */
#define X9NMC_ABI_VERSION        UINT32_C(2)
#define X9NMC_GPU_ID_MT6993      UINT64_C(0xe8800010)
#define X9NMC_MAX_COLOR_TARGETS  8u
#define X9NMC_MAX_VERTEX_ATTRIBS 31u
#define X9NMC_MAX_VERTEX_BUFFERS 31u

typedef enum X9nmcStatus {
    X9NMC_OK                          = 0,
    X9NMC_ERR_INVALID_ARGUMENT        = -1,
    X9NMC_ERR_UNSUPPORTED_GPU         = -2,
    X9NMC_ERR_INVALID_METALLIB        = -3,
    X9NMC_ERR_FUNCTION_NOT_FOUND      = -4,
    X9NMC_ERR_INVALID_BITCODE         = -5,
    X9NMC_ERR_UNSUPPORTED_STAGE       = -6,
    X9NMC_ERR_UNSUPPORTED_OPCODE      = -7,
    X9NMC_ERR_UNSUPPORTED_INTRINSIC   = -8,
    X9NMC_ERR_MISSING_LINKED_FUNCTION = -9,
    X9NMC_ERR_MISSING_REQUIRED_FC     = -10,
    X9NMC_ERR_NIR_LOWERING_FAILED     = -11,
    X9NMC_ERR_NIR_VALIDATION_FAILED   = -12,
    X9NMC_ERR_BACKEND_COMPILE_FAILED  = -13,
    X9NMC_ERR_BACKEND_UNAVAILABLE     = -14,
    X9NMC_ERR_OUT_OF_MEMORY           = -15,
    /* Honest-unsupported on this line: raytracing, tessellation, mesh/object, imageblocks /
     * tile shaders, function pointers / visible function tables without a binding, ... */
    X9NMC_ERR_UNSUPPORTED_FEATURE     = -16,
    X9NMC_ERR_VERTEX_DESCRIPTOR       = -17, /* stage_in vs. vertex descriptor mismatch */
    X9NMC_ERR_ATTACHMENT_FORMAT       = -18, /* color output vs. MTLPixelFormat mismatch */
    X9NMC_ERR_RESOURCE_LIMIT          = -19, /* FAU / table / shared memory limits */
    X9NMC_ERR_CACHE_MISS              = -20, /* cache lookup only */
    X9NMC_ERR_IO                      = -21, /* cache / seed pack I/O */
    X9NMC_ERR_CACHE_CORRUPT           = -22, /* cache entry / seed pack failed validation */
} X9nmcStatus;
#define X9NMC_STATUS_MIN (-22)

typedef enum X9nmcStage {
    X9NMC_STAGE_VERTEX   = 0,
    X9NMC_STAGE_FRAGMENT = 1,
    X9NMC_STAGE_COMPUTE  = 2,
} X9nmcStage;

enum X9nmcCompileFlags {
    X9NMC_FLAG_CAPTURE_NIR     = 1u << 0, /* fill result.nir_text (frontend NIR + final NIR) */
    X9NMC_FLAG_CAPTURE_DISASM  = 1u << 1, /* fill result.disasm_text (Valhall disassembly) */
    X9NMC_FLAG_VERIFY_MTLB_SHA = 1u << 2, /* verify per-function SHA-256 in the MTLB */
    X9NMC_FLAG_NO_FP16         = 1u << 3, /* promote AIR half ALU to fp32 */
    X9NMC_FLAG_TIER2_ARGBUF    = 1u << 4, /* argument-buffer textures/samplers are 64-bit resource IDs
                                            (low 32 bits = TEXTURE/SAMPLER table index) */
    X9NMC_FLAG_NO_IDVS         = 1u << 5, /* force a non-IDVS vertex shader */
    X9NMC_FLAG_BLEND_DESCRIPTORS = 1u << 6, /* fragment: outputs through blend_pan, descriptors from FAU (see
                                            * X9NMC_BLEND_DESC_FAU_BASE); set when the pipeline has shader blends */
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
    X9nmVertexAttribute attributes[X9NMC_MAX_VERTEX_ATTRIBS];
    X9nmVertexLayout    layouts[X9NMC_MAX_VERTEX_BUFFERS];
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
    uint32_t color_formats[X9NMC_MAX_COLOR_TARGETS]; /* MTLPixelFormat, 0 = no attachment */
    uint32_t depth_format;                          /* MTLPixelFormat */
    uint32_t stencil_format;                        /* MTLPixelFormat */
    uint32_t sample_count;                          /* rasterSampleCount, 0 treated as 1 */

    uint32_t flags;                   /* X9nmcCompileFlags */
    uint32_t local_size_override[3];  /* compute: fixed threadsPerThreadgroup if non-zero */

    const X9nmLinkedFunction *linked_functions;     /* MTLLinkedFunctions */
    uint32_t                  linked_function_count;

    /* Optional: fragment shader linked against this vertex varying layout blob (from
     * X9nmCompileResult.varying_layout of the VS); enables LD_VAR_BUF without descriptors. */
    const uint8_t *vs_varying_layout;
    size_t         vs_varying_layout_size;
} X9nmCompileRequest;

/* ---------------------------------------------------------------- reflection ---- */

typedef enum X9nmcBindingKind {
    X9NMC_BIND_BUFFER_DEVICE      = 1,
    X9NMC_BIND_BUFFER_CONSTANT    = 2,
    X9NMC_BIND_BUFFER_THREADGROUP = 3,
    X9NMC_BIND_TEXTURE            = 4,
    X9NMC_BIND_SAMPLER            = 5,
    X9NMC_BIND_INLINE_SAMPLER     = 6,
    X9NMC_BIND_FRAMEBUFFER_FETCH  = 7,
    X9NMC_BIND_ARGUMENT_BUFFER    = 8,
    X9NMC_BIND_VISIBLE_FN_TABLE   = 9,
    X9NMC_BIND_VERTEX_BUFFER      = 10, /* buffer read by vertex pulling */
    X9NMC_BIND_DUMMY_SAMPLER      = 11, /* any valid sampler at SAMPLER entry 32: Valhall TEX needs a sampler
                                           even for read()/get_width()/... (metal_index = UINT32_MAX) */
} X9nmcBindingKind;

typedef enum X9nmcLocationKind {
    X9NMC_LOC_NONE          = 0,
    X9NMC_LOC_FAU_ADDRESS   = 1, /* 64-bit address at fau_offset (8*b); length at fau_len_offset */
    X9NMC_LOC_TEXTURE_TABLE = 2, /* table = texture_table, index = table_index */
    X9NMC_LOC_SAMPLER_TABLE = 3, /* table = sampler_table, index = table_index */
    X9NMC_LOC_TILE_BUFFER   = 4, /* framebuffer fetch of render target table_index */
    X9NMC_LOC_SHARED        = 5, /* threadgroup memory (WLS): table_index = byte offset in WLS;
                                    buffer_size = 0 for a [[threadgroup(N)]] sized at dispatch.  The
                                    driver allocates wls_size + the dispatch length of the last
                                    dynamic slot (earlier dynamic slots have a fixed 4096 B stride). */
} X9nmcLocationKind;

typedef struct X9nmBinding {
    uint32_t kind;          /* X9nmcBindingKind */
    uint32_t metal_index;   /* [[buffer(n)]] / [[texture(n)]] / [[sampler(n)]] / [[id(n)]] */
    uint32_t parent_buffer; /* argument buffer [[buffer(b)]] for argbuf fields, else UINT32_MAX */
    uint32_t access;        /* 1 read, 2 write */
    uint32_t address_space; /* LLVM addrspace (1 device, 2 constant, 3 threadgroup) */
    uint32_t tex_dim;       /* 1=1D 2=2D 3=3D 4=Cube 5=Buffer 6=2DMS */
    uint32_t tex_array;
    uint32_t type_size;
    uint32_t buffer_size;
    uint32_t location;      /* X9nmcLocationKind */
    uint32_t table;         /* resource table for TEXTURE/SAMPLER locations */
    uint32_t table_index;
    uint32_t fau_offset;    /* bytes, FAU_ADDRESS */
    uint32_t fau_len_offset;/* bytes, FAU_ADDRESS (UINT32_MAX if length not read) */
    char     name[64];
} X9nmBinding;

typedef struct X9nmSysval {
    uint32_t id;          /* internal sysval id (stable within X9NMC_ABI_VERSION) */
    uint32_t fau_offset;  /* bytes */
    uint32_t size;        /* bytes */
    char     name[32];    /* "num_workgroups", "workgroup_size", "base_instance", ... */
} X9nmSysval;

typedef struct X9nmVarying {
    uint32_t slot;          /* Mesa gl_varying_slot */
    uint32_t metal_location;/* user(locnN) / VAR index, UINT32_MAX for builtins */
    uint32_t format;        /* Mesa enum pipe_format of the varying in memory (a linked FS: the VS's memory format) */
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

enum X9nmcReflectionFlags {
    X9NMC_REFL_CAN_DISCARD          = 1u << 0,
    X9NMC_REFL_WRITES_DEPTH         = 1u << 1,
    X9NMC_REFL_WRITES_STENCIL       = 1u << 2,
    X9NMC_REFL_WRITES_SAMPLE_MASK   = 1u << 3,
    X9NMC_REFL_READS_FRAG_COORD     = 1u << 4,
    X9NMC_REFL_READS_FACE           = 1u << 5,
    X9NMC_REFL_READS_POINT_COORD    = 1u << 6,
    X9NMC_REFL_READS_PRIMITIVE_ID   = 1u << 7,
    X9NMC_REFL_SAMPLE_SHADING       = 1u << 8,
    X9NMC_REFL_EARLY_FRAGMENT_TESTS = 1u << 9,
    X9NMC_REFL_CAN_EARLY_Z          = 1u << 10,
    X9NMC_REFL_CAN_FPK              = 1u << 11,
    X9NMC_REFL_CONTAINS_BARRIER     = 1u << 12,
    X9NMC_REFL_WRITES_GLOBAL        = 1u << 13,
    X9NMC_REFL_SIDE_EFFECTS         = 1u << 14,
    X9NMC_REFL_USES_FB_FETCH        = 1u << 15,
    X9NMC_REFL_IDVS                 = 1u << 16,
    X9NMC_REFL_IDVS_SECONDARY       = 1u << 17,
    X9NMC_REFL_WRITES_POINT_SIZE    = 1u << 18,
    X9NMC_REFL_ALLOW_MERGE_WG       = 1u << 19,
    X9NMC_REFL_USES_LD_VAR          = 1u << 20, /* FS needs varying attribute descriptors */
    X9NMC_REFL_USES_FLAT_SHADING    = 1u << 21,
    X9NMC_REFL_UNTYPED_COLOR_OUT    = 1u << 22,
    X9NMC_REFL_USES_FP16            = 1u << 23,
    X9NMC_REFL_USES_SUBGROUPS       = 1u << 24,
    X9NMC_REFL_WG_SIZE_VARIABLE     = 1u << 25, /* threadsPerThreadgroup supplied at dispatch */
    X9NMC_REFL_NEEDS_EXT_FIFO       = 1u << 26,
    X9NMC_REFL_FTZ_FP16             = 1u << 27,
    X9NMC_REFL_FTZ_FP32             = 1u << 28,
    X9NMC_REFL_BLEND_DESCRIPTORS    = 1u << 29, /* compiled with X9NMC_FLAG_BLEND_DESCRIPTORS: the driver writes the FAU blend words */
};

typedef struct X9nmReflection {
    uint64_t gpu_id;
    uint32_t arch;
    uint32_t stage;               /* X9nmcStage */
    uint32_t flags;               /* X9nmcReflectionFlags */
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
    X9nmColorOutput color[X9NMC_MAX_COLOR_TARGETS];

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
    X9nmcStatus     status;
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
X9nmcStatus  x9nm_compiler_create(uint64_t gpu_id, X9nmCompiler **out);
void        x9nm_compiler_destroy(X9nmCompiler *c);

/* Compile one function.  result is always initialized; free with x9nm_result_free. */
X9nmcStatus  x9nm_compile(X9nmCompiler *c, const X9nmCompileRequest *req, X9nmCompileResult *result);
void        x9nm_result_free(X9nmCompileResult *result);
const char *x9nm_status_string(X9nmcStatus st);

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

typedef enum X9nmcCacheSource {
    X9NMC_CACHE_NONE = 0, X9NMC_CACHE_USER = 1, X9NMC_CACHE_SYSTEM = 2, X9NMC_CACHE_SEED_PACK = 3, X9NMC_CACHE_COMPILED = 4,
} X9nmcCacheSource;

X9nmcStatus x9nm_cache_open(const X9nmCacheConfig *cfg, X9nmCache **out);
void       x9nm_cache_close(X9nmCache *cache);
X9nmcStatus x9nm_cache_key(const X9nmCompileRequest *req, X9nmCacheKey *out_key);
X9nmcStatus x9nm_cache_lookup(X9nmCache *cache, const X9nmCacheKey *key, X9nmCompileResult *result,
                             X9nmcCacheSource *out_source);
X9nmcStatus x9nm_cache_store(X9nmCache *cache, const X9nmCacheKey *key, const X9nmCompileResult *result);
/* lookup -> compile on miss -> store.  out_source may be NULL. */
X9nmcStatus x9nm_compile_cached(X9nmCompiler *c, X9nmCache *cache, const X9nmCompileRequest *req,
                               X9nmCompileResult *result, X9nmcCacheSource *out_source);

/* Seed packs: write every cache entry file found under src_dir into one NMAIRPK1 pack
 * (written atomically: temp file + fsync + rename).  Invalid entry files are skipped and counted
 * in out_skipped (may be NULL). */
X9nmcStatus x9nm_seed_pack_build_from_dir(const char *src_dir, const char *pack_path, uint32_t *out_entries);
X9nmcStatus x9nm_seed_pack_build_from_dir_ex(const char *src_dir, const char *pack_path, uint32_t *out_entries,
                                             uint32_t *out_skipped);
/* Number of entries in a pack (validates the header and the sorted index). */
X9nmcStatus x9nm_seed_pack_count(const char *pack_path, uint32_t *out_entries);
/* 64 lowercase hex chars + NUL. */
void        x9nm_cache_key_hex(const X9nmCacheKey *key, char out_hex[65]);

/* --------------------------------------------------------------- metallib info ---- */
typedef struct X9nmcFunctionInfo {
    char     name[256];
    uint32_t stage;          /* X9NMC_STAGE_* or X9NMC_STAGE_OTHER (visible / kernel helpers / tile ...) */
    uint32_t air_major, air_minor, lang_major, lang_minor;
    uint64_t bitcode_size;
    uint8_t  sha256[32];     /* MTLB per-function hash */
} X9nmcFunctionInfo;
#define X9NMC_STAGE_OTHER 255u

/* Lists every function of a metallib (or the entry points of raw / wrapped AIR bitcode).
 * *out is malloc'ed; free with x9nm_free(). */
X9nmcStatus x9nm_metallib_list_functions(const uint8_t *bytes, size_t size, X9nmcFunctionInfo **out,
                                         uint32_t *out_count);
/* Function constants declared by one function (name, index, type, required). */
X9nmcStatus x9nm_metallib_list_function_constants(const uint8_t *bytes, size_t size, const char *function_name,
                                                  X9nmFuncConstInfo **out, uint32_t *out_count);
void        x9nm_free(void *p);

/* ---------------------------------------------------------------- meta shaders ---- */
/* Blit / fill / copy / mipmap compute shaders built straight from NIR (contract section 4).
 * Parameters live in the FAU area at byte X9NMC_META_FAU_BASE (64 bytes):
 *   FILL_BUFFER            u64 dst_va; u64 bytes; u32 pattern; u32 pad
 *   COPY_BUFFER            u64 src_va; u64 dst_va; u64 bytes
 *   COPY_BUFFER_TO_IMAGE   u64 buffer_va; u32 bytes_per_row; u32 bytes_per_image; u32 origin[3]; u32 size[3]
 *   COPY_IMAGE_TO_BUFFER   same layout; source = TEXTURE 0, destination buffer
 *   COPY_IMAGE             u32 src_origin[3]; u32 dst_origin[3]; u32 size[3]
 *   DOWNSAMPLE_IMAGE       u32 dst_size[3]; u32 src_level; u32 dst_level
 * Images: source = TEXTURE table entry 0 (+ SAMPLER 0 for DOWNSAMPLE), destination image =
 * TEXTURE table entry 1 (written through LEA_TEX; BUFFER_TO_IMAGE has no source image).
 * The reflection (bindings / texture_count / sampler_count / local_size) states exactly that.
 * Workgroup: 64x1x1 for buffer kinds, 8x8x1 for image kinds; grid = ceil(extent / workgroup);
 * every invocation bound-checks.  For array textures z (or the layer) is the third grid axis. */
#define X9NMC_META_FAU_BASE 576u
typedef enum X9nmcMetaKind {
    X9NMC_META_FILL_BUFFER          = 1,
    X9NMC_META_COPY_BUFFER          = 2,
    X9NMC_META_COPY_BUFFER_TO_IMAGE = 3,
    X9NMC_META_COPY_IMAGE_TO_BUFFER = 4,
    X9NMC_META_COPY_IMAGE           = 5,
    X9NMC_META_DOWNSAMPLE_IMAGE     = 6, /* mip level n-1 -> n, linear filter, 2x2 box for integer formats */
    /* Fragment shaders (LOAD preload, contract section 4): texel fetch at frag_coord.xy, no parameters.
     * PRELOAD_COLOR: TEXTURE 0 -> colour output 0, alu type from key.pixel_format (dim ignored).
     * PRELOAD_ZS:    TEXTURE 0 -> depth (flag DEPTH), TEXTURE 1 -> stencil (flag STENCIL); key.pixel_format ignored. */
    X9NMC_META_PRELOAD_COLOR        = 7,
    X9NMC_META_PRELOAD_ZS           = 8,
    /* Several colour outputs at once (LOAD of more than one colour attachment, PanVK fb colour preload with one
     * shader and one blend descriptor per RT). Key: X9nmcMetaKeyMrt, built by x9nm_compile_meta_mrt only.
     * Output i is written for each set bit i of loaded_mask; the loaded outputs in ascending order read
     * TEXTURE 0, 1, ... (texel fetch at frag_coord.xy, alu type from each pixel format). */
    X9NMC_META_PRELOAD_COLOR_MRT    = 9,
    /* MultisampleResolve after StoreAndMultisampleResolve (PanVK resolve; Mesa pan_fb_nir.c combine_samples): the
     * fragment writes colour output 0 from TEXTURE 0, a multisampled texture of the key's pixel_format whose sample
     * count is in the SAMPLES flags (2 or 4). Float and sRGB formats average the samples (sum / N); integer formats
     * take sample 0 (Metal). Texel fetch at frag_coord.xy, no per-sample shading. */
    X9NMC_META_RESOLVE_COLOR        = 10,
} X9nmcMetaKind;
#define X9NMC_META_MAX_RT 8
enum X9nmcMetaFlags {
    X9NMC_META_FLAG_NONE = 0,
    X9NMC_META_FLAG_PRELOAD_DEPTH = 1,   /* PRELOAD_ZS: write depth from TEXTURE 0 */
    X9NMC_META_FLAG_PRELOAD_STENCIL = 2, /* PRELOAD_ZS: write stencil from TEXTURE 1 */
    /* Source sample count of a multisampled TEXTURE 0 (PRELOAD_COLOR, PRELOAD_COLOR_MRT, RESOLVE_COLOR). Neither bit set:
     * single-sample. Multisampled preloads fetch each sample (txf_ms at the sample id) and shade per sample. */
    X9NMC_META_FLAG_SAMPLES_2 = 4,
    X9NMC_META_FLAG_SAMPLES_4 = 8,
};
typedef struct X9nmcMetaKey {
    uint32_t kind;          /* X9nmcMetaKind */
    uint32_t pixel_format;  /* MTLPixelFormat (image kinds) or 0 */
    uint32_t dim;           /* 1, 2, 3, 4 = 2D array (image kinds); ignored for buffer kinds */
    uint32_t flags;         /* X9nmcMetaFlags */
} X9nmcMetaKey;
/* PRELOAD_COLOR_MRT key (kind 9). Outputs without a loaded bit are not written; their pixel_format is 0. */
typedef struct X9nmcMetaKeyMrt {
    uint32_t kind;                              /* X9NMC_META_PRELOAD_COLOR_MRT */
    uint32_t loaded_mask;                       /* bit i: colour output i preloaded; 1..255 (non-zero) */
    uint32_t pixel_format[X9NMC_META_MAX_RT];   /* MTLPixelFormat of each loaded output; 0 otherwise */
    uint32_t flags;                             /* must be 0 */
} X9nmcMetaKeyMrt;
/* Compiles the meta shaders of the X9nmcMetaKey kinds. Kind 9 is refused here (INVALID_ARGUMENT): use the _mrt call. */
X9nmcStatus x9nm_compile_meta(X9nmCompiler *c, const X9nmcMetaKey *key, X9nmCompileResult *result);
X9nmcStatus x9nm_compile_meta_mrt(X9nmCompiler *c, const X9nmcMetaKeyMrt *key, X9nmCompileResult *result);

/* ------------------------------------------------------------- blend shaders ---- */
/* Blend FAU layout (bytes), shared by a fragment shader and its blend shaders (the blend shader reads the FAU block of the draw):
 * X9NMC_BLEND_CONST_FAU_BASE: 4 x float32 blend constant; X9NMC_BLEND_DESC_FAU_BASE + 8*rt: words 2..3 of colour target
 * rt's BLEND descriptor (64 bits), for fragment shaders with X9NMC_REFL_BLEND_DESCRIPTORS. */
#define X9NMC_BLEND_CONST_FAU_BASE 768u
#define X9NMC_BLEND_DESC_FAU_BASE 784u

/* Blend shader of one colour target (PanVK pan_blend_create_shader, panvk_vX_blend.c get_blend_shader): a fragment shader
 * that reads the source colour (load_blend_input), the destination (load_tile), blends it with the Metal equation,
 * writes the result (blend) and returns (blend_return).  The blend constant is read from FAU words 0:3 at run time
 * (lower_load_blend_const); it is not part of the key, so one shader serves every constant value. */
typedef struct X9nmcBlendKey {
    uint32_t rt;             /* colour target 0..7 (FRAG_RESULT_DATA0 + rt) */
    uint32_t pixel_format;   /* MTLPixelFormat of the attachment (formats listed in mali_meta.c) */
    uint32_t src0_type;      /* nir_alu_type of the fragment output (0 = float32) */
    uint32_t src1_type;      /* nir_alu_type of the second source (0 = not dual-source) */
    uint32_t blend_enable;   /* 0: the equation is replace (the shader only stores the source) */
    uint32_t rgb_op, rgb_src, rgb_dst;        /* MTLBlendOperation, MTLBlendFactor */
    uint32_t alpha_op, alpha_src, alpha_dst;  /* MTLBlendOperation, MTLBlendFactor */
    uint32_t color_mask;     /* bit 0 R .. bit 3 A */
    uint32_t sample_count;   /* must be 1 */
    uint64_t internal_desc;  /* INTERNAL_BLEND descriptor of the target: the tile store descriptor (PanVK
                              * pan_blend_get_internal_desc, OPAQUE mode); its high word is the load_tile conversion */
    uint32_t flags;          /* X9NMC_FLAG_CAPTURE_DISASM or 0 */
} X9nmcBlendKey;
/* Builds and compiles one blend shader.  Unsupported formats and factors (dual-source without src1, unknown
 * enums) are refused with a status and error_detail; nothing is compiled silently. */
X9nmcStatus x9nm_compile_blend(X9nmCompiler *c, const X9nmcBlendKey *key, X9nmCompileResult *result);

/* --------------------------------------------------------- fallback accounting ---- */
/* Process-wide counters (atomic).  Every x9nm_compile / x9nm_compile_cached / x9nm_compile_meta
 * call is counted once under its final status, so the frontend can report the per-shader
 * fallback rate and reasons (Phase 3 acceptance: < 1 %). */
typedef struct X9nmcCompileStats {
    uint64_t requests;            /* compile calls (cached or not, meta included) */
    uint64_t compiled_ok;         /* backend compiles that succeeded */
    uint64_t failed;              /* calls that ended with a non-OK status */
    uint64_t by_status[32];       /* index = -status (0 = OK) */
    uint64_t cache_hits[5];       /* index = X9nmcCacheSource (USER, SYSTEM, SEED_PACK) */
    uint64_t cache_misses;
    uint64_t cache_store_failures;
    uint64_t meta_compiles;
    uint64_t compile_ns;          /* wall time spent in the backend (successful + failed) */
} X9nmcCompileStats;
void        x9nm_compile_stats(X9nmcCompileStats *out);
void        x9nm_compile_stats_reset(void);
/* Stable machine-readable token for a status ("ok", "unsupported_feature", ...): use it as the
 * fallback-reason key.  x9nm_status_string() is the human text. */
const char *x9nm_status_name(X9nmcStatus st);

#ifdef __cplusplus
}
#endif

#endif /* X9NMC_COMPILER_H */

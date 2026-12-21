/* SPDX-License-Identifier: MIT */
/* NativeMetal V2 shader compiler C ABI: Apple AIR (.metallib / AIR bitcode) -> Mesa NIR ->
 * Panfrost Valhall backend for Mali v14 (MT6993, gpu_id 0xe8800010, CSF).
 *
 * Plain C11, safe for C, C++, ObjC and Rust bindgen.  All structs are POD and zero-init safe.
 * Resource locations follow docs/binding-model.md; every location the emitter needs is
 * reported in PLJ110NmReflection.  Unsupported features never compile silently: they return a
 * non-zero PLJ110NmcStatus with an explicit error_detail string. */
#ifndef PLJ110NMC_COMPILER_H
#define PLJ110NMC_COMPILER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ABI 3: render-pass tile shading (imageblock seed/writeback masks + extent in the request,
 * imageblock layout in reflection, PLJ110NMC_BIND_IMAGEBLOCK_ATTACHMENT). */
#define PLJ110NMC_ABI_VERSION        UINT32_C(3)
#define PLJ110NMC_GPU_ID_MT6993      UINT64_C(0xe8800010)
#define PLJ110NMC_MAX_COLOR_TARGETS  8u
#define PLJ110NMC_MAX_VERTEX_ATTRIBS 31u
#define PLJ110NMC_MAX_VERTEX_BUFFERS 31u

typedef enum PLJ110NmcStatus {
    PLJ110NMC_OK                          = 0,
    PLJ110NMC_ERR_INVALID_ARGUMENT        = -1,
    PLJ110NMC_ERR_UNSUPPORTED_GPU         = -2,
    PLJ110NMC_ERR_INVALID_METALLIB        = -3,
    PLJ110NMC_ERR_FUNCTION_NOT_FOUND      = -4,
    PLJ110NMC_ERR_INVALID_BITCODE         = -5,
    PLJ110NMC_ERR_UNSUPPORTED_STAGE       = -6,
    PLJ110NMC_ERR_UNSUPPORTED_OPCODE      = -7,
    PLJ110NMC_ERR_UNSUPPORTED_INTRINSIC   = -8,
    PLJ110NMC_ERR_MISSING_LINKED_FUNCTION = -9,
    PLJ110NMC_ERR_MISSING_REQUIRED_FC     = -10,
    PLJ110NMC_ERR_NIR_LOWERING_FAILED     = -11,
    PLJ110NMC_ERR_NIR_VALIDATION_FAILED   = -12,
    PLJ110NMC_ERR_BACKEND_COMPILE_FAILED  = -13,
    PLJ110NMC_ERR_BACKEND_UNAVAILABLE     = -14,
    PLJ110NMC_ERR_OUT_OF_MEMORY           = -15,
    /* Honest-unsupported on this line: raytracing, tessellation, mesh/object, imageblocks /
     * tile shaders, function pointers / visible function tables without a binding, ... */
    PLJ110NMC_ERR_UNSUPPORTED_FEATURE     = -16,
    PLJ110NMC_ERR_VERTEX_DESCRIPTOR       = -17, /* stage_in vs. vertex descriptor mismatch */
    PLJ110NMC_ERR_ATTACHMENT_FORMAT       = -18, /* color output vs. MTLPixelFormat mismatch */
    PLJ110NMC_ERR_RESOURCE_LIMIT          = -19, /* FAU / table / shared memory limits */
    PLJ110NMC_ERR_CACHE_MISS              = -20, /* cache lookup only */
    PLJ110NMC_ERR_IO                      = -21, /* cache / seed pack I/O */
    PLJ110NMC_ERR_CACHE_CORRUPT           = -22, /* cache entry / seed pack failed validation */
} PLJ110NmcStatus;
#define PLJ110NMC_STATUS_MIN (-22)

typedef enum PLJ110NmcStage {
    PLJ110NMC_STAGE_VERTEX   = 0,
    PLJ110NMC_STAGE_FRAGMENT = 1,
    PLJ110NMC_STAGE_COMPUTE  = 2,
} PLJ110NmcStage;

enum PLJ110NmcCompileFlags {
    PLJ110NMC_FLAG_CAPTURE_NIR     = 1u << 0, /* fill result.nir_text (frontend NIR + final NIR) */
    PLJ110NMC_FLAG_CAPTURE_DISASM  = 1u << 1, /* fill result.disasm_text (Valhall disassembly) */
    PLJ110NMC_FLAG_VERIFY_MTLB_SHA = 1u << 2, /* verify per-function SHA-256 in the MTLB */
    PLJ110NMC_FLAG_NO_FP16         = 1u << 3, /* promote AIR half ALU to fp32 */
    PLJ110NMC_FLAG_TIER2_ARGBUF    = 1u << 4, /* argument-buffer textures/samplers are 64-bit resource IDs
                                            (low 32 bits = TEXTURE/SAMPLER table index) */
    PLJ110NMC_FLAG_NO_IDVS         = 1u << 5, /* force a non-IDVS vertex shader */
    PLJ110NMC_FLAG_BLEND_DESCRIPTORS = 1u << 6, /* fragment: outputs through blend_pan, descriptors from FAU (see
                                            * PLJ110NMC_BLEND_DESC_FAU_BASE); set when the pipeline has shader blends */
};

typedef struct PLJ110NmFunctionConstant {
    uint32_t index;
    uint32_t type;    /* NM_AIR_FC_MAKE_TYPE(base, comps), see NmAirFuncConstType */
    uint32_t size;    /* bytes */
    uint8_t  data[32];
} PLJ110NmFunctionConstant;

typedef struct PLJ110NmVertexAttribute {
    uint32_t format;       /* MTLVertexFormat (0 = invalid) */
    uint32_t offset;
    uint32_t buffer_index; /* [[buffer(n)]] slot, address at FAU 8*n */
} PLJ110NmVertexAttribute;

typedef struct PLJ110NmVertexLayout {
    uint32_t stride;
    uint32_t step_function; /* MTLVertexStepFunction: 0 constant, 1 per-vertex, 2 per-instance */
    uint32_t step_rate;
} PLJ110NmVertexLayout;

typedef struct PLJ110NmVertexDescriptor {
    uint32_t            attribute_mask; /* bit a => attributes[a] valid */
    uint32_t            layout_mask;    /* bit n => layouts[n] valid */
    PLJ110NmVertexAttribute attributes[PLJ110NMC_MAX_VERTEX_ATTRIBS];
    PLJ110NmVertexLayout    layouts[PLJ110NMC_MAX_VERTEX_BUFFERS];
} PLJ110NmVertexDescriptor;

typedef struct PLJ110NmLinkedFunction {
    const char    *symbol_name;   /* e.g. "custom_blend" or "custom_blend.MTL_VISIBLE_FN_REF" */
    const uint8_t *metallib_bytes;
    size_t         metallib_size;
    const uint8_t *bitcode_bytes;
    size_t         bitcode_size;
    const char    *entry_name;    /* optional */
    const PLJ110NmFunctionConstant *function_constants;
    uint32_t                    function_constant_count;
} PLJ110NmLinkedFunction;

typedef struct PLJ110NmCompileRequest {
    /* EITHER metallib_bytes (+ function_name) OR raw / wrapped AIR bitcode. */
    const uint8_t *metallib_bytes;
    size_t         metallib_size;
    const uint8_t *bitcode_bytes;
    size_t         bitcode_size;
    const char    *function_name;

    const PLJ110NmFunctionConstant *function_constants;
    uint32_t                    function_constant_count;

    /* Vertex stage: required when the shader has [[stage_in]] attributes (vertex pulling). */
    const PLJ110NmVertexDescriptor *vertex_descriptor;

    /* Fragment stage render state (all part of the cache key). */
    uint32_t color_formats[PLJ110NMC_MAX_COLOR_TARGETS]; /* MTLPixelFormat, 0 = no attachment */
    uint32_t depth_format;                          /* MTLPixelFormat */
    uint32_t stencil_format;                        /* MTLPixelFormat */
    uint32_t sample_count;                          /* rasterSampleCount, 0 treated as 1 */

    uint32_t flags;                   /* PLJ110NmcCompileFlags */
    uint32_t local_size_override[3];  /* compute: fixed threadsPerThreadgroup if non-zero */

    const PLJ110NmLinkedFunction *linked_functions;     /* MTLLinkedFunctions */
    uint32_t                  linked_function_count;

    /* Optional: fragment shader linked against this vertex varying layout blob (from
     * PLJ110NmCompileResult.varying_layout of the VS); enables LD_VAR_BUF without descriptors. */
    const uint8_t *vs_varying_layout;
    size_t         vs_varying_layout_size;

    /* Render-pass tile kernel ([[imageblock]] with attachment seed/writeback): bit i of
     * imageblock_seed_mask / imageblock_writeback_mask names colour attachment i (its
     * MTLPixelFormat in color_formats[i]); the compiler prologue seeds the imageblock
     * scratch from TEXTURE table entry PLJ110NMC_IMAGEBLOCK_TEXTURE_BASE+i and the
     * epilogue writes it back there. imageblock_extent is the render-pass size in
     * pixels (edge tiles are guarded); {0,0} means the dispatch grid is exact.
     * imageblock_layers > 1 makes the attachment bindings 2D-array (layer = workgroup z).
     * All zero = plain compute imageblock scratch, no seed/writeback. */
    uint32_t imageblock_seed_mask;
    uint32_t imageblock_writeback_mask;
    uint32_t imageblock_extent[2];
    uint32_t imageblock_layers;
    /* Imageblock (tile) dimensions when they differ from local_size_override
     * (threadsPerTile != tile pixels). Zero = take local_size_override[0..1]. */
    uint32_t imageblock_width;
    uint32_t imageblock_height;
} PLJ110NmCompileRequest;
/* TEXTURE table entries reserved for tile-kernel colour attachments (seed/writeback).
 * A tile kernel using [[texture(120..127)]] itself is refused at compile time. */
#define PLJ110NMC_IMAGEBLOCK_TEXTURE_BASE 120u

/* ---------------------------------------------------------------- reflection ---- */

typedef enum PLJ110NmcBindingKind {
    PLJ110NMC_BIND_BUFFER_DEVICE      = 1,
    PLJ110NMC_BIND_BUFFER_CONSTANT    = 2,
    PLJ110NMC_BIND_BUFFER_THREADGROUP = 3,
    PLJ110NMC_BIND_TEXTURE            = 4,
    PLJ110NMC_BIND_SAMPLER            = 5,
    PLJ110NMC_BIND_INLINE_SAMPLER     = 6,
    PLJ110NMC_BIND_FRAMEBUFFER_FETCH  = 7,
    PLJ110NMC_BIND_ARGUMENT_BUFFER    = 8,
    PLJ110NMC_BIND_VISIBLE_FN_TABLE   = 9,
    PLJ110NMC_BIND_VERTEX_BUFFER      = 10, /* buffer read by vertex pulling */
    PLJ110NMC_BIND_DUMMY_SAMPLER      = 11, /* any valid sampler at SAMPLER entry 32: Valhall TEX needs a sampler
                                           even for read()/get_width()/... (metal_index = UINT32_MAX) */
    PLJ110NMC_BIND_IMAGEBLOCK_ATTACHMENT = 12, /* tile kernel colour attachment i (metal_index = i) at TEXTURE
                                           PLJ110NMC_IMAGEBLOCK_TEXTURE_BASE+i, read+write per the seed/
                                           writeback masks; tex_dim 2 or 6 (MSAA), tex_array for layered passes */
} PLJ110NmcBindingKind;

typedef enum PLJ110NmcLocationKind {
    PLJ110NMC_LOC_NONE          = 0,
    PLJ110NMC_LOC_FAU_ADDRESS   = 1, /* 64-bit address at fau_offset (8*b); length at fau_len_offset */
    PLJ110NMC_LOC_TEXTURE_TABLE = 2, /* table = texture_table, index = table_index */
    PLJ110NMC_LOC_SAMPLER_TABLE = 3, /* table = sampler_table, index = table_index */
    PLJ110NMC_LOC_TILE_BUFFER   = 4, /* framebuffer fetch of render target table_index */
    PLJ110NMC_LOC_SHARED        = 5, /* threadgroup memory (WLS): table_index = byte offset in WLS;
                                    buffer_size = 0 for a [[threadgroup(N)]] sized at dispatch.  The
                                    driver allocates wls_size + the dispatch length of the last
                                    dynamic slot (earlier dynamic slots have a fixed 4096 B stride). */
} PLJ110NmcLocationKind;

typedef struct PLJ110NmBinding {
    uint32_t kind;          /* PLJ110NmcBindingKind */
    uint32_t metal_index;   /* [[buffer(n)]] / [[texture(n)]] / [[sampler(n)]] / [[id(n)]] */
    uint32_t parent_buffer; /* argument buffer [[buffer(b)]] for argbuf fields, else UINT32_MAX */
    uint32_t access;        /* 1 read, 2 write */
    uint32_t address_space; /* LLVM addrspace (1 device, 2 constant, 3 threadgroup) */
    uint32_t tex_dim;       /* 1=1D 2=2D 3=3D 4=Cube 5=Buffer 6=2DMS */
    uint32_t tex_array;
    uint32_t type_size;
    uint32_t buffer_size;
    uint32_t location;      /* PLJ110NmcLocationKind */
    uint32_t table;         /* resource table for TEXTURE/SAMPLER locations */
    uint32_t table_index;
    uint32_t fau_offset;    /* bytes, FAU_ADDRESS */
    uint32_t fau_len_offset;/* bytes, FAU_ADDRESS (UINT32_MAX if length not read) */
    char     name[64];
} PLJ110NmBinding;

typedef struct PLJ110NmSysval {
    uint32_t id;          /* internal sysval id (stable within PLJ110NMC_ABI_VERSION) */
    uint32_t fau_offset;  /* bytes */
    uint32_t size;        /* bytes */
    char     name[32];    /* "num_workgroups", "workgroup_size", "base_instance", ... */
} PLJ110NmSysval;

typedef struct PLJ110NmVarying {
    uint32_t slot;          /* Mesa gl_varying_slot */
    uint32_t metal_location;/* user(locnN) / VAR index, UINT32_MAX for builtins */
    uint32_t format;        /* Mesa enum pipe_format of the varying in memory (a linked FS: the VS's memory format) */
    uint32_t alu_type;      /* nir_alu_type of the register value */
    uint32_t ncomps;
    uint32_t section;       /* enum pan_varying_section */
    int32_t  offset;        /* bytes within section, -1 if unknown (FS without VS layout) */
    uint32_t interp;        /* 0 smooth, 1 flat, 2 noperspective */
    char     name[64];
} PLJ110NmVarying;

typedef struct PLJ110NmColorOutput {
    uint32_t written;       /* 1 if [[color(i)]] is written */
    uint32_t alu_type;      /* nir_alu_type of the written value (e.g. float32=160, float16=144) */
    uint32_t ncomps;
    uint32_t format;        /* MTLPixelFormat from the request */
} PLJ110NmColorOutput;

typedef struct PLJ110NmInlineSampler {
    uint32_t sampler_table_index; /* SAMPLER entry 16 + k */
    uint32_t address_s, address_t, address_r; /* 0 clamp_to_zero/border, 1 clamp_to_edge, 2 repeat, 3 mirrored_repeat */
    uint32_t mag_filter, min_filter, mip_filter;
    uint32_t unnormalized_coords;
    uint32_t compare_func;        /* 8 none, 0 never .. 7 always */
    uint32_t max_anisotropy;
    uint32_t border_color;        /* 0 transparent black, 1 opaque black, 2 opaque white */
    float    lod_min, lod_max;
    uint64_t raw_state[2];
} PLJ110NmInlineSampler;

typedef struct PLJ110NmFuncConstInfo {
    uint32_t index;
    uint32_t type;
    uint32_t required;
    uint32_t specialized;
    char     name[64];
} PLJ110NmFuncConstInfo;

enum PLJ110NmcReflectionFlags {
    PLJ110NMC_REFL_CAN_DISCARD          = 1u << 0,
    PLJ110NMC_REFL_WRITES_DEPTH         = 1u << 1,
    PLJ110NMC_REFL_WRITES_STENCIL       = 1u << 2,
    PLJ110NMC_REFL_WRITES_SAMPLE_MASK   = 1u << 3,
    PLJ110NMC_REFL_READS_FRAG_COORD     = 1u << 4,
    PLJ110NMC_REFL_READS_FACE           = 1u << 5,
    PLJ110NMC_REFL_READS_POINT_COORD    = 1u << 6,
    PLJ110NMC_REFL_READS_PRIMITIVE_ID   = 1u << 7,
    PLJ110NMC_REFL_SAMPLE_SHADING       = 1u << 8,
    PLJ110NMC_REFL_EARLY_FRAGMENT_TESTS = 1u << 9,
    PLJ110NMC_REFL_CAN_EARLY_Z          = 1u << 10,
    PLJ110NMC_REFL_CAN_FPK              = 1u << 11,
    PLJ110NMC_REFL_CONTAINS_BARRIER     = 1u << 12,
    PLJ110NMC_REFL_WRITES_GLOBAL        = 1u << 13,
    PLJ110NMC_REFL_SIDE_EFFECTS         = 1u << 14,
    PLJ110NMC_REFL_USES_FB_FETCH        = 1u << 15,
    PLJ110NMC_REFL_IDVS                 = 1u << 16,
    PLJ110NMC_REFL_IDVS_SECONDARY       = 1u << 17,
    PLJ110NMC_REFL_WRITES_POINT_SIZE    = 1u << 18,
    PLJ110NMC_REFL_ALLOW_MERGE_WG       = 1u << 19,
    PLJ110NMC_REFL_USES_LD_VAR          = 1u << 20, /* FS needs varying attribute descriptors */
    PLJ110NMC_REFL_USES_FLAT_SHADING    = 1u << 21,
    PLJ110NMC_REFL_UNTYPED_COLOR_OUT    = 1u << 22,
    PLJ110NMC_REFL_USES_FP16            = 1u << 23,
    PLJ110NMC_REFL_USES_SUBGROUPS       = 1u << 24,
    PLJ110NMC_REFL_WG_SIZE_VARIABLE     = 1u << 25, /* threadsPerThreadgroup supplied at dispatch */
    PLJ110NMC_REFL_NEEDS_EXT_FIFO       = 1u << 26,
    PLJ110NMC_REFL_FTZ_FP16             = 1u << 27,
    PLJ110NMC_REFL_FTZ_FP32             = 1u << 28,
    PLJ110NMC_REFL_BLEND_DESCRIPTORS    = 1u << 29, /* compiled with PLJ110NMC_FLAG_BLEND_DESCRIPTORS: the driver writes the FAU blend words */
};

typedef struct PLJ110NmReflection {
    uint64_t gpu_id;
    uint32_t arch;
    uint32_t stage;               /* PLJ110NmcStage */
    uint32_t flags;               /* PLJ110NmcReflectionFlags */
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
    PLJ110NmColorOutput color[PLJ110NMC_MAX_COLOR_TARGETS];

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

    PLJ110NmBinding       *bindings;       uint32_t binding_count;
    PLJ110NmSysval        *sysvals;        uint32_t sysval_count;
    PLJ110NmVarying       *varyings;       uint32_t varying_count;  /* VS outputs / FS inputs */
    PLJ110NmInlineSampler *inline_samplers;uint32_t inline_sampler_count;
    PLJ110NmFuncConstInfo *func_constants; uint32_t func_constant_count;

    /* Tile kernel [[imageblock]] layout (all zero when the shader has none). */
    uint32_t imageblock_width, imageblock_height;
    uint32_t imageblock_stride;       /* bytes per pixel per sample plane */
    uint32_t imageblock_sample_count;
    uint32_t imageblock_shared_offset;
    uint32_t imageblock_color_mask;   /* [[color(i)]] fields present */
    uint32_t imageblock_explicit_layout;
} PLJ110NmReflection;

typedef struct PLJ110NmCompileResult {
    PLJ110NmcStatus     status;
    char          *error_detail;     /* UTF-8, set on error (and for warnings on success) */
    uint8_t       *binary;
    size_t         binary_size;
    PLJ110NmReflection reflection;
    uint8_t       *varying_layout;   /* VS: opaque blob for PLJ110NmCompileRequest.vs_varying_layout */
    size_t         varying_layout_size;
    char          *nir_text;
    char          *disasm_text;
} PLJ110NmCompileResult;

typedef struct PLJ110NmCompiler PLJ110NmCompiler;

const char *plj110nm_compiler_revision(void);
PLJ110NmcStatus  plj110nm_compiler_create(uint64_t gpu_id, PLJ110NmCompiler **out);
void        plj110nm_compiler_destroy(PLJ110NmCompiler *c);

/* Compile one function.  result is always initialized; free with plj110nm_result_free. */
PLJ110NmcStatus  plj110nm_compile(PLJ110NmCompiler *c, const PLJ110NmCompileRequest *req, PLJ110NmCompileResult *result);
void        plj110nm_result_free(PLJ110NmCompileResult *result);
const char *plj110nm_status_string(PLJ110NmcStatus st);

/* Disassemble a Mali v14 binary (Panfrost disassembler).  Caller frees with free(). */
char       *plj110nm_disassemble(const uint8_t *binary, size_t size, int verbose);

/* ---------------------------------------------------------------- disk cache ---- */
/* Format-v3 cache.  Lookup order: per-user dir, read-only system dir, seed packs (NMAIRPK1).
 * Writes go to the per-user dir only (temp file + fsync + rename). */
typedef struct PLJ110NmCache PLJ110NmCache;

typedef struct PLJ110NmCacheConfig {
    const char        *user_dir;        /* writable; created if missing; NULL disables writes */
    const char        *system_dir;      /* read-only; may be NULL */
    const char *const *seed_packs;      /* read-only NMAIRPK1 files; may be NULL */
    uint32_t           seed_pack_count;
} PLJ110NmCacheConfig;

typedef struct PLJ110NmCacheKey { uint8_t bytes[32]; } PLJ110NmCacheKey;

typedef enum PLJ110NmcCacheSource {
    PLJ110NMC_CACHE_NONE = 0, PLJ110NMC_CACHE_USER = 1, PLJ110NMC_CACHE_SYSTEM = 2, PLJ110NMC_CACHE_SEED_PACK = 3, PLJ110NMC_CACHE_COMPILED = 4,
} PLJ110NmcCacheSource;

PLJ110NmcStatus plj110nm_cache_open(const PLJ110NmCacheConfig *cfg, PLJ110NmCache **out);
void       plj110nm_cache_close(PLJ110NmCache *cache);
PLJ110NmcStatus plj110nm_cache_key(const PLJ110NmCompileRequest *req, PLJ110NmCacheKey *out_key);
PLJ110NmcStatus plj110nm_cache_lookup(PLJ110NmCache *cache, const PLJ110NmCacheKey *key, PLJ110NmCompileResult *result,
                             PLJ110NmcCacheSource *out_source);
PLJ110NmcStatus plj110nm_cache_store(PLJ110NmCache *cache, const PLJ110NmCacheKey *key, const PLJ110NmCompileResult *result);
/* lookup -> compile on miss -> store.  out_source may be NULL. */
PLJ110NmcStatus plj110nm_compile_cached(PLJ110NmCompiler *c, PLJ110NmCache *cache, const PLJ110NmCompileRequest *req,
                               PLJ110NmCompileResult *result, PLJ110NmcCacheSource *out_source);

/* Seed packs: write every cache entry file found under src_dir into one NMAIRPK1 pack
 * (written atomically: temp file + fsync + rename).  Invalid entry files are skipped and counted
 * in out_skipped (may be NULL). */
PLJ110NmcStatus plj110nm_seed_pack_build_from_dir(const char *src_dir, const char *pack_path, uint32_t *out_entries);
PLJ110NmcStatus plj110nm_seed_pack_build_from_dir_ex(const char *src_dir, const char *pack_path, uint32_t *out_entries,
                                             uint32_t *out_skipped);
/* Number of entries in a pack (validates the header and the sorted index). */
PLJ110NmcStatus plj110nm_seed_pack_count(const char *pack_path, uint32_t *out_entries);
/* 64 lowercase hex chars + NUL. */
void        plj110nm_cache_key_hex(const PLJ110NmCacheKey *key, char out_hex[65]);

/* --------------------------------------------------------------- metallib info ---- */
typedef struct PLJ110NmcFunctionInfo {
    const char *name;       /* full name, owned by the array (free with plj110nm_free) */
    uint32_t stage;          /* PLJ110NMC_STAGE_* or PLJ110NMC_STAGE_OTHER (visible / kernel helpers / tile ...) */
    uint32_t air_major, air_minor, lang_major, lang_minor;
    uint64_t bitcode_size;
    uint8_t  sha256[32];     /* MTLB per-function hash */
} PLJ110NmcFunctionInfo;
#define PLJ110NMC_STAGE_OTHER 255u

/* Lists every function of a metallib (or the entry points of raw / wrapped AIR bitcode).
 * *out is malloc'ed; free with plj110nm_free(). */
PLJ110NmcStatus plj110nm_metallib_list_functions(const uint8_t *bytes, size_t size, PLJ110NmcFunctionInfo **out,
                                         uint32_t *out_count);
/* Function constants declared by one function (name, index, type, required). */
PLJ110NmcStatus plj110nm_metallib_list_function_constants(const uint8_t *bytes, size_t size, const char *function_name,
                                                  PLJ110NmFuncConstInfo **out, uint32_t *out_count);
void        plj110nm_free(void *p);

/* ---------------------------------------------------------------- meta shaders ---- */
/* Blit / fill / copy / mipmap compute shaders built straight from NIR (contract section 4).
 * Parameters live in the FAU area at byte PLJ110NMC_META_FAU_BASE (64 bytes):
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
#define PLJ110NMC_META_FAU_BASE 576u
typedef enum PLJ110NmcMetaKind {
    PLJ110NMC_META_FILL_BUFFER          = 1,
    PLJ110NMC_META_COPY_BUFFER          = 2,
    PLJ110NMC_META_COPY_BUFFER_TO_IMAGE = 3,
    PLJ110NMC_META_COPY_IMAGE_TO_BUFFER = 4,
    PLJ110NMC_META_COPY_IMAGE           = 5,
    PLJ110NMC_META_DOWNSAMPLE_IMAGE     = 6, /* mip level n-1 -> n, linear filter, 2x2 box for integer formats */
    /* Fragment shaders (LOAD preload, contract section 4): texel fetch at frag_coord.xy, no parameters.
     * PRELOAD_COLOR: TEXTURE 0 -> colour output 0, alu type from key.pixel_format (dim ignored).
     * PRELOAD_ZS:    TEXTURE 0 -> depth (flag DEPTH), TEXTURE 1 -> stencil (flag STENCIL); key.pixel_format ignored. */
    PLJ110NMC_META_PRELOAD_COLOR        = 7,
    PLJ110NMC_META_PRELOAD_ZS           = 8,
    /* Several colour outputs at once (LOAD of more than one colour attachment, PanVK fb colour preload with one
     * shader and one blend descriptor per RT). Key: PLJ110NmcMetaKeyMrt, built by plj110nm_compile_meta_mrt only.
     * Output i is written for each set bit i of loaded_mask; the loaded outputs in ascending order read
     * TEXTURE 0, 1, ... (texel fetch at frag_coord.xy, alu type from each pixel format). */
    PLJ110NMC_META_PRELOAD_COLOR_MRT    = 9,
    /* MultisampleResolve after StoreAndMultisampleResolve (PanVK resolve; Mesa pan_fb_nir.c combine_samples): the
     * fragment writes colour output 0 from TEXTURE 0, a multisampled texture of the key's pixel_format whose sample
     * count is in the SAMPLES flags (2 or 4). Float and sRGB formats average the samples (sum / N); integer formats
     * take sample 0 (Metal). Texel fetch at frag_coord.xy, no per-sample shading. */
    PLJ110NMC_META_RESOLVE_COLOR        = 10,
} PLJ110NmcMetaKind;
#define PLJ110NMC_META_MAX_RT 8
enum PLJ110NmcMetaFlags {
    PLJ110NMC_META_FLAG_NONE = 0,
    PLJ110NMC_META_FLAG_PRELOAD_DEPTH = 1,   /* PRELOAD_ZS: write depth from TEXTURE 0 */
    PLJ110NMC_META_FLAG_PRELOAD_STENCIL = 2, /* PRELOAD_ZS: write stencil from TEXTURE 1 */
    /* Source sample count of a multisampled TEXTURE 0 (PRELOAD_COLOR, PRELOAD_COLOR_MRT, RESOLVE_COLOR). Neither bit set:
     * single-sample. Multisampled preloads fetch each sample (txf_ms at the sample id) and shade per sample. */
    PLJ110NMC_META_FLAG_SAMPLES_2 = 4,
    PLJ110NMC_META_FLAG_SAMPLES_4 = 8,
};
typedef struct PLJ110NmcMetaKey {
    uint32_t kind;          /* PLJ110NmcMetaKind */
    uint32_t pixel_format;  /* MTLPixelFormat (image kinds) or 0 */
    uint32_t dim;           /* 1, 2, 3, 4 = 2D array (image kinds); ignored for buffer kinds */
    uint32_t flags;         /* PLJ110NmcMetaFlags */
} PLJ110NmcMetaKey;
/* PRELOAD_COLOR_MRT key (kind 9). Outputs without a loaded bit are not written; their pixel_format is 0. */
typedef struct PLJ110NmcMetaKeyMrt {
    uint32_t kind;                              /* PLJ110NMC_META_PRELOAD_COLOR_MRT */
    uint32_t loaded_mask;                       /* bit i: colour output i preloaded; 1..255 (non-zero) */
    uint32_t pixel_format[PLJ110NMC_META_MAX_RT];   /* MTLPixelFormat of each loaded output; 0 otherwise */
    uint32_t flags;                             /* must be 0 */
} PLJ110NmcMetaKeyMrt;
/* Compiles the meta shaders of the PLJ110NmcMetaKey kinds. Kind 9 is refused here (INVALID_ARGUMENT): use the _mrt call. */
PLJ110NmcStatus plj110nm_compile_meta(PLJ110NmCompiler *c, const PLJ110NmcMetaKey *key, PLJ110NmCompileResult *result);
PLJ110NmcStatus plj110nm_compile_meta_mrt(PLJ110NmCompiler *c, const PLJ110NmcMetaKeyMrt *key, PLJ110NmCompileResult *result);

/* ------------------------------------------------------------- blend shaders ---- */
/* Blend FAU layout (bytes), shared by a fragment shader and its blend shaders (the blend shader reads the FAU block of the draw):
 * PLJ110NMC_BLEND_CONST_FAU_BASE: 4 x float32 blend constant; PLJ110NMC_BLEND_DESC_FAU_BASE + 8*rt: words 2..3 of colour target
 * rt's BLEND descriptor (64 bits), for fragment shaders with PLJ110NMC_REFL_BLEND_DESCRIPTORS. */
#define PLJ110NMC_BLEND_CONST_FAU_BASE 768u
#define PLJ110NMC_BLEND_DESC_FAU_BASE 784u

/* Blend shader of one colour target (PanVK pan_blend_create_shader, panvk_vX_blend.c get_blend_shader): a fragment shader
 * that reads the source colour (load_blend_input), the destination (load_tile), blends it with the Metal equation,
 * writes the result (blend) and returns (blend_return).  The blend constant is read from FAU words 0:3 at run time
 * (lower_load_blend_const); it is not part of the key, so one shader serves every constant value. */
typedef struct PLJ110NmcBlendKey {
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
    uint32_t flags;          /* PLJ110NMC_FLAG_CAPTURE_DISASM or 0 */
} PLJ110NmcBlendKey;
/* Builds and compiles one blend shader.  Unsupported formats and factors (dual-source without src1, unknown
 * enums) are refused with a status and error_detail; nothing is compiled silently. */
PLJ110NmcStatus plj110nm_compile_blend(PLJ110NmCompiler *c, const PLJ110NmcBlendKey *key, PLJ110NmCompileResult *result);

/* --------------------------------------------------------- fallback accounting ---- */
/* Process-wide counters (atomic).  Every plj110nm_compile / plj110nm_compile_cached / plj110nm_compile_meta
 * call is counted once under its final status, so the frontend can report the per-shader
 * fallback rate and reasons (Phase 3 acceptance: < 1 %). */
typedef struct PLJ110NmcCompileStats {
    uint64_t requests;            /* compile calls (cached or not, meta included) */
    uint64_t compiled_ok;         /* backend compiles that succeeded */
    uint64_t failed;              /* calls that ended with a non-OK status */
    uint64_t by_status[32];       /* index = -status (0 = OK) */
    uint64_t cache_hits[5];       /* index = PLJ110NmcCacheSource (USER, SYSTEM, SEED_PACK) */
    uint64_t cache_misses;
    uint64_t cache_store_failures;
    uint64_t meta_compiles;
    uint64_t compile_ns;          /* wall time spent in the backend (successful + failed) */
} PLJ110NmcCompileStats;
void        plj110nm_compile_stats(PLJ110NmcCompileStats *out);
void        plj110nm_compile_stats_reset(void);
/* Stable machine-readable token for a status ("ok", "unsupported_feature", ...): use it as the
 * fallback-reason key.  plj110nm_status_string() is the human text. */
const char *plj110nm_status_name(PLJ110NmcStatus st);

#ifdef __cplusplus
}
#endif

#endif /* PLJ110NMC_COMPILER_H */

/* SPDX-License-Identifier: MIT */
/* plj110nm_* C ABI v0: ObjC++ Metal frontend <-> Rust planner/emitter (rust/plj110nm-ffi).
 * Hand-written; tools/check_ffi_header.py checks it against the Rust exports and layouts. */
#ifndef PLJ110NM_H
#define PLJ110NM_H
#include <stddef.h>
#include <stdint.h>
#include "../schema/include/plj110nm/resource_contract.h"
#include "../schema/include/plj110nm/fence_contract.h"
#include "../schema/include/plj110nm/command_batch.h"
#include "plj110nm_record.h" /* PLJ110NM_ERR_* status codes and the PLJ110NmRecorder arena (contract section 1) */
#ifdef __cplusplus
extern "C" {
#endif

#define PLJ110NM_ABI_VERSION 0u
#define PLJ110NM_BACKEND_OPS_ABI 1u

typedef struct PLJ110NmDevice PLJ110NmDevice;
typedef struct PLJ110NmBatch PLJ110NmBatch;

/* The PLJ110Render user client, as the frontend opened it. call returns the kern_return_t. */
typedef struct PLJ110NmBackendOps {
    uint32_t abi; /* PLJ110NM_BACKEND_OPS_ABI */
    uint32_t reserved;
    void *ctx;
    int32_t (*call)(void *ctx, uint32_t op, const void *in, size_t in_bytes, void *out, size_t out_bytes);
    void *(*map_cpu)(void *ctx, uint32_t memory_type, uint64_t *bytes);
    int32_t (*unmap_cpu)(void *ctx, uint32_t memory_type, void *address);
    void (*close)(void *ctx); /* once, from plj110nm_device_close, after all kernel objects are released */
} PLJ110NmBackendOps;

typedef struct PLJ110NmDeviceInfo {
    uint32_t abi_version;
    uint32_t kernel_abi; /* 1, or 2 when QUERY_CAPS2 answered */
    uint32_t capabilities;
    uint32_t shader_cores;
    uint64_t gpu_id;
    uint64_t shader_present;
    uint64_t timestamp_frequency;
    uint64_t va_start;
    uint64_t va_end;
    uint64_t max_buffer_bytes;
    uint64_t max_client_bytes;
    uint64_t address_space_generation;
    uint64_t fence_wait_timeout_ms;
} PLJ110NmDeviceInfo;

uint32_t plj110nm_abi_version(void);
uint64_t plj110nm_fence_wait_timeout_ms(const char *env_value);
int32_t plj110nm_device_open(const PLJ110NmBackendOps *ops, const char *env_timeout, PLJ110NmDevice **out);
uint32_t plj110nm_copy_open_error(char *buf, uint32_t len);
void plj110nm_device_close(PLJ110NmDevice *dev);
uint32_t plj110nm_device_copy_last_error(const PLJ110NmDevice *dev, char *buf, uint32_t len);
/* Fault triage: one line per call after the first GPU failure; 0 when none are left. */
uint32_t plj110nm_device_take_dump_line(const PLJ110NmDevice *dev, char *buf, uint32_t len);
int32_t plj110nm_device_info(const PLJ110NmDevice *dev, PLJ110NmDeviceInfo *out);
uint32_t plj110nm_device_held_count(const PLJ110NmDevice *dev);

int32_t plj110nm_queue_create(const PLJ110NmDevice *dev, uint32_t *out_queue);
void plj110nm_queue_destroy(const PLJ110NmDevice *dev, uint32_t queue);

int32_t plj110nm_event_create(const PLJ110NmDevice *dev, uint32_t shared, uint32_t *out_event);
void plj110nm_event_destroy(const PLJ110NmDevice *dev, uint32_t event);
int32_t plj110nm_event_value(const PLJ110NmDevice *dev, uint32_t event, uint64_t *out_value);
int32_t plj110nm_event_signal(const PLJ110NmDevice *dev, uint32_t event, uint64_t value);

int32_t plj110nm_batch_create(const PLJ110NmDevice *dev, uint32_t queue, PLJ110NmBatch **out);
void plj110nm_batch_destroy(PLJ110NmBatch *batch);
int32_t plj110nm_batch_begin_pass(PLJ110NmBatch *batch, uint16_t opcode);
int32_t plj110nm_batch_barrier(PLJ110NmBatch *batch, uint32_t before_stages, uint32_t after_stages);
int32_t plj110nm_batch_use_resource(PLJ110NmBatch *batch, PLJ110NmResourceToken resource, uint32_t access, uint32_t stages);
int32_t plj110nm_batch_add_range(PLJ110NmBatch *batch, PLJ110NmPhysRange range);
int32_t plj110nm_batch_wait_event(PLJ110NmBatch *batch, uint32_t event, uint64_t value);
int32_t plj110nm_batch_signal_event(PLJ110NmBatch *batch, uint32_t event, uint64_t value);
int32_t plj110nm_batch_fence(PLJ110NmBatch *batch, uint32_t fence_id, uint32_t update, uint32_t stages);
/* Consumes the batch whatever the outcome. */
int32_t plj110nm_batch_commit(PLJ110NmBatch *batch, PLJ110NmFenceToken *out_fence);
/* Commits a recorder as one batch (same commit path as above). rec is only read: reset or free it after.
 * deps may be NULL when dep_count is 0. */
int32_t plj110nm_batch_commit_recorded(const PLJ110NmDevice *dev, uint32_t queue, const PLJ110NmRecorder *rec,
                                   const PLJ110NmFenceDependency *deps, uint32_t dep_count, uint32_t flags,
                                   PLJ110NmFenceToken *out_fence);

uint32_t plj110nm_fence_status(const PLJ110NmDevice *dev, PLJ110NmFenceToken fence);
/* timeout_ms 0 = device policy: 30 s, NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS clamped to 1..120 s. */
int32_t plj110nm_fence_wait(const PLJ110NmDevice *dev, PLJ110NmFenceToken fence, uint64_t timeout_ms);

/* ---- Phase 2: resources ------------------------------------------------- */
typedef struct PLJ110NmResourceInfo {
    uint64_t id;
    uint64_t gpu_va;
    void *cpu;          /* NULL while purgeable-discarded */
    uint64_t bytes;
    uint64_t offset;    /* inside its kernel BO */
    uint32_t bo_handle;
    uint16_t kind;      /* PLJ110NM_RESOURCE_KIND_* */
    uint16_t purgeable; /* MTLPurgeableState */
} PLJ110NmResourceInfo;

typedef struct PLJ110NmMemoryStats {
    uint64_t allocated_bytes; /* currentAllocatedSize */
    uint64_t live_resources;
    uint64_t kernel_bos;
    uint64_t pool_parked_bytes;
    uint64_t pool_hits;
    uint64_t pool_misses;
    uint64_t retired_pending;
    uint64_t quarantined;
    uint64_t discarded_bytes;
    uint64_t slabs;
} PLJ110NmMemoryStats;

typedef struct PLJ110NmSurfacePlane {
    uint64_t offset;
    uint64_t row_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_element;
    uint32_t row_align; /* 64, or 16 for planar YCbCr (plj110nm_ycbcr_planes) */
} PLJ110NmSurfacePlane;

typedef struct PLJ110NmSurfaceImport {
    PLJ110NmResourceInfo root;
    PLJ110NmResourceInfo shadow; /* id 0 when every plane is zero-copy */
    uint64_t plane_va[4];
    uint64_t plane_row_stride[4];
    uint32_t plane_count;
    uint32_t shadow_plane_mask;
} PLJ110NmSurfaceImport;

typedef struct PLJ110NmTextureDesc {
    uint32_t pixel_format; /* MTLPixelFormat */
    uint32_t width, height, depth;
    uint32_t layers;       /* arrayLength, x6 for cubes */
    uint32_t levels;
    uint32_t samples;
    uint32_t layout;       /* PLJ110NM_IMAGE_LAYOUT_LINEAR / _U_INTERLEAVED_16X16 */
    uint64_t row_stride;   /* 0 = derive; linear textures over a buffer: bytesPerRow */
} PLJ110NmTextureDesc;

typedef struct PLJ110NmTextureLayout {
    uint64_t size;
    uint64_t align;
    uint64_t array_stride;
    uint32_t level_count;
    uint32_t block_bytes;
    uint32_t block_width;
    uint32_t block_height;
    uint64_t level_offset[16];
    uint64_t level_row_stride[16];
    uint64_t level_surface_stride[16];
} PLJ110NmTextureLayout;

typedef struct PLJ110NmPlaneFormat {
    uint32_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_element;
    uint32_t row_align;
    uint32_t reserved;
} PLJ110NmPlaneFormat;

/* Memory returns only after every commit that named a resource completed; a failed commit
 * quarantines its resources for the device lifetime. */
int32_t plj110nm_buffer_create(const PLJ110NmDevice *dev, uint64_t bytes, PLJ110NmResourceInfo *out);
int32_t plj110nm_buffer_import_host(const PLJ110NmDevice *dev, void *host, uint64_t bytes, PLJ110NmResourceInfo *out);
int32_t plj110nm_heap_create(const PLJ110NmDevice *dev, uint64_t bytes, uint32_t placement, PLJ110NmResourceInfo *out);
/* offset = UINT64_MAX: automatic placement. */
int32_t plj110nm_heap_alloc(const PLJ110NmDevice *dev, uint64_t heap, uint64_t bytes, uint64_t align, uint64_t offset, uint16_t kind, PLJ110NmResourceInfo *out);
/* out = {usedSize, size, maxAvailableSizeWithAlignment:} */
int32_t plj110nm_heap_usage(const PLJ110NmDevice *dev, uint64_t heap, uint64_t align, uint64_t out[3]);
int32_t plj110nm_resource_make_aliasable(const PLJ110NmDevice *dev, uint64_t id);
int32_t plj110nm_resource_is_aliasable(const PLJ110NmDevice *dev, uint64_t id, uint32_t *out);
int32_t plj110nm_resource_info(const PLJ110NmDevice *dev, uint64_t id, PLJ110NmResourceInfo *out);
int32_t plj110nm_resource_release(const PLJ110NmDevice *dev, uint64_t id);
uint32_t plj110nm_resource_retired(const PLJ110NmDevice *dev, uint64_t id);
int32_t plj110nm_resource_did_modify(const PLJ110NmDevice *dev, uint64_t id, uint64_t offset, uint64_t bytes);
int32_t plj110nm_resource_set_purgeable(const PLJ110NmDevice *dev, uint64_t id, uint32_t state, uint32_t *out_old);
int32_t plj110nm_device_trim(const PLJ110NmDevice *dev, uint32_t everything, uint64_t *out);
int32_t plj110nm_device_memory_stats(const PLJ110NmDevice *dev, PLJ110NmMemoryStats *out);

int32_t plj110nm_residency_set_create(const PLJ110NmDevice *dev, uint32_t *out);
void plj110nm_residency_set_destroy(const PLJ110NmDevice *dev, uint32_t set);
/* op: 1 add, 2 remove, 3 remove all, 4 commit, 5 requestResidency, 6 endResidency */
int32_t plj110nm_residency_set_op(const PLJ110NmDevice *dev, uint32_t set, uint32_t op, uint64_t id, uint64_t *out_generation);
int32_t plj110nm_residency_set_size(const PLJ110NmDevice *dev, uint32_t set, uint64_t out[2]);
int32_t plj110nm_queue_residency_set(const PLJ110NmDevice *dev, uint32_t queue, uint32_t set, uint32_t add);

int32_t plj110nm_iosurface_import(const PLJ110NmDevice *dev, uint32_t surface_id, void *base, uint64_t alloc_size, const PLJ110NmSurfacePlane *planes, uint32_t plane_count, PLJ110NmSurfaceImport *out);
int32_t plj110nm_iosurface_sync(const PLJ110NmDevice *dev, uint64_t root, uint32_t seed, uint32_t *out_copied);
int32_t plj110nm_iosurface_writeback(const PLJ110NmDevice *dev, uint64_t root, uint32_t *out_copied);
int32_t plj110nm_texture_layout(const PLJ110NmTextureDesc *desc, PLJ110NmTextureLayout *out);
int32_t plj110nm_pvrtc_decode(uint32_t pixel_format, uint32_t width, uint32_t height, const uint8_t *src, uint64_t src_len, uint8_t *dst, uint64_t dst_len, uint64_t dst_row_stride);
int32_t plj110nm_ycbcr_planes(uint32_t fourcc, uint32_t width, uint32_t height, PLJ110NmPlaneFormat out[4], uint32_t *out_count);

/* ---- Phase 4 (R): descriptor objects (rust/plj110nm-plan/src/desc.rs, rust/plj110nm-ffi/src/device/objects.rs; contract section 3) ---- */
typedef struct PLJ110NmSamplerDesc { uint32_t min_filter, mag_filter, mip_filter, s, t, r; uint32_t border_color, compare, max_anisotropy, normalized, lod_average, support_argument_buffers; float lod_min, lod_max; } PLJ110NmSamplerDesc;
typedef struct PLJ110NmStencilDesc { uint32_t compare, fail, depth_fail, pass, read_mask, write_mask; } PLJ110NmStencilDesc;
typedef struct PLJ110NmDepthStencilDesc { uint32_t depth_compare, depth_write, stencil_enabled, reserved; PLJ110NmStencilDesc front, back; } PLJ110NmDepthStencilDesc;
typedef struct PLJ110NmTextureViewDesc {
    uint64_t resource;          /* texture resource id (plj110nm_buffer_create / heap_alloc / iosurface plane root) */
    uint64_t byte_offset;       /* into the resource */
    PLJ110NmTextureDesc texture;    /* geometry of the underlying texture */
    uint32_t pixel_format, texture_type /*MTLTextureType*/;
    uint32_t base_level, level_count, base_layer, layer_count;
    uint8_t  swizzle[4];        /* MTLTextureSwizzle */
    uint32_t usage;             /* MTLTextureUsage */
} PLJ110NmTextureViewDesc;
/* descriptor_out: the packed 32-byte Mali v14 SAMPLER descriptor; the object's resource id is its SAMPLER heap slot. */
int32_t plj110nm_sampler_create(const PLJ110NmDevice *dev, const PLJ110NmSamplerDesc *desc, uint64_t *out, uint8_t descriptor_out[32]);
void    plj110nm_sampler_destroy(const PLJ110NmDevice *dev, uint64_t sampler);
int32_t plj110nm_sampler_resource_id(const PLJ110NmDevice *dev, uint64_t sampler, uint64_t *out_id);
int32_t plj110nm_depth_stencil_create(const PLJ110NmDevice *dev, const PLJ110NmDepthStencilDesc *desc, uint64_t *out);
void    plj110nm_depth_stencil_destroy(const PLJ110NmDevice *dev, uint64_t state);
/* descriptor_out: the packed 32-byte Mali v14 TEXTURE descriptor; the object's resource id is its TEXTURE heap slot. */
int32_t plj110nm_texture_view_create(const PLJ110NmDevice *dev, const PLJ110NmTextureViewDesc *desc, uint64_t *out, uint8_t descriptor_out[32]);
void    plj110nm_texture_view_destroy(const PLJ110NmDevice *dev, uint64_t view);
int32_t plj110nm_texture_view_resource_id(const PLJ110NmDevice *dev, uint64_t view, uint64_t *out_id);
/* out = {texture_table_va, sampler_table_va, texture_cap (4096), sampler_cap (2048)}: device-global descriptor heaps. */
int32_t plj110nm_descriptor_heap_info(const PLJ110NmDevice *dev, uint64_t out[4]);

/* ---- Phase 4b (R): shaders, pipelines, meta provider (rust/plj110nm-plan/src/pipeline.rs, rust/plj110nm-ffi/src/device/pipelines.rs; contract sections 3-4) ---- */
#define PLJ110NM_META_OPS_ABI 3u
/* Meta kinds the render path requests for LOAD (preserve) attachments: fragment shaders (contract section 4).
 * PRELOAD_COLOR (7): colour output 0 <- TEXTURE 0 texel fetch at frag_coord.xy (pixel_format = the target's format).
 * PRELOAD_ZS (8): depth <- TEXTURE 0 and/or stencil <- TEXTURE 1; flags bit 0 depth, bit 1 stencil. dim is ignored. */
#define PLJ110NM_META_KIND_PRELOAD_COLOR 7u
#define PLJ110NM_META_KIND_PRELOAD_ZS 8u
/* Multi-output colour preload (ABI 2): PLJ110NmMetaKeyMrt, built through build_preload_mrt only. Output i of loaded_mask is
 * written; the loaded outputs in ascending order read TEXTURE 0, 1, ... (cpp/include/plj110nm_compiler.h kind 9). */
#define PLJ110NM_META_KIND_PRELOAD_COLOR_MRT 9u
#define PLJ110NM_META_KIND_RESOLVE_COLOR 10u /* MultisampleResolve (StoreAndMultisampleResolve): TEXTURE 0 samples, flags carry the count */
#define PLJ110NM_META_SAMPLES_2 4u /* flags: TEXTURE 0 is 2-sample (PRELOAD_COLOR, PRELOAD_COLOR_MRT, RESOLVE_COLOR) */
#define PLJ110NM_META_SAMPLES_4 8u /* flags: TEXTURE 0 is 4-sample */
#define PLJ110NM_META_PRELOAD_DEPTH 1u
#define PLJ110NM_META_PRELOAD_STENCIL 2u

/* Compiler reflection, frontend-filled (cpp/include/plj110nm_compiler.h PLJ110NmReflection). fau_consts: fau_const_count words, copied. */
typedef struct PLJ110NmShaderSysval { uint32_t id, fau_offset, size; } PLJ110NmShaderSysval;
typedef struct PLJ110NmShaderVarying { uint32_t slot, metal_location, format, section; int32_t offset; uint32_t ncomps, interp; } PLJ110NmShaderVarying;
typedef struct PLJ110NmShaderColor { uint32_t written, alu_type, ncomps, format; } PLJ110NmShaderColor;
typedef struct PLJ110NmShaderInfo {
    uint32_t stage;                       /* 0 vertex, 1 fragment, 2 compute (PLJ110NMC_STAGE_*) */
    uint32_t flags;                       /* PLJ110NMC_REFL_* bits, unchanged */
    uint32_t work_reg_count, tls_size, wls_size;
    uint32_t local_size[3];
    uint64_t preload;
    uint32_t secondary_offset, secondary_work_reg_count;
    uint64_t secondary_preload;
    uint32_t no_psiz_offset, varying_generic_size;
    uint32_t fau_words, buffer_addr_mask, buffer_len_mask, fau_const_offset, fau_const_count;
    uint32_t texture_table, sampler_table, texture_count, sampler_count;
    uint32_t fb_fetch_mask, vertex_buffers_used;
    uint32_t sysval_count, varying_count;
    PLJ110NmShaderSysval sysvals[16];
    PLJ110NmShaderVarying varyings[32];
    PLJ110NmShaderColor color[8];
    const uint32_t *fau_consts;
} PLJ110NmShaderInfo;

/* Compiles-in binary (copied) into a GPU-executable BO; out = shader handle. */
int32_t plj110nm_shader_create(const PLJ110NmDevice *dev, const uint8_t *binary, uint64_t size, const PLJ110NmShaderInfo *info, uint64_t *out);
typedef struct PLJ110NmInlineSamplerDesc {
    uint32_t index, address_s, address_t, address_r;
    uint32_t mag_filter, min_filter, mip_filter, unnormalized_coords;
    uint32_t compare_func, max_anisotropy, border_color;
    float lod_min, lod_max;
} PLJ110NmInlineSamplerDesc;
int32_t plj110nm_shader_create_with_inline_samplers(const PLJ110NmDevice *dev, const uint8_t *binary, uint64_t size, const PLJ110NmShaderInfo *info,
                                               const PLJ110NmInlineSamplerDesc *samplers, uint32_t sampler_count, uint64_t *out);
void    plj110nm_shader_destroy(const PLJ110NmDevice *dev, uint64_t shader); /* deferred until no pipeline or pending commit uses it */
/* Startup self-test: exchange two identical fragment programs' binary addresses (swap=1), or restore (swap=0). */
int32_t plj110nm_debug_fragment_pc_swap(const PLJ110NmDevice *dev, uint64_t shader_a, uint64_t shader_b, uint32_t swap);
/* Diagnostics: dump the next count (at most 4) drawing submissions of this process in full (FT DUMP lines). */
void plj110nm_debug_dump_next(uint32_t count);
/* Enable bounded GPU visibility probes before creating the device. */
void plj110nm_debug_draw_probes(uint32_t enabled);

/* Metal values throughout (MTLBlendFactor, MTLBlendOperation, MTLColorWriteMask; pixel format MTLPixelFormat). */
typedef struct PLJ110NmBlendTarget { uint32_t pixel_format, write_mask, blend_enabled; uint32_t rgb_op, alpha_op, src_rgb, dst_rgb, src_alpha, dst_alpha; } PLJ110NmBlendTarget;
typedef struct PLJ110NmRenderPipelineDesc {
    uint64_t vertex_shader, fragment_shader;  /* fragment 0 = no fragment stage */
    PLJ110NmBlendTarget color[8]; uint32_t color_count;
    uint32_t depth_format, stencil_format, sample_count;
    uint32_t alpha_to_coverage, alpha_to_one, rasterization_enabled, topology_class;
    uint32_t reserved[4];
} PLJ110NmRenderPipelineDesc;
typedef struct PLJ110NmComputePipelineDesc { uint64_t shader; uint32_t max_threads_per_group; uint32_t reserved[3]; } PLJ110NmComputePipelineDesc;
int32_t plj110nm_render_pipeline_create(const PLJ110NmDevice *dev, const PLJ110NmRenderPipelineDesc *desc, uint64_t *out);
/* 1 when the fragment function of this pipeline must be compiled with PLJ110NMC_FLAG_BLEND_DESCRIPTORS (blend shader or blend constant); 0 otherwise. */
int32_t plj110nm_render_needs_blend_shader(const PLJ110NmRenderPipelineDesc *desc);
int32_t plj110nm_compute_pipeline_create(const PLJ110NmDevice *dev, const PLJ110NmComputePipelineDesc *desc, uint64_t *out);
void    plj110nm_pipeline_destroy(const PLJ110NmDevice *dev, uint64_t pipeline);

/* Meta-shader provider (contract section 4): build fills blob for kind/pixel_format/dim/flags; release
 * runs after a successful build once the shader copied the binary. */
typedef struct PLJ110NmMetaBlob { const uint8_t *binary; uint64_t size; PLJ110NmShaderInfo info; } PLJ110NmMetaBlob;
typedef struct PLJ110NmMetaKeyMrt { uint32_t kind; uint32_t loaded_mask; uint32_t pixel_format[8]; uint32_t flags; } PLJ110NmMetaKeyMrt;
/* ABI 3: blend shader of one colour target (cpp/include/plj110nm_compiler.h PLJ110NmcBlendKey, same field order). The Metal
 * blend state is passed as enum values; internal_desc is the target's OPAQUE INTERNAL_BLEND descriptor. Size 72. */
typedef struct PLJ110NmMetaKeyBlend {
    uint32_t rt, pixel_format, src0_type, src1_type, blend_enable;
    uint32_t rgb_op, rgb_src, rgb_dst, alpha_op, alpha_src, alpha_dst;
    uint32_t color_mask, sample_count;
    uint64_t internal_desc;
    uint32_t flags;
} PLJ110NmMetaKeyBlend;
typedef struct PLJ110NmMetaOps {
    uint32_t abi; uint32_t reserved;          /* abi == PLJ110NM_META_OPS_ABI */
    void *ctx;
    int32_t (*build)(void *ctx, uint32_t kind, uint32_t pixel_format, uint32_t dim, uint32_t flags, PLJ110NmMetaBlob *out);
    void (*release)(void *ctx, PLJ110NmMetaBlob *blob);
    /* ABI 2: kind 9 (PLJ110NM_META_KIND_PRELOAD_COLOR_MRT); NULL = the device refuses multi-output colour preloads. */
    int32_t (*build_preload_mrt)(void *ctx, const PLJ110NmMetaKeyMrt *key, PLJ110NmMetaBlob *out);
    /* ABI 3: blend shaders; NULL = the device refuses shader blends (Unsupported). */
    int32_t (*build_blend)(void *ctx, const PLJ110NmMetaKeyBlend *key, PLJ110NmMetaBlob *out);
} PLJ110NmMetaOps;
int32_t plj110nm_device_set_meta_ops(const PLJ110NmDevice *dev, const PLJ110NmMetaOps *ops);

/* ---- Phase 5 (KP): scan-out and present (rust/plj110nm-ffi/src/device/present.rs, docs/present.md) ---- */
typedef struct PLJ110NmScanoutInfo { uint64_t id, gpu_va, bytes; uint32_t kernel_handle, slot, width, height, stride, pixel_format; } PLJ110NmScanoutInfo;
typedef struct PLJ110NmPresentCaps { uint32_t scanout_count, width, height, stride, pixel_format, display_hz, cpu_copy, afbc_scanout; uint64_t scanout_bytes; } PLJ110NmPresentCaps;
typedef struct PLJ110NmPresentSource { uint32_t pixel_format, width, height, layout, sample_count, flags /*1 = source is the scan-out*/; uint64_t resource; } PLJ110NmPresentSource;
typedef struct PLJ110NmPresentResult { uint64_t display_fence, bound_submission; uint32_t path /*0 refuse,1 zero-copy,2 resolve,3 cpu copy*/, status /*1 queued,2 deferred,3 dropped,4 cpu copy*/; } PLJ110NmPresentResult;
typedef struct PLJ110NmPresentStats { uint64_t zero_copy, resolved, cpu_copied, dropped_failed, dropped_refused, deferred, queued, kernel_flipped, kernel_dropped, kernel_superseded, display_fence, display_gpu_timestamp; } PLJ110NmPresentStats;
int32_t plj110nm_present_caps(const PLJ110NmDevice *dev, PLJ110NmPresentCaps *out);
int32_t plj110nm_present_set_cpu_copy(const PLJ110NmDevice *dev, uint32_t on);
int32_t plj110nm_scanout_create(const PLJ110NmDevice *dev, uint32_t pixel_format, uint32_t width, uint32_t height, PLJ110NmScanoutInfo *out);
int32_t plj110nm_scanout_destroy(const PLJ110NmDevice *dev, uint64_t scanout);
int32_t plj110nm_present_classify(const PLJ110NmDevice *dev, uint64_t scanout, const PLJ110NmPresentSource *src, uint32_t *out_path);
int32_t plj110nm_present_queue(const PLJ110NmDevice *dev, const PLJ110NmPresentPayload *payload, PLJ110NmFenceToken fence, uint32_t path, PLJ110NmPresentResult *out);
int32_t plj110nm_present_pump(const PLJ110NmDevice *dev);
int32_t plj110nm_present_stats(const PLJ110NmDevice *dev, PLJ110NmPresentStats *out);
void plj110nm_present_detach(const PLJ110NmDevice *dev);

#ifdef __cplusplus
}
#endif
#endif

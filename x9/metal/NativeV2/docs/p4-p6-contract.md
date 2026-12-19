# NativeMetal V2 Phase 4–6 contract (frontend ⇄ Rust planner ⇄ compiler ⇄ kernel)

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

Status: binding for every Phase 4–6 workstream. Change it only together with every consumer.
Owners: schema/rust = **R** (Rust emitter), cpp = **CC** (compiler), objc core = **OE**
(encoders/pipelines/library), objc extra + P6 = **OX**, kernel + present = **KP**.

## 0. Name collisions

`cpp/include/plj110nm_compiler.h` and `objc/plj110nm.h` must be includable in one TU. The compiler header
uses the prefix **PLJ110NMC_ / PLJ110Nmc** for every enum constant, macro and type that collides
(`PLJ110NMC_OK`, `PLJ110NMC_ABI_VERSION`, `PLJ110NMC_ERR_*`, `PLJ110NmcStatus` …). Owner: CC. Functions keep
the `plj110nm_compile*`, `plj110nm_cache_*`, `plj110nm_compiler_*` names; the frontend calls them directly.
The Rust planner never links the compiler.

## 1. Recording model (zero per-draw FFI)

The encoders record into a frontend-owned arena with the header-only writer
**`objc/plj110nm_record.h`** (owner R; plain C, inline functions, no Rust call):

```c
typedef struct PLJ110NmRecorder { /* opaque-ish, fields public for inlining */
    PLJ110NmCommand *cmds; uint32_t cmd_count, cmd_cap;
    uint8_t *payload; uint32_t payload_bytes, payload_cap;
    PLJ110NmResourceToken *resources; uint32_t resource_count, resource_cap;   /* every resource the batch names */
    PLJ110NmPhysRange *ranges; uint32_t range_count, range_cap;
    uint32_t pass_id; int32_t error;    /* sticky PLJ110NM_ERR_NO_MEMORY / _INVALID_ARG */
} PLJ110NmRecorder;
void plj110nm_rec_init(PLJ110NmRecorder *r);  void plj110nm_rec_free(PLJ110NmRecorder *r);  void plj110nm_rec_reset(PLJ110NmRecorder *r);
/* append one command; payload copied (8-byte aligned); returns pointer to the copied payload or NULL */
void *plj110nm_rec_push(PLJ110NmRecorder *r, uint16_t opcode, const void *payload, uint32_t bytes);
void *plj110nm_rec_push_inline(PLJ110NmRecorder *r, uint16_t opcode, const void *payload, uint32_t bytes, const void *tail, uint32_t tail_bytes);
void plj110nm_rec_use(PLJ110NmRecorder *r, PLJ110NmResourceToken t);   /* dedup is the planner's job */
void plj110nm_rec_range(PLJ110NmRecorder *r, PLJ110NmPhysRange pr);
```

At commit the frontend calls **one** FFI function:

```c
int32_t plj110nm_batch_commit_recorded(const PLJ110NmDevice *dev, uint32_t queue, const PLJ110NmRecorder *rec,
                                   const PLJ110NmFenceDependency *deps, uint32_t dep_count,
                                   uint32_t flags /* PLJ110NmBatchFlags */, PLJ110NmFenceToken *out_fence);
```

It serializes the recorder into the `command_batch` wire format (existing BatchBuilder / BatchView,
CRC, validation) and runs the same commit path as `plj110nm_batch_commit` (events, residency, deferred
release, dirty ranges, quarantine). The existing per-call `plj110nm_batch_*` functions stay for the
sync-only path and tests.

## 2. New opcodes and payloads (schema `command_batch`, owner R; C headers/Rust generated)

All payloads little-endian, natural alignment, sizes fixed by the schema. Handles are `u64`
returned by the object FFI (§3). Resources are named by `PLJ110NmResourceToken` (id + generation).
`PLJ110NmBindPayload.kind` and all enums below are schema enums.

| opcode (existing number kept) | payload |
|---|---|
| BEGIN_RENDER_PASS 1 | `PLJ110NmRenderPassPayload` |
| END_RENDER_PASS 2 | none |
| BEGIN_COMPUTE_PASS 3 / END 4, BEGIN_BLIT_PASS 5 / END 6 | none |
| BIND_COMPUTE_PIPELINE 10, BIND_RENDER_PIPELINE 42 | `PLJ110NmBindPipelinePayload { u64 pipeline; }` |
| DISPATCH 11 | `PLJ110NmDispatchPayload { u32 groups[3]; u32 group_size[3]; u32 grid[3] /* threads, 0 = threadgroup dispatch */; u32 reserved; }` |
| DISPATCH_INDIRECT 12 | `PLJ110NmDispatchIndirectPayload { PLJ110NmResourceToken buffer; u64 offset; u32 group_size[3]; u32 reserved; }` |
| BLIT_FILL_BUFFER 20, BLIT_COPY_BUFFER 21 | existing |
| BLIT_COPY_BUFFER_TO_TEXTURE 22 / TEXTURE_TO_BUFFER 23 | `PLJ110NmCopyBufferTexturePayload { PLJ110NmResourceToken buffer; u64 buffer_offset; u64 bytes_per_row; u64 bytes_per_image; u64 texture /*view handle*/; u32 level, slice; u32 origin[3]; u32 size[3]; u32 options; u32 reserved; }` |
| BLIT_COPY_TEXTURE 24 | `PLJ110NmCopyTexturePayload { u64 src, dst /*view handles*/; u32 src_level, src_slice, dst_level, dst_slice; u32 src_origin[3], dst_origin[3], size[3]; u32 slice_count, level_count; u32 reserved; }` |
| BLIT_GENERATE_MIPMAPS 26 | `PLJ110NmMipmapPayload { u64 texture; }` |
| BARRIER 30 … USE_RESOURCE 34 | existing |
| DRAW 40 | `PLJ110NmDrawPayload { u32 primitive /*MTLPrimitiveType*/; u32 vertex_start, vertex_count, instance_count, base_instance; u32 reserved; }` |
| DRAW_INDEXED 41 | `PLJ110NmDrawIndexedPayload { u32 primitive, index_type /*MTLIndexType: 0 u16, 1 u32*/; PLJ110NmResourceToken index_buffer; u64 index_offset; u32 index_count, instance_count; i32 base_vertex; u32 base_instance; }` |
| DRAW_INDIRECT 52 | `PLJ110NmDrawIndirectPayload { u32 primitive, reserved; PLJ110NmResourceToken indirect; u64 indirect_offset; }` |
| DRAW_INDEXED_INDIRECT 53 | `PLJ110NmDrawIndexedIndirectPayload { u32 primitive, index_type; PLJ110NmResourceToken index_buffer; u64 index_offset; PLJ110NmResourceToken indirect; u64 indirect_offset; }` |
| SET_VIEWPORT_SCISSOR 43 | `PLJ110NmViewportScissorPayload { f32 viewport[6] /*x,y,w,h,znear,zfar*/; u32 scissor[4] /*x,y,w,h*/; u32 flags /*1 viewport valid, 2 scissor valid*/; u32 reserved; }` |
| SET_VERTEX_BUFFERS 44 | not used (vertex buffers are `SET_BINDINGS` on the vertex stage) |
| SET_DEPTH_STENCIL_STATE 45 | `PLJ110NmDepthStencilPayload { u64 state; u32 front_ref, back_ref; }` |
| SET_BLEND_COLOR 46 | `PLJ110NmBlendColorPayload { f32 rgba[4]; }` |
| SET_BINDINGS 47 | `PLJ110NmBindPayload` (+ inline tail for BYTES) |
| SET_RASTER 48 (new) | `PLJ110NmRasterPayload { u32 cull_mode, front_winding, fill_mode, depth_clip_mode; }` (Metal enums) |
| SET_DEPTH_BIAS 54 | `PLJ110NmDepthBiasPayload { f32 bias, slope, clamp; u32 reserved; }` |
| SET_VISIBILITY_RESULT 55 | `PLJ110NmVisibilityPayload { u32 mode /*MTLVisibilityResultMode*/; u32 reserved; u64 offset; }` |
| PRESENT_DRAWABLE 60 | `PLJ110NmPresentPayload` (§5) |
| SET_THREADGROUP_MEMORY 49 (new) | `PLJ110NmThreadgroupMemoryPayload { u32 index, bytes; }` |
| SET_STAGE_IN_REGION 50 (new, reserved) | refused (no tessellation) |

```text
PLJ110NmBindPayload { u32 stage /*PLJ110NmStageMask bit: 1 vertex, 2 fragment, 4 compute (render "object/mesh" refused)*/;
                  u32 kind  /*PLJ110NmBindKind: 1 BUFFER, 2 BYTES, 3 TEXTURE, 4 SAMPLER, 5 BUFFER_OFFSET (offset only)*/;
                  u32 index /*Metal slot*/; u32 tail_bytes /*BYTES: data follows the payload*/;
                  PLJ110NmResourceToken resource /*BUFFER*/; u64 handle /*TEXTURE view / SAMPLER handle*/;
                  u64 offset; u64 length /*buffer length visible to the shader (bounds / FAU 256+4b)*/;
                  f32 lod_min, lod_max /*setSamplerState:lodMinClamp:lodMaxClamp:, NaN = from state*/; }

PLJ110NmRenderPassPayload {
    u32 width, height, layers /*renderTargetArrayLength, 0→1*/, sample_count;
    PLJ110NmAttachment color[8]; PLJ110NmAttachment depth; PLJ110NmAttachment stencil;
    PLJ110NmResourceToken visibility_buffer; u32 color_count; u32 flags /*1 = default raster size from attachments*/;
    u32 tile_width, tile_height /*0 = driver*/; u32 reserved[2]; }
PLJ110NmAttachment { u64 view /*0 = none*/; u64 resolve_view; u32 level, slice, depth_plane, resolve_level, resolve_slice, resolve_depth_plane;
                 u32 load_action /*MTLLoadAction*/, store_action /*MTLStoreAction*/;
                 f64 clear[4] /*color rgba; depth = clear[0]; stencil = (u32)clear[0]*/; }
```

Encoder state not covered by an opcode (e.g. `setTriangleFillMode:`, `setFrontFacingWinding:`)
folds into `SET_RASTER`; per-encoder memory barriers use `BARRIER`; `useResource(s)` / `useHeap(s)`
use `USE_RESOURCE`. Anything the emitter cannot lower refuses the **whole batch**
(`PLJ110NM_ERR_UNSUPPORTED`) and is counted; never dropped.

## 3. Object FFI (owner R; declared in `objc/plj110nm.h` Phase 4 section)

```c
typedef struct PLJ110NmShaderInfo {           /* filled by the frontend from PLJ110NmReflection (compiler) */
    uint32_t stage;                       /* 0 vertex, 1 fragment, 2 compute (compiler PLJ110NmStage) */
    uint32_t flags;                       /* compiler PLJ110NM_REFL_* bits, unchanged */
    uint32_t work_reg_count, tls_size, wls_size;
    uint32_t local_size[3];
    uint64_t preload;
    uint32_t secondary_offset, secondary_work_reg_count; uint64_t secondary_preload;
    uint32_t no_psiz_offset, varying_generic_size;
    uint32_t fau_words, buffer_addr_mask, buffer_len_mask, fau_const_offset, fau_const_count;
    uint32_t texture_table, sampler_table, texture_count, sampler_count;
    uint32_t fb_fetch_mask, vertex_buffers_used;
    uint32_t sysval_count, varying_count;
    PLJ110NmShaderSysval sysvals[16];          /* {id, fau_offset, size} copied from reflection */
    PLJ110NmShaderVarying varyings[32];        /* {slot, metal_location, format, section, offset, ncomps, interp} */
    PLJ110NmShaderColor color[8];              /* {written, alu_type, ncomps, format} */
    const uint32_t *fau_consts;            /* fau_const_count words, copied by Rust */
} PLJ110NmShaderInfo;

int32_t plj110nm_shader_create(const PLJ110NmDevice*, const uint8_t *binary, uint64_t size, const PLJ110NmShaderInfo*, uint64_t *out);
void    plj110nm_shader_destroy(const PLJ110NmDevice*, uint64_t shader);   /* deferred until no commit uses it */

typedef struct PLJ110NmBlendTarget { uint32_t pixel_format, write_mask, blend_enabled;
    uint32_t rgb_op, alpha_op, src_rgb, dst_rgb, src_alpha, dst_alpha; } PLJ110NmBlendTarget;  /* Metal enums */
typedef struct PLJ110NmRenderPipelineDesc {
    uint64_t vertex_shader, fragment_shader;  /* fragment 0 = no fragment stage (depth-only / rasterization disabled) */
    PLJ110NmBlendTarget color[8]; uint32_t color_count;
    uint32_t depth_format, stencil_format, sample_count;
    uint32_t alpha_to_coverage, alpha_to_one, rasterization_enabled, topology_class;
    uint32_t reserved[4];
} PLJ110NmRenderPipelineDesc;
int32_t plj110nm_render_pipeline_create(const PLJ110NmDevice*, const PLJ110NmRenderPipelineDesc*, uint64_t *out);
typedef struct PLJ110NmComputePipelineDesc { uint64_t shader; uint32_t max_threads_per_group; uint32_t reserved[3]; } PLJ110NmComputePipelineDesc;
int32_t plj110nm_compute_pipeline_create(const PLJ110NmDevice*, const PLJ110NmComputePipelineDesc*, uint64_t *out);
void    plj110nm_pipeline_destroy(const PLJ110NmDevice*, uint64_t pipeline);

typedef struct PLJ110NmSamplerDesc { uint32_t min_filter, mag_filter, mip_filter, s, t, r;
    uint32_t border_color, compare, max_anisotropy, normalized, lod_average, support_argument_buffers;
    float lod_min, lod_max; } PLJ110NmSamplerDesc;  /* Metal enums */
/* descriptor_out: the packed 32-byte Mali v14 SAMPLER descriptor (argument buffers, gpuResourceID) */
int32_t plj110nm_sampler_create(const PLJ110NmDevice*, const PLJ110NmSamplerDesc*, uint64_t *out, uint8_t descriptor_out[32]);
void    plj110nm_sampler_destroy(const PLJ110NmDevice*, uint64_t sampler);

typedef struct PLJ110NmStencilDesc { uint32_t compare, fail, depth_fail, pass, read_mask, write_mask; } PLJ110NmStencilDesc;
typedef struct PLJ110NmDepthStencilDesc { uint32_t depth_compare, depth_write, stencil_enabled, reserved;
    PLJ110NmStencilDesc front, back; } PLJ110NmDepthStencilDesc;
int32_t plj110nm_depth_stencil_create(const PLJ110NmDevice*, const PLJ110NmDepthStencilDesc*, uint64_t *out);
void    plj110nm_depth_stencil_destroy(const PLJ110NmDevice*, uint64_t state);

typedef struct PLJ110NmTextureViewDesc {
    uint64_t resource;          /* texture resource id (plj110nm_buffer_create / heap_alloc / iosurface plane root) */
    uint64_t byte_offset;       /* into the resource (IOSurface plane, buffer-backed texture) */
    PLJ110NmTextureDesc texture;    /* geometry of the underlying texture (Phase 2 struct) */
    uint32_t pixel_format, texture_type /*MTLTextureType*/;
    uint32_t base_level, level_count, base_layer, layer_count;
    uint8_t  swizzle[4];        /* MTLTextureSwizzle */
    uint32_t usage;             /* MTLTextureUsage */
} PLJ110NmTextureViewDesc;
/* descriptor_out: packed 32-byte Mali v14 TEXTURE descriptor (argument buffers, gpuResourceID). */
int32_t plj110nm_texture_view_create(const PLJ110NmDevice*, const PLJ110NmTextureViewDesc*, uint64_t *out, uint8_t descriptor_out[32]);
void    plj110nm_texture_view_destroy(const PLJ110NmDevice*, uint64_t view);

/* Mali descriptor heap (Tier-2 bindless, gpuResourceID): a device-global GPU table of TEXTURE and
 * SAMPLER descriptors. Index = low 32 bits of MTLResourceID. */
int32_t plj110nm_descriptor_heap_info(const PLJ110NmDevice*, uint64_t out[4]); /* {texture_table_va, sampler_table_va, texture_cap, sampler_cap} */
int32_t plj110nm_texture_view_resource_id(const PLJ110NmDevice*, uint64_t view, uint64_t *out_id);
int32_t plj110nm_sampler_resource_id(const PLJ110NmDevice*, uint64_t sampler, uint64_t *out_id);
```

## 4. Meta shaders (blit / fill / copy / mipmap) — owner CC builds, R consumes

The planner lowers blits with compute shaders built from NIR (no AIR) by the compiler library:

```c
/* compiler side (cpp/include/plj110nm_compiler.h) */
typedef enum PLJ110NmcMetaKind { PLJ110NMC_META_FILL_BUFFER = 1, PLJ110NMC_META_COPY_BUFFER = 2,
    PLJ110NMC_META_COPY_BUFFER_TO_IMAGE = 3, PLJ110NMC_META_COPY_IMAGE_TO_BUFFER = 4, PLJ110NMC_META_COPY_IMAGE = 5,
    PLJ110NMC_META_DOWNSAMPLE_IMAGE = 6 /* mip level n-1 -> n, linear filter, 2x2 box for integer formats */ } PLJ110NmcMetaKind;
typedef struct PLJ110NmcMetaKey { uint32_t kind, pixel_format /*MTLPixelFormat or 0*/, dim /*1,2,3, 4 = 2D array*/, flags; } PLJ110NmcMetaKey;
PLJ110NmcStatus plj110nm_compile_meta(PLJ110NmCompiler *c, const PLJ110NmcMetaKey *key, PLJ110NmCompileResult *result);
```

Meta ABI (all compute, workgroup 64×1×1 for buffers, 8×8×1 for images, reflection still filled):
- parameters are FAU words at byte offset **576** (`NM_MALI_FAU_META_BASE`), 64 bytes:
  - FILL_BUFFER: `u64 dst_va; u64 bytes; u32 pattern; u32 pad` (bytes multiple of 4 handled; tail bytes byte-wise)
  - COPY_BUFFER: `u64 src_va; u64 dst_va; u64 bytes`
  - COPY_BUFFER_TO_IMAGE / IMAGE_TO_BUFFER: `u64 buffer_va; u32 bytes_per_row; u32 bytes_per_image; u32 origin[3]; u32 size[3]`; image = TEXTURE table entry 0 (read) or the image binding the reflection reports (write)
  - COPY_IMAGE: `u32 src_origin[3]; u32 dst_origin[3]; u32 size[3]`; src TEXTURE entry 0, dst image binding 1
  - DOWNSAMPLE_IMAGE: `u32 dst_size[3]; u32 src_level; u32 dst_level`; src TEXTURE 0 + SAMPLER 0, dst image binding 1
- Fragment meta shaders (LOAD preload, kinds 7 and 8; no dispatch, reflection stage fragment): params are none.
  PRELOAD_COLOR (7): `texelFetch(TEXTURE 0, frag_coord.xy)` written to colour output 0, alu type from `pixel_format`
  (float for unorm/snorm/float/sRGB, int/uint for integer formats); `dim` is ignored.
  PRELOAD_ZS (8): depth output <- TEXTURE 0 (flag bit 0 = PLJ110NMC_META_FLAG_PRELOAD_DEPTH) and stencil output <- TEXTURE 1
  (flag bit 1 = PLJ110NMC_META_FLAG_PRELOAD_STENCIL); `pixel_format` is 0. The render path consumes them through
  PRELOAD_COLOR_MRT (9, ABI 2 only): `plj110nm_compile_meta_mrt` with `PLJ110NmcMetaKeyMrt { kind; loaded_mask; pixel_format[8]; flags }`.
  Output i is written for each set bit i of `loaded_mask` (1..255, flags 0); the loaded outputs in ascending order read
  TEXTURE 0, 1, ... by texel fetch at frag_coord.xy, alu type per format. Outputs not loaded have pixel_format 0 and are not
  written. Kind 9 is refused by `plj110nm_compile_meta` (INVALID_ARGUMENT); the planner uses `Resolver::preload_color_mrt`, and the
  device calls `PLJ110NmMetaOps.build_preload_mrt`. Kind 7 stays the single-output shader used when only colour 0 loads.
  `Resolver::preload_shader` (planner) and `PLJ110NM_META_KIND_PRELOAD_*` (objc/plj110nm.h).
- grid = ceil(size / workgroup); shaders bound-check.

The Rust device gets binaries through a provider the frontend installs once:

```c
typedef struct PLJ110NmMetaBlob { const uint8_t *binary; uint64_t size; PLJ110NmShaderInfo info; } PLJ110NmMetaBlob;
typedef struct PLJ110NmMetaKeyMrt { uint32_t kind; uint32_t loaded_mask; uint32_t pixel_format[8]; uint32_t flags; } PLJ110NmMetaKeyMrt;
typedef struct PLJ110NmMetaOps { uint32_t abi; uint32_t reserved; /* abi == 2 */ void *ctx;
    int32_t (*build)(void *ctx, uint32_t kind, uint32_t pixel_format, uint32_t dim, uint32_t flags, PLJ110NmMetaBlob *out);
    void (*release)(void *ctx, PLJ110NmMetaBlob *blob);
    int32_t (*build_preload_mrt)(void *ctx, const PLJ110NmMetaKeyMrt *key, PLJ110NmMetaBlob *out); /* kind 9; NULL = refused */
    int32_t (*build_blend)(void *ctx, const PLJ110NmMetaKeyBlend *key, PLJ110NmMetaBlob *out); /* ABI 3: blend shader; NULL = refused */ } PLJ110NmMetaOps;
int32_t plj110nm_device_set_meta_ops(const PLJ110NmDevice*, const PLJ110NmMetaOps*);
```
Rust caches the resulting shader handles per key. Host tests use a mock provider.

## 5. Present (owner KP; Rust part in `rust/plj110nm-ffi/src/device/present.rs`)

- Kernel op **ALLOC_SCANOUT** (v2, number from rpc_protocol) allocates or registers a linear BGRA8
  scan-out buffer the display backend accepts; QUERY_CAPS2 `afbc_scanout` stays 0 until hardware proves it.
- `PLJ110NmPresentPayload { u64 scanout /*plj110nm scanout handle*/; PLJ110NmResourceToken source; u64 source_view;
   u64 present_id; u64 target_time_ns /*0 = asap*/; u64 min_duration_ns; u32 flags; u32 reserved; }`.
- Planner: a linear BGRA8 source of the scan-out size is presented in place (zero copy); anything
  else gets a resolve/copy pass to a linear target first (meta COPY_IMAGE), counted.
- Display fence published after the final submission is queued (not after GPU completion); flip
  happens in the kernel once the submission fence signals; a failed or uncertain submission never
  flips (frame dropped and counted).
- Frame timeline fence: completion value = GPU timestamp of the frame's final submission.
- `plj110nm_present_stats` exposes zero-copy / copied / dropped counters. Boot token `plj110_present_cpu_copy=1`
  keeps the CPU-copy fallback path.

## 6. Ownership of files (to avoid edit collisions)

| Area | Owner | Files |
|---|---|---|
| compiler | CC | `cpp/**` (incl. tests, tools, Makefile, iOS cross build script) |
| schema, planner, emitter, FFI objects | R | `schema/*.schema` (except new present records → KP may add to rpc_protocol.schema), `rust/plj110nm-plan/**`, `rust/plj110nm-ffi/src/{lib.rs,device.rs,device/pipelines.rs,device/encode.rs,tests.rs}`, `objc/plj110nm.h`, `objc/plj110nm_record.h`, `tools/gen_schema.py`, `tools/check_ffi_header.py` |
| kernel + present | KP | `plj110/kernel/**`, `plj110/tools/tests/plj110_render_v2_host.cpp`, `rust/plj110nm-ffi/src/device/present.rs`, `objc/PLJ110NMV2Present.mm`, `schema/rpc_protocol.schema` |
| objc core | OE | `objc/PLJ110NMV2Encoders.mm`, `objc/PLJ110NMV2Pipelines.mm`, `objc/PLJ110NMV2Library.mm`, `objc/PLJ110NMV2Compiler.mm`, `objc/PLJ110NMV2States.mm` |
| objc extra + P6 | OX | `objc/PLJ110NMV2ArgumentEncoder.mm`, `objc/PLJ110NMV2FunctionTables.mm`, `objc/PLJ110NMV2ParallelDeferred.mm`, `tools/reconcile.py`, `docs/reconciliation/**`, `plj110/build/scripts/**`, `plj110/metal/README.md`, legacy retirement |
| shared | everyone, small anchored edits only, re-read before editing | `objc/PLJ110NMV2Internal.h` (each owner adds a section headed `/* ---- <owner>: ... ---- */`), `objc/PLJ110NativeMetalV2.mm` (only hook lines), `objc/plj110nm.h` additions by KP in a separate `Phase 5` section, `rust/plj110nm-ffi/src/lib.rs` exports by KP in a separate block |

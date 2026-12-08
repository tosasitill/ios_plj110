# NativeMetal V2 Phase 4–6 contract (frontend ⇄ Rust planner ⇄ compiler ⇄ kernel)

Status: binding for every Phase 4–6 workstream. Change it only together with every consumer.
Owners: schema/rust = **R** (Rust emitter), cpp = **CC** (compiler), objc core = **OE**
(encoders/pipelines/library), objc extra + P6 = **OX**, kernel + present = **KP**.

## 0. Name collisions

`cpp/include/x9nm_compiler.h` and `objc/x9nm.h` must be includable in one TU. The compiler header
uses the prefix **X9NMC_ / X9nmc** for every enum constant, macro and type that collides
(`X9NMC_OK`, `X9NMC_ABI_VERSION`, `X9NMC_ERR_*`, `X9nmcStatus` …). Owner: CC. Functions keep
the `x9nm_compile*`, `x9nm_cache_*`, `x9nm_compiler_*` names; the frontend calls them directly.
The Rust planner never links the compiler.

## 1. Recording model (zero per-draw FFI)

The encoders record into a frontend-owned arena with the header-only writer
**`objc/x9nm_record.h`** (owner R; plain C, inline functions, no Rust call):

```c
typedef struct X9nmRecorder { /* opaque-ish, fields public for inlining */
    X9nmCommand *cmds; uint32_t cmd_count, cmd_cap;
    uint8_t *payload; uint32_t payload_bytes, payload_cap;
    X9nmResourceToken *resources; uint32_t resource_count, resource_cap;   /* every resource the batch names */
    X9nmPhysRange *ranges; uint32_t range_count, range_cap;
    uint32_t pass_id; int32_t error;    /* sticky X9NM_ERR_NO_MEMORY / _INVALID_ARG */
} X9nmRecorder;
void x9nm_rec_init(X9nmRecorder *r);  void x9nm_rec_free(X9nmRecorder *r);  void x9nm_rec_reset(X9nmRecorder *r);
/* append one command; payload copied (8-byte aligned); returns pointer to the copied payload or NULL */
void *x9nm_rec_push(X9nmRecorder *r, uint16_t opcode, const void *payload, uint32_t bytes);
void *x9nm_rec_push_inline(X9nmRecorder *r, uint16_t opcode, const void *payload, uint32_t bytes, const void *tail, uint32_t tail_bytes);
void x9nm_rec_use(X9nmRecorder *r, X9nmResourceToken t);   /* dedup is the planner's job */
void x9nm_rec_range(X9nmRecorder *r, X9nmPhysRange pr);
```

At commit the frontend calls **one** FFI function:

```c
int32_t x9nm_batch_commit_recorded(const X9nmDevice *dev, uint32_t queue, const X9nmRecorder *rec,
                                   const X9nmFenceDependency *deps, uint32_t dep_count,
                                   uint32_t flags /* X9nmBatchFlags */, X9nmFenceToken *out_fence);
```

It serializes the recorder into the `command_batch` wire format (existing BatchBuilder / BatchView,
CRC, validation) and runs the same commit path as `x9nm_batch_commit` (events, residency, deferred
release, dirty ranges, quarantine). The existing per-call `x9nm_batch_*` functions stay for the
sync-only path and tests.

## 2. New opcodes and payloads (schema `command_batch`, owner R; C headers/Rust generated)

All payloads little-endian, natural alignment, sizes fixed by the schema. Handles are `u64`
returned by the object FFI (§3). Resources are named by `X9nmResourceToken` (id + generation).
`X9nmBindPayload.kind` and all enums below are schema enums.

| opcode (existing number kept) | payload |
|---|---|
| BEGIN_RENDER_PASS 1 | `X9nmRenderPassPayload` |
| END_RENDER_PASS 2 | none |
| BEGIN_COMPUTE_PASS 3 / END 4, BEGIN_BLIT_PASS 5 / END 6 | none |
| BIND_COMPUTE_PIPELINE 10, BIND_RENDER_PIPELINE 42 | `X9nmBindPipelinePayload { u64 pipeline; }` |
| DISPATCH 11 | `X9nmDispatchPayload { u32 groups[3]; u32 group_size[3]; u32 grid[3] /* threads, 0 = threadgroup dispatch */; u32 reserved; }` |
| DISPATCH_INDIRECT 12 | `X9nmDispatchIndirectPayload { X9nmResourceToken buffer; u64 offset; u32 group_size[3]; u32 reserved; }` |
| BLIT_FILL_BUFFER 20, BLIT_COPY_BUFFER 21 | existing |
| BLIT_COPY_BUFFER_TO_TEXTURE 22 / TEXTURE_TO_BUFFER 23 | `X9nmCopyBufferTexturePayload { X9nmResourceToken buffer; u64 buffer_offset; u64 bytes_per_row; u64 bytes_per_image; u64 texture /*view handle*/; u32 level, slice; u32 origin[3]; u32 size[3]; u32 options; u32 reserved; }` |
| BLIT_COPY_TEXTURE 24 | `X9nmCopyTexturePayload { u64 src, dst /*view handles*/; u32 src_level, src_slice, dst_level, dst_slice; u32 src_origin[3], dst_origin[3], size[3]; u32 slice_count, level_count; u32 reserved; }` |
| BLIT_GENERATE_MIPMAPS 26 | `X9nmMipmapPayload { u64 texture; }` |
| BARRIER 30 … USE_RESOURCE 34 | existing |
| DRAW 40 | `X9nmDrawPayload { u32 primitive /*MTLPrimitiveType*/; u32 vertex_start, vertex_count, instance_count, base_instance; u32 reserved; }` |
| DRAW_INDEXED 41 | `X9nmDrawIndexedPayload { u32 primitive, index_type /*MTLIndexType: 0 u16, 1 u32*/; X9nmResourceToken index_buffer; u64 index_offset; u32 index_count, instance_count; i32 base_vertex; u32 base_instance; }` |
| DRAW_INDIRECT 52 | `X9nmDrawIndirectPayload { u32 primitive, reserved; X9nmResourceToken indirect; u64 indirect_offset; }` |
| DRAW_INDEXED_INDIRECT 53 | `X9nmDrawIndexedIndirectPayload { u32 primitive, index_type; X9nmResourceToken index_buffer; u64 index_offset; X9nmResourceToken indirect; u64 indirect_offset; }` |
| SET_VIEWPORT_SCISSOR 43 | `X9nmViewportScissorPayload { f32 viewport[6] /*x,y,w,h,znear,zfar*/; u32 scissor[4] /*x,y,w,h*/; u32 flags /*1 viewport valid, 2 scissor valid*/; u32 reserved; }` |
| SET_VERTEX_BUFFERS 44 | not used (vertex buffers are `SET_BINDINGS` on the vertex stage) |
| SET_DEPTH_STENCIL_STATE 45 | `X9nmDepthStencilPayload { u64 state; u32 front_ref, back_ref; }` |
| SET_BLEND_COLOR 46 | `X9nmBlendColorPayload { f32 rgba[4]; }` |
| SET_BINDINGS 47 | `X9nmBindPayload` (+ inline tail for BYTES) |
| SET_RASTER 48 (new) | `X9nmRasterPayload { u32 cull_mode, front_winding, fill_mode, depth_clip_mode; }` (Metal enums) |
| SET_DEPTH_BIAS 54 | `X9nmDepthBiasPayload { f32 bias, slope, clamp; u32 reserved; }` |
| SET_VISIBILITY_RESULT 55 | `X9nmVisibilityPayload { u32 mode /*MTLVisibilityResultMode*/; u32 reserved; u64 offset; }` |
| PRESENT_DRAWABLE 60 | `X9nmPresentPayload` (§5) |
| SET_THREADGROUP_MEMORY 49 (new) | `X9nmThreadgroupMemoryPayload { u32 index, bytes; }` |
| SET_STAGE_IN_REGION 50 (new, reserved) | refused (no tessellation) |

```text
X9nmBindPayload { u32 stage /*X9nmStageMask bit: 1 vertex, 2 fragment, 4 compute (render "object/mesh" refused)*/;
                  u32 kind  /*X9nmBindKind: 1 BUFFER, 2 BYTES, 3 TEXTURE, 4 SAMPLER, 5 BUFFER_OFFSET (offset only)*/;
                  u32 index /*Metal slot*/; u32 tail_bytes /*BYTES: data follows the payload*/;
                  X9nmResourceToken resource /*BUFFER*/; u64 handle /*TEXTURE view / SAMPLER handle*/;
                  u64 offset; u64 length /*buffer length visible to the shader (bounds / FAU 256+4b)*/;
                  f32 lod_min, lod_max /*setSamplerState:lodMinClamp:lodMaxClamp:, NaN = from state*/; }

X9nmRenderPassPayload {
    u32 width, height, layers /*renderTargetArrayLength, 0→1*/, sample_count;
    X9nmAttachment color[8]; X9nmAttachment depth; X9nmAttachment stencil;
    X9nmResourceToken visibility_buffer; u32 color_count; u32 flags /*1 = default raster size from attachments*/;
    u32 tile_width, tile_height /*0 = driver*/; u32 reserved[2]; }
X9nmAttachment { u64 view /*0 = none*/; u64 resolve_view; u32 level, slice, depth_plane, resolve_level, resolve_slice, resolve_depth_plane;
                 u32 load_action /*MTLLoadAction*/, store_action /*MTLStoreAction*/;
                 f64 clear[4] /*color rgba; depth = clear[0]; stencil = (u32)clear[0]*/; }
```

Encoder state not covered by an opcode (e.g. `setTriangleFillMode:`, `setFrontFacingWinding:`)
folds into `SET_RASTER`; per-encoder memory barriers use `BARRIER`; `useResource(s)` / `useHeap(s)`
use `USE_RESOURCE`. Anything the emitter cannot lower refuses the **whole batch**
(`X9NM_ERR_UNSUPPORTED`) and is counted; never dropped.

## 3. Object FFI (owner R; declared in `objc/x9nm.h` Phase 4 section)

```c
typedef struct X9nmShaderInfo {           /* filled by the frontend from X9nmReflection (compiler) */
    uint32_t stage;                       /* 0 vertex, 1 fragment, 2 compute (compiler X9nmStage) */
    uint32_t flags;                       /* compiler X9NM_REFL_* bits, unchanged */
    uint32_t work_reg_count, tls_size, wls_size;
    uint32_t local_size[3];
    uint64_t preload;
    uint32_t secondary_offset, secondary_work_reg_count; uint64_t secondary_preload;
    uint32_t no_psiz_offset, varying_generic_size;
    uint32_t fau_words, buffer_addr_mask, buffer_len_mask, fau_const_offset, fau_const_count;
    uint32_t texture_table, sampler_table, texture_count, sampler_count;
    uint32_t fb_fetch_mask, vertex_buffers_used;
    uint32_t sysval_count, varying_count;
    X9nmShaderSysval sysvals[16];          /* {id, fau_offset, size} copied from reflection */
    X9nmShaderVarying varyings[32];        /* {slot, metal_location, format, section, offset, ncomps, interp} */
    X9nmShaderColor color[8];              /* {written, alu_type, ncomps, format} */
    const uint32_t *fau_consts;            /* fau_const_count words, copied by Rust */
} X9nmShaderInfo;

int32_t x9nm_shader_create(const X9nmDevice*, const uint8_t *binary, uint64_t size, const X9nmShaderInfo*, uint64_t *out);
void    x9nm_shader_destroy(const X9nmDevice*, uint64_t shader);   /* deferred until no commit uses it */

typedef struct X9nmBlendTarget { uint32_t pixel_format, write_mask, blend_enabled;
    uint32_t rgb_op, alpha_op, src_rgb, dst_rgb, src_alpha, dst_alpha; } X9nmBlendTarget;  /* Metal enums */
typedef struct X9nmRenderPipelineDesc {
    uint64_t vertex_shader, fragment_shader;  /* fragment 0 = no fragment stage (depth-only / rasterization disabled) */
    X9nmBlendTarget color[8]; uint32_t color_count;
    uint32_t depth_format, stencil_format, sample_count;
    uint32_t alpha_to_coverage, alpha_to_one, rasterization_enabled, topology_class;
    uint32_t reserved[4];
} X9nmRenderPipelineDesc;
int32_t x9nm_render_pipeline_create(const X9nmDevice*, const X9nmRenderPipelineDesc*, uint64_t *out);
typedef struct X9nmComputePipelineDesc { uint64_t shader; uint32_t max_threads_per_group; uint32_t reserved[3]; } X9nmComputePipelineDesc;
int32_t x9nm_compute_pipeline_create(const X9nmDevice*, const X9nmComputePipelineDesc*, uint64_t *out);
void    x9nm_pipeline_destroy(const X9nmDevice*, uint64_t pipeline);

typedef struct X9nmSamplerDesc { uint32_t min_filter, mag_filter, mip_filter, s, t, r;
    uint32_t border_color, compare, max_anisotropy, normalized, lod_average, support_argument_buffers;
    float lod_min, lod_max; } X9nmSamplerDesc;  /* Metal enums */
/* descriptor_out: the packed 32-byte Mali v14 SAMPLER descriptor (argument buffers, gpuResourceID) */
int32_t x9nm_sampler_create(const X9nmDevice*, const X9nmSamplerDesc*, uint64_t *out, uint8_t descriptor_out[32]);
void    x9nm_sampler_destroy(const X9nmDevice*, uint64_t sampler);

typedef struct X9nmStencilDesc { uint32_t compare, fail, depth_fail, pass, read_mask, write_mask; } X9nmStencilDesc;
typedef struct X9nmDepthStencilDesc { uint32_t depth_compare, depth_write, stencil_enabled, reserved;
    X9nmStencilDesc front, back; } X9nmDepthStencilDesc;
int32_t x9nm_depth_stencil_create(const X9nmDevice*, const X9nmDepthStencilDesc*, uint64_t *out);
void    x9nm_depth_stencil_destroy(const X9nmDevice*, uint64_t state);

typedef struct X9nmTextureViewDesc {
    uint64_t resource;          /* texture resource id (x9nm_buffer_create / heap_alloc / iosurface plane root) */
    uint64_t byte_offset;       /* into the resource (IOSurface plane, buffer-backed texture) */
    X9nmTextureDesc texture;    /* geometry of the underlying texture (Phase 2 struct) */
    uint32_t pixel_format, texture_type /*MTLTextureType*/;
    uint32_t base_level, level_count, base_layer, layer_count;
    uint8_t  swizzle[4];        /* MTLTextureSwizzle */
    uint32_t usage;             /* MTLTextureUsage */
} X9nmTextureViewDesc;
/* descriptor_out: packed 32-byte Mali v14 TEXTURE descriptor (argument buffers, gpuResourceID). */
int32_t x9nm_texture_view_create(const X9nmDevice*, const X9nmTextureViewDesc*, uint64_t *out, uint8_t descriptor_out[32]);
void    x9nm_texture_view_destroy(const X9nmDevice*, uint64_t view);

/* Mali descriptor heap (Tier-2 bindless, gpuResourceID): a device-global GPU table of TEXTURE and
 * SAMPLER descriptors. Index = low 32 bits of MTLResourceID. */
int32_t x9nm_descriptor_heap_info(const X9nmDevice*, uint64_t out[4]); /* {texture_table_va, sampler_table_va, texture_cap, sampler_cap} */
int32_t x9nm_texture_view_resource_id(const X9nmDevice*, uint64_t view, uint64_t *out_id);
int32_t x9nm_sampler_resource_id(const X9nmDevice*, uint64_t sampler, uint64_t *out_id);
```

## 4. Meta shaders (blit / fill / copy / mipmap) — owner CC builds, R consumes

The planner lowers blits with compute shaders built from NIR (no AIR) by the compiler library:

```c
/* compiler side (cpp/include/x9nm_compiler.h) */
typedef enum X9nmcMetaKind { X9NMC_META_FILL_BUFFER = 1, X9NMC_META_COPY_BUFFER = 2,
    X9NMC_META_COPY_BUFFER_TO_IMAGE = 3, X9NMC_META_COPY_IMAGE_TO_BUFFER = 4, X9NMC_META_COPY_IMAGE = 5,
    X9NMC_META_DOWNSAMPLE_IMAGE = 6 /* mip level n-1 -> n, linear filter, 2x2 box for integer formats */ } X9nmcMetaKind;
typedef struct X9nmcMetaKey { uint32_t kind, pixel_format /*MTLPixelFormat or 0*/, dim /*1,2,3, 4 = 2D array*/, flags; } X9nmcMetaKey;
X9nmcStatus x9nm_compile_meta(X9nmCompiler *c, const X9nmcMetaKey *key, X9nmCompileResult *result);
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
  PRELOAD_ZS (8): depth output <- TEXTURE 0 (flag bit 0 = X9NMC_META_FLAG_PRELOAD_DEPTH) and stencil output <- TEXTURE 1
  (flag bit 1 = X9NMC_META_FLAG_PRELOAD_STENCIL); `pixel_format` is 0. The render path consumes them through
  PRELOAD_COLOR_MRT (9, ABI 2 only): `x9nm_compile_meta_mrt` with `X9nmcMetaKeyMrt { kind; loaded_mask; pixel_format[8]; flags }`.
  Output i is written for each set bit i of `loaded_mask` (1..255, flags 0); the loaded outputs in ascending order read
  TEXTURE 0, 1, ... by texel fetch at frag_coord.xy, alu type per format. Outputs not loaded have pixel_format 0 and are not
  written. Kind 9 is refused by `x9nm_compile_meta` (INVALID_ARGUMENT); the planner uses `Resolver::preload_color_mrt`, and the
  device calls `X9nmMetaOps.build_preload_mrt`. Kind 7 stays the single-output shader used when only colour 0 loads.
  `Resolver::preload_shader` (planner) and `X9NM_META_KIND_PRELOAD_*` (objc/x9nm.h).
- grid = ceil(size / workgroup); shaders bound-check.

The Rust device gets binaries through a provider the frontend installs once:

```c
typedef struct X9nmMetaBlob { const uint8_t *binary; uint64_t size; X9nmShaderInfo info; } X9nmMetaBlob;
typedef struct X9nmMetaKeyMrt { uint32_t kind; uint32_t loaded_mask; uint32_t pixel_format[8]; uint32_t flags; } X9nmMetaKeyMrt;
typedef struct X9nmMetaOps { uint32_t abi; uint32_t reserved; /* abi == 2 */ void *ctx;
    int32_t (*build)(void *ctx, uint32_t kind, uint32_t pixel_format, uint32_t dim, uint32_t flags, X9nmMetaBlob *out);
    void (*release)(void *ctx, X9nmMetaBlob *blob);
    int32_t (*build_preload_mrt)(void *ctx, const X9nmMetaKeyMrt *key, X9nmMetaBlob *out); /* kind 9; NULL = refused */
    int32_t (*build_blend)(void *ctx, const X9nmMetaKeyBlend *key, X9nmMetaBlob *out); /* ABI 3: blend shader; NULL = refused */ } X9nmMetaOps;
int32_t x9nm_device_set_meta_ops(const X9nmDevice*, const X9nmMetaOps*);
```
Rust caches the resulting shader handles per key. Host tests use a mock provider.

## 5. Present (owner KP; Rust part in `rust/x9nm-ffi/src/device/present.rs`)

- Kernel op **ALLOC_SCANOUT** (v2, number from rpc_protocol) allocates or registers a linear BGRA8
  scan-out buffer the display backend accepts; QUERY_CAPS2 `afbc_scanout` stays 0 until hardware proves it.
- `X9nmPresentPayload { u64 scanout /*x9nm scanout handle*/; X9nmResourceToken source; u64 source_view;
   u64 present_id; u64 target_time_ns /*0 = asap*/; u64 min_duration_ns; u32 flags; u32 reserved; }`.
- Planner: a linear BGRA8 source of the scan-out size is presented in place (zero copy); anything
  else gets a resolve/copy pass to a linear target first (meta COPY_IMAGE), counted.
- Display fence published after the final submission is queued (not after GPU completion); flip
  happens in the kernel once the submission fence signals; a failed or uncertain submission never
  flips (frame dropped and counted).
- Frame timeline fence: completion value = GPU timestamp of the frame's final submission.
- `x9nm_present_stats` exposes zero-copy / copied / dropped counters. Boot token `x9_present_cpu_copy=1`
  keeps the CPU-copy fallback path.

## 6. Ownership of files (to avoid edit collisions)

| Area | Owner | Files |
|---|---|---|
| compiler | CC | `cpp/**` (incl. tests, tools, Makefile, iOS cross build script) |
| schema, planner, emitter, FFI objects | R | `schema/*.schema` (except new present records → KP may add to rpc_protocol.schema), `rust/x9nm-plan/**`, `rust/x9nm-ffi/src/{lib.rs,device.rs,device/pipelines.rs,device/encode.rs,tests.rs}`, `objc/x9nm.h`, `objc/x9nm_record.h`, `tools/gen_schema.py`, `tools/check_ffi_header.py` |
| kernel + present | KP | `x9/kernel/**`, `x9/tools/tests/x9_render_v2_host.cpp`, `rust/x9nm-ffi/src/device/present.rs`, `objc/X9NMV2Present.mm`, `schema/rpc_protocol.schema` |
| objc core | OE | `objc/X9NMV2Encoders.mm`, `objc/X9NMV2Pipelines.mm`, `objc/X9NMV2Library.mm`, `objc/X9NMV2Compiler.mm`, `objc/X9NMV2States.mm` |
| objc extra + P6 | OX | `objc/X9NMV2ArgumentEncoder.mm`, `objc/X9NMV2FunctionTables.mm`, `objc/X9NMV2ParallelDeferred.mm`, `tools/reconcile.py`, `docs/reconciliation/**`, `x9/build/scripts/**`, `x9/metal/README.md`, legacy retirement |
| shared | everyone, small anchored edits only, re-read before editing | `objc/X9NMV2Internal.h` (each owner adds a section headed `/* ---- <owner>: ... ---- */`), `objc/X9NativeMetalV2.mm` (only hook lines), `objc/x9nm.h` additions by KP in a separate `Phase 5` section, `rust/x9nm-ffi/src/lib.rs` exports by KP in a separate block |

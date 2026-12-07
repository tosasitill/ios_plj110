# NativeMetal V2 emitter (compute and blit)

The planner (`rust/x9nm-plan`) lowers a recorded batch into one Mali v14 CSF stream. Render passes and
draws are still refused for the whole batch. Sync-only batches (barriers, ranges, events) take the
Phase 1 path and produce the same stream as before.

## What is lowered

| Command | Lowering |
| --- | --- |
| SET_BINDINGS (compute) | SRT of RESOURCE descriptors, FAU words (buffer address, length, sysvals, meta parameters) |
| SET_THREADGROUP_MEMORY | WLS size in the shader's LOCAL_STORAGE descriptor |
| BIND_COMPUTE_PIPELINE | SPD (shader program address with the register allocation) and per-shader FAU constants |
| DISPATCH | register program of `cmd_dispatch_shader`, RUN_COMPUTE over the task axis |
| DISPATCH_INDIRECT | LOAD_MULTIPLE of the group counts from the buffer, optional mirror store, RUN_COMPUTE on X |
| FILL / COPY_BUFFER / BUFFER<->TEXTURE / COPY_TEXTURE / GENERATE_MIPMAPS | meta-shader dispatch (provider blob, contract section 4) |
| barriers, pass boundaries | CSF waits on scoreboards, FLUSH_CACHE2 |

Each dispatch ends with a wait on its iterator scoreboard (`SB_ITER0`), so dispatches are serialized.

## PanVK mirrors

| NV function | PanVK source |
| --- | --- |
| `dispatch::program` | `cmd_dispatch_shader` (panvk_cmd_buffer / cmd_dispatch.c) |
| `task_axis_and_increment` | `calculate_task_axis_and_increment` |
| `workgroups_per_task` | `pan_calc_workgroups_per_task` |
| `wls_instances`, `total_wls_bytes` | `pan_calc_wls_instances`, `pan_calc_total_wls_size` |
| `stack_shift`, `wls_adjust` | `pan_get_stack_shift`, the WLS size rounding |
| `max_thread_count` | `pan_compute_max_thread_count` (lib/pan_props.c) |
| `pack_local_storage` | `pan_emit_tls` (packed TLS, base pointer = address >> 8) |
| SPD value | `pan_shader_get_spd_addr` (address | register allocation, v14 compute) |

Packing uses the generated `mali_v14.rs` packers only; no field offsets are written by hand.

## Unverified on hardware

- `ComputeProps` is a guess (2048 threads, 4 tasks, 1024 per workgroup, 65536 registers, core count from the
  shader-present mask). `ComputeProps::unverified` marks it. Task axis and WLS instance counts depend on it.
- TLS and WLS sizing: the rounding and instance arithmetic are mirrored from PanVK but not measured on X9.
- RESOURCE table alignment: the table is assumed to need only 1-byte alignment in the upload window.
- Dynamic threadgroup memory layout: the offset of each threadgroup-memory binding is not checked against
  a shader that reads it.
- Serialization: the per-dispatch wait is conservative; no overlap between dispatches is attempted.
- Image write entry: `META_WRITE_ENTRY = 1` is hard-coded because `X9nmShaderInfo` does not report it yet.
- Grid-size sysval: the compiler enum does not expose it, so indirect dispatch relies on the group counts
  loaded into the job size registers instead.

## Refused (Unsupported, the whole batch)

- Draws and render-state opcodes (only BEGIN_RENDER_PASS .. END_RENDER_PASS without draws is lowered).
- Render passes with a LOAD (preserve) action: no preload meta kind exists in contract section 4.
- Render passes with sample_count > 1, StoreAndMultisampleResolve, or MultisampleResolve with a resolve view
  (single-sample MultisampleResolve is an identity write-back).
- Render pass depth formats other than Depth32Float, Depth16Unorm, Stencil8; Depth32Float_Stencil8 (split plane
  not lowered); stencil-only attachments; explicit tile sizes; layered passes (layers > 1).
- A render pass together with compute or blit work in one batch (cross-subqueue order is not lowered).
- Multi-slice and array mipmap generation.
- LOD overrides in texture copies.
- Multi-level COPY_TEXTURE (one level per command).

## Resource limits

- Upload window: 4 MiB GPU-read ring, 1 MiB reservable per batch. A batch whose image plus stream exceed the
  window is refused with ERR_NO_MEMORY; a full window waits for the oldest submission first.
- Scratch pool (TLS/WLS): 8 MiB GPU read/write, 4 KiB granules. Blocks return when the batch completes.
- Ranges: at most 4096 per submit after merging per buffer object and cache operation; more is refused with ERR_NO_MEMORY.
- Stream larger than one 1 KiB CS ring slot: written to the batch's upload window instead.

## Lifetimes

- Buffers and textures named by a batch are marked with the batch's sequence number (`mark_used`); released
  resources are reclaimed only after every batch that named them completes.
- A held batch (waiting on an event) owns its upload chunk under a placeholder id; it is rebound to the
  submission id on submit, released on discard, and quarantined if the kernel submit fails.

## Render passes without draws

- BEGIN_RENDER_PASS .. END_RENDER_PASS lowers to one fragment job (RUN_FRAGMENT2) on its own stream, written
  to the batch's upload window and submitted as the second stream on SUBQUEUE_FRAGMENT. The main stream stays
  on SUBQUEUE_COMPUTE (a NOP when empty).
- Lowered: clear and store per attachment (BGRA8, RGBA8, R8, RGBA32Float, Depth32Float, Depth16Unorm, Stencil8),
  one layer, tiled or linear attachment planes. Clear colours are packed per format by `render::clear_words`.
- Tiler pointer is 0 (no draws, no tiler heap use). The framebuffer descriptor is layer state, then ZS CRC
  extension when depth or stencil is present, then one render-target slot per colour attachment.
- Discarded attachments (DONT_CARE load and DISCARD store) use the null render-target form.
- Visibility buffer is accepted only when the pass has no draws (it is then not referenced).
- Planner entry points: `render::select_tile`, `render::encode_pass`, `render::emit_fragment`.

### Unverified on hardware

- `TileBudget::UNVERIFIED` (RT 8 KiB, Z 4 KiB per SA) is not measured; tile size selection depends on it.
- SAMPLE_POSITION_ARRAY_POINTER is 0; no FINISH_FRAGMENT is emitted.
- Clean-tile flags mirror pan_get_clean_tile_info without pan_force_clean_write_on; pre-frame shader mode NEVER.

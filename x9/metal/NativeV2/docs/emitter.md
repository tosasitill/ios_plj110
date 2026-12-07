# NativeMetal V2 emitter (compute and blit)

The planner (`rust/x9nm-plan`) lowers a recorded batch into Mali v14 CSF streams. Render passes with draws
are lowered (vertex/tiler stream plus fragment stream, see "Render passes and draws"); indirect draws and
batches that mix render work with compute or blit work are refused for the whole batch. Sync-only batches
(barriers, ranges, events) take the Phase 1 path and produce the same stream as before.

## What is lowered

| Command | Lowering |
| --- | --- |
| SET_BINDINGS (compute) | SRT of RESOURCE descriptors, FAU words (buffer address, length, sysvals, meta parameters) |
| SET_THREADGROUP_MEMORY | WLS size in the shader's LOCAL_STORAGE descriptor |
| BIND_COMPUTE_PIPELINE | SPD (shader program address with the register allocation) and per-shader FAU constants |
| DISPATCH | register program of `cmd_dispatch_shader`, RUN_COMPUTE over the task axis |
| DISPATCH_INDIRECT | LOAD_MULTIPLE of the group counts from the buffer, optional mirror store, RUN_COMPUTE on X |
| FILL / COPY_BUFFER / BUFFER<->TEXTURE / COPY_TEXTURE / GENERATE_MIPMAPS | meta-shader dispatch (provider blob, contract section 4) |
| BIND_RENDER_PIPELINE | vertex and fragment SHADER_PROGRAM addresses, FAU and SRT of both stages (via `render_pipeline` in the resolver) |
| SET_BINDINGS (VERTEX, FRAGMENT) | per-stage buffer, texture and sampler slots; FAU 8*b (address) and 256+4*b (length) |
| SET_VIEWPORT_SCISSOR, SET_RASTER, SET_DEPTH_STENCIL_STATE, SET_BLEND_COLOR, SET_DEPTH_BIAS | IDVS viewport and scissor registers, DCD flags, ZSD descriptor with refs and bias, blend constant in the BLEND words |
| SET_VISIBILITY_RESULT | counting mode only: OQ register points into the pass's visibility buffer |
| DRAW, DRAW_INDEXED | one RUN_IDVS2 per call on the vertex/tiler stream (index buffer and offset in the IDVS index registers) |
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

- DRAW_INDIRECT and DRAW_INDEXED_INDIRECT: the base-instance patch needs a conditional branch the stream
  builder does not emit (PanVK launch_indirect_draw).
- Direct and indexed draws with a non-zero base instance (PanVK keeps instance IDs zero-based).
- Vertex shaders with a secondary IDVS section (varying program): the varying program is not lowered yet.
  This refuses most real vertex shaders, so it is the main gap of the draw path.
- Render-stage system values (vertex_id, instance_id, ...), render-stage TLS and WLS.
- Depth-only pipelines (no fragment stage), rasterization-disabled draws, multisampled draws (sample_count > 1),
  line primitives and non-uniform blend constants (they need a blend shader).
- Boolean occlusion (SET_VISIBILITY_RESULT mode boolean) and counting results without a visibility buffer.
- Explicit render pass tile sizes.
- Pipeline colour formats that differ from the pass attachments.
- Render passes with a LOAD (preserve) action: no preload meta kind exists in contract section 4.
- Render passes with sample_count > 1, StoreAndMultisampleResolve, or MultisampleResolve with a resolve view
  (single-sample MultisampleResolve is an identity write-back).
- Render pass depth formats other than Depth32Float, Depth16Unorm, Stencil8; Depth32Float_Stencil8 (split plane
  not lowered); stencil-only attachments; explicit tile sizes; layered passes (layers > 1).
- A render pass or draw together with compute or blit work in one batch (the streams run on concurrent
  subqueues and their order is not lowered).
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

## Render passes and draws

- BEGIN_RENDER_PASS .. END_RENDER_PASS lowers to one fragment job (RUN_FRAGMENT2) on its own stream, written
  to the batch's upload window and submitted as the second stream on SUBQUEUE_FRAGMENT. The main stream stays
  on SUBQUEUE_COMPUTE (a NOP when empty).
- Lowered: clear and store per attachment (BGRA8, RGBA8, R8, RGBA32Float, Depth32Float, Depth16Unorm, Stencil8),
  one layer, tiled or linear attachment planes. Clear colours are packed per format by `render::clear_words`.
- Streams: the vertex/tiler stream (SUBQUEUE_VERTEX_TILER) is the batch's main stream when it has draws; it
  starts at the first draw of the batch. Each draw pass gets its own tiler heap and TILER_CONTEXT (scratch pool,
  1 MiB heap chunk and 512 KiB geometry area per pass, freed when the batch completes).
- Per pass: the vertex/tiler stream waits until every earlier pass's fragment job finished (fragment-done counter),
  runs its RUN_IDVS2 draws, then FINISH_TILING and adds 1 to the tiler-done counter. The fragment stream waits for
  the pass's tiler-done value, runs RUN_FRAGMENT2 with TILER_DESCRIPTOR_POINTER set to the pass's TILER_CONTEXT,
  then adds 1 to the fragment-done counter. Both counters live at the start of the upload window (+0 and +8),
  which is now GPU-writable as well as GPU-read.
- Passes without draws keep the old behaviour: fragment job only, tiler pointer 0, no counters.
- Draw state follows PanVK v14 (panvk_vX_cmd_draw.c): IDVS viewport/scissor (inclusive maxima), DCD flags
  (FORCE_LATE pixel kill, cull only for polygons, no shader depth/stencil reads when not needed), primitive flags
  per topology and index type, blend descriptors from the pipeline's blend state with the constant placed in the
  probed bits, depth/stencil descriptor with refs masked to 8 bits and bias when non-zero.
- The framebuffer descriptor is layer state, then ZS CRC extension when depth or stencil is present, then one
  render-target slot per colour attachment. Discarded attachments (DONT_CARE load and DISCARD store) use the
  null render-target form.
- Planner entry points: `render::select_tile`, `render::encode_pass`, `render::emit_fragment`, and in
  `emit_draw.rs`: `emit_idvs`, `viewport_regs`, `dcd_flags`, `primitive_flags`, `tiler_context`,
  `tiler_heap`, `depth_stencil_with`.

### Unverified on hardware

- `TileBudget::UNVERIFIED` (RT 8 KiB, Z 4 KiB per SA) is not measured; tile size selection depends on it.
- SAMPLE_POSITION_ARRAY_POINTER is 0; no FINISH_FRAGMENT is emitted.
- Clean-tile flags mirror pan_get_clean_tile_info without pan_force_clean_write_on; pre-frame shader mode NEVER.
- Draw path (all of it is unverified on hardware): tiler hierarchy mask 0, layer count 1, polygon list 0; heap
  and geometry sizes (1 MiB chunk, 512 KiB geometry) and the TILER_HEAP bottom and top words; FORCE_LATE pixel
  kill; sample mask 0xffff; provoking vertex false; blend constant packing for formats other than RGBA8.
- Counter protocol: the tiler-done and fragment-done counters rely on SYNC_ADD64 and SYNC_WAIT64 with the
  GREATER condition in both streams; the host mock does not execute these.

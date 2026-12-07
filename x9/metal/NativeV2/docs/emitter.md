# NativeMetal V2 emitter (compute and blit)

The planner (`rust/x9nm-plan`) lowers a recorded batch into Mali v14 CSF streams. Render passes (with or without
draws), direct and indirect draws, and batches that mix render passes with compute or blit work are lowered (see
"Render passes and draws" and "Mixed batches"). Sync-only batches (barriers, ranges, events) take the Phase 1 path
and produce the same stream as before.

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
| DRAW, DRAW_INDEXED | one RUN_IDVS2 per call on the vertex/tiler stream (index buffer and offset in the IDVS index registers); base instance and first/base vertex reach the vertex shader through its draw sysvals |
| DRAW_INDIRECT, DRAW_INDEXED_INDIRECT | one RUN_IDVS2 whose count, offset and base registers load from the argument buffer (LOAD_MULTIPLE into SR33..37); the sysvals the shader reads are stored from those registers (STORE_MULTIPLE into its FAU block) |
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
| LOAD preload DRAWs, frame shader modes | `cmd_get_frame_shaders`, `cmd_preload_color_attachments`, `cmd_preload_zs_attachments`, `cmd_emit_dcd` (panvk_vX_cmd_frame_shaders.c); `pan_fix_frame_shader_mode` (pan_desc.h) |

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

- Fragment shaders that read varyings through attribute descriptors (LD_VAR, `X9NMC_REFL_USES_LD_VAR`): PanVK
  `fs_varying_attr_desc_count`. Shaders that use LD_VAR_BUF only are lowered.
- Render-stage system values other than the draw sysvals (first vertex, base vertex, base instance, is-indexed on the
  vertex stage): viewport scale/offset, per-stage data. Any sysval on the fragment stage.
- Render-stage TLS and WLS.
- Depth-only pipelines (no fragment stage), rasterization-disabled draws, multisampled draws (sample_count > 1),
  line primitives and non-uniform blend constants (they need a blend shader).
- Boolean occlusion (SET_VISIBILITY_RESULT mode boolean) and counting results without a visibility buffer.
- Explicit render pass tile sizes.
- Pipeline colour formats that differ from the pass attachments.
- LOAD (preserve) on colour attachment N > 0, or on more than one colour attachment: the colour preload shader writes output 0 only (see "LOAD (preserve) attachments").
- Render passes with sample_count > 1, StoreAndMultisampleResolve, or MultisampleResolve with a resolve view
  (single-sample MultisampleResolve is an identity write-back).
- Depth32Float_Stencil8 attachments (combined): the split into the zs and s planes needs the storage layout of the
  combined format, which the frontend does not describe (it passes the texture's own format for both slots). Separate
  planes (Depth32Float or Depth16Unorm with a Stencil8 view) are lowered, and so is a stencil-only pass.
- Render pass depth formats other than Depth32Float, Depth16Unorm, Stencil8; explicit tile sizes; layered passes
  (layers > 1).
- More than 256 render passes in one batch (`MAX_RENDER_PASSES`, Exhausted); the upload window bounds the rest.
- Multi-slice and array mipmap generation.
- LOD overrides in texture copies.
- Multi-level COPY_TEXTURE (one level per command).

## Resource limits

- Upload window: 4 MiB GPU-read ring, 1 MiB reservable per batch. A batch whose image plus stream exceed the
  window is refused with ERR_NO_MEMORY; a full window waits for the oldest submission first.
- Scratch pool (TLS/WLS, tiler heap): 8 MiB GPU read/write, 4 KiB granules. Blocks return when the batch completes.
  A batch's draw passes share one tiler heap and geometry area (1 MiB chunk and 512 KiB geometry, about 1.5 MiB), so
  the pool does not grow with the number of passes.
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
  one layer, tiled or linear attachment planes; stencil-only passes (the S target alone, PanVK s_format without z_format). Clear colours are packed per format by `render::clear_words`.
- Streams: the vertex/tiler stream (SUBQUEUE_VERTEX_TILER) is the batch's main stream when it has draws; it
  starts at the first draw of the batch. The draw passes share one tiler heap and geometry area (scratch pool) and
  each has its own TILER_CONTEXT and heap descriptor; the next pass's vertex/tiler work waits for the previous
  fragment job before it starts, so the memory is reused in order.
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
  `tiler_heap`, `depth_stencil_with`, `emit_indirect_args`.

## LOAD (preserve) attachments

- A render pass with a LOAD colour attachment 0 (written back) or a LOAD depth and/or stencil attachment (written back)
  runs the preload fragment shaders of contract section 4 (meta kinds 7 and 8) before its fragment job, as PanVK v14 does.
  A discarded attachment (DONT_CARE load or discard store) needs no preload.
- The frame shader DCD array holds three DRAW descriptors (128 bytes each): slot 0 the colour preload (`pre_frame_0`),
  slot 1 the depth/stencil preload (`pre_frame_1`, PREPASS_ALWAYS), slot 2 the post-frame slot (unused). The layer state
  holds the modes (Fragment Flags 0 at byte 16) and the array pointer (`dcd_pointer`, byte 32); the fragment job loads
  FRAME_SHADER_DCD_POINTER from the same value (PanVK panvk_cmd_buffer.h).
- Colour mode: ALWAYS in a pass without draws (no primitive covers the tiles, so every tile is preloaded); INTERSECT in
  a pass with draws (only the tiles the primitives cover, PanVK). `fix_frame_mode` turns INTERSECT into ALWAYS when the
  pass clears a written attachment (pan_fix_frame_shader_mode).
- Each preload DRAW reads the attachment's current contents: a TEXTURE descriptor of the attachment view (texel 0 of its
  level and slice) in the resource table of the preload shader (texture entry 0 colour, 0 depth and 1 stencil). The
  colour DRAW has one blend descriptor with every channel written; the depth/stencil DRAW writes depth from the shader
  (`depth_source` SHADER) and stencil from the shader, with ALWAYS compares.
- Depth and stencil views are sampled as TEXTURE descriptors with the format table's hardware formats
  (`desc::texture_zs_sampled`); this path is unverified on X9. Other depth/stencil texture views stay refused.
- Refused: LOAD on colour attachment N > 0 or on more than one colour attachment (one shader writes output 0).
- Unverified on hardware: the sampled depth/stencil hardware formats, the INTERSECT coverage of draw passes, and the
  depth preload mode (PREPASS_ALWAYS, as PanVK uses on v13 and later).
- Planner entry points: `render::preload_needs`, `render::encode_pass_with`, `render::preload_draw`, and in
  `emit.rs`: `Lower::preload_frames`, `Lower::preload_tables`.

## Vertex shaders with varyings

- A vertex shader with a secondary IDVS section (`X9NMC_REFL_IDVS_SECONDARY`) is lowered like PanVK v14 does: the draw's
  PRIMITIVE_FLAGS carry `secondary_shader` (when the pass has a fragment shader), VARY_SIZE is the generic varying size
  of the shader, and RUN_IDVS2 (MALLOC) lets the hardware allocate the varying buffer from the tiler heap per pass.
- The planner still builds a Varying SHADER_PROGRAM at `secondary_offset` (`ProgramRole::Varying`), but the emitter never
  binds it: PanVK v14 (`PAN_ARCH >= 12`, panvk_vX_shader.c) creates no `spds.var`, and the v14 IDVS register file
  (`idvs_sr`) has no VERTEX_VARY_SPD. The position program is the only SPD of a draw.
- Fragment shaders that read varyings through LD_VAR_BUF are lowered (the hardware varying buffer, no descriptors).
  Shaders that need attribute descriptors (`X9NMC_REFL_USES_LD_VAR`) are refused.

## Draw sysvals and indirect draws

- The vertex stage reads the compiler's draw sysvals from its FAU block: FIRST_VERTEX (3), BASE_VERTEX (4),
  BASE_INSTANCE (5), IS_INDEXED_DRAW (6, 0 or ~0), the ids of `nm_mali_sysval`. Direct and indexed draws write them
  at record time (`DrawVals`).
- Indirect draws (PanVK launch_indirect_draw): LOAD_MULTIPLE of SR33..37 from the argument buffer (mask 0b11011 for
  DrawPrimitivesIndirectArguments, 0b11111 for DrawIndexedPrimitivesIndirectArguments), then the sysvals the shader
  reads are stored from VERTEX_OFFSET / INSTANCE_OFFSET into the vertex FAU block (STORE_MULTIPLE, LS wait), and
  INSTANCE_OFFSET returns to zero (instance IDs stay zero-based). The index buffer address folds in the payload's index
  offset; the argument's index start goes into INDEX_OFFSET.
- Only the argument buffer's bounds are checked on record. Index ranges of indirect draws are not checked on the GPU.
- No conditional branch is emitted: PanVK uses one only to patch per-instance vertex attribute descriptors
  (`attribs_changing_on_base_instance`), which this emitter does not create.

## Mixed batches (render passes with compute or blit work)

- Streams: the vertex/tiler stream is the main stream when the batch has draws (else the compute stream is), the
  fragment stream rides second, and the compute stream of a batch with draws rides third (`Emitted.compute`,
  SUBQUEUE_COMPUTE). One submission carries up to three streams (the kernel's `max_streams` is 3).
- Counters at the start of the upload window (24 bytes, present when the batch has draws or mixes in compute):
  +0 tiler-done, +8 fragment-done, +16 compute-done.
- A compute segment before a render pass ends with a flush and SYNC_ADD64 on +16 (`signal_compute`). The pass's
  vertex/tiler stream (at its first draw) and its fragment stream wait for +16 >= the number of segments before the
  pass, then invalidate their caches.
- Compute after a render pass waits for +8 >= the number of passes so far, then invalidates (`compute_enter`).
  The fragment stream flushes before it signals fragment-done in mixed batches.
- Order: compute segment k waits for the fragment jobs before it; a fragment job waits for its tiler job; a tiler job
  waits for the earlier fragment jobs (heap reuse) and compute segments. The waits point backwards only, so the graph
  has no cycle.
- A batch may hold at most `MAX_RENDER_PASSES` (256) render passes.

## Measured or assumed (draws, sysvals, mixed batches)

- The counter waits of mixed batches, the varying section reached through the position program, and the draw sysval
  ids are mirrored from PanVK and the compiler headers, not executed on X9.
- Base instance reaches the shader only through the draw sysvals. A shader that reads per-instance attributes with
  base instance through descriptors would need the PanVK descriptor patch, which the emitter does not have.

### Unverified on hardware

- `TileBudget::UNVERIFIED` (RT 8 KiB, Z 4 KiB per SA) is not measured; tile size selection depends on it.
- SAMPLE_POSITION_ARRAY_POINTER is 0; no FINISH_FRAGMENT is emitted.
- Clean-tile flags mirror pan_get_clean_tile_info without pan_force_clean_write_on; pre-frame shader mode NEVER.
- Draw path (all of it is unverified on hardware): tiler hierarchy mask 0, layer count 1, polygon list 0; heap
  and geometry sizes (1 MiB chunk, 512 KiB geometry) and the TILER_HEAP bottom and top words; FORCE_LATE pixel
  kill; sample mask 0xffff; provoking vertex false; blend constant packing for formats other than RGBA8.
- Counter protocol: the tiler-done, fragment-done and compute-done counters rely on SYNC_ADD64 and SYNC_WAIT64 with
  the GREATER condition in every stream; the host mock does not execute these.

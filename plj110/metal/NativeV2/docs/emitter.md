# NativeMetal V2 emitter (compute and blit)

> 命名迁移（2026-12-19，B1）：本文已按 [NAMING.md](../../../../NAMING.md) 使用 PLJ110 目标命名；代码/目录迁移按 B2–B13 分批进行，迁移完成前树内路径与符号可能仍为旧名，以 NAMING.md §2 对照表反查。功能状态口径为 2026-12-18 r2156 三级分级（真机成立 / 落码未验 / 未通），改名不升级状态结论。

The planner (`rust/plj110nm-plan`) lowers a recorded batch into Mali v14 CSF streams. Render passes (with or without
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
| fragment varying attribute table (LD_VAR) | `emit_varying_descs` and `prepare_fs_driver_set` (csf/panvk_vX_cmd_draw.c), `emit_varying_attrs` (panvk_vX_shader.c, memory format and offsets) |
| LOAD preload DRAWs, frame shader modes | `cmd_get_frame_shaders`, `cmd_preload_color_attachments`, `cmd_preload_zs_attachments`, `cmd_emit_dcd` (panvk_vX_cmd_frame_shaders.c); `pan_fix_frame_shader_mode` (pan_desc.h) |

Packing uses the generated `mali_v14.rs` packers only; no field offsets are written by hand.

## Unverified on hardware

- The FFI passes the device's thread, task, workgroup, register and TLS limits to `ComputeProps::from_caps`.
  Missing fields in minimal host fixtures use `ComputeProps::unverified` defaults. Scheduling uses the number
  of active cores, but TLS and WLS span the highest core ID plus one. A nonempty 1–16 byte stack is packed
  with shift zero and still needs a TLS base. Host tests inspect emitted descriptors, not device execution.
- `ComputeProps::from_caps` uses the kernel capability registers with defaults for absent fields. The highest
  set bit of the shader-present mask supplies `CORE_MAX_ID` for vertex, fragment and frame shaders. For
  example, mask `0x3300ff` has 12 active cores and a highest ID of 21, so the TLS allocation spans 22 IDs.
- TLS and WLS sizing: the rounding and instance arithmetic are mirrored from PanVK but not measured on PLJ110.
- RESOURCE table alignment: the table is assumed to need only 1-byte alignment in the upload window.
- Dynamic threadgroup memory layout: the offset of each threadgroup-memory binding is not checked against
  a shader that reads it.
- Serialization: the per-dispatch wait is conservative; no overlap between dispatches is attempted.
- Image write entry: `META_WRITE_ENTRY = 1` is hard-coded because `PLJ110NmShaderInfo` does not report it yet.
- Grid-size sysval: the compiler enum does not expose it, so indirect dispatch relies on the group counts
  loaded into the job size registers instead.

## Refused (Unsupported, the whole batch)

- Vertex-only draw values in fragment shaders, render target conversion in vertex shaders and compute-only
  system values in either render stage.
- Render-stage WLS. Render TLS uses the shared descriptor described below.
- Depth-only pipelines (no fragment stage), rasterization-disabled draws,
  indirect draws with triangle fill mode Lines, culled draws with triangle fill mode Lines, and blend targets that need
  a blend shader (or take a non-uniform blend constant) while the fragment shader was not compiled with
  PLJ110NMC_FLAG_BLEND_DESCRIPTORS (see "Blend shaders" below). Line primitives and triangle fill mode Lines are lowered
  (see "Lines and triangle line fill").
- Boolean occlusion (SET_VISIBILITY_RESULT mode boolean) and counting results without a visibility buffer.
- Explicit render pass tile sizes.
- Pipeline colour formats that differ from the pass attachments.
- Sample counts above 4 (see "Multisampling"), LOAD of depth or stencil in a multisampled pass, StoreAndMultisampleResolve
  on colour attachment 1 or later or without a resolve view, depth/stencil MultisampleResolve, a resolve view on a
  single-sample pass, alpha-to-one in a multisampled draw, and a multisampled blend shader (refused by the FFI in `pipelines.rs`).
- Copies and blits of depth or stencil planes (combined or separate): `BLIT_COPY_TEXTURE` and the texture/buffer copies
  of a depth or stencil format are refused. The copy opcode has no aspect option (Metal `MTLBlitOption
  DepthFromDepthStencil/StencilFromDepthStencil`), and the meta copy shader writes destinations through storage images,
  which depth and stencil formats do not have (`bind` 0x05 in the format table). Depth/stencil reads go through the
  unverified sampled path (`texture_zs_sampled`), so they are not used for copies.
- Depth24Unorm_Stencil8 and X24_Stencil8: macOS-only formats in Metal, not offered on iOS (checked against Apple's
  feature tables from memory; no iOS SDK on this host). Refused as an attachment format.
- Render pass depth formats other than Depth32Float, Depth16Unorm, Depth32Float_Stencil8 (as plane views, below),
  Stencil8; explicit tile sizes; layered passes (layers > 1).
- More than 256 render passes in one batch (`MAX_RENDER_PASSES`, Exhausted); the upload window bounds the rest.
- Multi-slice and array mipmap generation.
- LOD overrides in texture copies.
- Multi-level COPY_TEXTURE (one level per command).

## Resource limits

- Upload window: 4 MiB GPU-read ring, 1 MiB reservable per batch. A batch whose image plus stream exceed the
  window is refused with ERR_NO_MEMORY; a full window waits for the oldest submission first.
- Scratch pool (TLS/WLS, tiler heap): 48 MiB GPU read/write, 4 KiB granules. Blocks return when the batch completes.
- The device provides a 48 MiB GPU scratch pool for TLS, WLS and the tiler heap in 4 KiB granules.
  Blocks return when the batch completes. Vertex, fragment, preload and resolve shaders share one
  `LOCAL_STORAGE` descriptor per batch. The emitter records their largest TLS request and fills the descriptor
  after the last pass. A nonzero request uses a power-of-two stride of at least 16 bytes per thread, multiplied
  by the thread count per core and the full core ID range. A 16-byte stride has shift zero and still needs a
  packed base pointer. A zero-byte request consumes no TLS scratch.
  A batch's draw passes share one tiler heap and geometry area (1 MiB chunk and 512 KiB geometry, about 1.5 MiB), so
  the pool does not grow with the number of passes.
- Ranges: at most 4096 per submit after merging per buffer object and cache operation; more is refused with ERR_NO_MEMORY.
- Stream larger than one 1 KiB CS ring slot: written to the batch's upload window instead.

## Lifetimes

- Buffers and textures named by a batch are marked with the batch's sequence number (`mark_used`); released
  resources are reclaimed only after every batch that named them completes.
- A held batch (waiting on an event) owns its upload chunk under a placeholder id; it is rebound to the
  submission id on submit, released on discard, and quarantined if the kernel submit fails.

## Combined Depth32Float_Stencil8 (two planes)

- Mali v14 has no combined Z32+S8 format. PanVK stores `VK_FORMAT_D32_SFLOAT_S8_UINT` as two planes: a Z32_FLOAT plane
  and an S8_UINT plane, each its own `pan_image_plane` (`panvk_image.c`: `select_depth_plane_pfmt`,
  `select_stencil_plane_pfmt`, `panvk_image_init_layouts`, the plane offset advances by the previous plane's data size).
- Allocation (`resource::texture_layout`, format 260): the Z32 layout (4 bytes per texel) first, then the S8 layout
  (1 byte per texel) at the Z32 plane's size, which is page aligned. The levels and array stride reported are the Z32
  plane's; `size` covers both planes.
- Views (`resource::zs_plane`, used by `desc` and the emitter's `plane_of`): a view with pixel format Depth32Float
  (252) is the Z32 plane at offset 0; Stencil8 (253) is the S8 plane at the Z32 size. Any other view of a combined
  texture is refused (`Unsupported`). Plane views encode exactly like a standalone texture of that format at the plane
  offset (test `plane_views_encode_like_the_standalone_planes`).
- Frontend: the depth slot takes a Depth32Float view and the stencil slot a Stencil8 view of the combined texture
  (ObjC `plj110nmv2_attachment` with `newTextureViewWithPixelFormat`; `PLJ110NMV2Resources` creates the plane views with the
  plane offset in its own layout). The planner then sees two separate planes, so the Mali ZS_CRC targets get their
  own base and stride as for separate textures.
- Clear, store and LOAD preload behave as for separate planes (the preload samples each plane view).
- Unverified on hardware: the plane offset arithmetic (matches PanVK's plane layout, not measured), the S8 plane
  sampled by the LOAD preload, and the ObjC view wiring (not compiled here; no iOS SDK).

## Render passes and draws

- BEGIN_RENDER_PASS .. END_RENDER_PASS lowers to one fragment job (RUN_FRAGMENT2) on its own stream, written
  to the batch's upload window and submitted as the second stream on SUBQUEUE_FRAGMENT. The main stream stays
  on SUBQUEUE_COMPUTE (a NOP when empty).
- Lowered: clear and store per attachment (BGRA8, RGBA8, R8, RGBA32Float, Depth32Float, Depth16Unorm, Stencil8, Depth32Float_Stencil8 as two plane views),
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
- Draw state follows PanVK v14 (panvk_vX_cmd_draw.c): IDVS viewport/scissor use inclusive maxima. The DCD uses
  fragment reflection, the attached depth/stencil state and occlusion to choose early or late tests and updates.
  Each draw selects the depth and stencil sources from the fragment shader's reflected outputs.
  A shader emitting `ZS_EMIT.z` needs `depth_source=SHADER` even when it shares a Metal state object
  with a fixed-function depth draw. The state and attachments still control testing and write enables.
  DCD1 and DCD2 declare shader colour outputs intersected with bound targets. The blend table
  controls individual channel writes. DCD2 declares framebuffer reads independently.
  The tiler enables primitive ID for fragment shaders that read it, and uses the extended position FIFO for
  vertex shaders requiring it, including point draws with a shader-written point size. Blend descriptors come
  from pipeline state. Depth/stencil refs are masked to 8 bits.
- The framebuffer descriptor is layer state, then ZS CRC extension when depth or stencil is present, then one
  render-target slot per colour attachment. Discarded attachments (DONT_CARE load and DISCARD store) use the
  null render-target form.
- Planner entry points: `render::select_tile`, `render::encode_pass`, `render::emit_fragment`, and in
  `emit_draw.rs`: `emit_idvs`, `viewport_regs`, `dcd_flags`, `primitive_flags`, `tiler_context`,
  `tiler_heap`, `depth_stencil_with`, `emit_indirect_args`.

## Blend shaders

- Compiler: `plj110nm_compile_blend` (`PLJ110NmcBlendKey`, cpp/include/plj110nm_compiler.h) builds the blend shader of one colour
  target like PanVK `pan_blend_create_shader` (src/panfrost/lib/pan_blend.c): `nir_load_blend_input_pan` for the source,
  `nir_load_tile_pan` for the destination, `nir_color_blend` with the Metal equation (min/max, saturate, constant
  factors, dual-source when src1_type is given), `nir_blend_pan` with the internal OPAQUE descriptor (`internal_desc`), and
  `nir_blend_return_pan`. The blend constant is lowered to push words 0:3 (PanVK `lower_load_blend_const`), so the
  shader does not depend on the constant value. The compile sets `is_blend` (Panfrost `pan_compile_inputs.is_blend`).
- Provider: ABI 3 adds `PLJ110NmMetaOps.build_blend` (`PLJ110NmMetaKeyBlend`, 72 bytes); the Rust device caches one blob per key
  (`blend_shader`, `blend_shader_locked`) and the ObjC provider calls `plj110nm_compile_blend`.
- Host tests: `test_blend_shader_compile` (test_plj110nm_unit: src-alpha-saturate RGBA8, min/max BGRA8, float32 add, constant
  factors, replace RGBA16F compile with a non-empty binary and BLEND in the disassembly; dual-source without src1,
  multisampling, unknown format, mask and flag errors are refused), `blend_provider_builds_once_per_key` (plj110nm-ffi).
- Unverified on hardware: the Valhall blend ABI (the blend_return jump, the load_tile conversion word, the internal
  descriptor value the planner must pass), the constant words, and the ObjC provider (no iOS SDK on this host).
- Predicate: `pipeline::blend_state` sets `shader_required` where PanVK `blend_needs_shader` does (panvk_vX_blend.c:212-265):
  a format without hardware blending, or an equation `can_fixed_function` rejects (min/max, saturate, float factors).
  Opaque targets and logic ops stay fixed-function (logic ops are not lowered yet). `shader_base` holds the shader-mode
  BLEND words with PC 0; `with_blend_shader(pc)` patches the PC into word 3 bits 4..31. v14 has no BLEND return field
  (PanVK sets `return_value` only for PAN_ARCH < 9, panvk_vX_blend.c:146-152), so no return offset is exported.
- FAU layout (cpp mali_nir_passes.h, plj110nm_compiler.h; Rust `pipeline::BLEND_CONST_FAU`/`BLEND_DESC_FAU`): the blend
  constant is four f32 at byte 768 and colour target rt's BLEND descriptor address at byte 784 + 8*rt. PanVK keeps the
  constant at FAU 0:3 (panvk_vX_cmd_draw.c:879-882), but our FAU 0..255 holds buffer addresses.
- Fragment shader: `PLJ110NMC_FLAG_BLEND_DESCRIPTORS` lowers outputs with `pan_nir_lower_fs_outputs` and reads each
  descriptor from `nir_load_blend_descriptor_pan` at the FAU slot (PanVK fs.blend_descs[], panvk_vX_blend.c:439-442);
  the reflection reports `PLJ110NMC_REFL_BLEND_DESCRIPTORS` (bit 29).
- Draw: `stage_tables` writes the blend FAU words into a fragment stage compiled with the flag; the BLEND table is
  uploaded before the fragment FAU so the descriptor addresses are known (`BlendFau`, `select_blend_words`). A shader
  target uses its shader-mode words; a fixed-function target with a non-uniform constant uses its shader words.
- Pipeline creation (render_pipeline_create): a target that needs a shader, or uses the blend constant, builds its blend
  shader through `blend_shader_locked` (key: target format, factors, colour mask, internal descriptor, FS output type)
  and patches the PC from the blob's code address. If the fragment shader lacks the flag, shader-required targets are
  refused with ERR_UNSUPPORTED naming PLJ110NMC_FLAG_BLEND_DESCRIPTORS.
- Choosing the variant (ObjC): `plj110nm_render_needs_blend_shader` (the same predicate, plus constant-reading targets)
  decides per pipeline whether `plj110nmv2_render_stages` compiles the fragment function with
  `PLJ110NMC_FLAG_BLEND_DESCRIPTORS` (`PLJ110NMV2StageRequest.compile_flags`). The flag is in the compile cache key
  (`plj110nm_cache_key`, test `test_blend_descriptor_flag_key`), so the flagged variant is cached alongside the plain one.
  Plain pipelines compile exactly as before.
- Host-verified: the planner and FFI accept a shader-required blend with a flagged fragment (plj110nm-ffi
  `shader_blend_pipeline_needs_a_flagged_fragment_and_is_accepted_with_one`) and the draw emits the shader-mode BLEND
  descriptor (PC in word 3) with the blend constant and descriptor address in the fragment FAU
  (plj110nm-plan `shader_blend_draw_emits_shader_mode_descriptor_and_blend_fau`).
- Unverified: the ObjC wiring (PLJ110NMV2Pipelines.mm, PLJ110NMV2Compiler.mm) is not compiled on this host (no iOS SDK; the Mac
  tunnel was down). The Valhall blend ABI, the internal descriptor value (num_comps fixed at 4, where PanVK uses the
  format's channel count) and the constant words are unverified on hardware. Alpha-to-one is not part of the predicate.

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
  (`desc::texture_zs_sampled`); this path is unverified on PLJ110. Other depth/stencil texture views stay refused.
- Colour outputs: a pass whose only loaded output is colour 0 keeps the single-output shader (kind 7). Any other set of loaded
  colour outputs, on any attachment index up to 8, uses one multi-output shader (kind 9, `PLJ110NmcMetaKeyMrt`, PanVK's one preload
  shader for all bound RTs, panvk_vX_cmd_frame_shaders.c `cmd_emit_dcd`): output i of the loaded mask is a texel fetch of the
  k-th loaded attachment (TEXTURE k, ascending), and the key carries each loaded output's pixel format. Built through
  `PLJ110NmMetaOps.build_preload_mrt` (ABI 2); a provider without it refuses the batch as Unsupported.
- Multi-output DRAW (`render::preload_draw` with `rt_mask`): RENDER_TARGET_MASK and the write mask hold the loaded set; BLEND
  holds one 16-byte descriptor per colour attachment of the pass (`blend_count` = attachment count), every channel written
  for loaded outputs and the write mask off for the others (emit.rs `preload_frames`, as PanVK `fill_bds` per RT).
- Unverified on hardware: the sampled depth/stencil hardware formats, the INTERSECT coverage of draw passes, the depth preload
  mode (PREPASS_ALWAYS, as PanVK uses on v13 and later), and the multi-output colour preload (kind 9): the output-to-texture
  mapping, the N-entry BLEND array, and the RT mask of the unloaded outputs. The compiler's frontend lowers the MRT shader
  for every loaded set in the host tests only (no PLJ110 run). PanVK preloads every bound RT in one shader; here only the loaded
  ones are written (a deliberate difference, the others have no preload to do).
- Planner entry points: `render::preload_needs`, `render::encode_pass_with`, `render::preload_draw`, and in
  `emit.rs`: `Lower::preload_frames`, `Lower::preload_tables`.

## Vertex shaders with varyings

- A vertex shader with a secondary IDVS section (`PLJ110NMC_REFL_IDVS_SECONDARY`) is lowered like PanVK v14 does: the draw's
  PRIMITIVE_FLAGS carry `secondary_shader` (when the pass has a fragment shader), VARY_SIZE is the generic varying size
  of the shader, and RUN_IDVS2 (MALLOC) lets the hardware allocate the varying buffer from the tiler heap per pass.
- The planner still builds a Varying SHADER_PROGRAM at `secondary_offset` (`ProgramRole::Varying`), but the emitter never
  binds it: PanVK v14 (`PAN_ARCH >= 12`, panvk_vX_shader.c) creates no `spds.var`, and the v14 IDVS register file
  (`idvs_sr`) has no VERTEX_VARY_SPD. The position program is the only SPD of a draw.
- Fragment shaders that read varyings through LD_VAR_BUF are lowered (the hardware varying buffer, no descriptors).
  Shaders that need attribute descriptors (`PLJ110NMC_REFL_USES_LD_VAR`) are lowered as described in the next section.

## Fragment varyings through attribute descriptors (LD_VAR)

- Used when the fragment shader has `PLJ110NMC_REFL_USES_LD_VAR` (some input lies beyond the LD_VAR_BUF immediate range; PanVK
  `fs_varying_attr_desc_count`). Each generic input the reflection reports (`PLJ110NmVarying`, section GENERIC, VAR index below 32)
  gets one 32-byte ATTRIBUTE descriptor at its index. The LD_VAR base is that index (the FS layout slot), so the descriptor
  table is indexed by the Metal VAR index, with holes zeroed.
- The descriptor describes the vertex stage's memory slot, not the fragment input: VERTEX_PACKET, hardware varying table 61 at
  offset `1024 + offset` (the VS's offset, from the VS layout blob linked into the FS), buffer 1 (the IDVS varying buffer),
  attribute stride = VS generic size, packet stride = that + 16, format = the VS's memory format (`PLJ110NmVarying.format` of a
  linked FS is the VS's format: FS base type with the VS bit size and components, PanVK `emit_varying_descs`). The hardware
  word of a format is Mesa's `pan_format_from_pipe_format(f)->hw` for PAN_ARCH=14, generated into `formats_v14::VARYING_HW`.
- Bound per draw: the table is uploaded with the draw and is resource table entry 0 of the fragment stage
  (`ATTRIBUTE_TABLE`, PanVK's driver set, `cmd_prepare_shader_res_table`). The compiler's texture and sampler tables stay at 1 and 2.
  Built by `Lower::varying_attributes` (`emit_draw.rs`); the table is only needed by draws (the preload shaders are still refused).
- Refused (Unsupported): an LD_VAR input whose vertex offset is unknown (no VS layout linked, or the VS does not write the
  varying: PanVK would read offset 0 with the NONE format, Metal leaves it undefined), a varying format without a hardware
  word, and an LD_VAR fragment shader with no generic inputs reported.
- Unverified on hardware: that LD_VAR's attribute index is resolved through resource table entry 0 (as PanVK's driver set is),
  the table 61 offset `1024 + offset` and buffer 1 for a fragment read, the 32-byte descriptor stride, and the packet stride.
  The host tests check the bytes and the table placement only (`fragment_shader_reading_varyings_through_descriptors_lowers_an_attribute_table`); the compiler test
  (test_plj110nm_unit, v8 block 10d) checks the memory format of a linked input, not a run on PLJ110.

## Multisampling (sample counts 1, 2, 4)

- Planner: `render::sample_pattern_of` maps 1, 2 and 4 to SINGLE_SAMPLED, ROTATED_2X_GRID and ROTATED_4X_GRID (pan_sample_pattern
  for PAN_ARCH 14); 8 and 16 are refused. FLAGS_1 carries the count and pattern, and TILER_CONTEXT carries the same pattern. The tile budget multiplies each colour
  target's bytes per sample by the sample count (`select_tile(tib, samples, ..)`, pan_fb.c `rt_B_per_px = rt_B_per_sa * sample_count`),
  and the colour buffer offsets advance by bytes x tile pixels x samples (pan_desc.c pan_emit_rts).
- Writeback (`render::colour_target`, pan_desc.c mali_sampling_mode): a multisample attachment that stores writes back LAYERED
  (every sample; sample i at base + i x surface_stride). MultisampleResolve writes its single-sample resolve view with AVERAGE
  and does not store the samples; the format must be blendable (pan_format_supports_msaa_average). Depth and stencil planes
  write back LAYERED; their MultisampleResolve is refused.
- Layout (`resource::layout_of`): `surface_stride` of a multisample level is one sample's plane and the array stride holds
  `samples` planes, as Mesa's MSAA layout (pan_layout.c: a 3D image whose z is the sample index). The TEXTURE descriptor
  points each plane at its per-sample stride and its `size` covers all samples (`desc::texture_with`).
  Multisample reads already lower to txf_ms in the compiler (air_to_nir.cpp); this change does not touch the compiler.
- Sample positions: a render batch uploads `render::sample_position_lut` once. Every fragment job, including a
  single-sample pass or resolve job, points SAMPLE_POSITION_ARRAY_POINTER at its pattern's block
  (pan_desc.c `cfg.sample_locations`).
- Draws (`draw::dcd_flags`, `emit_draw`): the pipeline's sample count must equal the pass's (Malformed otherwise). DCD flags:
  multisample_enable, alpha_to_coverage (panvk_vX_cmd_draw.c `cfg.alpha_to_coverage`), evaluate_per_sample from the fragment
  reflection PLJ110NMC_REFL_SAMPLE_SHADING (panvk_vX_cmd_draw.c `cfg.evaluate_per_sample`), and shader_modifies_coverage
  when the fragment shader can discard or write the sample mask, or alpha-to-coverage is enabled.
- Metal sampleMask: `setSampleMask:` encodes SET_SAMPLE_MASK (opcode 56, `PLJ110NmSampleMaskPayload`, mask & 0xffff); the planner
  keeps it in the layout state and writes it to DCD Flags 1 sample_mask of every draw after it (default 0xffff). Preload
  DRAWs keep 0xffff. The mask applies to a pass's samples, so it is meaningful only for multisampled passes.
- StoreAndMultisampleResolve (PanVK: the attachment stores its samples, then a second job resolves them): the pass's own
  job stores the samples LAYERED (STORE), then `Lower::resolve_job` runs a fragment job over the single-sample resolve view.
  Its frame DRAW (`resolve_frames`, pre_frame_0 ALWAYS) runs the RESOLVE_COLOR meta shader (kind 10) with the MS attachment
  as TEXTURE 0 and the sample count in the key flags; one blend descriptor writes all channels. v14 has one writeback per
  render target, which is why this is a second job and not a second writeback.
- Per-sample LOAD: a colour LOAD in a multisampled pass runs the colour preload (kind 7, or kind 9 for several outputs) with
  the sample count in the key flags. The shader reads every sample with txf_ms at the sample id (`src_texel`, sample id from
  nir_load_sample_id, info.fs.uses_sample_shading) and the preload DRAW sets DCD evaluate_per_sample, so each sample is
  preloaded. The multisample view of the attachment is the texture (`texture_type` MULTISAMPLE). Depth/stencil LOAD in a
  multisampled pass is still refused (PRELOAD_ZS has no per-sample form here).
- RESOLVE_COLOR (kind 10, `PLJ110NMC_META_RESOLVE_COLOR`, `mali_meta.c build_resolve_color`): colour output 0 <- the average of
  the samples of TEXTURE 0 (float and sRGB: sum of txf_ms over the samples, divided by the count; PanVK combine_samples).
  Integer formats take sample 0, as Metal does. Flags SAMPLES_2 (4) or SAMPLES_4 (8) give the source sample count (kinds 7,
  9 and 10); other flag combinations and PRELOAD_ZS sample flags are refused by the compiler.
- Unverified on hardware: the LAYERED sample stride, the AVERAGE resolve, the 2x and 4x patterns and LUT offsets, the
  evaluate_per_sample, alpha-to-coverage and coverage DCD bits, and the per-sample texture plane stride. Metal's sampleMask
  sampleMask is forwarded to DCD sample_mask, but its effect on hardware is unverified. The ObjC change (PLJ110NMV2States: supportsTextureSampleCount 1, 2, 4) and the FFI
  sample-count gate were not compiled against the iOS SDK (none on this host); the FFI gate is host-tested.

## Lines and triangle line fill

- Line primitives (LINE, LINE_STRIP) use draw modes LINES and LINE_STRIP (PanVK translate_prim) with no culling bits
  (polygon only). IDVS LINE_WIDTH is written 1.0 on every line draw: Metal has no line width, and PanVK
  (panvk_vX_cmd_draw.c, prepare_tiler_primitive_size) writes the dynamic line width, which is 1.0 here.
  `dr::LINE_WIDTH_ONE`, `IdvsRegs::line_width`.
- Triangle fill mode Lines is not a hardware mode. Mali v14 has no polygon fill field (PRIMITIVE_FLAGS and DCD carry none;
  the v14 draw modes end at Polygon) and PanVK advertises `fillModeNonSolid = false`
  (panvk_vX_physical_device.c), so no PanVK path mirrors it. It is lowered as an edge expansion (the gallium
  draw_pipe_unfilled idea): each triangle of a list or strip contributes (a,b), (b,c), (c,a), giving a UINT32 line
  list in the upload window (`dr::wireframe_indices`), drawn once as LINES with the indexed sysvals.
- The vertex ids come from the call: a direct draw is 0..vertex_count relative to vertex_start (the base vertex);
  an indexed draw reads its index contents with `Resolver::read_buffer` when the batch is lowered, which is at commit,
  so writes made before commit are seen (Metal reads at execution). The expansion costs 6 indices per triangle and
  is bounded by the upload window (over the window: ERR_NO_MEMORY).
- Refused (Unsupported): indirect draws with triangle fill mode Lines (the vertex count is only known on the GPU), and
  culled draws with triangle fill mode Lines (culled edges need the vertex positions, which the lowering does not have).
  Culling is off for lines; a fill-mode Lines draw with cull none draws every edge of front and back faces.
- Unverified on hardware: 1-pixel line rasterization on Mali against Metal's wireframe pixels (line end and diamond
  rules); the sysvals of an expanded direct draw (lowered as indexed, IS_INDEXED set, base vertex = vertex_start);
  the LINE_WIDTH register write; the read of index contents through the device mapping. The host tests check the
  edge list, the register values and the upload bytes (`line_fill_*`, `line_draws_set_line_width` in render_emit_tests,
  `line_fill_indexed_draw_expands_the_index_contents_read_at_commit` in render_tests); no PLJ110 run.
- The ObjC frontend forwards setTriangleFillMode and the line draw types unchanged (PLJ110NMV2Encoders.mm); no refusal there,
  so nothing changed in objc/.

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
  has no cycle. The consumer invalidates its caches after its waits and before running shaders.
- Between submissions, consecutive single-stream jobs on the same subqueue use its FIFO. Other transitions wait for
  the previous submission's fence before publishing the next one, since a wrapper's wait covers only its own subqueue.
- A batch may hold at most `MAX_RENDER_PASSES` (256) render passes.

## Measured or assumed (draws, sysvals, mixed batches)

- The counter waits of mixed batches, the varying section reached through the position program, and the draw sysval
  ids are mirrored from PanVK and the compiler headers, not executed on PLJ110.
- Base instance reaches the shader only through the draw sysvals. A shader that reads per-instance attributes with
  base instance through descriptors would need the PanVK descriptor patch, which the emitter does not have.

### Unverified on hardware

- `TileBudget::UNVERIFIED` (RT 8 KiB, Z 4 KiB per SA) is not measured; tile size selection depends on it.
- SAMPLE_POSITION_ARRAY_POINTER is 0 for single-sample passes (the LUT of multisampled passes is in "Multisampling"); no FINISH_FRAGMENT is emitted.
- Clean-tile flags mirror pan_get_clean_tile_info without pan_force_clean_write_on; pre-frame shader mode NEVER.
- Draw path (all of it is unverified on hardware): tiler hierarchy mask 0, layer count 1, polygon list 0; heap
  and geometry sizes (1 MiB chunk, 512 KiB geometry) and the TILER_HEAP bottom and top words; FORCE_LATE pixel
  kill; sample mask 0xffff; provoking vertex false; blend constant packing for formats other than RGBA8.
- Counter protocol: the tiler-done, fragment-done and compute-done counters rely on SYNC_ADD64 and SYNC_WAIT64 with
  the GREATER condition in every stream; the host mock does not execute these.

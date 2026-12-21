// SPDX-License-Identifier: MIT
//! Draw lowering of the emitter (child of `emit`): render state opcodes, SET_BINDINGS for the vertex and
//! fragment stages, and DRAW / DRAW_INDEXED / DRAW_INDIRECT / DRAW_INDEXED_INDIRECT on the vertex/tiler
//! subqueue as one RUN_IDVS2 each.
//!
//! The vertex/tiler stream of a batch starts at a pass's first draw: it requires the tiler and IDVS
//! resources, waits until every earlier pass's fragments finished (counter at +8) and, in a batch that mixes
//! compute or blit work, until the compute segments before the pass completed (counter at +16). It runs the
//! draws, and at END_RENDER_PASS calls FINISH_TILING and adds 1 to the tiler-done counter (+0). The fragment
//! stream waits for that counter before the pass's RUN_FRAGMENT2 and adds 1 to the fragment-done counter.
//! PanVK v14 mirror: panvk_vX_cmd_draw.c (prepare_draw, launch_draw, launch_indirect_draw, get_tiler_desc,
//! flush_tiling, issue_fragment_jobs). See NV/docs/emitter.md for what is refused.
//!
//! Vertex shaders with a secondary IDVS section (varying output) are lowered as PanVK v14 does: the IDVS
//! register file has no separate varying SPD on v14, so the position program runs the section through the
//! primitive flags (secondary_shader); VARY_SIZE comes from the shader's generic varying size. Varyings are
//! written to the heap-allocated varying buffer that RUN_IDVS2 MALLOC requests.

use super::*;
use crate::cs::{Cs, SB_LS};
use crate::mali_v14::enums::{attribute_frequency, attribute_type, index_type, occlusion_mode};
use crate::mali_v14::Attribute;

/// Hardware varying table of a VERTEX_PACKET attribute (PanVK csf emit_varying_descs: `cfg.table = 61`).
const VARYING_TABLE: u32 = 61;
/// Hardware varying buffer index of a varying attribute on v12 and later (`cfg.buffer_index`).
const VARYING_BUFFER: u32 = 1;
/// Offset of the generic varying section in the hardware table (`cfg.offset = 1024 + offset`).
const VARYING_BASE: i32 = 1024;

/// One draw call's arguments (payload fields of DRAW and DRAW_INDEXED).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Call {
    Direct { vertex_start: u32, vertex_count: u32, instance_count: u32, base_instance: u32 },
    Indexed {
        index: PLJ110NmResourceToken,
        index_type: u32,
        index_offset: u64,
        index_count: u32,
        instance_count: u32,
        base_vertex: i32,
        base_instance: u32,
    },
    /// DRAW_INDIRECT (`index` is None) and DRAW_INDEXED_INDIRECT: the arguments are read on the GPU.
    Indirect { index: Option<IndirectIndex>, args: PLJ110NmResourceToken, args_offset: u64 },
}

/// The index buffer of an indexed indirect draw (the count and start come from the argument buffer).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) struct IndirectIndex {
    pub buffer: PLJ110NmResourceToken,
    pub index_type: u32,
    pub offset: u64,
}

/// Mirror of the compiler's nm_mali_sysval ids that the draw path fills (cpp/air-to-nir/src/mali_nir_passes.h).
pub(super) mod sysval {
    pub const FIRST_VERTEX: u32 = 3;
    pub const BASE_VERTEX: u32 = 4;
    pub const BASE_INSTANCE: u32 = 5;
    pub const IS_INDEXED_DRAW: u32 = 6;
    pub const VIEWPORT_SCALE: u32 = 7;
    pub const VIEWPORT_OFFSET: u32 = 8;
    pub const NOPERSPECTIVE_MASK: u32 = 9;
    pub const CORE_MAX_ID: u32 = 10;
    pub const RT_CONVERSION: u32 = 11;
    pub const VERTEX_LIMIT: u32 = 12;
}

/// Values of the vertex-stage draw sysvals. Direct draws know them at record time; indirect draws store the
/// loaded values into the FAU block on the GPU (PanVK launch_indirect_draw), so theirs stay zero here.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(super) struct DrawVals {
    pub first_vertex: u32,
    pub base_vertex: u32,
    pub base_instance: u32,
    pub indexed: bool,
    pub vertex_limit: u32,
    /// VIEWPORT_SCALE / VIEWPORT_OFFSET as f32 bits for the Metal viewport.
    pub vp_scale: [u32; 3],
    pub vp_offset: [u32; 3],
    pub noperspective_mask: u32,
    /// RT_CONVERSION: colour target i's INTERNAL_CONVERSION word (gallium panfrost_upload_rt_conversion_sysval:
    /// pan_blend_get_internal_desc(format, rt, ..) >> 32, i.e. the packed memory format), 0 for no target.
    pub rt_conv: [u32; 8],
}

/// Pre-encoded CSF instruction template for consecutive direct or indexed draws with unchanged render state.
pub(super) struct DirectDrawTemplate {
    pub state_gen: u64,
    pub scissor_gen: u64,
    pub scissor_word: u64,
    pub prim: u32,
    pub indexed_type: Option<u32>,
    pub index_elem_bytes: u32,
    pub index_buf_va: u64,
    pub index_buf_size: u32,
    pub vs_buf_gen: u64,
    pub vs_tex_gen: u64,
    pub vs_smp_gen: u64,
    pub fs_buf_gen: u64,
    pub fs_tex_gen: u64,
    pub fs_smp_gen: u64,
    pub has_draw_sysvals: bool,
    pub has_fs: bool,
    pub first_vertex_off: Option<usize>,
    pub base_vertex_off: Option<usize>,
    pub base_instance_off: Option<usize>,
    pub vs_fau_base: Option<(u64, usize)>,
    pub fs_fau_base: Option<(u64, usize)>,
    pub fs_attr: Option<(u64, u64)>,
    pub vertex_start: u32,
    pub base_instance: u32,
    pub index_count: u32,
    pub instance_count: u32,
    pub index_offset: u32,
    pub vertex_offset: u32,
    pub run_word: u64,
}

impl DrawVals {
    pub(super) fn with_viewport(mut self, v: &dr::ViewportState) -> Self {
        // Metal NDC +Y goes up, while render-target rows increase downwards.
        // Only the transform changes sign; viewport and scissor bounds stay in pixel coordinates.
        self.vp_scale = [v.width * 0.5, -v.height * 0.5, v.zfar - v.znear].map(f32::to_bits);
        self.vp_offset = [v.x + v.width * 0.5, v.y + v.height * 0.5, v.znear].map(f32::to_bits);
        self
    }
}

#[cfg(test)]
#[test]
fn metal_ndc_maps_to_framebuffer_corners() {
    let viewport = dr::ViewportState { x: 7.0, y: 13.0, width: 80.0, height: 48.0, znear: 0.25, zfar: 0.75 };
    let vals = DrawVals::default().with_viewport(&viewport);
    let scale = vals.vp_scale.map(f32::from_bits);
    let offset = vals.vp_offset.map(f32::from_bits);
    let pixel = |x, y, z| [x * scale[0] + offset[0], y * scale[1] + offset[1], z * scale[2] + offset[2]];
    assert_eq!(pixel(-1.0, 1.0, 0.0), [7.0, 13.0, 0.25]);
    assert_eq!(pixel(1.0, -1.0, 1.0), [87.0, 61.0, 0.75]);
}

/// The supported render sysvals as (id, FAU byte offset).
fn stage_sysvals(sh: &ComputeShader, vertex: bool) -> Result<Vec<(u32, usize)>, PlanError> {
    let mut out = Vec::with_capacity(sh.sysvals.len());
    for s in &sh.sysvals {
        match s.id {
            sysval::FIRST_VERTEX | sysval::BASE_VERTEX | sysval::BASE_INSTANCE | sysval::IS_INDEXED_DRAW | sysval::VERTEX_LIMIT if vertex => {}
            // 509: QuartzCore render shaders read the viewport transform; filled per draw for either stage.
            sysval::VIEWPORT_SCALE | sysval::VIEWPORT_OFFSET | sysval::NOPERSPECTIVE_MASK => {}
            // 510: backboardd's blend-shader / tile-read fragment shaders.
            sysval::RT_CONVERSION if !vertex => {}
            sysval::CORE_MAX_ID => {}
            sysval::RT_CONVERSION => return Err(PlanError::Unsupported("RT_CONVERSION read by a vertex shader")),
            sysval::FIRST_VERTEX | sysval::BASE_VERTEX | sysval::BASE_INSTANCE | sysval::IS_INDEXED_DRAW | sysval::VERTEX_LIMIT => {
                return Err(PlanError::Unsupported("draw system value read by the fragment stage is not lowered"))
            }
            _ => return Err(PlanError::Unsupported("compute system value in a render shader is not lowered")),
        }
        out.push((s.id, s.fau_offset as usize));
    }
    Ok(out)
}

fn draw_value(id: u32, v: DrawVals) -> u32 {
    match id {
        sysval::FIRST_VERTEX => v.first_vertex,
        sysval::BASE_VERTEX => v.base_vertex,
        sysval::BASE_INSTANCE => v.base_instance,
        sysval::VERTEX_LIMIT => v.vertex_limit,
        _ => {
            if v.indexed {
                u32::MAX
            } else {
                0
            }
        }
    }
}

fn triangle_padding(first: u32, count: u32) -> Option<(u32, u32)> {
    // Mali v14 can misplace a partial 12-vertex group. Only add whole
    // degenerate triangles, leaving an input with a partial primitive alone.
    let tail = count % 12;
    if tail == 0 || tail % 3 != 0 {
        return None;
    }
    let padded = count.checked_add(12 - tail)?;
    first.checked_add(padded)?;
    Some((padded, first + count))
}

/// A zeroed LOCAL_STORAGE descriptor. The batch patches TLS into this shared render descriptor in
/// `Lower::finish_render_tls`; WLS remains refused for render stages.
pub(super) fn empty_local_storage() -> Result<[u8; 32], PlanError> {
    dispatch::pack_local_storage(&LocalStorageInfo { tls_shift: 0, tls_ptr: 0, wls_instances: 0, wls_scale: 0, wls_ptr: 0 })
}

/// Bytes of the arguments of one indirect draw (DrawPrimitivesIndirectArguments, DrawIndexed...).
fn indirect_args_bytes(indexed: bool) -> u64 {
    if indexed {
        20
    } else {
        16
    }
}

/// The GPU work of one indirect draw in the vertex/tiler stream, after the IDVS registers were written:
/// the arguments load into the count and offset registers (PanVK: SR33..37 from the indirect buffer, with the
/// index start and base vertex only for indexed draws), then the draw sysvals that the shader reads are stored
/// into its FAU block and INSTANCE_OFFSET returns to zero (instance IDs stay zero-based).
fn emit_indirect_args(cs: &mut Cs, args_va: u64, indexed: bool, vs_fau: u64, runtime: &[(u32, usize)]) -> Result<(), PlanError> {
    use crate::mali_v14::enums::idvs_sr as sr;
    let addr = crate::cs::SCRATCH;
    cs.move64(addr, args_va)?;
    let mask = if indexed { 0b11111 } else { 0b11011 };
    cs.load_multiple(sr::INDEX_COUNT, mask, addr, 0)?;
    cs.wait(1 << SB_LS)?;
    for &(id, at) in runtime {
        let src = match id {
            sysval::FIRST_VERTEX => sr::VERTEX_OFFSET,
            sysval::BASE_VERTEX if indexed => sr::VERTEX_OFFSET,
            sysval::BASE_INSTANCE => sr::INSTANCE_OFFSET,
            _ => continue,
        };
        cs.move64(addr, vs_fau + at as u64)?;
        cs.store_multiple(src, 1, addr, 0)?;
    }
    cs.wait(1 << SB_LS)?;
    cs.move32(sr::INSTANCE_OFFSET, 0)
}

impl<'a, 's, R: Resolver> Lower<'a, 's, R> {
    /// Batch setup: the counters exist before the first pass when the batch has draws or mixes in compute.
    pub(super) fn prepare(&mut self, batch: &BatchView<'_>) -> Result<(), PlanError> {
        let mut draws = 0usize;
        let mut total_passes = 0u32;
        let mut compute = false;
        let mut compute_after_last_pass = false;
        for i in 0..batch.header.command_count {
            let Some(c) = batch.command(i) else { continue };
            match c.opcode {
                plj110nm_opcode::DRAW
                | plj110nm_opcode::DRAW_INDEXED
                | plj110nm_opcode::DRAW_INDIRECT
                | plj110nm_opcode::DRAW_INDEXED_INDIRECT => draws += 1,
                plj110nm_opcode::BEGIN_RENDER_PASS => {
                    total_passes += 1;
                    compute_after_last_pass = false;
                }
                plj110nm_opcode::DISPATCH
                | plj110nm_opcode::DISPATCH_TILE
                | plj110nm_opcode::DISPATCH_INDIRECT
                | plj110nm_opcode::BLIT_FILL_BUFFER
                | plj110nm_opcode::BLIT_COPY_BUFFER
                | plj110nm_opcode::BLIT_COPY_BUFFER_TO_TEXTURE
                | plj110nm_opcode::BLIT_COPY_TEXTURE_TO_BUFFER
                | plj110nm_opcode::BLIT_COPY_TEXTURE
                | plj110nm_opcode::BLIT_GENERATE_MIPMAPS => {
                    compute = true;
                    if total_passes > 0 {
                        compute_after_last_pass = true;
                    }
                }
                _ => {}
            }
        }
        self.draw_hint = draws;
        self.has_draws = draws > 0;
        self.total_passes = total_passes;
        self.has_compute_after_last_pass = compute_after_last_pass;
        self.ordered = total_passes > 0 && compute;
        if self.has_draws || self.ordered {
            self.counters = Some(self.up.put(&[0u8; SYNC_OBJECTS_BYTES], 16)?);
        }
        Ok(())
    }

    pub(super) fn bind_render_pipeline(&mut self, handle: u64) -> Result<(), PlanError> {
        if self.rpipe_handle == handle && self.rpipe.is_some() {
            return Ok(());
        }
        let slot = (handle as usize) & 7;
        let pipe = if (self.scratch.pipe_cache_mask & (1u8 << slot)) != 0 && self.scratch.pipe_cache[slot].0 == handle {
            self.scratch.pipe_cache[slot].1.as_ref().unwrap().clone()
        } else {
            let arc = std::sync::Arc::new(self.r.render_pipeline(handle)?);
            self.scratch.pipe_cache[slot] = (handle, Some(arc.clone()));
            self.scratch.pipe_cache_mask |= 1u8 << slot;
            arc
        };
        self.rpipe = Some(pipe);
        self.rpipe_handle = handle;
        self.state_gen = self.state_gen.wrapping_add(1);
        Ok(())
    }

    pub(super) fn set_raster(&mut self, p: &PLJ110NmRasterPayload) -> Result<(), PlanError> {
        let s = dr::RasterState { cull_mode: p.cull_mode, front_winding: p.front_winding, fill_mode: p.fill_mode, depth_clip_mode: p.depth_clip_mode };
        s.check()?;
        if self.raster != s {
            self.raster = s;
            self.state_gen = self.state_gen.wrapping_add(1);
        }
        Ok(())
    }

    pub(super) fn set_viewport(&mut self, p: &PLJ110NmViewportScissorPayload) -> Result<(), PlanError> {
        use plj110nm_viewport_scissor_flags as f;
        if p.flags & !(f::VIEWPORT_VALID | f::SCISSOR_VALID) != 0 {
            return Err(PlanError::Malformed("viewport/scissor flags"));
        }
        if p.flags & f::VIEWPORT_VALID != 0 {
            let v = p.viewport;
            let next = dr::ViewportState { x: v[0], y: v[1], width: v[2], height: v[3], znear: v[4], zfar: v[5] };
            let changed = match self.viewport {
                Some(cur) => {
                    [cur.x, cur.y, cur.width, cur.height, cur.znear, cur.zfar].map(f32::to_bits)
                        != v.map(f32::to_bits)
                }
                None => true,
            };
            if changed {
                self.viewport = Some(next);
                self.state_gen = self.state_gen.wrapping_add(1);
            }
        }
        if p.flags & f::SCISSOR_VALID != 0 {
            if self.scissor != Some(p.scissor) {
                self.scissor = Some(p.scissor);
                self.scissor_gen = self.scissor_gen.wrapping_add(1);
            }
        }
        Ok(())
    }

    pub(super) fn set_depth_stencil(&mut self, p: &PLJ110NmDepthStencilPayload) -> Result<(), PlanError> {
        self.ds = Some(self.r.depth_stencil(p.state)?);
        self.ds_refs = [p.front_ref, p.back_ref];
        self.state_gen = self.state_gen.wrapping_add(1);
        Ok(())
    }

    pub(super) fn set_visibility(&mut self, p: &PLJ110NmVisibilityPayload) -> Result<(), PlanError> {
        dr::occlusion_mode(p.mode)?;
        self.vis_mode = p.mode;
        self.vis_offset = p.offset;
        self.state_gen = self.state_gen.wrapping_add(1);
        Ok(())
    }

    /// The draw state of the open pass, built at its first draw: the attachments, the tiler context (its heap
    /// is shared by the batch's passes, see below) and the vertex/tiler stream with its waits.
    fn pass_draw_state(&mut self) -> Result<(), PlanError> {
        if self.pass_draw.is_some() {
            return Ok(());
        }
        let p = self.pass.ok_or(PlanError::Malformed("draw outside a render pass"))?;
        let pin = self.resolve_pass(&p)?;
        let tib: u32 = pin.color.iter().filter_map(|c| c.plane).map(|pl| pl.format.tib_bytes).sum();
        let tile = render::select_tile(tib, pin.sample_count, render::TileBudget::PLJ110)?;
        // One heap and geometry area serve every draw pass of the batch. Each pass's vertex/tiler work waits for
        // the previous pass's fragment job (fragment-done counter) before its first draw, so the memory is free.
        // 534: about half the draws were never binned at random although the GPU read the same inputs (CS readback
        // matched the CPU bytes): the unbinned ones took 0x80 from the heap top and nothing from the bottom. The heap
        // context, descriptor and chunk headers were rewritten for every batch at reused addresses, under the GPU's
        // heap state. PanVK creates them once per queue (panthor tiler heap) and never rewrites them; FINISH_FRAGMENT
        // returns the chunks. Use the device's persistent region [chunks | geometry | descriptor | context] when it
        // has one, initialised only by the first batch.
        let persistent_bytes = dr::HEAP_CHUNK_BYTES * dr::HEAP_CHUNKS + dr::GEOMETRY_BYTES + 192;
        let heap = match self.heap {
            Some(h) => h,
            None => {
                let h = match self.r.render_heap(persistent_bytes)? {
                    Some(h) => {
                        self.persistent_heap = true;
                        h
                    }
                    None => self.r.scratch(dr::HEAP_CHUNK_BYTES * dr::HEAP_CHUNKS + dr::GEOMETRY_BYTES, ScratchPool::GRANULE)?,
                };
                self.heap = Some(h);
                h
            }
        };
        let persistent = self.persistent_heap;
        let p_desc = heap + dr::HEAP_CHUNK_BYTES * dr::HEAP_CHUNKS + dr::GEOMETRY_BYTES;
        // 513 (r2020): FINISH_TILING faulted DATA_INVALID on the tiler context. PanVK binds a zeroed heap context
        // (HEAP_SET) on the vertex/tiler and fragment queues, and the old General line prelinked zeroed chunk headers.
        let (heap_ctx, fresh_ctx) = match self.heap_ctx {
            Some(c) => (c, false),
            None if persistent => {
                self.heap_ctx = Some(p_desc + 64);
                (p_desc + 64, false)
            }
            None => {
                let c = self.up.put(&[0u8; dr::HEAP_CONTEXT_BYTES], 64)?;
                self.heap_ctx = Some(c);
                (c, true)
            }
        };
        let heap_desc_words = dr::tiler_heap(heap, dr::HEAP_CHUNK_BYTES as u32)?;
        let heap_desc = if persistent { p_desc } else { self.up.put(&words_bytes(&heap_desc_words), 64)? };
        let ctx = dr::tiler_context(&dr::TilerIn {
            heap_desc,
            geometry: heap + dr::HEAP_CHUNK_BYTES * dr::HEAP_CHUNKS,
            geometry_bytes: dr::GEOMETRY_BYTES as u32,
            width: pin.width,
            height: pin.height,
            tile_px: tile.tile_px,
            sample_pattern: render::sample_pattern_of(pin.sample_count)?,
        })?;
        let tiler = self.up.put(&words_bytes(&ctx), 64)?;
        self.draw_passes += 1;
        let tiler_seq = self.draw_passes;
        self.pass_draw = Some(PassDraw { pin, tiler, tiler_seq, draws: 0, dirty_bbox: None, dirty_full: false });
        self.vt_start()?;
        let counters = self.counters.ok_or(PlanError::Malformed("sync counters"))?;
        let vt = self.vt.as_mut().ok_or(PlanError::Malformed("vertex stream"))?;
        if self.ordered && self.pass_comp_wait > 0 {
            // Compute segments before this pass finish first (compute-done counter at +16).
            vt.wait_counter(counters + SYNC_COMPUTE, u64::from(self.pass_comp_wait))?;
        }
        vt.wait_counter(counters + SYNC_FRAGMENT, u64::from(self.passes_done))?;
        if self.passes_done > 0 || self.pass_comp_wait > 0 {
            // VT can sample a previous pass's attachments or read buffers produced by compute.
            vt.invalidate_all()?;
        }
        // The previous pass's fragment job is done with the heap: rewrite every chunk header (link word, rest
        // zero) and bind the heap context before this pass tiles.
        let zero = crate::cs::SCRATCH;
        let addr = crate::cs::SCRATCH + 16;
        // 515 (r2023): still DATA_INVALID on the tiler context with CPU-uploaded words. PanVK get_tiler_desc writes
        // every word of the context from the stream (cs_store of words 0:15 and 16:31, then cs_flush_stores), so the
        // tiler reads what the CS wrote through the GPU's own caches. Do the same, words 0..31.
        vt.move48(addr, tiler)?;
        for half in 0..2usize {
            for pair in 0..8usize {
                let lo = u64::from(ctx[half * 16 + pair * 2]);
                let hi = u64::from(ctx[half * 16 + pair * 2 + 1]);
                vt.move64(zero + (pair * 2) as u32, lo | (hi << 32))?;
            }
            vt.store_multiple(zero, 0xffff, addr, (half * 64) as i32)?;
            vt.wait(1 << crate::cs::SB_LS)?;
        }
        let needs_init = !persistent || (tiler_seq == 1 && !self.r.render_heap_ready());
        if fresh_ctx {
            for r in (0..16).step_by(2) {
                vt.move48(zero + r, 0)?;
            }
            // The heap context starts zero (panthor_heap.c / PLJ110PanVKTilerHeap.c), also written from the stream.
            vt.move48(addr, heap_ctx)?;
            vt.store_multiple(zero, 0xffff, addr, 0)?;
            vt.wait(1 << crate::cs::SB_LS)?;
        }
        // Initialise the persistent heap when the GPU first uses it. Lowering can fail,
        // retry in a larger window, or hold a command buffer on an event. Once a prior
        // submission using this heap has completed on the GPU, omit the init branch.
        let init_branch = if persistent && needs_init {
            vt.move48(addr, p_desc + 128)?;
            vt.load_multiple(zero, 1, addr, 0)?;
            vt.wait(1 << crate::cs::SB_LS)?;
            let at = vt.words.len();
            vt.nop()?; // Patched to skip initialisation when the marker is nonzero.
            Some(at)
        } else {
            None
        };
        if needs_init {
            if !fresh_ctx {
                for r in (0..16).step_by(2) {
                    vt.move48(zero + r, 0)?;
                }
            }
            for i in 0..dr::HEAP_CHUNKS {
                vt.move48(zero, dr::heap_chunk_link(heap, dr::HEAP_CHUNK_BYTES, dr::HEAP_CHUNKS, i))?;
                vt.move48(addr, heap + i * dr::HEAP_CHUNK_BYTES)?;
                vt.store_multiple(zero, 0xffff, addr, 0)?;
            }
            vt.wait(1 << crate::cs::SB_LS)?;
        }
        if let Some(branch) = init_branch {
            // The dedicated heap BO starts zeroed, including the heap context and marker.
            for pair in 0..8usize {
                let lo = u64::from(heap_desc_words[pair * 2]);
                let hi = u64::from(heap_desc_words[pair * 2 + 1]);
                vt.move64(zero + (pair * 2) as u32, lo | (hi << 32))?;
            }
            vt.move48(addr, heap_desc)?;
            vt.store_multiple(zero, 0xffff, addr, 0)?;
            vt.wait(1 << crate::cs::SB_LS)?;
            vt.move48(addr, p_desc + 128)?;
            vt.move32(zero, 1)?;
            vt.store_multiple(zero, 1, addr, 0)?;
            vt.wait(1 << crate::cs::SB_LS)?;
            vt.skip_if_nonzero(branch, zero)?;
        }
        vt.move48(addr, heap_ctx)?;
        vt.heap_set(addr)?;
        // PanVK get_tiler_desc ends with cs_vt_start (HEAP_OPERATION VERTEX_TILER_STARTED, now).
        vt.heap_operation(crate::mali_v14::enums::cs_heap_operation::VERTEX_TILER_STARTED, 0, 0)
    }

    /// The vertex/tiler stream, started at the first draw of the batch.
    fn vt_start(&mut self) -> Result<(), PlanError> {
        if self.vt.is_none() {
            let min_cap = self.draw_hint.saturating_mul(12).saturating_add(96);
            let mut c = Cs::from_vec(self.scratch.take_vt(), min_cap);
            c.req_resource(false, false, true, true)?;
            c.init_scoreboards()?;
            c.clean_invalidate_all()?;
            self.vt = Some(c);
        }
        Ok(())
    }

    /// Resource tables and FAU of one render stage; the stage's shader program addresses are set by the caller.
    /// The draw sysvals of the vertex stage get `vals` written into their FAU words.
    fn stage_tables(
        &mut self,
        s: usize,
        sh: &ComputeShader,
        vals: DrawVals,
        attr: Option<(u64, u64)>,
        blend: Option<([u32; 4], [u64; 8])>,
        allow_fau_cache: bool,
    ) -> Result<dr::Stage, PlanError> {
        self.request_render_tls(sh)?;
        let vertex = s == VERTEX;
        for sv in &sh.sysvals {
            match sv.id {
                sysval::FIRST_VERTEX | sysval::BASE_VERTEX | sysval::BASE_INSTANCE | sysval::IS_INDEXED_DRAW | sysval::VERTEX_LIMIT if vertex => {}
                sysval::VIEWPORT_SCALE | sysval::VIEWPORT_OFFSET | sysval::NOPERSPECTIVE_MASK => {}
                sysval::RT_CONVERSION if !vertex => {}
                sysval::CORE_MAX_ID => {}
                sysval::RT_CONVERSION => return Err(PlanError::Unsupported("RT_CONVERSION read by a vertex shader")),
                sysval::FIRST_VERTEX | sysval::BASE_VERTEX | sysval::BASE_INSTANCE | sysval::IS_INDEXED_DRAW | sysval::VERTEX_LIMIT => {
                    return Err(PlanError::Unsupported("draw system value read by the fragment stage is not lowered"))
                }
                _ => return Err(PlanError::Unsupported("compute system value in a render shader is not lowered")),
            }
        }
        let mut fau_len = fau_bytes(sh);
        if blend.is_some() {
            fau_len = fau_len.max(pipeline::BLEND_DESC_FAU + 8 * 8);
        }
        if fau_len / 8 > FAU_MAX_WORDS as usize {
            return Err(PlanError::Unsupported("FAU block larger than the 8-bit count"));
        }
        let srt = self.bound_resource_tables(s, sh, attr)?;
        if allow_fau_cache {
            let bgen = self.scratch.rbind[s].buf_gen;
            let pkey = self.rpipe_handle;
            if let Some((_, _, _, _, fau_word)) = self.scratch.rbind[s].cached_fau.filter(|(g, p, v, b, _)| {
                *g == bgen && *p == pkey && *v == vals && *b == blend
            }) {
                return Ok(dr::Stage { srt, fau: fau_word, spd: sh.spd_va, tsd: 0 });
            }
        }
        let (fau_va, fau) = self.up.alloc_zeroed_mut(fau_len, 16)?;
        bind_fau_into(fau, &self.scratch.rbind[s], sh);
        let core_max_id = self.r.props().core_max_id();
        for sv in &sh.sysvals {
            let at = sv.fau_offset as usize;
            let words: &[u32] = match sv.id {
                sysval::VIEWPORT_SCALE => &vals.vp_scale,
                sysval::VIEWPORT_OFFSET => &vals.vp_offset,
                sysval::RT_CONVERSION => &vals.rt_conv,
                sysval::NOPERSPECTIVE_MASK => std::slice::from_ref(&vals.noperspective_mask),
                sysval::CORE_MAX_ID => std::slice::from_ref(&core_max_id),
                _ => {
                    let v = draw_value(sv.id, vals);
                    if at + 4 > fau.len() {
                        return Err(PlanError::Malformed("render sysval outside the FAU block"));
                    }
                    put_u32(fau, at, v);
                    continue;
                }
            };
            if at + 4 * words.len() > fau.len() {
                return Err(PlanError::Malformed("render sysval outside the FAU block"));
            }
            for (i, w) in words.iter().enumerate() {
                put_u32(fau, at + 4 * i, *w);
            }
        }
        if let Some((consts, descs)) = blend {
            for (k, w) in consts.iter().enumerate() {
                put_u32(fau, pipeline::BLEND_CONST_FAU + 4 * k, *w);
            }
            for (i, d) in descs.iter().enumerate() {
                put_u64(fau, pipeline::BLEND_DESC_FAU + 8 * i, *d);
            }
        }
        let fau_word = fau_va | ((fau_len as u64 / 8) << 56);
        if allow_fau_cache {
            let bgen = self.scratch.rbind[s].buf_gen;
            self.scratch.rbind[s].cached_fau = Some((bgen, self.rpipe_handle, vals, blend, fau_word));
        }
        Ok(dr::Stage { srt, fau: fau_word, spd: sh.spd_va, tsd: 0 })
    }

    /// Blend descriptor words of one target for this draw (see select_blend_words).
    fn blend_words(&self, st: &BlendState, chan_bits: u32) -> Result<[u32; 4], PlanError> {
        select_blend_words(st, self.blend_color, chan_bits)
    }

    /// The attribute descriptor table of a fragment shader that loads varyings through LD_VAR (PanVK
    /// emit_varying_descs, panvk_vX_cmd_draw.c): one 32-byte ATTRIBUTE per generic varying at its index, reading the
    /// hardware varying buffer (buffer 1, table 61) at the vertex stage's offset in the vertex stage's memory format,
    /// with the vertex stage's generic size as the stride. Returns (address, bytes); the caller binds it as entry
    /// `ATTRIBUTE_TABLE` of the fragment resource table.
    fn varying_attributes(&mut self, fs: &GfxShader, vary_size: u32) -> Result<(u64, u64), PlanError> {
        if fs.varyings.is_empty() {
            return Err(PlanError::Unsupported("LD_VAR fragment shader reports no generic varyings"));
        }
        if let Some((pkey, vsz, cached)) = self.last_vary_attr {
            if pkey == self.rpipe_handle && vsz == vary_size {
                return Ok(cached);
            }
        }
        let count = fs.varyings.iter().map(|v| v.index + 1).max().unwrap_or(0);
        let bytes = count as usize * DESC_BYTES;
        let (va, table) = self.up.alloc_zeroed_mut(bytes, 64)?;
        for v in &fs.varyings {
            if v.offset < 0 {
                return Err(PlanError::Unsupported("fragment varying the vertex stage does not write (or no vertex layout linked): LD_VAR descriptors not lowered"));
            }
            let format = formats::varying_hw(v.format).ok_or(PlanError::Unsupported("fragment varying format has no Mali attribute format"))?;
            let attr = Attribute {
                attribute_type: attribute_type::VERTEX_PACKET,
                format,
                table: VARYING_TABLE,
                frequency: attribute_frequency::VERTEX,
                offset: VARYING_BASE + v.offset,
                buffer_index: VARYING_BUFFER,
                attribute_stride: vary_size,
                packet_stride: vary_size + 16,
                ..Attribute::default()
            };
            let mut words = [0u32; Attribute::WORDS];
            attr.pack_into(&mut words).map_err(|e| PlanError::InvalidArgument(e.field))?;
            let at = v.index as usize * DESC_BYTES;
            for (k, word) in words.iter().enumerate() {
                table[at + 4 * k..at + 4 * k + 4].copy_from_slice(&word.to_le_bytes());
            }
        }
        let res = (va, bytes as u64);
        self.last_vary_attr = Some((self.rpipe_handle, vary_size, res));
        Ok(res)
    }

    /// The vertex ids a triangle line-fill draw expands, with the base vertex they are relative to. Refused:
    /// indirect draws (the count is only known on the GPU) and culled triangles (the culled edges need vertex
    /// positions, which the lowering does not have).
    fn wire_sequence(&mut self, call: &Call) -> Result<(Vec<u32>, u32), PlanError> {
        if self.raster.cull_mode != dr::mtl::CULL_NONE {
            return Err(PlanError::Unsupported("triangle line fill with culling (culled edges need vertex positions; no expansion pass)"));
        }
        match call {
            Call::Direct { vertex_start, vertex_count, .. } => Ok(((0..*vertex_count).collect(), *vertex_start)),
            Call::Indexed { index, index_type: metal, index_offset, index_count, base_vertex, .. } => {
                let (_, bytes) = dr::index_type(*metal)?;
                let g = self.r.buffer(*index)?;
                if index_offset % u64::from(bytes) != 0 {
                    return Err(PlanError::Malformed("index offset alignment"));
                }
                let len = u64::from(*index_count) * u64::from(bytes);
                if index_offset + len > g.bytes {
                    return Err(PlanError::Malformed("index range outside the buffer"));
                }
                let raw = self.r.read_buffer(*index, *index_offset, len)?;
                let seq = raw
                    .chunks_exact(bytes as usize)
                    .map(|c| if bytes == 2 { u32::from(u16::from_le_bytes([c[0], c[1]])) } else { u32::from_le_bytes([c[0], c[1], c[2], c[3]]) })
                    .collect();
                Ok((seq, *base_vertex as u32))
            }
            Call::Indirect { .. } => Err(PlanError::Unsupported("indirect draw with triangle line fill (the vertex count is only known on the GPU; no expansion pass)")),
        }
    }

    /// DRAW / DRAW_INDEXED / indirect draws: one RUN_IDVS2 on the vertex/tiler stream of the open pass.
    pub(super) fn draw(&mut self, prim_: u32, call: Call) -> Result<(), PlanError> {
        if !matches!(call, Call::Indirect { .. }) {
            if let Some(mut tmpl) = self.direct_tmpl.take() {
                let call_params = match call {
                    Call::Direct { vertex_start, vertex_count, instance_count, base_instance }
                        if tmpl.indexed_type.is_none() =>
                    {
                        Some((vertex_start, vertex_count, instance_count, base_instance, None))
                    }
                    Call::Indexed { index, index_type: metal_index, index_offset, index_count, instance_count, base_vertex, base_instance }
                        if tmpl.indexed_type == Some(metal_index) =>
                    {
                        Some((base_vertex as u32, index_count, instance_count, base_instance, Some((index, index_offset))))
                    }
                    _ => None,
                };
                let matches = call_params.is_some()
                    && self.pass.is_some()
                    && self.pass_draw.is_some()
                    && tmpl.state_gen == self.state_gen
                    && tmpl.prim == prim_
                    && !self.r.draw_probes_enabled();
                if matches {
                    let (vertex_start, draw_count, instance_count, base_instance, idx_info) = call_params.unwrap();
                    let vs_buf_dirty = tmpl.vs_buf_gen != self.scratch.rbind[VERTEX].buf_gen;
                    let vs_sysval_dirty = tmpl.has_draw_sysvals
                        && (tmpl.vertex_start != vertex_start || tmpl.base_instance != base_instance);
                    let vs_srt_dirty = tmpl.vs_tex_gen != self.scratch.rbind[VERTEX].tex_gen
                        || tmpl.vs_smp_gen != self.scratch.rbind[VERTEX].smp_gen;
                    let fs_buf_dirty = tmpl.has_fs && tmpl.fs_buf_gen != self.scratch.rbind[FRAGMENT].buf_gen;
                    let fs_srt_dirty = tmpl.has_fs
                        && (tmpl.fs_tex_gen != self.scratch.rbind[FRAGMENT].tex_gen
                            || tmpl.fs_smp_gen != self.scratch.rbind[FRAGMENT].smp_gen);
                    let can_fast = (!vs_buf_dirty && !vs_sysval_dirty || tmpl.vs_fau_base.is_some())
                        && (!fs_buf_dirty || tmpl.fs_fau_base.is_some());
                    if can_fast {
                        let mut delta = [0u64; 16];
                        let mut n = 0usize;
                        let mut index_offset_elems = 0u32;
                        if let Some((index_tok, index_offset)) = idx_info {
                            let elem_bytes = u64::from(tmpl.index_elem_bytes);
                            if index_offset % elem_bytes != 0 {
                                return Err(PlanError::Malformed("index offset alignment"));
                            }
                            let g = self.resolve_buffer_cached(index_tok)?;
                            if index_offset + u64::from(draw_count) * elem_bytes > g.bytes {
                                return Err(PlanError::Malformed("index range outside the buffer"));
                            }
                            let size = u32::try_from(g.bytes).map_err(|_| PlanError::Malformed("index buffer size"))?;
                            index_offset_elems = (index_offset / elem_bytes) as u32;
                            if g.va != tmpl.index_buf_va || size != tmpl.index_buf_size {
                                tmpl.index_buf_va = g.va;
                                tmpl.index_buf_size = size;
                                if let Some(last) = self.last_idvs.as_mut() {
                                    last.index_buffer = g.va;
                                    last.index_buffer_size = size;
                                }
                                delta[n] = crate::csf::move48(u64::from(idvs_sr::INDEX_BUFFER), g.va);
                                delta[n + 1] = crate::csf::move32(u64::from(idvs_sr::INDEX_BUFFER_SIZE), u64::from(size));
                                n += 2;
                            }
                        }
                        if tmpl.scissor_gen != self.scissor_gen {
                            let pd = self.pass_draw.as_ref().ok_or(PlanError::Malformed("pass draw state"))?;
                            let sc = self.scissor.unwrap_or([0, 0, pd.pin.width, pd.pin.height]);
                            let sc_word = dr::scissor_reg(sc)?;
                            tmpl.scissor_gen = self.scissor_gen;
                            if sc_word != tmpl.scissor_word {
                                tmpl.scissor_word = sc_word;
                                if let Some(last) = self.last_idvs.as_mut() {
                                    last.scissor = sc_word;
                                }
                                if sc_word <= 0xffff_ffff_ffff {
                                    delta[n] = crate::csf::move48(u64::from(idvs_sr::SCISSOR_BOX), sc_word);
                                    n += 1;
                                } else {
                                    delta[n] = crate::csf::move32(u64::from(idvs_sr::SCISSOR_BOX), sc_word & 0xffff_ffff);
                                    delta[n + 1] = crate::csf::move32(u64::from(idvs_sr::SCISSOR_BOX + 1), sc_word >> 32);
                                    n += 2;
                                }
                            }
                        }
                        if vs_buf_dirty || vs_sysval_dirty {
                            let pipe = self.rpipe.as_ref().ok_or(PlanError::Malformed("draw without a render pipeline"))?;
                            let sh = &pipe.vertex.sh;
                            let (base_va, fau_len) = tmpl.vs_fau_base.ok_or(PlanError::Malformed("missing vertex FAU template"))?;
                            let (fau_va, fau) = self.up.copy_from_va_mut(base_va, fau_len, 16)?;
                            bind_fau_into(fau, &self.scratch.rbind[VERTEX], sh);
                            tmpl.vs_buf_gen = self.scratch.rbind[VERTEX].buf_gen;
                            if let Some(at) = tmpl.first_vertex_off {
                                put_u32(fau, at, vertex_start);
                            }
                            if let Some(at) = tmpl.base_vertex_off {
                                put_u32(fau, at, if tmpl.indexed_type.is_some() { vertex_start } else { 0 });
                            }
                            if let Some(at) = tmpl.base_instance_off {
                                put_u32(fau, at, base_instance);
                            }
                            tmpl.vertex_start = vertex_start;
                            tmpl.base_instance = base_instance;
                            let fau_word = fau_va | ((fau_len as u64 / 8) << 56);
                            let prev_hi = self.last_idvs.as_ref().map(|last| last.vertex.fau >> 32);
                            if let Some(last) = self.last_idvs.as_mut() {
                                last.vertex.fau = fau_word;
                            }
                            delta[n] = crate::csf::move32(u64::from(idvs_sr::VERTEX_FAU), fau_word & 0xffff_ffff);
                            n += 1;
                            if prev_hi != Some(fau_word >> 32) {
                                delta[n] = crate::csf::move32(u64::from(idvs_sr::VERTEX_FAU + 1), fau_word >> 32);
                                n += 1;
                            }
                        }
                        if vs_srt_dirty {
                            let pipe = self.rpipe.clone().ok_or(PlanError::Malformed("draw without a render pipeline"))?;
                            let srt = self.bound_resource_tables(VERTEX, &pipe.vertex.sh, None)?;
                            tmpl.vs_tex_gen = self.scratch.rbind[VERTEX].tex_gen;
                            tmpl.vs_smp_gen = self.scratch.rbind[VERTEX].smp_gen;
                            if let Some(last) = self.last_idvs.as_mut() {
                                last.vertex.srt = srt;
                            }
                            delta[n] = crate::csf::move48(u64::from(idvs_sr::VERTEX_SRT), srt);
                            n += 1;
                        }
                        if fs_buf_dirty {
                            let pipe = self.rpipe.as_ref().ok_or(PlanError::Malformed("draw without a render pipeline"))?;
                            if let Some(fragment) = pipe.fragment.as_ref() {
                                let (base_va, fau_len) = tmpl.fs_fau_base.ok_or(PlanError::Malformed("missing fragment FAU template"))?;
                                let (fau_va, fau) = self.up.copy_from_va_mut(base_va, fau_len, 16)?;
                                bind_fau_into(fau, &self.scratch.rbind[FRAGMENT], &fragment.sh);
                                tmpl.fs_buf_gen = self.scratch.rbind[FRAGMENT].buf_gen;
                                let fau_word = fau_va | ((fau_len as u64 / 8) << 56);
                                let prev_hi = self.last_idvs.as_ref().map(|last| last.fragment.fau >> 32);
                                if let Some(last) = self.last_idvs.as_mut() {
                                    last.fragment.fau = fau_word;
                                }
                                delta[n] = crate::csf::move32(u64::from(idvs_sr::FRAGMENT_FAU), fau_word & 0xffff_ffff);
                                n += 1;
                                if prev_hi != Some(fau_word >> 32) {
                                    delta[n] = crate::csf::move32(u64::from(idvs_sr::FRAGMENT_FAU + 1), fau_word >> 32);
                                    n += 1;
                                }
                            }
                        }
                        if fs_srt_dirty {
                            let pipe = self.rpipe.clone().ok_or(PlanError::Malformed("draw without a render pipeline"))?;
                            if let Some(fragment) = pipe.fragment.as_ref() {
                                let srt = self.bound_resource_tables(FRAGMENT, &fragment.sh, tmpl.fs_attr)?;
                                tmpl.fs_tex_gen = self.scratch.rbind[FRAGMENT].tex_gen;
                                tmpl.fs_smp_gen = self.scratch.rbind[FRAGMENT].smp_gen;
                                if let Some(last) = self.last_idvs.as_mut() {
                                    last.fragment.srt = srt;
                                }
                                delta[n] = crate::csf::move48(u64::from(idvs_sr::FRAGMENT_SRT), srt);
                                n += 1;
                            }
                        }
                        if draw_count != tmpl.index_count {
                            tmpl.index_count = draw_count;
                            if let Some(last) = self.last_idvs.as_mut() {
                                last.index_count = draw_count;
                            }
                            delta[n] = crate::csf::move32(u64::from(idvs_sr::INDEX_COUNT), u64::from(draw_count));
                            n += 1;
                        }
                        if instance_count != tmpl.instance_count {
                            tmpl.instance_count = instance_count;
                            if let Some(last) = self.last_idvs.as_mut() {
                                last.instance_count = instance_count;
                            }
                            delta[n] = crate::csf::move32(u64::from(idvs_sr::INSTANCE_COUNT), u64::from(instance_count));
                            n += 1;
                        }
                        if tmpl.indexed_type.is_some() && index_offset_elems != tmpl.index_offset {
                            tmpl.index_offset = index_offset_elems;
                            if let Some(last) = self.last_idvs.as_mut() {
                                last.index_offset = index_offset_elems;
                            }
                            delta[n] = crate::csf::move32(u64::from(idvs_sr::INDEX_OFFSET), u64::from(index_offset_elems));
                            n += 1;
                        }
                        if vertex_start != tmpl.vertex_offset {
                            tmpl.vertex_offset = vertex_start;
                            if let Some(last) = self.last_idvs.as_mut() {
                                last.vertex_offset = vertex_start;
                            }
                            delta[n] = crate::csf::move32(u64::from(idvs_sr::VERTEX_OFFSET), u64::from(vertex_start));
                            n += 1;
                        }
                        delta[n] = tmpl.run_word;
                        n += 1;
                        let cs = self.vt.as_mut().ok_or(PlanError::Malformed("vertex stream"))?;
                        cs.words.extend_from_slice(&delta[..n]);
                        if let Some(pd) = self.pass_draw.as_mut() {
                            pd.draws += 1;
                            pd.note_scissor(self.scissor);
                        }
                        self.direct_tmpl = Some(tmpl);
                        return Ok(());
                    }
                }
            }
        }
        self.direct_tmpl = None;
        if self.pass.is_none() {
            return Err(PlanError::Malformed("draw outside a render pass"));
        }
        let pipe = self.rpipe.clone().ok_or(PlanError::Malformed("draw without a render pipeline"))?;
        let fragment = pipe.fragment.as_ref();
        let fs_flags = fragment.map_or(0, |f| f.flags);
        if !pipe.rasterization_enabled {
            return Err(PlanError::Unsupported("rasterization-disabled draw (no fragment job) is not lowered"));
        }
        self.pass_draw_state()?;
        let pd = self.pass_draw.as_ref().ok_or(PlanError::Malformed("pass draw state"))?;
        // Metal's default viewport is the whole render target (509: chronod drew without setViewport:).
        let vp = self.viewport.unwrap_or(dr::ViewportState {
            x: 0.0,
            y: 0.0,
            width: pd.pin.width as f32,
            height: pd.pin.height as f32,
            znear: 0.0,
            zfar: 1.0,
        });
        // The pipeline's sample count is the pass's (Metal validation); the pass's count is lowered by render::sample_pattern_of.
        let sc = pd.pin.sample_count;
        if pipe.sample_count.max(1) != sc {
            return Err(PlanError::Malformed("pipeline sample count differs from the render pass"));
        }
        render::sample_pattern_of(sc)?;
        if sc > 1 && pipe.alpha_to_one {
            return Err(PlanError::Unsupported("alpha-to-one in a multisampled draw is not lowered"));
        }
        let (width, height, tiler) = (pd.pin.width, pd.pin.height, pd.tiler);
        let color_len = pd.pin.color.len();
        if color_len > 8 {
            return Err(PlanError::Malformed("colour target count"));
        }
        let mut colors: [Option<(u32, u32, u32)>; 8] = [None; 8];
        for (i, c) in pd.pin.color.iter().enumerate() {
            if let Some(pl) = c.plane {
                colors[i] = Some((pl.format.mtl, pl.format.chan_bits, pl.format.blend_fmt));
            }
        }
        let has_depth = pd.pin.depth.is_some();
        let has_stencil = pd.pin.stencil.is_some();

        // Colour targets: the pipeline's formats must match the pass attachments.
        for i in 0..pipe.targets.len().max(color_len) {
            let want = pipe.targets.get(i).map_or(0, |t| t.0);
            let have = colors.get(i).and_then(|c| *c).map_or(0, |c| c.0);
            if want != have {
                return Err(PlanError::Malformed("pipeline colour format differs from the render pass attachment"));
            }
        }
        let mut rt_bound = 0u32;
        for (i, c) in colors[..color_len].iter().enumerate() {
            if c.is_some() {
                rt_bound |= 1 << i;
            }
        }

        // Triangle fill mode LINES: the triangle edges are drawn as a line list (see wire_sequence).
        let wire = if self.raster.fill_mode == dr::mtl::FILL_MODE_LINES && dr::is_polygon(prim_) { Some(self.wire_sequence(&call)?) } else { None };

        // PanVK color_attachment_written_mask uses shader outputs. Even an OFF
        // blend slot can have a BLEND instruction. Channel masks belong to the
        // blend table, not the DCD dependency masks for subsequent LD_TILE.
        let rt_written = fragment.map_or(0, |f| f.color_outputs) & rt_bound;

        // The call: index buffer, counts and the draw sysvals known at record time.
        let mut indirect: Option<(u64, bool)> = None;
        let (mut idx_mali, mut index_buffer, mut index_buffer_size, mut index_offset, mut index_count, mut vertex_offset, instance_count, mut vals) = match call {
            Call::Direct { vertex_start, vertex_count, instance_count, base_instance } => (
                index_type::NONE,
                0,
                0,
                0,
                vertex_count,
                vertex_start,
                instance_count,
                DrawVals { first_vertex: vertex_start, base_vertex: 0, base_instance, indexed: false, ..Default::default() },
            ),
            Call::Indexed { index, index_type: metal_index, index_offset, index_count, instance_count, base_vertex, base_instance } => {
                let (mali, bytes) = dr::index_type(metal_index)?;
                let g = self.r.buffer(index)?;
                if index_offset % u64::from(bytes) != 0 {
                    return Err(PlanError::Malformed("index offset alignment"));
                }
                if index_offset + u64::from(index_count) * u64::from(bytes) > g.bytes {
                    return Err(PlanError::Malformed("index range outside the buffer"));
                }
                let size = u32::try_from(g.bytes).map_err(|_| PlanError::Malformed("index buffer size"))?;
                (
                    mali,
                    g.va,
                    size,
                    (index_offset / u64::from(bytes)) as u32,
                    index_count,
                    base_vertex as u32,
                    instance_count,
                    DrawVals { first_vertex: base_vertex as u32, base_vertex: base_vertex as u32, base_instance, indexed: true, ..Default::default() },
                )
            }
            Call::Indirect { index, args, args_offset } => {
                let indexed = index.is_some();
                let g = self.r.buffer(args)?;
                if args_offset % 4 != 0 || args_offset.checked_add(indirect_args_bytes(indexed)).is_none_or(|e| e > g.bytes) {
                    return Err(PlanError::Malformed("indirect draw arguments outside the buffer"));
                }
                indirect = Some((g.va + args_offset, indexed));
                match index {
                    None => (index_type::NONE, 0, 0, 0, 0, 0, 0, DrawVals { indexed: false, ..Default::default() }),
                    Some(ix) => {
                        let (mali, bytes) = dr::index_type(ix.index_type)?;
                        let ig = self.r.buffer(ix.buffer)?;
                        if ix.offset % u64::from(bytes) != 0 || ix.offset > ig.bytes {
                            return Err(PlanError::Malformed("index buffer offset"));
                        }
                        // The argument's index start is relative to this offset: fold it into the buffer address.
                        let size = u32::try_from(ig.bytes - ix.offset).map_err(|_| PlanError::Malformed("index buffer size"))?;
                        (mali, ig.va + ix.offset, size, 0, 0, 0, 0, DrawVals { indexed: true, ..Default::default() })
                    }
                }
            }
        };

        // Line fill: the edges go to an expanded UINT32 line-list index buffer in the upload window. The vertex ids
        // are the draw's own (relative to base_vertex, as an indexed draw); the sysvals are those of an indexed draw.
        let mut draw_prim = prim_;
        if let Some((seq, base)) = wire {
            let edges = dr::wireframe_indices(prim_, &seq);
            if edges.is_empty() {
                return Ok(());
            }
            let bytes = words_bytes(&edges);
            let (mali, _) = dr::index_type(dr::mtl::INDEX_UINT32)?;
            index_buffer = self.up.put(&bytes, 4)?;
            index_buffer_size = u32::try_from(bytes.len()).map_err(|_| PlanError::Malformed("line fill index buffer size"))?;
            idx_mali = mali;
            index_offset = 0;
            index_count = edges.len() as u32;
            vertex_offset = base;
            vals = DrawVals { first_vertex: base, base_vertex: base, base_instance: vals.base_instance, indexed: true, ..Default::default() };
            draw_prim = dr::prim::LINE;
        }

        if draw_prim == dr::prim::TRIANGLE && idx_mali == index_type::NONE && indirect.is_none()
            && pipe.vertex.sh.sysvals.iter().any(|s| s.id == sysval::VERTEX_LIMIT)
        {
            if let Some((padded, limit)) = triangle_padding(vertex_offset, index_count) {
                index_count = padded;
                vals.vertex_limit = limit;
            }
        }

        // Shader stages. The vertex stage's draw sysvals: known values are written now, the loaded ones of an
        // indirect draw are stored by the stream after the arguments load.
        let attr = if let Some(f) = fragment.filter(|f| f.ld_var) { Some(self.varying_attributes(f, pipe.vertex.varying_size)?) } else { None };
        // PanVK uses the linked fragment shader's generic slot numbers to select which
        // varyings the vertex shader must compensate for before perspective interpolation.
        vals.noperspective_mask = fragment.into_iter().flat_map(|f| &f.varyings)
            .filter(|v| v.noperspective && v.index < 32)
            .fold(0, |mask, v| mask | (1 << v.index));
        let mut vs = self.stage_tables(VERTEX, &pipe.vertex.sh, vals.with_viewport(&vp), None, None, indirect.is_none())?;
        vs.spd = if prim_ == dr::prim::POINT { pipe.vertex.points_spd_va } else { pipe.vertex.sh.spd_va };
        // Blend descriptors: one per colour slot of the pass (null slots are off).
        // 522: always all 8 slots. A fragment shader not compiled with blend descriptors takes the BLEND descriptor of
        // each colour output it writes from this table by output index, and writes to unbound attachments are not
        // stripped from the shader. A slot past the table end read whatever follows; a zero descriptor is shader mode
        // with PC 0 (AS1 execute fault at address 0). PanVK never meets this: every fragment shader reads driver blend
        // descriptors with the disabled one in unused slots (panvk_vX_shader.c:1554-1557, panvk_vX_blend.c:432-444).
        let rt_count = 8;
        let blend_color_bits = self.blend_color.map(f64::to_bits);
        let bds_slot = (self.rpipe_handle as usize) & 3;
        let (bds_va, internal) = if let Some((_, _, va, intern)) = self.bds_cache[bds_slot].filter(|(p, bc, _, _)| {
            *p == self.rpipe_handle && *bc == blend_color_bits
        }) {
            (va, intern)
        } else {
            let mut bds = [0u8; 16 * 8];
            let mut internal = [0u64; 8];
            static BLEND_OFF: std::sync::OnceLock<[u32; 4]> = std::sync::OnceLock::new();
            let blend_off_words = match BLEND_OFF.get() {
                Some(w) => *w,
                None => {
                    let w = pipeline::blend_off()?.words;
                    let _ = BLEND_OFF.set(w);
                    w
                }
            };
            for i in 0..rt_count {
                let words = match (pipe.targets.get(i), colors[i]) {
                    (Some((fmt, st)), Some((_, chan_bits, _))) if fragment.is_some() && *fmt != 0 => self.blend_words(st, chan_bits)?,
                    _ => blend_off_words,
                };
                internal[i] = internal_half(&words);
                for (k, w) in words.iter().enumerate() {
                    bds[i * 16 + k * 4..i * 16 + k * 4 + 4].copy_from_slice(&w.to_le_bytes());
                }
            }
            let va = self.up.put(&bds, 64)?;
            self.bds_cache[bds_slot] = Some((self.rpipe_handle, blend_color_bits, va, internal));
            (va, internal)
        };
        let blend_desc = bds_va | rt_count as u64;
        // 521: the FAU slot holds the descriptor's internal half itself (load_blend_descriptor_pan reads it as the
        // descriptor), not its address. An address read as a descriptor is mode 0 (shader) with PC 0: the fragment
        // shader branched to address 0 (AS1 execute fault). Unused slots get the disabled descriptor, like PanVK.
        // PanVK prepare_fs: a null program still runs fixed-function
        // depth/stencil and occlusion. Clear the preceding draw's FS pointers.
        let mut fs = if let Some(fragment) = fragment {
            let fs_blend = fragment.blend_descriptors.then(|| {
                (self.blend_color.map(|c| (c as f32).to_bits()), internal)
            });
            let mut fs_vals = DrawVals::default().with_viewport(&vp);
            if fragment.sh.sysvals.iter().any(|sv| sv.id == sysval::RT_CONVERSION) {
                for (i, c) in colors[..color_len].iter().enumerate() {
                    if let Some((_, _, blend_fmt)) = *c {
                        let conv = crate::mali_v14::InternalConversion { memory_format: blend_fmt, raw: false };
                        fs_vals.rt_conv[i] = conv.pack().map_err(|_| PlanError::Unsupported("render target memory format does not pack"))?[0];
                    }
                }
            }
            self.stage_tables(FRAGMENT, &fragment.sh, fs_vals, attr, fs_blend, true)?
        } else {
            dr::Stage::default()
        };
        let runtime: Vec<(u32, usize)> = if indirect.is_some() {
            stage_sysvals(&pipe.vertex.sh, true)?
                .into_iter()
                .filter(|(id, _)| matches!(*id, sysval::FIRST_VERTEX | sysval::BASE_VERTEX | sysval::BASE_INSTANCE))
                .collect()
        } else {
            Vec::new()
        };
        let tsd = self.render_tsd()?;
        vs.tsd = tsd;
        fs.tsd = tsd;


        // Viewport, scissor, depth/stencil (the depth compare is ALWAYS without a depth attachment).
        let scissor = self.scissor.unwrap_or([0, 0, width, height]);
        let vp_key = [
            vp.x.to_bits(),
            vp.y.to_bits(),
            vp.width.to_bits(),
            vp.height.to_bits(),
            vp.znear.to_bits(),
            vp.zfar.to_bits(),
        ];
        let vr = if let Some((_, _, cached)) = self.last_vp.filter(|(vk, sc_k, _)| *vk == vp_key && *sc_k == scissor) {
            cached
        } else {
            let v = dr::viewport_regs(&vp, scissor)?;
            self.last_vp = Some((vp_key, scissor, v));
            v
        };
        let mut ds = self.ds.unwrap_or(DepthStencilDesc { depth_compare: desc::mtl::COMPARE_ALWAYS, depth_write: false, stencil_enabled: false, front: Default::default(), back: Default::default() });
        if !has_depth {
            ds.depth_compare = desc::mtl::COMPARE_ALWAYS;
            ds.depth_write = false;
        }
        ds.stencil_enabled &= has_stencil;
        let stencil_faces = [ds.front, ds.back];
        let zs_always_passes = ds.depth_compare == desc::mtl::COMPARE_ALWAYS
            && (!ds.stencil_enabled || stencil_faces.iter().all(|face| face.compare == desc::mtl::COMPARE_ALWAYS));
        let stencil_writes = ds.stencil_enabled && stencil_faces.iter().any(|face| {
            face.write_mask & 0xff != 0
                && [face.fail, face.depth_fail, face.pass].iter().any(|&op| op != desc::mtl::STENCIL_KEEP)
        });
        let bias_bits = self.bias.map(f32::to_bits);
        let zsd = if let Some((_, _, _, _, _, _, va)) = self.last_zsd.filter(|(d, r, b, f, hd, hs, _)| {
            *d == self.ds && *r == self.ds_refs && *b == bias_bits && *f == fs_flags && *hd == has_depth && *hs == has_stencil
        }) {
            va
        } else {
            let zsd_bytes = desc::depth_stencil_with(&ds, self.ds_refs, self.bias, fs_flags)?;
            let va = self.up.put(&zsd_bytes, 64)?;
            self.last_zsd = Some((self.ds, self.ds_refs, bias_bits, fs_flags, has_depth, has_stencil, va));
            va
        };

        // Occlusion counting writes into the pass's visibility buffer.
        let (occlusion, oq) = if self.vis_mode == dr::mtl::VISIBILITY_COUNTING {
            let tok = self.pass_vis.ok_or(PlanError::Malformed("counting visibility without a visibility buffer"))?;
            let g = self.r.buffer(tok)?;
            if self.vis_offset % 8 != 0 || self.vis_offset + 8 > g.bytes {
                return Err(PlanError::Malformed("visibility result offset"));
            }
            (occlusion_mode::COUNTER, g.va + self.vis_offset)
        } else {
            (occlusion_mode::DISABLED, 0)
        };

        let extended_fifo = pipe.vertex.flags & pipeline::refl::NEEDS_EXT_FIFO != 0
            || (draw_prim == dr::prim::POINT && pipe.vertex.flags & pipeline::refl::WRITES_POINT_SIZE != 0);
        let prim_key = (
            draw_prim,
            idx_mali,
            self.raster.depth_clip_mode == dr::mtl::DEPTH_CLIP_CLIP,
            pipe.vertex.secondary && fragment.is_some(),
            extended_fifo,
            fs_flags & pipeline::refl::READS_PRIMITIVE_ID != 0,
        );
        let (tiler_flags, tiler_flags2) = if let Some((_, cached)) = self.last_prim.filter(|(k, _)| *k == prim_key) {
            cached
        } else {
            let pf = dr::primitive_flags(
                dr::draw_mode(prim_key.0)?,
                prim_key.1,
                prim_key.2,
                prim_key.3,
                prim_key.4,
                prim_key.5,
            )?;
            self.last_prim = Some((prim_key, pf));
            pf
        };
        let dcd_in = dr::DcdIn {
            polygon: dr::is_polygon(draw_prim),
            cull_mode: self.raster.cull_mode,
            front_winding: self.raster.front_winding,
            occlusion,
            rt_read: fragment.map_or(0, |f| f.fb_fetch_mask) & rt_bound,
            rt_written,
            write_zs: ds.depth_write || ds.stencil_enabled,
            updates_zs: ds.depth_write || stencil_writes,
            zs_always_passes,
            fragment_flags: fs_flags,
            no_fragment: fragment.is_none(),
            sample_mask: self.sample_mask,
            multisample: sc > 1,
            alpha_to_coverage: fragment.is_some() && pipe.alpha_to_coverage,
            evaluate_per_sample: fragment.is_some() && pipe.sample_shading && sc > 1,
        };
        let dcd = if let Some((_, cached)) = self.last_dcd.filter(|(k, _)| *k == dcd_in) {
            cached
        } else {
            let d = dr::dcd_flags(&dcd_in)?;
            self.last_dcd = Some((dcd_in, d));
            d
        };

        let regs = dr::IdvsRegs {
            vertex: vs,
            fragment: fs,
            tiler_ctx: tiler,
            scissor: vr.scissor,
            viewport_high: vr.viewport_high,
            viewport_low: vr.viewport_low,
            index_buffer,
            index_buffer_size,
            vary_size: pipe.vertex.varying_size,
            zsd,
            blend_desc,
            tiler_flags,
            tiler_flags2,
            dcd,
            oq,
            index_count,
            instance_count,
            index_offset,
            vertex_offset,
            line_width: dr::is_line(draw_prim).then_some(dr::LINE_WIDTH_ONE),
        };
        let cs = self.vt.as_mut().ok_or(PlanError::Malformed("vertex stream"))?;
        let prev_idvs = if self.r.draw_probes_enabled() { None } else { self.last_idvs.as_ref() };
        dr::emit_idvs_diff(cs, &regs, prev_idvs)?;
        if let Some((args_va, indexed)) = indirect {
            emit_indirect_args(cs, args_va, indexed, vs.fau & 0x00ff_ffff_ffff_ffff, &runtime)?;
        }
        // Capture GPU-visible draw data before RUN_IDVS2. The fixed prefix is followed by the fragment SPD
        // and the full binaries of both stages when they fit the probe. MOVE48 r86 names the readback area.
        {
            static N: core::sync::atomic::AtomicU32 = core::sync::atomic::AtomicU32::new(0);
            if self.r.draw_probes_enabled() && fragment.is_some() && vs.fau & 0x00ff_ffff_ffff_ffff != 0 && N.load(core::sync::atomic::Ordering::Relaxed) < 64
                && N.fetch_add(1, core::sync::atomic::Ordering::Relaxed) < 64 {
                let binaries = self.r.draw_probe_binary(vs.spd).zip(self.r.draw_probe_binary(fs.spd));
                let extra = binaries.map_or(0, |(vs, fs)| 32 + vs.bytes + fs.bytes);
                let dbg = self.up.alloc(DRAW_PROBE_PREFIX_BYTES + extra, 64)?;
                let cs = self.vt.as_mut().ok_or(PlanError::Malformed("vertex stream"))?;
                let ls = 1u32 << crate::cs::SB_LS;
                let fau = vs.fau & 0x00ff_ffff_ffff_ffff;
                let fau_words = (vs.fau >> 56) as u32;
                cs.move48(84, dbg)?;
                if fau_words >= 76 {
                    cs.move48(82, fau)?;
                    cs.load_multiple(66, 0xff, 82, 0x240)?;
                    cs.wait(ls)?;
                    cs.store_multiple(66, 0xff, 84, 0)?;
                    cs.wait(ls)?;
                }
                cs.move48(82, tiler)?;
                cs.load_multiple(66, 0xff, 82, 0)?;
                cs.wait(ls)?;
                cs.store_multiple(66, 0xff, 84, 32)?;
                cs.load_multiple(74, 0xff, 72, 0)?;
                cs.wait(ls)?;
                cs.store_multiple(74, 0xff, 84, 64)?;
                cs.move48(82, vs.spd)?;
                cs.load_multiple(66, 0xff, 82, 0)?;
                cs.wait(ls)?;
                cs.store_multiple(66, 0xff, 84, 96)?;
                cs.load_multiple(74, 0xff, 68, 0)?;
                cs.wait(ls)?;
                cs.store_multiple(74, 0xff, 84, 128)?;
                cs.move48(82, fau)?;
                cs.load_multiple(66, 0xff, 82, 0)?;
                cs.wait(ls)?;
                cs.store_multiple(66, 0xff, 84, 160)?;
                cs.wait(ls)?;
                if let Some((vs_binary, fs_binary)) = binaries {
                    let mut dst = DRAW_PROBE_PREFIX_BYTES as i32;
                    for (va, bytes) in [(fs.spd, 32), (vs_binary.va, vs_binary.bytes), (fs_binary.va, fs_binary.bytes)] {
                        cs.move48(82, va)?;
                        for offset in (0..bytes).step_by(32) {
                            let words = (bytes - offset).min(32) / 4;
                            let mask = (1 << words) - 1;
                            cs.load_multiple(66, mask, 82, offset as i32)?;
                            cs.wait(ls)?;
                            cs.store_multiple(66, mask, 84, dst)?;
                            cs.wait(ls)?;
                            dst += (words * 4) as i32;
                        }
                    }
                }
                cs.move48(86, dbg)?;
            }
        }
        let cs = self.vt.as_mut().ok_or(PlanError::Malformed("vertex stream"))?;
        cs.run_idvs2(0)?;
        self.last_idvs = if indirect.is_some() { None } else { Some(regs) };
        let tmpl_call = match call {
            Call::Direct { vertex_start, base_instance, .. } => Some((None, 0u32, vertex_start, base_instance)),
            Call::Indexed { index_type: metal_index, base_vertex, base_instance, .. } => {
                let elem_bytes = dr::index_type(metal_index).map(|(_, b)| u32::from(b)).unwrap_or(0);
                Some((Some(metal_index), elem_bytes, base_vertex as u32, base_instance))
            }
            Call::Indirect { .. } => None,
        };
        if let Some((indexed_type, index_elem_bytes, vertex_start, base_instance)) = tmpl_call {
            let has_vlimit = pipe.vertex.sh.sysvals.iter().any(|s| s.id == sysval::VERTEX_LIMIT);
            if self.raster.fill_mode != dr::mtl::FILL_MODE_LINES && !has_vlimit && !self.r.draw_probes_enabled() {
                let run_word = *cs.words.last().unwrap();
                let mut first_vertex_off = None;
                let mut base_vertex_off = None;
                let mut base_instance_off = None;
                let mut has_draw_sysvals = false;
                for s in &pipe.vertex.sh.sysvals {
                    match s.id {
                        sysval::FIRST_VERTEX => {
                            first_vertex_off = Some(s.fau_offset as usize);
                            has_draw_sysvals = true;
                        }
                        sysval::BASE_VERTEX => {
                            base_vertex_off = Some(s.fau_offset as usize);
                            has_draw_sysvals = true;
                        }
                        sysval::BASE_INSTANCE => {
                            base_instance_off = Some(s.fau_offset as usize);
                            has_draw_sysvals = true;
                        }
                        sysval::IS_INDEXED_DRAW => {
                            has_draw_sysvals = true;
                        }
                        _ => {}
                    }
                }
                let vs_fau_va = vs.fau & 0x00ff_ffff_ffff_ffff;
                let vs_fau_len = ((vs.fau >> 56) as usize) * 8;
                let vs_fau_base = (vs_fau_len > 0 && self.up.slice_at(vs_fau_va, vs_fau_len).is_some()).then_some((vs_fau_va, vs_fau_len));
                let fs_fau_va = fs.fau & 0x00ff_ffff_ffff_ffff;
                let fs_fau_len = ((fs.fau >> 56) as usize) * 8;
                let fs_fau_base = (fs_fau_len > 0 && self.up.slice_at(fs_fau_va, fs_fau_len).is_some()).then_some((fs_fau_va, fs_fau_len));
                self.direct_tmpl = Some(DirectDrawTemplate {
                    state_gen: self.state_gen,
                    scissor_gen: self.scissor_gen,
                    scissor_word: vr.scissor,
                    prim: prim_,
                    indexed_type,
                    index_elem_bytes,
                    index_buf_va: index_buffer,
                    index_buf_size: index_buffer_size,
                    vs_buf_gen: self.scratch.rbind[VERTEX].buf_gen,
                    vs_tex_gen: self.scratch.rbind[VERTEX].tex_gen,
                    vs_smp_gen: self.scratch.rbind[VERTEX].smp_gen,
                    fs_buf_gen: self.scratch.rbind[FRAGMENT].buf_gen,
                    fs_tex_gen: self.scratch.rbind[FRAGMENT].tex_gen,
                    fs_smp_gen: self.scratch.rbind[FRAGMENT].smp_gen,
                    has_draw_sysvals,
                    has_fs: fragment.is_some(),
                    first_vertex_off,
                    base_vertex_off,
                    base_instance_off,
                    vs_fau_base,
                    fs_fau_base,
                    fs_attr: attr,
                    vertex_start,
                    base_instance,
                    index_count,
                    instance_count,
                    index_offset,
                    vertex_offset,
                    run_word,
                });
            }
        }
        if let Some(pd) = self.pass_draw.as_mut() {
            pd.draws += 1;
            pd.note_scissor(self.scissor);
        }
        Ok(())
    }
}

/// The bytes of a list of 32-bit words (little endian).
/// The blend FAU words of a fragment shader compiled with PLJ110NMC_FLAG_BLEND_DESCRIPTORS: the blend constant (f32 bits,
/// RGBA) at BLEND_CONST_FAU and, at BLEND_DESC_FAU + 8*rt, the internal half (words 2 and 3) of each colour target's
/// BLEND descriptor, the disabled descriptor's for unused slots (PanVK fs.blend_descs[], panvk_vX_blend.c:432-444;
/// the constant is the sysval of panvk_vX_cmd_draw.c:879-882).
#[cfg(test)]
pub(super) struct BlendFau {
    pub consts: [u32; 4],
    pub descs: Vec<u64>,
}

/// The 64-bit internal half of a BLEND descriptor (words 2 and 3), what load_blend_descriptor_pan returns.
pub(super) fn internal_half(words: &[u32; 4]) -> u64 {
    u64::from(words[2]) | u64::from(words[3]) << 32
}

#[cfg(test)]
pub(super) fn write_blend_fau(fau: &mut Vec<u8>, b: &BlendFau) -> Result<(), PlanError> {
    if b.descs.len() > 8 {
        return Err(PlanError::Malformed("blend descriptor count"));
    }
    let end = pipeline::BLEND_DESC_FAU + 8 * 8;
    if fau.len() < end {
        fau.resize(end, 0);
    }
    for (k, w) in b.consts.iter().enumerate() {
        fau[pipeline::BLEND_CONST_FAU + 4 * k..][..4].copy_from_slice(&w.to_le_bytes());
    }
    for (i, d) in b.descs.iter().enumerate() {
        fau[pipeline::BLEND_DESC_FAU + 8 * i..][..8].copy_from_slice(&d.to_le_bytes());
    }
    Ok(())
}

/// The BLEND words one target uses in a draw (PanVK blend_emit_descs, panvk_vX_blend.c:365-390). A target that runs a
/// blend shader uses its shader-mode words. A fixed-function target takes the blend constant in its word; a
/// non-uniform constant (channels that differ) is one value the fixed-function unit cannot take, so it needs the
/// blend shader (PanVK blend_needs_shader, the constant checks).
pub(super) fn select_blend_words(st: &BlendState, blend_color: [f64; 4], chan_bits: u32) -> Result<[u32; 4], PlanError> {
    let shader = || st.shader.ok_or(PlanError::Unsupported("blend target needs a blend shader, which is not built for it"));
    if st.shader_required {
        return shader();
    }
    if st.constant_mask == 0 {
        return Ok(st.words);
    }
    let vals: Vec<f64> = (0..4).filter(|c| st.constant_mask >> c & 1 == 1).map(|c| blend_color[c]).collect();
    let v = vals[0];
    if vals.iter().any(|x| *x != v) {
        return shader();
    }
    Ok(pipeline::blend_words_with_constant(st, dr::pack_constant(v, chan_bits)?))
}

pub(super) fn words_bytes(w: &[u32]) -> Vec<u8> {
    w.iter().flat_map(|v| v.to_le_bytes()).collect()
}

#[cfg(test)]
mod blend_tests {
    use super::*;
    use crate::formats::lookup;
    use crate::pipeline::{blend_state, with_blend_shader, BlendTarget};

    fn rgba8() -> &'static crate::formats::MtlFormat {
        lookup(70).expect("R8G8B8A8_UNORM")
    }

    fn target(rgb_op: u32, src: u32, dst: u32) -> BlendTarget {
        BlendTarget { pixel_format: 70, write_mask: 0xf, blend_enabled: true, rgb_op, alpha_op: rgb_op, src_rgb: src, dst_rgb: dst, src_alpha: src, dst_alpha: dst }
    }

    #[test]
    fn shader_target_takes_shader_words_whatever_the_constant() {
        let st = with_blend_shader(&blend_state(&target(3, 1, 1), Some(rgba8()), 0).unwrap(), 0x1_2000).unwrap();
        assert_eq!(select_blend_words(&st, [0.5; 4], 8).unwrap(), st.shader.unwrap());
    }

    #[test]
    fn uniform_constant_stays_fixed_function() {
        let st = blend_state(&target(0, 11, 12), Some(rgba8()), 0).unwrap();
        assert!(st.uses_blend_constant && !st.shader_required);
        let w = select_blend_words(&st, [0.25; 4], 8).unwrap();
        assert_eq!(w, pipeline::blend_words_with_constant(&st, dr::pack_constant(0.25, 8).unwrap()));
    }

    #[test]
    fn non_uniform_constant_uses_blend_shader_or_is_refused() {
        let st = blend_state(&target(0, 11, 12), Some(rgba8()), 0).unwrap();
        assert!(select_blend_words(&st, [0.1, 0.2, 0.3, 0.4], 8).is_err());
        let with = with_blend_shader(&st, 0x1_2000).unwrap();
        assert_eq!(select_blend_words(&with, [0.1, 0.2, 0.3, 0.4], 8).unwrap(), with.shader.unwrap());
    }

    #[test]
    fn blend_fau_words_hold_constant_and_descriptor_addresses() {
        let mut fau = vec![0u8; 16];
        let b = BlendFau { consts: [1.0f32.to_bits(), 0, 0, 0x3f00_0000], descs: vec![0x1_0000, 0x1_0010] };
        write_blend_fau(&mut fau, &b).unwrap();
        let word = |o: usize| u32::from_le_bytes(fau[o..o + 4].try_into().unwrap());
        let dword = |o: usize| u64::from_le_bytes(fau[o..o + 8].try_into().unwrap());
        assert_eq!(word(pipeline::BLEND_CONST_FAU), 1.0f32.to_bits());
        assert_eq!(word(pipeline::BLEND_CONST_FAU + 12), 0x3f00_0000);
        assert_eq!(dword(pipeline::BLEND_DESC_FAU), 0x1_0000);
        assert_eq!(dword(pipeline::BLEND_DESC_FAU + 8), 0x1_0010);
        assert!(fau.len() >= pipeline::BLEND_DESC_FAU + 64);
        assert!(write_blend_fau(&mut fau, &BlendFau { consts: [0; 4], descs: vec![0; 9] }).is_err());
    }
}
use crate::mali_v14::enums::idvs_sr;

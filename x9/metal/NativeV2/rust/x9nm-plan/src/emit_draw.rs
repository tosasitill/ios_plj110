// SPDX-License-Identifier: MIT
//! Draw lowering of the emitter (child of `emit`): render state opcodes, SET_BINDINGS for the vertex and
//! fragment stages, and DRAW / DRAW_INDEXED on the vertex/tiler subqueue as one RUN_IDVS2 each.
//!
//! The vertex/tiler stream of a batch starts at a pass's first draw: it requires the tiler and IDVS
//! resources, waits until every earlier pass's fragments finished (counter at +8), runs the draws, and at
//! END_RENDER_PASS calls FINISH_TILING and adds 1 to the tiler-done counter (+0). The fragment stream waits
//! for that counter before the pass's RUN_FRAGMENT2 and adds 1 to the fragment-done counter afterwards.
//! PanVK v14 mirror: panvk_vX_cmd_draw.c (prepare_draw, launch_draw, get_tiler_desc, flush_tiling,
//! issue_fragment_jobs). See NV/docs/emitter.md for what is refused.

use super::*;
use crate::cs::Cs;
use crate::mali_v14::enums::{index_type, occlusion_mode};

/// One draw call's arguments (payload fields of DRAW and DRAW_INDEXED).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Call {
    Direct { vertex_start: u32, vertex_count: u32, instance_count: u32, base_instance: u32 },
    Indexed {
        index: X9nmResourceToken,
        index_type: u32,
        index_offset: u64,
        index_count: u32,
        instance_count: u32,
        base_vertex: i32,
        base_instance: u32,
    },
}

/// Whether the batch names a draw (fixes the counter protocol before the first pass).
pub(super) fn batch_has_draws(batch: &BatchView<'_>) -> bool {
    (0..batch.header.command_count).any(|i| {
        batch.command(i).is_some_and(|c| {
            matches!(c.opcode, x9nm_opcode::DRAW | x9nm_opcode::DRAW_INDEXED | x9nm_opcode::DRAW_INDIRECT | x9nm_opcode::DRAW_INDEXED_INDIRECT)
        })
    })
}

/// A zeroed LOCAL_STORAGE descriptor (TLS and WLS are refused for render stages).
fn empty_local_storage() -> Result<[u8; 32], PlanError> {
    dispatch::pack_local_storage(&LocalStorageInfo { tls_shift: 0, tls_ptr: 0, wls_instances: 0, wls_scale: 0, wls_ptr: 0 })
}

impl<'a, R: Resolver> Lower<'a, R> {
    /// Batch setup: the counters exist before the first pass when the batch has draws.
    pub(super) fn prepare(&mut self, batch: &BatchView<'_>) -> Result<(), PlanError> {
        self.has_draws = batch_has_draws(batch);
        if self.has_draws {
            self.counters = Some(self.up.put(&[0u8; 16], 16)?);
        }
        Ok(())
    }

    pub(super) fn bind_render_pipeline(&mut self, handle: u64) -> Result<(), PlanError> {
        self.rpipe = Some(self.r.render_pipeline(handle)?);
        Ok(())
    }

    pub(super) fn set_raster(&mut self, p: &X9nmRasterPayload) -> Result<(), PlanError> {
        let s = dr::RasterState { cull_mode: p.cull_mode, front_winding: p.front_winding, fill_mode: p.fill_mode, depth_clip_mode: p.depth_clip_mode };
        s.check()?;
        self.raster = s;
        Ok(())
    }

    pub(super) fn set_viewport(&mut self, p: &X9nmViewportScissorPayload) -> Result<(), PlanError> {
        use x9nm_viewport_scissor_flags as f;
        if p.flags & !(f::VIEWPORT_VALID | f::SCISSOR_VALID) != 0 {
            return Err(PlanError::Malformed("viewport/scissor flags"));
        }
        if p.flags & f::VIEWPORT_VALID != 0 {
            let v = p.viewport;
            self.viewport = Some(dr::ViewportState { x: v[0], y: v[1], width: v[2], height: v[3], znear: v[4], zfar: v[5] });
        }
        if p.flags & f::SCISSOR_VALID != 0 {
            self.scissor = Some(p.scissor);
        }
        Ok(())
    }

    pub(super) fn set_depth_stencil(&mut self, p: &X9nmDepthStencilPayload) -> Result<(), PlanError> {
        self.ds = Some(self.r.depth_stencil(p.state)?);
        self.ds_refs = [p.front_ref, p.back_ref];
        Ok(())
    }

    pub(super) fn set_visibility(&mut self, p: &X9nmVisibilityPayload) -> Result<(), PlanError> {
        dr::occlusion_mode(p.mode)?;
        self.vis_mode = p.mode;
        self.vis_offset = p.offset;
        Ok(())
    }

    /// The draw state of the open pass, built at its first draw: the attachments, the tiler heap and
    /// the TILER_CONTEXT, and the vertex/tiler stream with its wait on the earlier passes.
    fn pass_draw_state(&mut self) -> Result<(), PlanError> {
        if self.pass_draw.is_some() {
            return Ok(());
        }
        let p = self.pass.ok_or(PlanError::Malformed("draw outside a render pass"))?;
        let pin = self.resolve_pass(&p)?;
        let tib: u32 = pin.color.iter().filter_map(|c| c.plane).map(|pl| pl.format.tib_bytes).sum();
        let tile = render::select_tile(tib, 1, render::TileBudget::UNVERIFIED)?;
        let heap = self.r.scratch(dr::HEAP_CHUNK_BYTES + dr::GEOMETRY_BYTES, ScratchPool::GRANULE)?;
        let heap_desc = self.up.put(&words_bytes(&dr::tiler_heap(heap, dr::HEAP_CHUNK_BYTES as u32)?), 64)?;
        let ctx = dr::tiler_context(&dr::TilerIn {
            heap_desc,
            geometry: heap + dr::HEAP_CHUNK_BYTES,
            geometry_bytes: dr::GEOMETRY_BYTES as u32,
            width: pin.width,
            height: pin.height,
            tile_px: tile.tile_px,
        })?;
        let tiler = self.up.put(&words_bytes(&ctx), 64)?;
        self.draw_passes += 1;
        let tiler_seq = self.draw_passes;
        self.pass_draw = Some(PassDraw { pin, tiler, tiler_seq, draws: 0 });
        self.vt_start()?;
        let frag_done = self.counters.ok_or(PlanError::Malformed("sync counters"))? + 8;
        let passes_done = u64::from(self.passes_done);
        self.vt.as_mut().ok_or(PlanError::Malformed("vertex stream"))?.wait_counter(frag_done, passes_done)
    }

    /// The vertex/tiler stream, started at the first draw of the batch.
    fn vt_start(&mut self) -> Result<(), PlanError> {
        if self.vt.is_none() {
            let mut c = Cs::new();
            c.req_resource(false, false, true, true)?;
            c.init_scoreboards()?;
            self.vt = Some(c);
        }
        Ok(())
    }

    /// Resource tables and FAU of one render stage; the stage's shader program addresses are set by the caller.
    fn stage_tables(&mut self, s: usize, sh: &ComputeShader) -> Result<dr::Stage, PlanError> {
        if !sh.sysvals.is_empty() {
            return Err(PlanError::Unsupported("render shader system values (vertex_id, instance_id, ...) are not lowered"));
        }
        if sh.tls_size > 0 || sh.wls_size > 0 {
            return Err(PlanError::Unsupported("render-stage TLS/WLS is not lowered"));
        }
        let fau = bind_fau(&self.rbind[s], sh);
        if fau.len() / 8 > FAU_MAX_WORDS as usize {
            return Err(PlanError::Unsupported("FAU block larger than the 8-bit count"));
        }
        let (tex, smp) = encode_bound(&mut *self.up, &self.rbind[s], sh)?;
        let srt = self.resource_tables(sh, tex, smp)?;
        let fau_va = self.up.put(&fau, 16)?;
        Ok(dr::Stage { srt, fau: fau_va | ((fau.len() as u64 / 8) << 56), spd: sh.spd_va, tsd: 0 })
    }

    /// Blend descriptor words of one target with the encoder's blend constant (PanVK blend_emit_descs).
    fn blend_words(&self, st: &BlendState, chan_bits: u32) -> Result<[u32; 4], PlanError> {
        if st.constant_mask == 0 {
            return Ok(st.words);
        }
        let vals: Vec<f64> = (0..4).filter(|c| st.constant_mask >> c & 1 == 1).map(|c| self.blend_color[c]).collect();
        let v = vals[0];
        if vals.iter().any(|x| *x != v) {
            return Err(PlanError::Unsupported("non-uniform blend constant needs a blend shader (PanVK blend_needs_shader)"));
        }
        Ok(pipeline::blend_words_with_constant(st, dr::pack_constant(v, chan_bits)?))
    }

    /// DRAW / DRAW_INDEXED: one RUN_IDVS2 on the vertex/tiler stream of the open pass.
    pub(super) fn draw(&mut self, prim_: u32, call: Call) -> Result<(), PlanError> {
        if self.pass.is_none() {
            return Err(PlanError::Malformed("draw outside a render pass"));
        }
        let pipe = self.rpipe.clone().ok_or(PlanError::Malformed("draw without a render pipeline"))?;
        let fragment = pipe.fragment.clone().ok_or(PlanError::Unsupported("draw with a depth-only pipeline (no fragment shader) is not lowered"))?;
        if !pipe.rasterization_enabled {
            return Err(PlanError::Unsupported("rasterization-disabled draw (no fragment job) is not lowered"));
        }
        if pipe.sample_count != 1 {
            return Err(PlanError::Unsupported("multisampled draw (MSAA) is not lowered"));
        }
        if pipe.vertex.secondary {
            return Err(PlanError::Unsupported("vertex shader with a secondary IDVS section (varying program) is not lowered"));
        }
        let vp = self.viewport.ok_or(PlanError::Malformed("draw without a viewport"))?;
        self.pass_draw_state()?;
        let pd = self.pass_draw.as_ref().ok_or(PlanError::Malformed("pass draw state"))?;
        let (width, height, tiler, colors) = (pd.pin.width, pd.pin.height, pd.tiler, pd.pin.color.clone());
        let has_depth = pd.pin.depth.is_some();

        // Colour targets: the pipeline's formats must match the pass attachments.
        for i in 0..pipe.targets.len().max(colors.len()) {
            let want = pipe.targets.get(i).map_or(0, |t| t.0);
            let have = colors.get(i).and_then(|c| c.plane).map_or(0, |pl| pl.format.mtl);
            if want != have {
                return Err(PlanError::Malformed("pipeline colour format differs from the render pass attachment"));
            }
        }
        let mut rt_written = 0u32;
        for (i, c) in colors.iter().enumerate() {
            if c.plane.is_some() && pipe.targets.get(i).is_some_and(|t| t.1.write_mask != 0) {
                rt_written |= 1 << i;
            }
        }

        // Shader stages.
        let mut vs = self.stage_tables(VERTEX, &pipe.vertex.sh)?;
        vs.spd = if prim_ == dr::prim::POINT { pipe.vertex.points_spd_va } else { pipe.vertex.sh.spd_va };
        let mut fs = self.stage_tables(FRAGMENT, &fragment.sh)?;
        let tsd = self.up.put(&empty_local_storage()?, 64)?;
        vs.tsd = tsd;
        fs.tsd = tsd;

        // Blend descriptors: one per colour slot of the pass (null slots are off).
        let rt_count = colors.len().max(1);
        let mut bds = Vec::with_capacity(16 * rt_count);
        for i in 0..rt_count {
            let words = match (pipe.targets.get(i), colors.get(i).and_then(|c| c.plane)) {
                (Some((fmt, st)), Some(pl)) if *fmt != 0 => self.blend_words(st, pl.format.chan_bits)?,
                _ => pipeline::blend_off()?.words,
            };
            bds.extend(words_bytes(&words));
        }
        let blend_desc = self.up.put(&bds, 64)? | rt_count as u64;

        // Viewport, scissor, depth/stencil (the depth compare is ALWAYS without a depth attachment).
        let vr = dr::viewport_regs(&vp, self.scissor.unwrap_or([0, 0, width, height]))?;
        let mut ds = self.ds.unwrap_or(DepthStencilDesc { depth_compare: desc::mtl::COMPARE_ALWAYS, depth_write: false, stencil_enabled: false, front: Default::default(), back: Default::default() });
        if !has_depth {
            ds.depth_compare = desc::mtl::COMPARE_ALWAYS;
            ds.depth_write = false;
        }
        let zsd = self.up.put(&desc::depth_stencil_with(&ds, self.ds_refs, self.bias)?, 64)?;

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

        // The call and its index buffer.
        let (idx_mali, index_buffer, index_buffer_size, index_offset, index_count, vertex_offset, instance_count) = match call {
            Call::Direct { vertex_start, vertex_count, instance_count, base_instance } => {
                if base_instance != 0 {
                    return Err(PlanError::Unsupported("base instance of a direct draw is not lowered (PanVK keeps instance IDs zero-based)"));
                }
                (index_type::NONE, 0, 0, 0, vertex_count, vertex_start, instance_count)
            }
            Call::Indexed { index, index_type: metal_index, index_offset, index_count, instance_count, base_vertex, base_instance } => {
                if base_instance != 0 {
                    return Err(PlanError::Unsupported("base instance of an indexed draw is not lowered (PanVK keeps instance IDs zero-based)"));
                }
                let (mali, bytes) = dr::index_type(metal_index)?;
                let g = self.r.buffer(index)?;
                if index_offset % u64::from(bytes) != 0 {
                    return Err(PlanError::Malformed("index offset alignment"));
                }
                if index_offset + u64::from(index_count) * u64::from(bytes) > g.bytes {
                    return Err(PlanError::Malformed("index range outside the buffer"));
                }
                let size = u32::try_from(g.bytes).map_err(|_| PlanError::Malformed("index buffer size"))?;
                (mali, g.va, size, (index_offset / u64::from(bytes)) as u32, index_count, base_vertex as u32, instance_count)
            }
        };

        let (tiler_flags, tiler_flags2) = dr::primitive_flags(dr::draw_mode(prim_)?, idx_mali, self.raster.depth_clip_mode == dr::mtl::DEPTH_CLIP_CLIP, false)?;
        let dcd = dr::dcd_flags(&dr::DcdIn {
            polygon: dr::is_polygon(prim_),
            cull_mode: self.raster.cull_mode,
            front_winding: self.raster.front_winding,
            occlusion,
            rt_written,
            write_zs: ds.depth_write || ds.stencil_enabled,
            sample_mask: 0xffff,
        })?;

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
        };
        let cs = self.vt.as_mut().ok_or(PlanError::Malformed("vertex stream"))?;
        dr::emit_idvs(cs, &regs)?;
        cs.run_idvs2(0)?;
        if let Some(pd) = self.pass_draw.as_mut() {
            pd.draws += 1;
        }
        Ok(())
    }
}

/// The bytes of a list of 32-bit words (little endian).
pub(super) fn words_bytes(w: &[u32]) -> Vec<u8> {
    w.iter().flat_map(|v| v.to_le_bytes()).collect()
}

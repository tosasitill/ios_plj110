// SPDX-License-Identifier: MIT
//! Draw lowering helpers (PanVK v14 CSF mirror, panvk_vX_cmd_draw.c): primitive and index translation,
//! viewport and scissor registers (prepare_vp), the DCD flags (build_dcd_flags), the primitive words
//! (set_tiler_idvs_flags), the tiler context and tiler heap descriptors (get_tiler_desc), and the IDVS
//! register program that ends in RUN_IDVS2 (launch_draw).
//!
//! Everything here is pure: the emitter supplies GPU addresses and resolved state, and the packing uses
//! the generated `mali_v14` packers only. Values that are not measured on PLJ110 are marked UNVERIFIED in
//! NV/docs/emitter.md.

use crate::cs::Cs;
use crate::mali_v14::enums::*;
use crate::mali_v14::*;
use crate::PlanError;

/// MTLPrimitiveType values.
pub mod prim {
    pub const POINT: u32 = 0;
    pub const LINE: u32 = 1;
    pub const LINE_STRIP: u32 = 2;
    pub const TRIANGLE: u32 = 3;
    pub const TRIANGLE_STRIP: u32 = 4;
}

/// Metal enum values used by the state opcodes.
pub mod mtl {
    pub const CULL_NONE: u32 = 0;
    pub const CULL_FRONT: u32 = 1;
    pub const CULL_BACK: u32 = 2;
    pub const WINDING_CLOCKWISE: u32 = 0;
    pub const WINDING_COUNTER_CLOCKWISE: u32 = 1;
    pub const FILL_MODE_FILL: u32 = 0;
    pub const FILL_MODE_LINES: u32 = 1;
    pub const DEPTH_CLIP_CLIP: u32 = 0;
    pub const DEPTH_CLIP_CLAMP: u32 = 1;
    pub const VISIBILITY_DISABLED: u32 = 0;
    pub const VISIBILITY_BOOLEAN: u32 = 1;
    pub const VISIBILITY_COUNTING: u32 = 2;
    pub const INDEX_UINT16: u32 = 0;
    pub const INDEX_UINT32: u32 = 1;
}

/// Bytes of the packed TILER_CONTEXT and TILER_HEAP descriptors (64 each).
pub const TILER_CONTEXT_BYTES: u64 = 128;
pub const TILER_HEAP_DESC_BYTES: u64 = 64;
/// Heap chunk and geometry buffer of one draw pass. UNVERIFIED: sized without the OOM handler PanVK uses.
/// 2 MiB: Mesa's chunk size (panvk_physical_device.c), the size the old General line ran on this firmware.
pub const HEAP_CHUNK_BYTES: u64 = 2 << 20;
/// Chunks linked per batch heap (the old General line prelinked every chunk; there is no tiler OOM handler).
/// r2192: 4 chunks (8 MiB) ran out in Maps -> CSF TILER OOM -> the kernel marks the whole GPU uncertain and every
/// client (backboardd included) gets device lost. 16 chunks = 32 MiB per device's persistent heap, still below
/// the General line's 64 x 2 MiB. A real grow handler replaces this.
pub const HEAP_CHUNKS: u64 = 16;
/// Heap chunk header (panthor_heap.c / PLJ110PanVKTilerHeap.c): 64 bytes, word 0 = next chunk VA | size >> 12.
pub const HEAP_CHUNK_HEADER: u64 = 64;
/// The tiler heap context HEAP_SET names: 32 bytes, zero at creation, cache-line aligned.
pub const HEAP_CONTEXT_BYTES: usize = 64;
/// PanVK's geometry buffer (panvk_vX_gpu_queue.c: 64 KiB, size in the low 12 bits of the address).
pub const GEOMETRY_BYTES: u64 = 64 << 10;

/// Packs one generated descriptor into 16 words (zero padded).
pub fn pack_words(f: impl FnOnce(&mut [u32]) -> Result<(), PackError>) -> Result<[u32; 16], PlanError> {
    let mut w = [0u32; 16];
    f(&mut w).map_err(|e| PlanError::InvalidArgument(e.field))?;
    Ok(w)
}

fn pack64(lo: u32, hi: u32) -> u64 {
    u64::from(lo) | (u64::from(hi) << 32)
}

/// Mali draw_mode of a Metal primitive type (PanVK translate_prim).
pub fn draw_mode(p: u32) -> Result<u32, PlanError> {
    match p {
        prim::POINT => Ok(draw_mode::POINTS),
        prim::LINE => Ok(draw_mode::LINES),
        prim::LINE_STRIP => Ok(draw_mode::LINE_STRIP),
        prim::TRIANGLE => Ok(draw_mode::TRIANGLES),
        prim::TRIANGLE_STRIP => Ok(draw_mode::TRIANGLE_STRIP),
        _ => Err(PlanError::Malformed("primitive type")),
    }
}

/// True for the polygon primitives (culling and winding apply to them only).
pub fn is_polygon(p: u32) -> bool {
    p == prim::TRIANGLE || p == prim::TRIANGLE_STRIP
}

/// True for the line primitives (the line width applies to them).
pub fn is_line(p: u32) -> bool {
    p == prim::LINE || p == prim::LINE_STRIP
}

/// Line width of a line draw. Metal has no line width state, so the width is 1.0 (PanVK's default rs.line.width,
/// written as a float bit pattern to IDVS LINE_WIDTH by prepare_tiler_primitive_size, panvk_vX_cmd_draw.c).
pub const LINE_WIDTH_ONE: u32 = 0x3f80_0000;

/// Line-list indices of the triangle edges of a triangle list or strip, for triangle fill mode LINES.
/// Mali v14 has no polygon line mode and PanVK does not advertise fillModeNonSolid, so the edges are drawn as
/// lines (the gallium draw module does the same in draw_pipe_unfilled.c). `seq` is the vertex sequence the draw
/// feeds, indices already resolved. Each triangle contributes (a,b), (b,c), (c,a); an edge shared by two
/// triangles is drawn twice, which rasterises the same pixels.
pub fn wireframe_indices(p: u32, seq: &[u32]) -> Vec<u32> {
    let mut out = Vec::new();
    {
        let mut edges = |a: u32, b: u32, c: u32| out.extend_from_slice(&[a, b, b, c, c, a]);
        match p {
            prim::TRIANGLE => seq.chunks_exact(3).for_each(|t| edges(t[0], t[1], t[2])),
            prim::TRIANGLE_STRIP => seq.windows(3).for_each(|t| edges(t[0], t[1], t[2])),
            _ => {}
        }
    }
    out
}

/// Mali index_type and the index size in bytes of a Metal index type (0 = u16, 1 = u32).
pub fn index_type(metal: u32) -> Result<(u32, u32), PlanError> {
    match metal {
        mtl::INDEX_UINT16 => Ok((index_type::UINT16, 2)),
        mtl::INDEX_UINT32 => Ok((index_type::UINT32, 4)),
        _ => Err(PlanError::Malformed("index type")),
    }
}

/// The Mali occlusion mode of a Metal visibility result mode. Boolean (predicate) visibility is refused:
/// PanVK's predicate path is not mirrored; counting uses the OQ counter pointer.
pub fn occlusion_mode(metal: u32) -> Result<u32, PlanError> {
    match metal {
        mtl::VISIBILITY_DISABLED => Ok(occlusion_mode::DISABLED),
        mtl::VISIBILITY_COUNTING => Ok(occlusion_mode::COUNTER),
        mtl::VISIBILITY_BOOLEAN => Err(PlanError::Unsupported("boolean visibility result mode (predicate path not mirrored)")),
        _ => Err(PlanError::Malformed("visibility result mode")),
    }
}

/// The rasterizer state of SET_RASTER (Metal enum values).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct RasterState {
    pub cull_mode: u32,
    pub front_winding: u32,
    pub fill_mode: u32,
    pub depth_clip_mode: u32,
}

impl RasterState {
    /// Validates the enum values. Line fill mode is lowered by the emitter as an edge expansion ([wireframe_indices]).
    pub fn check(&self) -> Result<(), PlanError> {
        if self.cull_mode > mtl::CULL_BACK {
            return Err(PlanError::Malformed("cull mode"));
        }
        if self.front_winding > mtl::WINDING_COUNTER_CLOCKWISE {
            return Err(PlanError::Malformed("front winding"));
        }
        if self.depth_clip_mode > mtl::DEPTH_CLIP_CLAMP {
            return Err(PlanError::Malformed("depth clip mode"));
        }
        match self.fill_mode {
            mtl::FILL_MODE_FILL => Ok(()),
            mtl::FILL_MODE_LINES => Ok(()),
            _ => Err(PlanError::Malformed("fill mode")),
        }
    }
}

/// A viewport as SET_VIEWPORT_SCISSOR carries it (f32 rectangle and depth range).
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct ViewportState {
    pub x: f32,
    pub y: f32,
    pub width: f32,
    pub height: f32,
    pub znear: f32,
    pub zfar: f32,
}

/// The IDVS viewport registers: the scissor box and the two halves of the viewport descriptor.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ViewportRegs {
    pub scissor: u64,
    pub viewport_high: u64,
    pub viewport_low: u64,
}

fn clamp16(v: i64) -> u32 {
    v.clamp(0, 65535) as u32
}

/// Inclusive maximum of a rectangle edge (PanVK: a zero extent keeps max == min).
fn inclusive_max(max: i64, min: i64) -> i64 {
    if max > min {
        max - 1
    } else {
        max
    }
}

/// VIEWPORT and SCISSOR descriptors of prepare_vp (the IDVS branch: the scissor is the scissor rect alone).
/// Packs a Metal scissor rectangle `[x, y, w, h]` into the Mali v14 `SCISSOR_BOX` register word.
pub fn scissor_reg(scissor: [u32; 4]) -> Result<u64, PlanError> {
    let [sx, sy, sw, sh] = scissor.map(i64::from);
    let sc = pack_words(|w| {
        Scissor {
            scissor_minimum_x: clamp16(sx),
            scissor_minimum_y: clamp16(sy),
            scissor_maximum_x: clamp16(inclusive_max(sx + sw, sx)),
            scissor_maximum_y: clamp16(inclusive_max(sy + sh, sy)),
        }
        .pack_into(w)
    })?;
    Ok(pack64(sc[0], sc[1]))
}

pub fn viewport_regs(v: &ViewportState, scissor: [u32; 4]) -> Result<ViewportRegs, PlanError> {
    if !(v.width >= 0.0) || !v.x.is_finite() || !v.y.is_finite() || !v.height.is_finite() {
        return Err(PlanError::Malformed("viewport"));
    }
    let minx = v.x as i64;
    let maxx = (v.x + v.width) as i64;
    // The viewport height may be negative.
    let (y0, y1) = (v.y as i64, (v.y + v.height) as i64);
    let (miny, maxy) = (y0.min(y1), y0.max(y1));
    let vp = pack_words(|w| {
        Viewport {
            min_x: clamp16(minx),
            min_y: clamp16(miny),
            max_x: clamp16(inclusive_max(maxx, minx)),
            max_y: clamp16(inclusive_max(maxy, miny)),
            min_depth: v.znear,
            max_depth: v.zfar,
        }
        .pack_into(w)
    })?;
    let scissor = scissor_reg(scissor)?;
    Ok(ViewportRegs {
        scissor,
        viewport_high: pack64(vp[0], vp[1]),
        viewport_low: pack64(vp[2], vp[3]),
    })
}

/// The per-draw inputs of the DCD flags.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct DcdIn {
    pub polygon: bool,
    pub cull_mode: u32,
    pub front_winding: u32,
    /// Mali occlusion_mode (see [occlusion_mode]).
    pub occlusion: u32,
    /// Bound colour targets read from the tile buffer by the fragment shader.
    pub rt_read: u32,
    /// Colour targets written by the fragment shader (render_target_mask / write_mask).
    pub rt_written: u32,
    /// Depth write or stencil test enabled.
    pub write_zs: bool,
    /// Whether this draw can modify the attached depth or stencil buffer.
    pub updates_zs: bool,
    pub zs_always_passes: bool,
    pub fragment_flags: u32,
    pub no_fragment: bool,
    pub sample_mask: u32,
    /// Multisampled pass (DCD multisample_enable).
    pub multisample: bool,
    /// Alpha-to-coverage pipeline state (DCD alpha_to_coverage; the shader may modify coverage with it).
    pub alpha_to_coverage: bool,
    /// Per-sample shading from the fragment reflection (PanVK panvk_vX_cmd_draw.c: evaluate_per_sample).
    pub evaluate_per_sample: bool,
}

/// The three DCD flag words (IDVS DCD0..DCD2).
pub fn dcd_flags(i: &DcdIn) -> Result<[u32; 3], PlanError> {
    use crate::pipeline::refl;
    let flags = i.fragment_flags;
    let modifies_coverage = i.alpha_to_coverage || flags & (refl::CAN_DISCARD | refl::WRITES_SAMPLE_MASK) != 0;
    let shader_writes_zs = flags & (refl::WRITES_DEPTH | refl::WRITES_STENCIL) != 0;
    let force_early = i.no_fragment || flags & refl::EARLY_FRAGMENT_TESTS != 0;
    // PanVK pan_earlyzs.c, arch 14. The Metal path exposes colour fetch, but
    // does not lower shader reads of the depth/stencil tile buffer.
    let late_kill = !force_early && (shader_writes_zs || flags & refl::WRITES_GLOBAL != 0);
    let late_update = !force_early && (shader_writes_zs || i.alpha_to_coverage
        || (modifies_coverage && (i.updates_zs || i.occlusion != occlusion_mode::DISABLED)));
    let kill = if late_kill {
        pixel_kill::FORCE_LATE
    } else if i.zs_always_passes && !force_early {
        pixel_kill::WEAK_EARLY
    } else {
        pixel_kill::FORCE_EARLY
    };
    let f0 = pack_words(|w| {
        DCDFlags0 {
            // panvk_vX_cmd_draw.c cmd_emit_dcd, no-FS branch.
            allow_forward_pixel_to_kill: i.no_fragment,
            allow_forward_pixel_to_be_killed: i.no_fragment,
            overdraw_alpha0: i.no_fragment,
            overdraw_alpha1: i.no_fragment,
            pixel_kill_operation: kill,
            zs_update_operation: if late_update { pixel_kill::FORCE_LATE } else { pixel_kill::FORCE_EARLY },
            occlusion_query: i.occlusion,
            multisample_enable: i.multisample,
            alpha_to_coverage: i.alpha_to_coverage,
            evaluate_per_sample: i.evaluate_per_sample,
            shader_modifies_coverage: modifies_coverage,
            front_face_ccw: i.front_winding == mtl::WINDING_COUNTER_CLOCKWISE,
            cull_front_face: i.polygon && i.cull_mode == mtl::CULL_FRONT,
            cull_back_face: i.polygon && i.cull_mode == mtl::CULL_BACK,
            scissor_to_bounding_box: true,
            ..Default::default()
        }
        .pack_into(w)
    })?;
    let f1 = pack_words(|w| DCDFlags1 { sample_mask: i.sample_mask, render_target_mask: i.rt_written, ..Default::default() }.pack_into(w))?;
    let f2 = pack_words(|w| {
        DCDFlags2 {
            read_mask: i.rt_read,
            write_mask: i.rt_written,
            no_shader_depth_read: true,
            no_shader_stencil_read: true,
            z_write_or_stencil: !i.no_fragment && i.write_zs,
            hsr_update_operation: if modifies_coverage || late_update {
                hsr_update::LATE
            } else {
                hsr_update::EARLY
            },
            ..Default::default()
        }
        .pack_into(w)
    })?;
    Ok([f0[0], f1[0], f2[0]])
}

/// TILER_FLAGS and TILER_FLAGS2 of a draw (PanVK set_tiler_idvs_flags).
pub fn primitive_flags(
    draw_mode_value: u32, index_type_value: u32, depth_clip: bool, secondary: bool,
    extended_fifo: bool, primitive_id: bool,
) -> Result<(u32, u32), PlanError> {
    let f = pack_words(|w| {
        PrimitiveFlags {
            draw_mode: draw_mode_value,
            index_type: index_type_value,
            primitive_index_enable: primitive_id,
            low_depth_cull: depth_clip,
            high_depth_cull: depth_clip,
            secondary_shader: secondary,
            // Metal indexed strips use an all-ones separator. Without restart
            // IDVS fetches vertex 65535 (or 0xffffffff) at a strip boundary.
            primitive_restart: matches!(draw_mode_value, draw_mode::LINE_STRIP | draw_mode::TRIANGLE_STRIP)
                && matches!(index_type_value, index_type::UINT16 | index_type::UINT32),
            layer_index_enable: false,
            position_fifo_format: if extended_fifo { fifo_format::EXTENDED } else { fifo_format::BASIC },
            ..PrimitiveFlags::default()
        }
        .pack_into(w)
    })?;
    let f2 = pack_words(|w| PrimitiveFlags2 { view_mask: 0, ..PrimitiveFlags2::default() }.pack_into(w))?;
    Ok((f[0], f2[0]))
}

/// The inputs of the tiler context descriptor.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TilerIn {
    /// GPU address of the TILER_HEAP descriptor.
    pub heap_desc: u64,
    pub geometry: u64,
    pub geometry_bytes: u32,
    pub width: u32,
    pub height: u32,
    pub tile_px: u32,
    pub sample_pattern: u32,
}

/// TILER_CONTEXT (get_tiler_desc, single layer). The hierarchy mask is 0, which on v12+ lets the hardware
/// choose the bin hierarchy (PanVK does the same when the bins fit its budget). UNVERIFIED on PLJ110.
pub fn tiler_context(t: &TilerIn) -> Result<[u32; 32], PlanError> {
    let mut w = [0u32; 32];
    TilerContext {
            polygon_list: 0,
            hierarchy_mask: 0,
            sample_pattern: t.sample_pattern,
            // Metal always uses the first vertex of each primitive for [[flat]]
            // interpolation (MSL §5.4.1), unlike Vulkan's last-vertex default.
            first_provoking_vertex: true,
            effective_tile_size: t.tile_px,
            fb_width: t.width,
            fb_height: t.height,
            layer_count: 1,
            heap: t.heap_desc,
            geometry_buffer_size: t.geometry_bytes,
            geometry_buffer: t.geometry,
        ..TilerContext::default()
    }
    .pack_into(&mut w)
    .map_err(|e| PlanError::InvalidArgument(e.field))?;
    Ok(w)
}

/// TILER_HEAP descriptor of the first chunk at base with size bytes (panvk_vX_gpu_queue.c init_tiler: the chunk
/// starts with a 64-byte header, so bottom = base + 64).
pub fn tiler_heap(base: u64, size: u32) -> Result<[u32; 16], PlanError> {
    pack_words(|w| {
        TilerHeap {
            buffer_type: buffer_type::TILER_HEAP,
            size,
            base,
            bottom: base + HEAP_CHUNK_HEADER,
            top: base + u64::from(size),
            ..TilerHeap::default()
        }
        .pack_into(w)
    })
}

/// Header word 0 of chunk i of a heap of `chunks` linked chunks at base: the next chunk's VA with the chunk size
/// in 4 KiB units in the low 12 bits; 0 for the last chunk.
pub fn heap_chunk_link(base: u64, chunk: u64, chunks: u64, i: u64) -> u64 {
    if i + 1 < chunks { (base + (i + 1) * chunk) | (chunk >> 12) } else { 0 }
}

/// One shader stage's IDVS pointers: resource table, FAU, SHADER_PROGRAM and LOCAL_STORAGE.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Stage {
    pub srt: u64,
    pub fau: u64,
    pub spd: u64,
    pub tsd: u64,
}

/// Every IDVS register a draw writes before RUN_IDVS2 (idvs_sr layout).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct IdvsRegs {
    pub vertex: Stage,
    pub fragment: Stage,
    pub tiler_ctx: u64,
    pub scissor: u64,
    pub viewport_high: u64,
    pub viewport_low: u64,
    pub index_buffer: u64,
    pub index_buffer_size: u32,
    pub vary_size: u32,
    pub zsd: u64,
    pub blend_desc: u64,
    pub tiler_flags: u32,
    pub tiler_flags2: u32,
    pub dcd: [u32; 3],
    pub oq: u64,
    pub index_count: u32,
    pub instance_count: u32,
    pub index_offset: u32,
    pub vertex_offset: u32,
    /// IDVS LINE_WIDTH (line draws only); None leaves the register alone.
    pub line_width: Option<u32>,
}

/// Writes the IDVS registers of one draw. INSTANCE_OFFSET is zero: PanVK keeps instance IDs zero-based
/// (base instance is refused by the emitter for direct draws).
pub fn emit_idvs(cs: &mut Cs, r: &IdvsRegs) -> Result<(), PlanError> {
    use idvs_sr as sr;
    cs.words.reserve(44);
    cs.move64(sr::VERTEX_SRT, r.vertex.srt)?;
    cs.move64(sr::FRAGMENT_SRT, r.fragment.srt)?;
    cs.move64(sr::VERTEX_FAU, r.vertex.fau)?;
    cs.move64(sr::FRAGMENT_FAU, r.fragment.fau)?;
    cs.move64(sr::VERTEX_SPD, r.vertex.spd)?;
    cs.move64(sr::FRAGMENT_SPD, r.fragment.spd)?;
    cs.move64(sr::VERTEX_TSD, r.vertex.tsd)?;
    cs.move64(sr::FRAGMENT_TSD, r.fragment.tsd)?;
    cs.move32(sr::GLOBAL_ATTRIBUTE_OFFSET, 0)?;
    cs.move32(sr::INDEX_COUNT, r.index_count)?;
    cs.move32(sr::INSTANCE_COUNT, r.instance_count)?;
    cs.move32(sr::INDEX_OFFSET, r.index_offset)?;
    cs.move32(sr::VERTEX_OFFSET, r.vertex_offset)?;
    cs.move32(sr::INSTANCE_OFFSET, 0)?;
    cs.move64(sr::TILER_CTX, r.tiler_ctx)?;
    cs.move64(sr::SCISSOR_BOX, r.scissor)?;
    cs.move64(sr::VIEWPORT_HIGH, r.viewport_high)?;
    cs.move64(sr::VIEWPORT_LOW, r.viewport_low)?;
    cs.move64(sr::INDEX_BUFFER, r.index_buffer)?;
    cs.move32(sr::INDEX_BUFFER_SIZE, r.index_buffer_size)?;
    cs.move32(sr::VARY_SIZE, r.vary_size)?;
    cs.move64(sr::ZSD, r.zsd)?;
    cs.move64(sr::BLEND_DESC, r.blend_desc)?;
    cs.move32(sr::TILER_FLAGS, r.tiler_flags)?;
    cs.move32(sr::TILER_FLAGS2, r.tiler_flags2)?;
    cs.move32(sr::DCD0, r.dcd[0])?;
    cs.move32(sr::DCD1, r.dcd[1])?;
    cs.move32(sr::DCD2, r.dcd[2])?;
    if let Some(w) = r.line_width {
        cs.move32(sr::LINE_WIDTH, w)?;
    }
    cs.move64(sr::OQ, r.oq)
}

/// Writes only the IDVS registers whose value differs from `prev` (or all registers when `prev` is `None`).
pub fn emit_idvs_diff(cs: &mut Cs, r: &IdvsRegs, prev: Option<&IdvsRegs>) -> Result<(), PlanError> {
    let Some(p) = prev else {
        return emit_idvs(cs, r);
    };
    use idvs_sr as sr;
    if r.vertex.srt != p.vertex.srt { cs.move64(sr::VERTEX_SRT, r.vertex.srt)?; }
    if r.fragment.srt != p.fragment.srt { cs.move64(sr::FRAGMENT_SRT, r.fragment.srt)?; }
    if r.vertex.fau != p.vertex.fau { cs.move64(sr::VERTEX_FAU, r.vertex.fau)?; }
    if r.fragment.fau != p.fragment.fau { cs.move64(sr::FRAGMENT_FAU, r.fragment.fau)?; }
    if r.vertex.spd != p.vertex.spd { cs.move64(sr::VERTEX_SPD, r.vertex.spd)?; }
    if r.fragment.spd != p.fragment.spd { cs.move64(sr::FRAGMENT_SPD, r.fragment.spd)?; }
    if r.vertex.tsd != p.vertex.tsd { cs.move64(sr::VERTEX_TSD, r.vertex.tsd)?; }
    if r.fragment.tsd != p.fragment.tsd { cs.move64(sr::FRAGMENT_TSD, r.fragment.tsd)?; }
    if r.index_count != p.index_count { cs.move32(sr::INDEX_COUNT, r.index_count)?; }
    if r.instance_count != p.instance_count { cs.move32(sr::INSTANCE_COUNT, r.instance_count)?; }
    if r.index_offset != p.index_offset { cs.move32(sr::INDEX_OFFSET, r.index_offset)?; }
    if r.vertex_offset != p.vertex_offset { cs.move32(sr::VERTEX_OFFSET, r.vertex_offset)?; }
    if r.tiler_ctx != p.tiler_ctx { cs.move64(sr::TILER_CTX, r.tiler_ctx)?; }
    if r.scissor != p.scissor { cs.move64(sr::SCISSOR_BOX, r.scissor)?; }
    if r.viewport_high != p.viewport_high { cs.move64(sr::VIEWPORT_HIGH, r.viewport_high)?; }
    if r.viewport_low != p.viewport_low { cs.move64(sr::VIEWPORT_LOW, r.viewport_low)?; }
    if r.index_buffer != p.index_buffer { cs.move64(sr::INDEX_BUFFER, r.index_buffer)?; }
    if r.index_buffer_size != p.index_buffer_size { cs.move32(sr::INDEX_BUFFER_SIZE, r.index_buffer_size)?; }
    if r.vary_size != p.vary_size { cs.move32(sr::VARY_SIZE, r.vary_size)?; }
    if r.zsd != p.zsd { cs.move64(sr::ZSD, r.zsd)?; }
    if r.blend_desc != p.blend_desc { cs.move64(sr::BLEND_DESC, r.blend_desc)?; }
    if r.tiler_flags != p.tiler_flags { cs.move32(sr::TILER_FLAGS, r.tiler_flags)?; }
    if r.tiler_flags2 != p.tiler_flags2 { cs.move32(sr::TILER_FLAGS2, r.tiler_flags2)?; }
    if r.dcd[0] != p.dcd[0] { cs.move32(sr::DCD0, r.dcd[0])?; }
    if r.dcd[1] != p.dcd[1] { cs.move32(sr::DCD1, r.dcd[1])?; }
    if r.dcd[2] != p.dcd[2] { cs.move32(sr::DCD2, r.dcd[2])?; }
    if let Some(w) = r.line_width {
        if p.line_width != Some(w) {
            cs.move32(sr::LINE_WIDTH, w)?;
        }
    }
    if r.oq != p.oq { cs.move64(sr::OQ, r.oq)?; }
    Ok(())
}

/// Pack a blend constant for a target (panvk pan_pack_blend_constant): the UNORM of the channel size,
/// shifted to the top of 16 bits, truncated like Mesa's float-to-uint16 store.
pub fn pack_constant(value: f64, chan_bits: u32) -> Result<u32, PlanError> {
    if chan_bits == 0 || chan_bits > 16 {
        return Err(PlanError::Unsupported("blend constant channel size"));
    }
    let factor = ((((1u32 << chan_bits) - 1) << (16 - chan_bits)) as f32) as f64;
    let v = if value.is_finite() { ((value as f32) * (factor as f32)) as f64 } else { 0.0 };
    Ok(v.clamp(0.0, 65535.0) as u32)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn primitive_and_index_translation() {
        assert_eq!(draw_mode(prim::TRIANGLE_STRIP).unwrap(), draw_mode::TRIANGLE_STRIP);
        assert_eq!(draw_mode(prim::POINT).unwrap(), draw_mode::POINTS);
        assert!(draw_mode(9).is_err());
        assert_eq!(index_type(mtl::INDEX_UINT16).unwrap(), (index_type::UINT16, 2));
        assert_eq!(index_type(mtl::INDEX_UINT32).unwrap(), (index_type::UINT32, 4));
        assert!(matches!(occlusion_mode(mtl::VISIBILITY_BOOLEAN), Err(PlanError::Unsupported(_))));
        assert_eq!(occlusion_mode(mtl::VISIBILITY_COUNTING).unwrap(), occlusion_mode::COUNTER);
    }

    #[test]
    fn raster_accepts_line_fill_and_wireframe_lists_triangle_edges() {
        assert!(RasterState::default().check().is_ok());
        let lines = RasterState { fill_mode: mtl::FILL_MODE_LINES, ..Default::default() };
        assert!(lines.check().is_ok());
        assert!(RasterState { fill_mode: 7, ..Default::default() }.check().is_err());
        assert_eq!(wireframe_indices(prim::TRIANGLE, &[0, 1, 2, 2, 3, 0]), vec![0, 1, 1, 2, 2, 0, 2, 3, 3, 0, 0, 2]);
        assert_eq!(wireframe_indices(prim::TRIANGLE_STRIP, &[5, 6, 7, 8]), vec![5, 6, 6, 7, 7, 5, 6, 7, 7, 8, 8, 6]);
        assert!(wireframe_indices(prim::TRIANGLE, &[0, 1]).is_empty(), "an incomplete triangle is dropped");
        assert!(wireframe_indices(prim::TRIANGLE_STRIP, &[0, 1]).is_empty());
        assert!(is_line(prim::LINE_STRIP) && !is_line(prim::TRIANGLE));
    }

    #[test]
    fn viewport_and_scissor_registers_match_the_packers() {
        let v = ViewportState { x: 0.0, y: 0.0, width: 64.0, height: 48.0, znear: 0.0, zfar: 1.0 };
        let r = viewport_regs(&v, [0, 0, 64, 48]).unwrap();
        // Inclusive maxima: viewport (63, 47), scissor (63, 47).
        let mut vw = [0u32; 16];
        Viewport { min_x: 0, min_y: 0, max_x: 63, max_y: 47, min_depth: 0.0, max_depth: 1.0 }.pack_into(&mut vw).unwrap();
        assert_eq!(r.viewport_high, pack64(vw[0], vw[1]));
        assert_eq!(r.viewport_low, pack64(vw[2], vw[3]));
        assert_eq!(f32::from_bits(vw[3]), 1.0, "zfar is the high word of the low half");
        let mut sw = [0u32; 16];
        Scissor { scissor_minimum_x: 0, scissor_minimum_y: 0, scissor_maximum_x: 63, scissor_maximum_y: 47 }.pack_into(&mut sw).unwrap();
        assert_eq!(r.scissor, pack64(sw[0], sw[1]));
    }

    #[test]
    fn dcd_flags_follow_the_polygon_and_target_inputs() {
        let mut want = [0u32; 16];
        DCDFlags0 { pixel_kill_operation: pixel_kill::FORCE_EARLY, zs_update_operation: pixel_kill::FORCE_EARLY, scissor_to_bounding_box: true, cull_back_face: true, ..Default::default() }
            .pack_into(&mut want)
            .unwrap();
        let back = dcd_flags(&DcdIn { polygon: true, cull_mode: mtl::CULL_BACK, rt_written: 1, ..Default::default() }).unwrap();
        assert_eq!(back[0], want[0]);
        let mut f1 = [0u32; 16];
        DCDFlags1 { render_target_mask: 1, ..Default::default() }.pack_into(&mut f1).unwrap();
        assert_eq!(back[1], f1[0], "render_target_mask is target 0");
        let mut f2 = [0u32; 16];
        DCDFlags2 { write_mask: 1, no_shader_depth_read: true, no_shader_stencil_read: true, ..Default::default() }.pack_into(&mut f2).unwrap();
        assert_eq!(back[2], f2[0], "write_mask is target 0");
        // Points and lines are never culled by the DCD (PanVK clears the cull bits for non-polygons).
        let pts = dcd_flags(&DcdIn { polygon: false, cull_mode: mtl::CULL_BACK, ..Default::default() }).unwrap();
        assert_eq!(pts[0], dcd_flags(&DcdIn::default()).unwrap()[0]);
    }

    #[test]
    fn early_zs_and_coverage_follow_fragment_reflection() {
        use crate::pipeline::refl;
        use pixel_kill::{FORCE_EARLY, FORCE_LATE, WEAK_EARLY};
        let baseline = DcdIn { zs_always_passes: true, ..Default::default() };
        for (input, kill, update, changes_coverage) in [
            (baseline, WEAK_EARLY, FORCE_EARLY, false),
            (DcdIn { zs_always_passes: false, ..baseline }, FORCE_EARLY, FORCE_EARLY, false),
            (DcdIn { fragment_flags: refl::CAN_DISCARD, ..baseline }, WEAK_EARLY, FORCE_EARLY, true),
            (DcdIn { fragment_flags: refl::CAN_DISCARD, occlusion: occlusion_mode::COUNTER, ..baseline }, WEAK_EARLY, FORCE_LATE, true),
            (DcdIn { fragment_flags: refl::WRITES_SAMPLE_MASK, updates_zs: true, ..baseline }, WEAK_EARLY, FORCE_LATE, true),
            (DcdIn { fragment_flags: refl::WRITES_DEPTH, ..baseline }, FORCE_LATE, FORCE_LATE, false),
            (DcdIn { fragment_flags: refl::WRITES_GLOBAL, ..baseline }, FORCE_LATE, FORCE_EARLY, false),
            (DcdIn { fragment_flags: refl::WRITES_GLOBAL | refl::EARLY_FRAGMENT_TESTS, ..baseline }, FORCE_EARLY, FORCE_EARLY, false),
            (DcdIn { alpha_to_coverage: true, multisample: true, ..baseline }, WEAK_EARLY, FORCE_LATE, true),
        ] {
            let [dcd0, _, dcd2] = dcd_flags(&input).unwrap();
            assert_eq!((dcd0 >> 2) & 3, kill, "{input:?}");
            assert_eq!((dcd0 >> 4) & 3, update, "{input:?}");
            assert_eq!(dcd0 & (1 << 20) != 0, changes_coverage, "{input:?}");
            assert_eq!(dcd2 & (1 << 30) != 0, changes_coverage || update == FORCE_LATE, "{input:?}");
        }
    }

    #[test]
    fn blend_constant_packing_is_unorm_top_aligned() {
        // RGBA8: a unit value is 255 << 8 (the 8 bits sit in the top byte of 16).
        assert_eq!(pack_constant(1.0, 8).unwrap(), 0xff00);
        assert_eq!(pack_constant(0.0, 8).unwrap(), 0);
        assert_eq!(pack_constant(f64::NAN, 8).unwrap(), 0);
        assert_eq!(pack_constant(2.0, 8).unwrap(), 0xffff);
        assert!(pack_constant(1.0, 32).is_err());
    }

    #[test]
    fn tiler_descriptors_pack() {
        let heap = tiler_heap(0x1000_0000, HEAP_CHUNK_BYTES as u32).unwrap();
        let mut w = [0u32; 16];
        TilerHeap { buffer_type: buffer_type::TILER_HEAP, size: HEAP_CHUNK_BYTES as u32, base: 0x1000_0000, bottom: 0x1000_0040, top: 0x1000_0000 + HEAP_CHUNK_BYTES, ..TilerHeap::default() }
            .pack_into(&mut w)
            .unwrap();
        assert_eq!(heap, w);
        let ctx = tiler_context(&TilerIn { heap_desc: 0x2000, geometry: 0x3000, geometry_bytes: 4096, width: 64, height: 48, tile_px: 1024, sample_pattern: sample_pattern::SINGLE_SAMPLED }).unwrap();
        let mut c = [0u32; 32];
        TilerContext { heap: 0x2000, geometry_buffer: 0x3000, geometry_buffer_size: 4096, fb_width: 64, fb_height: 48, effective_tile_size: 1024, layer_count: 1, first_provoking_vertex: true, ..TilerContext::default() }
            .pack_into(&mut c)
            .unwrap();
        assert_eq!(ctx, c);
    }
}

#[test]
fn indexed_strip_restart_bit() {
    for mode in [draw_mode::TRIANGLE_STRIP, draw_mode::LINE_STRIP, draw_mode::TRIANGLES, draw_mode::LINES, draw_mode::POINTS] {
        for ty in [index_type::NONE, index_type::UINT16, index_type::UINT32] {
            let (flags, _) = primitive_flags(mode, ty, true, true, false, false).unwrap();
            let strip = mode == draw_mode::TRIANGLE_STRIP || mode == draw_mode::LINE_STRIP;
            assert_eq!(flags & (1 << 19) != 0, strip && ty != index_type::NONE);
            assert_eq!(flags & 15, mode);
            assert_eq!((flags >> 8) & 7, ty);
        }
    }
}

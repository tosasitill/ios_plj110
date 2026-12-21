// SPDX-License-Identifier: MIT
//! Plan-level tests of the render pass lowering (no draws): a mock resolver supplies the attachment
//! views, the fragment stream is checked against the FRAGMENT registers and the framebuffer
//! descriptor bytes in the upload image are checked against the generated v14 packers.

use crate::emit::VaryingAttr;
use super::*;
use crate::batch::{BatchBuilder, BatchView};
use crate::csf;
use crate::desc::{mtl, TextureViewDesc, DESC_BYTES};
use crate::render;
use crate::dispatch::ComputeProps;
use crate::draw as dr;
use crate::formats;
use crate::mali_v14::enums::{block_format, cs_opcode, fragment_sr as sr, idvs_sr, msaa, zs_format};
use crate::pipeline::{self, BlendTarget};
use crate::mali_v14::*;
use crate::render::{load, store};
use crate::mali_v14::enums::pre_post_frame_shader_mode as mode;
use crate::resource::TextureDesc;

use plj110nm_schema::plj110nm_image_layout;

const UP_BASE: u64 = 0x8000_0000;
const UP_CAP: u64 = 1 << 20;
const COLOR_VA: u64 = 0x6000_0000;
const DEPTH_VA: u64 = 0x7000_0000;
const BGRA8: u32 = 80;
const DEPTH32: u32 = 252;
const PRELOAD_COLOR_SPD: u64 = 0x1_7000;
/// Bytes of one DRAW descriptor (the frame shader DCD array slot).
const DRAW_DESC: usize = 128;
const PRELOAD_ZS_SPD: u64 = 0x1_7100;
const PRELOAD_MRT_SPD: u64 = 0x1_7200;
const RESOLVE_SPD: u64 = 0x1_7300;
const STENCIL8: u32 = 253;

fn as_bytes<T>(t: &T) -> Vec<u8> {
    // SAFETY: the payload types are repr(C) plain data; the bytes are copied out.
    unsafe { core::slice::from_raw_parts(t as *const T as *const u8, core::mem::size_of::<T>()) }.to_vec()
}

fn view(format: u32, pixel: u32, layout: u16) -> TextureViewDesc {
    TextureViewDesc {
        texture: TextureDesc { format, width: 64, height: 48, depth: 1, layers: 1, levels: 1, samples: 1, layout, row_stride: 0 },
        byte_offset: 0,
        pixel_format: pixel,
        texture_type: mtl::TEXTURE_TYPE_2D,
        base_level: 0,
        level_count: 1,
        base_layer: 0,
        layer_count: 1,
        swizzle: [2, 3, 4, 5],
        usage: mtl::USAGE_RENDER_TARGET,
    }
}

struct Mock {
    cpipes: Vec<(u64, ComputeShader)>,
    scratch_calls: u32,
    scratch_requests: Vec<(u64, u64)>,
    persistent_heap: Option<u64>,
    persistent_heap_ready: bool,
    preload_tls: u32,
    preload_sysvals: Vec<SysvalSlot>,
    props: ComputeProps,
    images: Vec<(u64, ImageView)>,
    buffers: Vec<(u64, GpuRange)>,
    /// Contents of resources read at lowering (index buffers of the line-fill expansion).
    index_data: Vec<(u64, Vec<u8>)>,
    pipes: Vec<(u64, RenderPipeline)>,
    dss: Vec<(u64, DepthStencilDesc)>,
}

/// A render stage with no sysvals: `textures` and `samplers` entries in its resource tables.
fn render_shader(spd_va: u64, textures: u32, samplers: u32) -> ComputeShader {
    ComputeShader {
        spd_va,
        work_reg_count: 16,
        local_size: [1, 1, 1],
        tls_size: 0,
        wls_size: 0,
        fau_words: 64,
        fau_const_offset: 0,
        fau_consts: Vec::new(),
        sysvals: Vec::new(),
        texture_table: 2,
        texture_count: textures,
        sampler_table: 3,
        sampler_count: samplers,
        inline_samplers: Vec::new(),
        image_write_entry: 1,
    }
}

/// Pipeline 5: triangle, one BGRA8 target with alpha blending. Pipeline 9: no fragment stage.
fn pipelines() -> Vec<(u64, RenderPipeline)> {
    let blend = pipeline::blend_state(
        &BlendTarget {
            pixel_format: BGRA8,
            write_mask: 0xf,
            blend_enabled: true,
            rgb_op: pipeline::mtl::blend_operation::ADD,
            alpha_op: pipeline::mtl::blend_operation::ADD,
            src_rgb: pipeline::mtl::blend_factor::SOURCE_ALPHA,
            dst_rgb: pipeline::mtl::blend_factor::ONE_MINUS_SOURCE_ALPHA,
            src_alpha: pipeline::mtl::blend_factor::ONE,
            dst_alpha: pipeline::mtl::blend_factor::ONE_MINUS_SOURCE_ALPHA,
        },
        formats::lookup(BGRA8),
        0,
    )
    .unwrap();
    let vertex = GfxShader { sh: render_shader(0x1_1000, 0, 0), points_spd_va: 0x1_1800, varying_size: 16, secondary: false, ld_var: false, blend_descriptors: false, fb_fetch_mask: 0, color_outputs: 0, flags: 0, varyings: Vec::new() };
    let fragment = GfxShader { sh: render_shader(0x1_3000, 1, 1), points_spd_va: 0, varying_size: 0, secondary: false, ld_var: false, blend_descriptors: false, fb_fetch_mask: 0, color_outputs: 1, flags: 0, varyings: Vec::new() };
    vec![
        (5, RenderPipeline { vertex: vertex.clone(), fragment: Some(fragment), targets: vec![(BGRA8, blend)], sample_count: 1, rasterization_enabled: true, sample_shading: false, alpha_to_coverage: false, alpha_to_one: false }),
        (9, RenderPipeline { vertex, fragment: None, targets: Vec::new(), sample_count: 1, rasterization_enabled: true, sample_shading: false, alpha_to_coverage: false, alpha_to_one: false }),
    ]
}

/// Pipelines 11-14: a vertex shader with a secondary (varying) IDVS section; the same with a fragment shader that
/// loads varyings through descriptors (LD_VAR) at the vertex stage's offsets (13); the same with a varying the vertex
/// stage does not write (14, refused); a vertex shader that reads the draw sysvals.
fn extra_pipelines() -> Vec<(u64, RenderPipeline)> {
    let targets = pipelines()[0].1.targets.clone();
    let fragment = || GfxShader { sh: render_shader(0x1_3000, 1, 1), points_spd_va: 0, varying_size: 0, secondary: false, ld_var: false, blend_descriptors: false, fb_fetch_mask: 0, color_outputs: 1, flags: 0, varyings: Vec::new() };
    let ld_var = |varyings: Vec<VaryingAttr>| GfxShader { sh: render_shader(0x1_3000, 1, 1), points_spd_va: 0, varying_size: 0, secondary: false, ld_var: true, blend_descriptors: false, fb_fetch_mask: 0, color_outputs: 1, flags: 0, varyings };
    let varying = GfxShader { sh: render_shader(0x1_1000, 0, 0), points_spd_va: 0x1_1800, varying_size: 32, secondary: true, ld_var: false, blend_descriptors: false, fb_fetch_mask: 0, color_outputs: 0, flags: 0, varyings: Vec::new() };
    let mut sh = render_shader(0x1_1000, 0, 0);
    sh.fau_words = 160;
    sh.sysvals = vec![
        SysvalSlot { id: 3, fau_offset: 512 + 48, size: 4 },
        SysvalSlot { id: 4, fau_offset: 512 + 52, size: 4 },
        SysvalSlot { id: 5, fau_offset: 512 + 56, size: 4 },
        SysvalSlot { id: 6, fau_offset: 512 + 60, size: 4 },
    ];
    let sysvals = GfxShader { sh, points_spd_va: 0x1_1800, varying_size: 16, secondary: false, ld_var: false, blend_descriptors: false, fb_fetch_mask: 0, color_outputs: 0, flags: 0, varyings: Vec::new() };
    // Pipeline 13: an RGBA32Float input at offset 0 and an RGBA16Float input at offset 16 (index 2).
    let linked = vec![
        VaryingAttr { index: 0, format: 24, offset: 0, noperspective: false },
        VaryingAttr { index: 2, format: 56, offset: 16, noperspective: true },
    ];
    let unwritten = vec![VaryingAttr { index: 0, format: 24, offset: -1, noperspective: false }];
    let pipe = |vertex, fragment| RenderPipeline { vertex, fragment: Some(fragment), targets: targets.clone(), sample_count: 1, rasterization_enabled: true, sample_shading: false, alpha_to_coverage: false, alpha_to_one: false };
    // Pipeline 15: a MIN blend (a blend shader, PanVK blend_needs_shader) on the BGRA8 target, its fragment compiled with
    // PLJ110NMC_FLAG_BLEND_DESCRIPTORS; the blend shader's code is at 0x1_2000.
    let bgra = targets[0].0;
    let min = pipeline::BlendTarget {
        pixel_format: bgra,
        write_mask: pipeline::mtl::color_write_mask::ALL,
        blend_enabled: true,
        rgb_op: pipeline::mtl::blend_operation::MIN,
        alpha_op: pipeline::mtl::blend_operation::MIN,
        src_rgb: pipeline::mtl::blend_factor::ONE,
        dst_rgb: pipeline::mtl::blend_factor::ONE,
        src_alpha: pipeline::mtl::blend_factor::ONE,
        dst_alpha: pipeline::mtl::blend_factor::ONE,
    };
    let min_state = pipeline::with_blend_shader(&pipeline::blend_state(&min, crate::formats::lookup(bgra), 0).unwrap(), 0x1_2000).unwrap();
    let shader_fs = GfxShader { sh: render_shader(0x1_3000, 1, 1), points_spd_va: 0, varying_size: 0, secondary: false, ld_var: false, blend_descriptors: true, fb_fetch_mask: 0, color_outputs: 1, flags: 0, varyings: Vec::new() };
    vec![
        (15, RenderPipeline { vertex: varying.clone(), fragment: Some(shader_fs), targets: vec![(bgra, min_state)], sample_count: 1, rasterization_enabled: true, sample_shading: false, alpha_to_coverage: false, alpha_to_one: false }),
        (11, pipe(varying.clone(), fragment())),
        (12, pipe(sysvals, fragment())),
        (13, pipe(varying.clone(), ld_var(linked))),
        (14, pipe(varying, ld_var(unwritten))),
    ]
}

/// A one-thread compute shader (pipeline 3 of the mock).
fn compute_shader() -> ComputeShader {
    ComputeShader {
        spd_va: 0x1_5000,
        work_reg_count: 16,
        local_size: [1, 1, 1],
        tls_size: 0,
        wls_size: 0,
        fau_words: 64,
        fau_const_offset: 0,
        fau_consts: Vec::new(),
        sysvals: Vec::new(),
        texture_table: 2,
        texture_count: 0,
        sampler_table: 3,
        sampler_count: 0,
        inline_samplers: Vec::new(),
        image_write_entry: 1,
    }
}

impl Mock {
    fn new() -> Self {
        Self {
            images: vec![
                (30, ImageView { desc: view(BGRA8, BGRA8, plj110nm_image_layout::LINEAR), resource_va: COLOR_VA }),
                (31, ImageView { desc: view(DEPTH32, DEPTH32, plj110nm_image_layout::LINEAR), resource_va: DEPTH_VA }),
                (33, ImageView { desc: view(STENCIL8, STENCIL8, plj110nm_image_layout::LINEAR), resource_va: DEPTH_VA + 0x4_0000 }),
                (32, ImageView { desc: view(BGRA8, BGRA8, plj110nm_image_layout::U_INTERLEAVED_16X16), resource_va: COLOR_VA + 0x10_0000 }),
                (34, ImageView { desc: view(DEPTH32, DEPTH32, plj110nm_image_layout::LINEAR), resource_va: DEPTH_VA + 0x8_0000 }),
            ],
            buffers: vec![(7, GpuRange { va: 0x2000_0000, bytes: 4096 })],
            pipes: {
                let mut p = pipelines();
                p.extend(extra_pipelines());
                p
            },
            cpipes: vec![(3, compute_shader())],
            scratch_calls: 0,
            scratch_requests: Vec::new(),
            persistent_heap: None,
            persistent_heap_ready: false,
            preload_tls: 0,
            preload_sysvals: Vec::new(),
            props: ComputeProps::unverified(4),
            index_data: vec![(7, [0u16, 1, 2, 2, 3, 0].iter().flat_map(|v| v.to_le_bytes()).collect())],
            dss: vec![(6, DepthStencilDesc { depth_compare: mtl::COMPARE_ALWAYS, depth_write: false, stencil_enabled: false, front: Default::default(), back: Default::default() })],
        }
    }
}

impl Resolver for Mock {
    fn compute_pipeline(&mut self, h: u64) -> Result<ComputeShader, PlanError> {
        self.cpipes.iter().find(|p| p.0 == h).map(|p| p.1.clone()).ok_or(PlanError::Malformed("unknown compute pipeline"))
    }
    fn buffer(&mut self, t: PLJ110NmResourceToken) -> Result<GpuRange, PlanError> {
        self.buffers.iter().find(|b| b.0 == t.id).map(|b| b.1).ok_or(PlanError::Malformed("unknown resource"))
    }
    fn read_buffer(&mut self, t: PLJ110NmResourceToken, offset: u64, len: u64) -> Result<Vec<u8>, PlanError> {
        let data = self.index_data.iter().find(|d| d.0 == t.id).ok_or(PlanError::Malformed("no contents for resource"))?;
        let end = offset.checked_add(len).ok_or(PlanError::Malformed("read range"))?;
        data.1.get(offset as usize..end as usize).map(<[u8]>::to_vec).ok_or(PlanError::Malformed("read outside the test contents"))
    }
    fn image(&mut self, v: u64) -> Result<ImageView, PlanError> {
        self.images.iter().find(|i| i.0 == v).map(|i| i.1.clone()).ok_or(PlanError::Malformed("unknown view"))
    }
    fn sampler(&mut self, _: u64) -> Result<[u8; DESC_BYTES], PlanError> {
        Ok([0x5a; DESC_BYTES])
    }
    fn render_pipeline(&mut self, h: u64) -> Result<RenderPipeline, PlanError> {
        self.pipes.iter().find(|p| p.0 == h).map(|p| p.1.clone()).ok_or(PlanError::Malformed("unknown pipeline"))
    }
    fn depth_stencil(&mut self, h: u64) -> Result<DepthStencilDesc, PlanError> {
        self.dss.iter().find(|d| d.0 == h).map(|d| d.1).ok_or(PlanError::Malformed("unknown depth/stencil state"))
    }
    fn dummy_sampler(&mut self) -> Result<[u8; DESC_BYTES], PlanError> {
        Ok([0; DESC_BYTES])
    }
    fn linear_sampler(&mut self) -> Result<[u8; DESC_BYTES], PlanError> {
        Ok([0; DESC_BYTES])
    }
    fn meta_shader(&mut self, kind: u32, _: u32, _: u32, _: u32) -> Result<ComputeShader, PlanError> {
        let texture_count = if matches!(kind, META_COPY_BUFFER_TO_IMAGE | META_COPY_IMAGE_TO_BUFFER | META_COPY_IMAGE) { 2 } else { 0 };
        Ok(ComputeShader { local_size: [64, 1, 1], texture_count, texture_table: 1, ..compute_shader() })
    }
    /// Mock preload shaders: the colour one reads one texture, the depth/stencil one two (texture 0 depth, 1 stencil).
    fn preload_shader(&mut self, kind: u32, _: u32, _: u32) -> Result<GfxShader, PlanError> {
        let (spd_va, texture_count) = match kind {
            META_PRELOAD_COLOR => (PRELOAD_COLOR_SPD, 1),
            META_RESOLVE_COLOR => (RESOLVE_SPD, 1),
            _ => (PRELOAD_ZS_SPD, 2),
        };
        let sh = ComputeShader {
            spd_va,
            work_reg_count: 16,
            tls_size: self.preload_tls,
            sysvals: self.preload_sysvals.clone(),
            texture_count,
            texture_table: 1,
            sampler_count: 0,
            ..compute_shader()
        };
        Ok(GfxShader { sh, points_spd_va: 0, varying_size: 0, secondary: false, ld_var: false, blend_descriptors: false, fb_fetch_mask: 0, color_outputs: 1, flags: 0, varyings: Vec::new() })
    }
    /// Mock multi-output colour preload: one texture per loaded output.
    fn preload_color_mrt(&mut self, key: &PreloadColorKey) -> Result<GfxShader, PlanError> {
        let sh = ComputeShader {
            spd_va: PRELOAD_MRT_SPD,
            work_reg_count: 16,
            tls_size: self.preload_tls,
            sysvals: self.preload_sysvals.clone(),
            texture_count: key.loaded_mask.count_ones(),
            texture_table: 1,
            sampler_count: 0,
            ..compute_shader()
        };
        Ok(GfxShader { sh, points_spd_va: 0, varying_size: 0, secondary: false, ld_var: false, blend_descriptors: false, fb_fetch_mask: 0, color_outputs: 1, flags: 0, varyings: Vec::new() })
    }
    fn props(&self) -> ComputeProps {
        self.props
    }
    fn render_heap(&mut self, _: u64) -> Result<Option<u64>, PlanError> {
        Ok(self.persistent_heap)
    }
    fn render_heap_ready(&self) -> bool {
        self.persistent_heap_ready
    }
    fn scratch(&mut self, bytes: u64, align: u64) -> Result<u64, PlanError> {
        self.scratch_calls += 1;
        self.scratch_requests.push((bytes, align));
        Ok(0x5000_0000)
    }
}

fn attachment(view: u64, load: u32, store: u32, clear: [f64; 4]) -> PLJ110NmAttachment {
    PLJ110NmAttachment { view, load_action: load, store_action: store, clear, ..Default::default() }
}

/// A clear-only pass: BGRA8 colour cleared to (1,0,0,1) and Depth32Float cleared to 1.0.
fn clear_pass() -> PLJ110NmRenderPassPayload {
    let mut p = PLJ110NmRenderPassPayload { width: 64, height: 48, sample_count: 1, color_count: 1, flags: 1, ..Default::default() };
    p.color[0] = attachment(30, load::CLEAR, store::STORE, [1.0, 0.0, 0.0, 1.0]);
    p.depth = attachment(31, load::CLEAR, store::STORE, [1.0, 0.0, 0.0, 0.0]);
    p
}

fn batch(cmds: &[(u16, Vec<u8>)]) -> Vec<u8> {
    let mut b = BatchBuilder::new();
    for (op, payload) in cmds {
        b.push_recorded(*op, 0, 0, payload).unwrap();
    }
    b.finish(1, 1, 0).unwrap()
}

fn pass_cmds(p: &PLJ110NmRenderPassPayload) -> Vec<(u16, Vec<u8>)> {
    vec![(plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(p)), (plj110nm_opcode::END_RENDER_PASS, Vec::new())]
}

fn run(cmds: &[(u16, Vec<u8>)]) -> Result<Emitted, PlanError> {
    let bytes = batch(cmds);
    let view = BatchView::parse(&bytes)?;
    let mut m = Mock::new();
    let mut up = Upload::new(UP_BASE, UP_CAP);
    emit_with(&view, &mut m, &mut up)
}

/// The value written to a FRAGMENT register by the stream (MOVE32 or MOVE48 of that register).
fn written(words: &[u64], reg: u32) -> Option<u64> {
    words.iter().find_map(|w| {
        let r = ((w >> 48) & 0xff) as u32;
        if r != reg {
            return None;
        }
        match (w >> 56) as u8 {
            x if x == (csf::move32(0, 0) >> 56) as u8 => Some(w & 0xffff_ffff),
            x if x == (csf::move48(0, 0) >> 56) as u8 => Some(w & 0xffff_ffff_ffff),
            _ => None,
        }
    })
}


// ---- draws inside a render pass (plan level) ----

const SCRATCH_HEAP: u64 = 0x5000_0000;

fn direct(primitive: u32, vertex_count: u32) -> (u16, Vec<u8>) {
    (plj110nm_opcode::DRAW, as_bytes(&PLJ110NmDrawPayload { primitive, vertex_start: 0, vertex_count, instance_count: 1, base_instance: 0, reserved: 0 }))
}

/// A pass body with the triangle state set (pipeline, viewport, raster, depth/stencil, blend constant,
/// depth bias, the vertex buffer, a fragment texture and sampler) around `body`.
fn frame(pipe: u64, pass: PLJ110NmRenderPassPayload, body: Vec<(u16, Vec<u8>)>) -> Vec<(u16, Vec<u8>)> {
    let vp = PLJ110NmViewportScissorPayload {
        viewport: [0.0, 0.0, 64.0, 48.0, 0.0, 1.0],
        scissor: [0, 0, 64, 48],
        flags: plj110nm_viewport_scissor_flags::VIEWPORT_VALID | plj110nm_viewport_scissor_flags::SCISSOR_VALID,
        reserved: 0,
    };
    let mut c = vec![
        (plj110nm_opcode::BIND_RENDER_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: pipe })),
        (plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&pass)),
        (plj110nm_opcode::SET_VIEWPORT_SCISSOR, as_bytes(&vp)),
        (plj110nm_opcode::SET_RASTER, as_bytes(&PLJ110NmRasterPayload { cull_mode: 0, front_winding: 1, fill_mode: 0, depth_clip_mode: 0 })),
        (plj110nm_opcode::SET_DEPTH_STENCIL_STATE, as_bytes(&PLJ110NmDepthStencilPayload { state: 6, front_ref: 0, back_ref: 0 })),
        (plj110nm_opcode::SET_BLEND_COLOR, as_bytes(&PLJ110NmBlendColorPayload { rgba: [0.0; 4] })),
        (plj110nm_opcode::SET_SAMPLE_MASK, as_bytes(&PLJ110NmSampleMaskPayload { mask: 0xf })),
        (plj110nm_opcode::SET_DEPTH_BIAS, as_bytes(&PLJ110NmDepthBiasPayload::default())),
        (plj110nm_opcode::SET_BINDINGS, as_bytes(&PLJ110NmBindPayload { stage: plj110nm_bind_stage::VERTEX, kind: plj110nm_bind_kind::BUFFER, index: 0, resource: tok(7), ..Default::default() })),
        (plj110nm_opcode::SET_BINDINGS, as_bytes(&PLJ110NmBindPayload { stage: plj110nm_bind_stage::FRAGMENT, kind: plj110nm_bind_kind::TEXTURE, index: 0, handle: 30, ..Default::default() })),
        (plj110nm_opcode::SET_BINDINGS, as_bytes(&PLJ110NmBindPayload { stage: plj110nm_bind_stage::FRAGMENT, kind: plj110nm_bind_kind::SAMPLER, index: 0, handle: 40, lod_min: f32::NAN, lod_max: f32::NAN, ..Default::default() })),
    ];
    c.extend(body);
    c.push((plj110nm_opcode::END_RENDER_PASS, Vec::new()));
    c
}

/// The 64-bit value of a register pair written by MOVE48 (one register) or MOVE32 (a pair).
fn reg64(words: &[u64], reg: u32) -> Option<u64> {
    let lo = written(words, reg)?;
    let is48 = words.iter().any(|w| ((w >> 48) & 0xff) as u32 == reg && (w >> 56) as u8 == (csf::move48(0, 0) >> 56) as u8);
    Some(if is48 { lo } else { lo | (written(words, reg + 1).unwrap_or(0) << 32) })
}

/// The live vertex and fragment FAU addresses at each RUN_IDVS2 in the stream.
fn draw_fau_addresses(e: &Emitted) -> Vec<(u64, u64)> {
    let mut regs = [0u32; 96];
    let mut out = Vec::new();
    for &w in e.stream.words() {
        let op = (w >> 56) as u32;
        let reg = ((w >> 48) & 0xff) as usize;
        if op == cs_opcode::MOVE32 && reg < regs.len() {
            regs[reg] = w as u32;
        } else if op == cs_opcode::MOVE48 && reg + 1 < regs.len() {
            regs[reg] = w as u32;
            regs[reg + 1] = ((w >> 32) & 0xffff) as u32;
        } else if op == cs_opcode::RUN_IDVS2 {
            let pair = |r: usize| u64::from(regs[r]) | (u64::from(regs[r + 1]) << 32);
            out.push((pair(idvs_sr::VERTEX_FAU as usize), pair(idvs_sr::FRAGMENT_FAU as usize)));
        }
    }
    out
}

/// The draw part of a vertex/tiler stream: what follows the pass's heap setup (header stores + HEAP_SET).
fn after_heap_set(words: &[u64]) -> &[u64] {
    let at = words.iter().position(|w| (*w >> 56) as u32 == cs_opcode::HEAP_SET).expect("HEAP_SET");
    &words[at + 1..]
}

#[test]
fn draw_pass_sets_up_the_tiler_heap_like_panvk() {
    // 513: FINISH_TILING faulted without a heap context; PanVK / the General line bind a zeroed context and
    // prelink zeroed chunk headers, and the heap descriptor's bottom skips the 64-byte header.
    let e = run(&frame(5, clear_pass(), vec![direct(3, 3)])).unwrap();
    let vt = e.stream.words();
    let hs = vt.iter().position(|w| (*w >> 56) as u32 == cs_opcode::HEAP_SET).expect("HEAP_SET on the vertex/tiler stream");
    let rd = vt.iter().position(|w| (*w >> 56) as u32 == cs_opcode::RUN_IDVS2).unwrap();
    assert!(hs < rd, "heap bound before the first draw");
    // 515: two halves of the tiler context and the fresh heap context are written from the stream (PanVK
    // get_tiler_desc), then one header store per chunk.
    assert_eq!(count_op(&vt[..hs], cs_opcode::STORE_MULTIPLE), 3 + crate::draw::HEAP_CHUNKS as usize, "context and header stores");
    assert!(count_op(&vt[..hs], cs_opcode::FLUSH_CACHE2) >= 1, "caches cleaned and invalidated before the pass (panthor job prologue)");
    let frag = e.fragment.as_ref().expect("fragment stream").words();
    assert_eq!(count_op(frag, cs_opcode::HEAP_SET), 1, "fragment stream has the heap context too");
    assert_eq!(count_op(vt, cs_opcode::HEAP_OPERATION), 2, "VERTEX_TILER_STARTED and _COMPLETED");
    assert_eq!(count_op(frag, cs_opcode::FINISH_FRAGMENT), 1, "FINISH_FRAGMENT returns the pass's chunks");
    assert_eq!(crate::draw::heap_chunk_link(0x1000_0000, 1 << 20, 4, 0), 0x1010_0100);
    assert_eq!(crate::draw::heap_chunk_link(0x1000_0000, 1 << 20, 4, 3), 0);
}

fn count_op(words: &[u64], op: u32) -> usize {
    words.iter().filter(|w| (*w >> 56) as u32 == op).count()
}

fn le64(b: &[u8], o: usize) -> u64 {
    u64::from_le_bytes(b[o..o + 8].try_into().unwrap())
}

fn le32(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes(b[o..o + 4].try_into().unwrap())
}

/// A shader-mode blend (PanVK blend_needs_shader) with a flagged fragment: the BLEND table holds the shader-mode
/// descriptor with the blend shader's PC, and the fragment FAU holds the blend constant and the descriptor address.
#[test]
fn plane_color_fragment_fau() {
    // RenderBox 24A446 default.metallib, FC0=0, RT0=115. globals [[buffer(0)]]
    // is 36 bytes. LOAD.i64 uses u0 + u1.w0. No sysvals or length read.
    for mode in ["buffer", "offset", "bytes", "unbound"] {
        let mut m = Mock::new();
        let mut target = view(115, 115, plj110nm_image_layout::U_INTERLEAVED_16X16);
        target.texture.width = 194;
        target.texture.height = 194;
        m.images.push((100, ImageView { desc: target, resource_va: 0x6100_0000 }));
        let mut pass = PLJ110NmRenderPassPayload { width: 194, height: 194, sample_count: 1, color_count: 1, flags: 1, ..Default::default() };
        pass.color[0] = attachment(100, load::LOAD, store::STORE, [0.0; 4]);
        let mut pipe = m.render_pipeline(5).unwrap();
        pipe.targets[0].0 = 115;
        let fs = pipe.fragment.as_mut().unwrap();
        fs.sh.fau_words = 3;
        fs.sh.fau_const_offset = 2;
        fs.sh.fau_consts = vec![28];
        fs.sh.sysvals.clear();
        fs.sh.work_reg_count = 32;
        fs.sh.texture_count = 0;
        fs.sh.sampler_count = 0;
        fs.flags = 0xe00;
        fs.blend_descriptors = false;
        m.pipes.push((99, pipe));
        let stage = plj110nm_bind_stage::FRAGMENT;
        let mut body = vec![];
        let bind = plj110nm_opcode::SET_BINDINGS;
        if mode == "bytes" {
            let mut data = as_bytes(&PLJ110NmBindPayload { stage, kind: plj110nm_bind_kind::BYTES, length: 36, tail_bytes: 36, ..Default::default() });
            data.extend([0x5a; 36]);
            body.push((bind, data));
        } else if mode != "unbound" {
            body.push((bind, as_bytes(&PLJ110NmBindPayload { stage, kind: plj110nm_bind_kind::BUFFER, resource: tok(7), offset: 64, length: 4032, ..Default::default() })));
            if mode == "offset" {
                body.push((bind, as_bytes(&PLJ110NmBindPayload { stage, kind: plj110nm_bind_kind::BUFFER_OFFSET, offset: 128, length: 3968, ..Default::default() })));
            }
        }
        body.push(direct(4, 4));
        let mut commands = frame(99, pass, body);
        commands.retain(|(op, _)| *op != plj110nm_opcode::SET_VIEWPORT_SCISSOR);
        let bytes = batch(&commands);
        let mut up = Upload::new(UP_BASE, UP_CAP);
        let e = emit_with(&BatchView::parse(&bytes).unwrap(), &mut m, &mut up).unwrap();
        let reg = reg64(e.stream.words(), idvs_sr::FRAGMENT_FAU).unwrap();
        let at = ((reg & 0x00ff_ffff_ffff_ffff) - e.upload_base) as usize;
        let va = le64(&e.upload, at);
        let delta = le32(&e.upload, at + 8);
        eprintln!("{mode}: u0={va:#x} u1.w0={delta:#x}");
        assert_eq!(delta, 28);
        match mode {
            "bytes" => {
                let start = (va + 28 - e.upload_base) as usize;
                assert_eq!(e.upload[start..start + 8], [0x5a; 8]);
            }
            "offset" => assert_eq!(va, 0x2000_0080),
            "buffer" => assert_eq!(va, 0x2000_0040),
            _ => assert_eq!(va, 0),
        }
    }
}

#[test]
fn shader_blend_draw_emits_shader_mode_descriptor_and_blend_fau() {
    let e = run(&frame(15, clear_pass(), vec![direct(3, 3)])).unwrap();
    let vt = e.stream.words();
    let fau = reg64(vt, idvs_sr::FRAGMENT_FAU).unwrap();
    let fau_off = ((fau & 0x00ff_ffff_ffff_ffff) - e.upload_base) as usize;
    assert!((fau >> 56) as usize * 8 >= pipeline::BLEND_DESC_FAU + 64, "fragment FAU covers the blend words");
    // frame() sets the blend constant to zero.
    assert_eq!(le32(&e.upload, fau_off + pipeline::BLEND_CONST_FAU), 0);
    let table = reg64(vt, idvs_sr::BLEND_DESC).unwrap() & !0x3f;
    let at = (table - e.upload_base) as usize;
    // 521: the FAU slot is the descriptor's internal half (what load_blend_descriptor_pan returns), not its address.
    assert_eq!(le64(&e.upload, fau_off + pipeline::BLEND_DESC_FAU), le64(&e.upload, at + 8), "FAU holds the target's internal blend words");
    for rt in 1..8 {
        let slot = le64(&e.upload, fau_off + pipeline::BLEND_DESC_FAU + 8 * rt);
        assert_eq!(slot as u32 & 3, crate::mali_v14::enums::blend_mode::OFF, "unused slot {rt} is the disabled descriptor");
    }
    assert_eq!(le32(&e.upload, at + 8) & 3, crate::mali_v14::enums::blend_mode::SHADER, "shader-mode BLEND");
    assert_eq!(le32(&e.upload, at + 12) & !0xf, 0x1_2000, "blend shader PC");
}

#[test]
fn triangle_draw_runs_idvs_and_the_fragment_job_after_tiling() {
    let e = run(&frame(5, clear_pass(), vec![direct(3, 3)])).unwrap();
    assert_eq!(e.subqueue, csf::SUBQUEUE_VERTEX_TILER, "draws run on the vertex/tiler subqueue");
    let vt = e.stream.words();
    assert_eq!(count_op(vt, cs_opcode::RUN_IDVS2), 1);
    assert_eq!(count_op(vt, cs_opcode::FINISH_TILING), 1);
    assert_eq!(count_op(vt, cs_opcode::SYNC_ADD64), 1, "tiler-done signal at the pass end");
    assert_eq!(count_op(vt, cs_opcode::SYNC_WAIT64), 0, "the first draw pass waits on nothing");
    assert_eq!(written(vt, idvs_sr::INDEX_COUNT), Some(3));
    assert_eq!(written(vt, idvs_sr::INSTANCE_COUNT), Some(1));
    assert_eq!(written(vt, idvs_sr::VERTEX_OFFSET), Some(0));

    // Viewport, DCD and blend registers decode to the same encoders' values. The batch's SET_SAMPLE_MASK 0xf is the DCD sample mask.
    let vr = dr::viewport_regs(&dr::ViewportState { x: 0.0, y: 0.0, width: 64.0, height: 48.0, znear: 0.0, zfar: 1.0 }, [0, 0, 64, 48]).unwrap();
    assert_eq!(reg64(vt, idvs_sr::VIEWPORT_HIGH), Some(vr.viewport_high));
    assert_eq!(reg64(vt, idvs_sr::VIEWPORT_LOW), Some(vr.viewport_low));
    assert_eq!(reg64(vt, idvs_sr::SCISSOR_BOX), Some(vr.scissor));
    let dcd = dr::dcd_flags(&dr::DcdIn { polygon: true, cull_mode: 0, front_winding: 1, occlusion: 0, rt_read: 0, rt_written: 1, write_zs: false, updates_zs: false, zs_always_passes: true, fragment_flags: 0, no_fragment: false, sample_mask: 0xf, multisample: false, alpha_to_coverage: false, evaluate_per_sample: false }).unwrap();
    assert_eq!([written(vt, 57), written(vt, 58), written(vt, 59)], dcd.map(|w| Some(u64::from(w))));
    // 522: all 8 slots, the ones past the pass's colour targets disabled (a shader may write an unbound output).
    let bd = written(vt, idvs_sr::BLEND_DESC).unwrap();
    assert_eq!(bd & 0x3f, 8, "eight colour slots in the blend count");
    for rt in 1..8 {
        let at = ((bd & !0x3f) - e.upload_base) as usize + 16 * rt;
        assert_eq!(le32(&e.upload, at + 8) & 3, crate::mali_v14::enums::blend_mode::OFF, "slot {rt} disabled");
    }
    assert!(reg64(vt, idvs_sr::ZSD).unwrap_or(0) != 0, "depth/stencil descriptor address");

    // Vertex FAU: buffer 0 at 8*0 and its length at 256 + 4*0.
    let fau = reg64(vt, idvs_sr::VERTEX_FAU).unwrap();
    let off = ((fau & 0x00ff_ffff_ffff_ffff) - e.upload_base) as usize;
    assert_eq!(le64(&e.upload, off), 0x2000_0000);
    assert_eq!(le32(&e.upload, off + 256), 4096);
    assert!(reg64(vt, idvs_sr::FRAGMENT_SRT).unwrap_or(0) != 0, "fragment resource table");

    // Fragment stream: waits for the tiler-done counter, runs the job at the pass's tiler context.
    let frag = e.fragment.as_ref().expect("fragment stream").words();
    assert_eq!(count_op(frag, cs_opcode::RUN_FRAGMENT2), 1);
    assert!(count_op(frag, cs_opcode::SYNC_WAIT64) >= 1);
    assert_eq!(reg64(frag, sr::TILER_DESCRIPTOR_POINTER), reg64(vt, idvs_sr::TILER_CTX), "one tiler context per pass");
    assert!(reg64(vt, idvs_sr::TILER_CTX).unwrap_or(0) != 0);
    assert_eq!(SCRATCH_HEAP, 0x5000_0000);
}

#[test]
fn framebuffer_fetch_declares_a_bound_read_even_when_color_writes_are_masked() {
    let mut resolver = Mock::new();
    let mut fetch = resolver.render_pipeline(5).unwrap();
    fetch.fragment.as_mut().unwrap().fb_fetch_mask = (1 << 0) | (1 << 2);
    fetch.targets[0].1 = pipeline::blend_off().unwrap();
    resolver.pipes.push((99, fetch));
    let switch = PLJ110NmBindPipelinePayload { pipeline: 99 };
    let bytes = batch(&frame(5, clear_pass(), vec![
        direct(3, 3),
        (plj110nm_opcode::BIND_RENDER_PIPELINE, as_bytes(&switch)),
        direct(3, 3),
    ]));
    let view = BatchView::parse(&bytes).unwrap();
    let e = emit_with(&view, &mut resolver, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
    let dcd2: Vec<_> = e.stream.words().iter().copied()
        .filter(|w| w >> 56 == u64::from(cs_opcode::MOVE32) && (w >> 48) & 0xff == u64::from(idvs_sr::DCD2))
        .map(|w| w as u32)
        .collect();
    assert_eq!(dcd2, [0x0300_1000, 0x0300_1001]);
}

#[test]
fn icon_mrt_outputs_survive_alternating_blend_masks() {
    // r55 FT DRAW 158/219/280: both BLEND instructions survive in all three
    // binaries. The last shader fetches both tiles after the RT1-only draw.
    let mut m = Mock::new();
    let mut pass = PLJ110NmRenderPassPayload { width: 194, height: 194, sample_count: 1, color_count: 3, flags: 1, ..Default::default() };
    let mut pipe = m.render_pipeline(5).unwrap();
    pipe.targets.clear();
    for (i, fmt) in [115, 65, 115].into_iter().enumerate() {
        let mut target = view(fmt, fmt, plj110nm_image_layout::U_INTERLEAVED_16X16);
        target.texture.width = 194;
        target.texture.height = 194;
        let h = 100 + i as u64;
        m.images.push((h, ImageView { desc: target, resource_va: 0x6100_0000 + i as u64 * 0x100000 }));
        pass.color[i] = if i == 0 { attachment(h, load::LOAD, store::STORE, [0.0; 4]) } else { attachment(h, load::CLEAR, store::DONT_CARE, [0.0; 4]) };
        let bt = BlendTarget { pixel_format: fmt, write_mask: 15, blend_enabled: false, rgb_op: 0, alpha_op: 0, src_rgb: 0, dst_rgb: 0, src_alpha: 0, dst_alpha: 0 };
        pipe.targets.push((fmt, pipeline::blend_state(&bt, formats::lookup(fmt), i as u32).unwrap()));
    }
    // r57: the pass also has an unused RT2 and depth/stencil. Draws 1 and 2
    // share depth state but only draw 2 emits ZS_EMIT.z.
    pipe.targets[2].1 = pipeline::blend_off().unwrap();
    for (h, fmt) in [(31, DEPTH32), (33, STENCIL8)] {
        let image = &mut m.images.iter_mut().find(|(id, _)| *id == h).unwrap().1;
        assert_eq!(image.desc.pixel_format, fmt);
        image.desc.texture.width = 194;
        image.desc.texture.height = 194;
    }
    pass.depth = attachment(31, load::CLEAR, store::STORE, [0.0; 4]);
    pass.stencil = attachment(33, load::CLEAR, store::STORE, [0.0; 4]);
    m.dss[0].1.depth_compare = mtl::COMPARE_GREATER_EQUAL;
    m.dss[0].1.depth_write = true;
    m.dss.push((7, DepthStencilDesc { depth_write: false, ..m.dss[0].1 }));
    let mut body = Vec::new();
    for (i, flags) in [0xe00, 0x801002, 0x808600].into_iter().enumerate() {
        let mut draw = pipe.clone();
        let fs = draw.fragment.as_mut().unwrap();
        fs.flags = flags;
        fs.color_outputs = 3;
        fs.fb_fetch_mask = if i == 2 { 3 } else { 0 };
        if i == 2 {
            body.push((plj110nm_opcode::SET_DEPTH_STENCIL_STATE, as_bytes(&PLJ110NmDepthStencilPayload { state: 7, front_ref: 0, back_ref: 0 })));
            fs.sh.sysvals.push(SysvalSlot { id: draw_emit::sysval::RT_CONVERSION, fau_offset: 624, size: 32 });
            fs.sh.fau_words = 164;
        }
        draw.targets[1 - i % 2].1 = pipeline::blend_off().unwrap();
        let pipeline = 90 + i as u64;
        m.pipes.push((pipeline, draw));
        body.push((plj110nm_opcode::BIND_RENDER_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline })));
        body.push(direct(4, 4));
    }
    let bytes = batch(&frame(90, pass, body));
    let e = emit_with(&BatchView::parse(&bytes).unwrap(), &mut m, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
    // Simulate the live Mali CSF register file at each RUN_IDVS2 so differential register writes
    // are verified by the exact hardware state observed by every draw.
    let mut regs = [0u32; 96];
    let mut draw_snaps: Vec<[u32; 96]> = Vec::new();
    for &w in e.stream.words() {
        let op = (w >> 56) as u32;
        let r = ((w >> 48) & 0xff) as usize;
        if op == cs_opcode::MOVE32 && r < regs.len() {
            regs[r] = w as u32;
        } else if op == cs_opcode::MOVE48 && r + 1 < regs.len() {
            regs[r] = w as u32;
            regs[r + 1] = ((w >> 32) & 0xffff) as u32;
        } else if op == cs_opcode::RUN_IDVS2 {
            draw_snaps.push(regs);
        }
    }
    assert_eq!(draw_snaps.len(), 3);
    assert_eq!(draw_snaps.iter().map(|s| s[idvs_sr::DCD1 as usize] >> 16).collect::<Vec<_>>(), [3, 3, 3]);
    assert_eq!(draw_snaps.iter().map(|s| s[idvs_sr::DCD2 as usize] & 0xffffff).collect::<Vec<_>>(), [0x3000, 0x3000, 0x3003]);
    let zsd: Vec<_> = draw_snaps.iter().map(|s| {
        let va = u64::from(s[idvs_sr::ZSD as usize]) | (u64::from(s[idvs_sr::ZSD as usize + 1]) << 32);
        le32(&e.upload, (va - e.upload_base) as usize + 16)
    }).collect();
    assert_eq!(zsd, [0xccc00000, 0xcec00000, 0xc4c00000]);
    let last = draw_snaps.last().unwrap();
    let fau = u64::from(last[idvs_sr::FRAGMENT_FAU as usize])
        | (u64::from(last[idvs_sr::FRAGMENT_FAU as usize + 1] & 0xffff) << 32);
    let conv = (fau - e.upload_base) as usize + 624;
    assert_eq!([le32(&e.upload, conv), le32(&e.upload, conv + 4)], [0xdf000, 0xcf000]);
}

#[test]
fn idvs_diff_and_scissor_template_preserve_exact_register_state() {
    let mut m = Mock::new();
    let base = m.pipes.iter().find(|(h, _)| *h == 5).unwrap().1.clone();
    let mut p1 = base.clone();
    p1.vertex.sh.spd_va = 0x3000_1000;
    p1.fragment.as_mut().unwrap().sh.spd_va = 0x3000_2000;
    let mut p2 = base;
    p2.vertex.sh.spd_va = 0x3000_3000;
    p2.fragment.as_mut().unwrap().sh.spd_va = 0x3000_4000;
    m.pipes.push((101, p1));
    m.pipes.push((102, p2));

    let sc0 = [0u32, 0, 64, 48];
    let sc1 = [8u32, 12, 24, 16];
    let sc2 = [16u32, 4, 32, 20];
    let vp = [0.0f32, 0.0, 64.0, 48.0, 0.0, 1.0];
    let mut body = Vec::new();
    // Draw 0: pipe 101, sc0, 3 verts
    body.push((plj110nm_opcode::SET_VIEWPORT_SCISSOR, as_bytes(&PLJ110NmViewportScissorPayload { viewport: vp, scissor: sc0, flags: 3, reserved: 0 })));
    body.push(direct(dr::prim::TRIANGLE, 3));
    // Draw 1: same pipe 101, sc1 (hits scissor-aware DirectDrawTemplate), 6 verts
    body.push((plj110nm_opcode::SET_VIEWPORT_SCISSOR, as_bytes(&PLJ110NmViewportScissorPayload { viewport: vp, scissor: sc1, flags: 3, reserved: 0 })));
    body.push(direct(dr::prim::TRIANGLE, 6));
    // Draw 2: switch to pipe 102, sc2 (hits emit_idvs_diff), 6 verts
    body.push((plj110nm_opcode::BIND_RENDER_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 102 })));
    body.push((plj110nm_opcode::SET_VIEWPORT_SCISSOR, as_bytes(&PLJ110NmViewportScissorPayload { viewport: vp, scissor: sc2, flags: 3, reserved: 0 })));
    body.push(direct(dr::prim::TRIANGLE, 6));
    // Draw 3: switch back to pipe 101 (hits pipe_cache + bds_cache + emit_idvs_diff), same sc2, 3 verts
    body.push((plj110nm_opcode::BIND_RENDER_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 101 })));
    body.push(direct(dr::prim::TRIANGLE, 3));

    let bytes = batch(&frame(101, clear_pass(), body));
    let e = emit_with(&BatchView::parse(&bytes).unwrap(), &mut m, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
    let mut regs = [0u32; 96];
    let mut snaps = Vec::new();
    for &w in e.stream.words() {
        let op = (w >> 56) as u32;
        let r = ((w >> 48) & 0xff) as usize;
        if op == cs_opcode::MOVE32 && r < regs.len() {
            regs[r] = w as u32;
        } else if op == cs_opcode::MOVE48 && r + 1 < regs.len() {
            regs[r] = w as u32;
            regs[r + 1] = ((w >> 32) & 0xffff) as u32;
        } else if op == cs_opcode::RUN_IDVS2 {
            snaps.push(regs);
        }
    }
    let r64 = |s: &[u32; 96], r: u32| u64::from(s[r as usize]) | (u64::from(s[r as usize + 1]) << 32);
    assert_eq!(snaps.len(), 4);
    assert_eq!(r64(&snaps[0], idvs_sr::SCISSOR_BOX), dr::scissor_reg(sc0).unwrap());
    assert_eq!(r64(&snaps[1], idvs_sr::SCISSOR_BOX), dr::scissor_reg(sc1).unwrap());
    assert_eq!(r64(&snaps[2], idvs_sr::SCISSOR_BOX), dr::scissor_reg(sc2).unwrap());
    assert_eq!(r64(&snaps[3], idvs_sr::SCISSOR_BOX), dr::scissor_reg(sc2).unwrap());
    assert_eq!(r64(&snaps[0], idvs_sr::VERTEX_SPD), 0x3000_1000);
    assert_eq!(r64(&snaps[1], idvs_sr::VERTEX_SPD), 0x3000_1000);
    assert_eq!(r64(&snaps[2], idvs_sr::VERTEX_SPD), 0x3000_3000);
    assert_eq!(r64(&snaps[3], idvs_sr::VERTEX_SPD), 0x3000_1000);
    assert_eq!(r64(&snaps[0], idvs_sr::FRAGMENT_SPD), 0x3000_2000);
    assert_eq!(r64(&snaps[2], idvs_sr::FRAGMENT_SPD), 0x3000_4000);
    assert_eq!(r64(&snaps[3], idvs_sr::FRAGMENT_SPD), 0x3000_2000);
    assert_eq!(snaps[0][idvs_sr::INDEX_COUNT as usize], 3);
    assert_eq!(snaps[1][idvs_sr::INDEX_COUNT as usize], 6);
    assert_eq!(snaps[2][idvs_sr::INDEX_COUNT as usize], 6);
    assert_eq!(snaps[3][idvs_sr::INDEX_COUNT as usize], 3);
}

#[test]
fn second_draw_pass_waits_for_the_first_fragment_job() {
    let mut cmds = frame(5, clear_pass(), vec![direct(3, 3)]);
    cmds.extend(frame(5, clear_pass(), vec![direct(3, 3)]));
    let e = run(&cmds).unwrap();
    let vt = e.stream.words();
    assert_eq!(count_op(vt, cs_opcode::RUN_IDVS2), 2);
    assert_eq!(count_op(vt, cs_opcode::FINISH_TILING), 2);
    assert_eq!(count_op(vt, cs_opcode::SYNC_ADD64), 2, "one tiler-done signal per pass");
    assert_eq!(count_op(vt, cs_opcode::SYNC_WAIT64), 1, "pass 2 waits for pass 1's fragment-done counter");
    let frag = e.fragment.as_ref().expect("fragment stream").words();
    assert_eq!(count_op(frag, cs_opcode::RUN_FRAGMENT2), 2);
    assert_eq!(count_op(frag, cs_opcode::SYNC_WAIT64), 2, "each pass waits for its tiler-done counter");
    assert_eq!(count_op(frag, cs_opcode::SYNC_ADD64), 1, "only non-final passes signal fragment-done");
    let l2_cleans = |words: &[u64]| {
        words
            .iter()
            .filter(|&&w| crate::cs::opcode(w) == cs_opcode::FLUSH_CACHE2 && (w & 0xf) != u64::from(crate::mali_v14::enums::cs_flush_mode::NONE))
            .count()
    };
    assert_eq!(l2_cleans(vt), 1, "VT cleans L2 only in its prologue clean_invalidate_all; VT->FRAG handoffs flush LSC only");
    assert_eq!(l2_cleans(frag), 1, "fragment cleans L2 to DRAM only on the final pass, not intermediate passes");
    let vt_wait = vt.iter().position(|&w| crate::cs::opcode(w) == cs_opcode::SYNC_WAIT64).unwrap();
    let vt_draw = vt.iter().rposition(|&w| crate::cs::opcode(w) == cs_opcode::RUN_IDVS2).unwrap();
    let frag_wait = frag.iter().rposition(|&w| crate::cs::opcode(w) == cs_opcode::SYNC_WAIT64).unwrap();
    let frag_draw = frag.iter().rposition(|&w| crate::cs::opcode(w) == cs_opcode::RUN_FRAGMENT2).unwrap();
    let invalidates = |w: &u64| crate::cs::opcode(*w) == cs_opcode::FLUSH_CACHE2
        && (*w >> 8) & 0xf == u64::from(crate::mali_v14::enums::cs_other_flush_mode::INVALIDATE);
    assert!(vt[vt_wait + 1..vt_draw].iter().any(invalidates));
    assert!(frag[frag_wait + 1..frag_draw].iter().any(invalidates));
}

#[test]
fn tiled_pass_after_clear_binds_the_fragment_heap_after_the_tiler_wait() {
    let mut cmds = pass_cmds(&clear_pass());
    cmds.extend(frame(5, clear_pass(), vec![direct(3, 3)]));
    let e = run(&cmds).unwrap();
    let frag = e.fragment.as_ref().unwrap().words();
    let flow: Vec<_> = frag.iter().copied().map(crate::cs::opcode).filter(|op| {
        [cs_opcode::RUN_FRAGMENT2, cs_opcode::SYNC_WAIT64, cs_opcode::HEAP_SET, cs_opcode::FINISH_FRAGMENT].contains(op)
    }).collect();
    assert_eq!(flow, [
        cs_opcode::RUN_FRAGMENT2,
        cs_opcode::SYNC_WAIT64,
        cs_opcode::HEAP_SET,
        cs_opcode::RUN_FRAGMENT2,
        cs_opcode::FINISH_FRAGMENT,
    ]);
}

#[test]
fn persistent_heap_init_is_guarded_in_every_batch_and_skips_to_heap_binding() {
    let mut cmds = frame(5, clear_pass(), vec![direct(3, 3)]);
    cmds.extend(frame(5, clear_pass(), vec![direct(3, 3)]));
    let bytes = batch(&cmds);
    let view = BatchView::parse(&bytes).unwrap();
    let mut resolver = Mock { persistent_heap: Some(SCRATCH_HEAP), ..Mock::new() };
    let mut too_small = Upload::new(UP_BASE, 1024);
    assert!(emit_with(&view, &mut resolver, &mut too_small).is_err());
    for _ in 0..2 {
        let mut up = Upload::new(UP_BASE, UP_CAP);
        let e = emit_with(&view, &mut resolver, &mut up).unwrap();
        let vt = e.stream.words();
        assert_eq!(count_op(vt, cs_opcode::BRANCH), 1);
        assert_eq!(count_op(vt, cs_opcode::HEAP_SET), 2);
        let at = vt.iter().position(|&word| crate::cs::opcode(word) == cs_opcode::BRANCH).unwrap();
        let target = at + 1 + (vt[at] & 0xffff) as usize;
        let heap_ctx = SCRATCH_HEAP + dr::HEAP_CHUNK_BYTES * dr::HEAP_CHUNKS + dr::GEOMETRY_BYTES + 64;
        assert_eq!(vt[target], csf::move48(u64::from(crate::cs::SCRATCH + 16), heap_ctx));
        assert_eq!(crate::cs::opcode(vt[target + 1]), cs_opcode::HEAP_SET);
    }
    resolver.persistent_heap_ready = true;
    let mut up = Upload::new(UP_BASE, UP_CAP);
    let ready = emit_with(&view, &mut resolver, &mut up).unwrap();
    let vt_ready = ready.stream.words();
    assert_eq!(count_op(vt_ready, cs_opcode::BRANCH), 0, "ready persistent heap omits init branch");
    assert_eq!(count_op(vt_ready, cs_opcode::LOAD_MULTIPLE), 0, "ready persistent heap omits marker load");
    assert_eq!(count_op(vt_ready, cs_opcode::HEAP_SET), 2);
}

#[test]
fn indexed_draw_binds_the_index_buffer_and_counts() {
    let call = (
        plj110nm_opcode::DRAW_INDEXED,
        as_bytes(&PLJ110NmDrawIndexedPayload { primitive: 3, index_type: 0, index_buffer: tok(7), index_offset: 0, index_count: 6, instance_count: 1, base_vertex: 0, base_instance: 0 }),
    );
    let e = run(&frame(5, clear_pass(), vec![call])).unwrap();
    let vt = e.stream.words();
    assert_eq!(count_op(vt, cs_opcode::RUN_IDVS2), 1);
    assert_eq!(written(vt, idvs_sr::INDEX_COUNT), Some(6));
    assert_eq!(reg64(vt, idvs_sr::INDEX_BUFFER), Some(0x2000_0000));
    assert_eq!(written(vt, idvs_sr::INDEX_BUFFER_SIZE), Some(4096));
    assert_eq!(written(vt, idvs_sr::INDEX_OFFSET), Some(0));
}

#[test]
fn indirect_draw_with_arguments_outside_the_buffer_is_malformed() {
    let args = PLJ110NmDrawIndirectPayload { primitive: 3, reserved: 0, indirect: tok(7), indirect_offset: 4090 };
    let r = run(&frame(5, clear_pass(), vec![(plj110nm_opcode::DRAW_INDIRECT, as_bytes(&args))]));
    assert!(matches!(r, Err(PlanError::Malformed(_))), "16 argument bytes at 4090 of a 4096-byte buffer");
}

#[test]
fn boolean_visibility_is_refused_and_counting_writes_the_slot() {
    let boolean = (plj110nm_opcode::SET_VISIBILITY_RESULT, as_bytes(&PLJ110NmVisibilityPayload { mode: 1, reserved: 0, offset: 0 }));
    let r = run(&frame(5, clear_pass(), vec![boolean, direct(3, 3)]));
    assert!(matches!(r, Err(PlanError::Unsupported(_))), "boolean occlusion");

    let mut pass = clear_pass();
    pass.visibility_buffer = tok(7);
    let counting = (plj110nm_opcode::SET_VISIBILITY_RESULT, as_bytes(&PLJ110NmVisibilityPayload { mode: 2, reserved: 0, offset: 8 }));
    let e = run(&frame(5, pass, vec![counting, direct(3, 3)])).unwrap();
    assert_eq!(reg64(e.stream.words(), idvs_sr::OQ), Some(0x2000_0008), "counter slot inside the visibility buffer");
}

#[test]
fn depth_only_draw_has_no_fragment_program_or_color_writes() {
    let mut pass = clear_pass();
    pass.color_count = 0;
    pass.color[0] = Default::default();
    pass.depth = attachment(31, load::CLEAR, store::STORE, [0.0; 4]);
    let mut m = Mock::new();
    m.dss[0].1.depth_write = true;
    let bytes = batch(&frame(9, pass, vec![direct(3, 3)]));
    let e = emit_with(&BatchView::parse(&bytes).unwrap(), &mut m, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
    let vt = e.stream.words();
    let zsd = reg64(vt, idvs_sr::ZSD).unwrap();
    let depth = le32(&e.upload, (zsd - e.upload_base) as usize + 16);
    assert_eq!((depth >> 25) & 7, 6, "fixed-function depth source and write enable");
    assert_eq!(written(vt, idvs_sr::DCD0).unwrap() & 0x1bf, 0x183);
    for reg in [idvs_sr::FRAGMENT_SPD, idvs_sr::FRAGMENT_SRT, idvs_sr::FRAGMENT_FAU] {
        assert_eq!(reg64(vt, reg), Some(0));
    }
    assert_eq!(written(vt, idvs_sr::DCD1).unwrap() >> 16, 0);
    assert_eq!(written(vt, idvs_sr::DCD2).unwrap() & 0xffffff, 0);
    assert!(vt.iter().any(|w| w >> 56 == u64::from(cs_opcode::RUN_IDVS2)));
    assert!(e.fragment.is_some());
}

#[test]
fn depth_only_pipeline_still_checks_attachment_formats() {
    let r = run(&frame(9, clear_pass(), vec![direct(3, 3)]));
    assert!(matches!(r, Err(PlanError::Malformed(_))));
}

#[test]
fn draw_without_a_viewport_uses_the_whole_target() {
    // Metal's default viewport is the full render target; a draw before any setViewport: is valid.
    let mut cmds = frame(5, clear_pass(), vec![direct(3, 3)]);
    cmds.remove(2);
    let with = run(&frame(5, clear_pass(), vec![direct(3, 3)]));
    let without = run(&cmds);
    assert!(without.is_ok(), "{:?}", without.err());
    assert!(with.is_ok());
}

fn word_of<T: Copy>(f: impl FnOnce(&mut [u32]) -> Result<(), PackError>, _: T) -> u32 {
    let mut w = [0u32; 16];
    f(&mut w).unwrap();
    w[0]
}

#[test]
fn clear_only_pass_runs_the_fragment_job() {
    let e = run(&pass_cmds(&clear_pass())).unwrap();
    let frag = e.fragment.expect("fragment stream present");
    let words = frag.words();
    assert!(words.iter().any(|w| (w >> 56) as u32 == cs_opcode::RUN_FRAGMENT2), "RUN_FRAGMENT2 issued");
    assert!(words.iter().any(|w| (w >> 56) as u32 == cs_opcode::REQ_RESOURCE), "fragment resource requested");
    assert_eq!(e.subqueue, csf::SUBQUEUE_COMPUTE, "main stream stays on the compute subqueue");
    assert_eq!(e.stream.words(), &[0], "no compute work: the main stream is one NOP");
}

#[test]
fn framebuffer_registers_decode_to_the_pass() {
    let e = run(&pass_cmds(&clear_pass())).unwrap();
    let f = e.fragment.as_ref().unwrap();
    let w = f.words();
    // 64x48 frame, bounding box 0..63 x 0..47; Mali-G1 tile budget (32 KiB rt and z) with BGRA8 4 B/px:
    // 32768 >> 2 = 8192 px, clamped to 64x64 = 4096 px, colour allocation 4 B x 4096 = 16 KiB.
    assert_eq!(written(w, sr::FRAME_SIZE), Some(u64::from(word_of(|x| FrameSize { width: 64, height: 48 }.pack_into(x), ()))));
    assert_eq!(written(w, sr::BBOX_MIN), Some(u64::from(word_of(|x| FragmentBoundingBox { bound_min_x: 0, bound_min_y: 0, bound_max_x: 63, bound_max_y: 47 }.pack_into(x), ()))));
    let flags1 = FragmentFlags1 { sample_count: 1, sample_pattern: 0, effective_tile_size: 4096, first_provoking_vertex: true, render_target_count: 1, color_buffer_allocation: 16384, ..Default::default() };
    assert_eq!(written(w, sr::FLAGS_1), Some(u64::from(word_of(|x| flags1.pack_into(x), ()))));
    // Tiler pointer is 0 (no draws, no tiler context).
    assert_eq!(written(w, sr::TILER_DESCRIPTOR_POINTER), Some(0));
}

#[test]
fn rt_and_zs_descriptors_hold_clear_words_and_write_back_addresses() {
    let e = run(&pass_cmds(&clear_pass())).unwrap();
    let w = e.fragment.as_ref().unwrap().words().to_vec();
    let rtd = written_pair(&w, sr::RTD_POINTER);
    let dbd = written_pair(&w, sr::DBD_POINTER);
    assert_eq!(dbd, rtd - render::DESC_BYTES, "ZS descriptor sits right before the RTs");
    // Read the framebuffer image back from the upload window.
    let image = e.upload.clone();
    let at = |va: u64| (va - UP_BASE) as usize;
    let rt = &image[at(rtd)..at(rtd) + 64];
    let (lrow, lsurf) = layer_strides(&view(BGRA8, BGRA8, plj110nm_image_layout::LINEAR).texture);
    let mut expect_rt = RGBRenderTarget {
        write_enable: true,
        writeback_block_format: block_format::LINEAR,
        writeback_format: 0,
        internal_format: 0,
        swizzle: 0,
        srgb: false,
        dithering_enable: true,
        writeback_msaa: msaa::SINGLE,
        clean_tile_write_enable: true,
        // Red, R-first in the tile buffer and replicated (pan_pack_color); the BGRA swizzle applies on writeback.
        clear: RTClear { color_0: 0xff00_00ff, color_1: 0xff00_00ff, color_2: 0xff00_00ff, color_3: 0xff00_00ff },
        writeback_buffer: RTBuffer { base: COLOR_VA, row_stride: lrow as u32, surface_stride_hi: 0, surface_stride: lsurf as u32 },
        ..Default::default()
    };
    // The formats come from the table the lowering reads; take them from it.
    let f = *crate::formats::lookup(BGRA8).unwrap();
    expect_rt.writeback_format = f.rt_writeback;
    expect_rt.internal_format = f.rt_internal;
    expect_rt.swizzle = f.rt_swizzle;
    let mut words = [0u32; 16];
    expect_rt.pack_into(&mut words).unwrap();
    let got: Vec<u32> = rt.chunks(4).map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]])).collect();
    assert_eq!(got, words.to_vec(), "RENDER_TARGET 0 matches the generated packer");
    // ZS: depth 32-bit, linear, clean on clear, written back.
    let (lrow2, lsurf2) = layer_strides(&view(DEPTH32, DEPTH32, plj110nm_image_layout::LINEAR).texture);
    let zs = &image[at(dbd)..at(dbd) + 64];
    let mut expect_zs = ZSCRCExtension {
        zs: Some(ZSTarget {
            write_format: zs_format::D32,
            block_format: block_format::LINEAR,
            msaa: msaa::SINGLE,
            clean_tile_write_enable: true,
            base: DEPTH_VA,
            row_stride: lrow2 as u32,
            surface_stride_hi: 0,
            surface_stride: lsurf2 as u32,
        }),
        ..Default::default()
    };
    expect_zs.crc = None;
    let _ = (lrow2, lsurf2);
    let mut zw = [0u32; 16];
    expect_zs.pack_into(&mut zw).unwrap();
    let got: Vec<u32> = zs.chunks(4).map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]])).collect();
    assert_eq!(got, zw.to_vec(), "ZS_CRC_EXTENSION matches the generated packer");
    // Layer state: z clear bits (1.0f) and the pointers.
    let layer = &image[at(rtd - 2 * render::DESC_BYTES)..][..56];
    let z_clear = u32::from_le_bytes(layer[24..28].try_into().unwrap());
    assert_eq!(z_clear, 1.0f32.to_bits());
    assert_eq!(u64::from_le_bytes(layer[40..48].try_into().unwrap()), dbd);
    assert_eq!(u64::from_le_bytes(layer[48..56].try_into().unwrap()), rtd);
    assert!(!image.is_empty());
}

fn written_pair(w: &[u64], reg: u32) -> u64 {
    written(w, reg).expect("register written")
}

/// True when the upload image holds the TEXTURE descriptor of `v` (resource at `resource_va`) whose plane array
/// sits at some 32-byte aligned address of the image: the descriptor the emitter encodes for a LOAD attachment.
fn holds_texture(image: &[u8], base: u64, v: &TextureViewDesc, resource_va: u64, zs_sampled: bool) -> bool {
    (0..image.len()).step_by(DESC_BYTES).any(|o| {
        let at = base + o as u64;
        let enc = if zs_sampled {
            crate::desc::texture_zs_sampled(v, resource_va + v.byte_offset, at)
        } else {
            crate::desc::texture(v, resource_va + v.byte_offset, at)
        };
        enc.map(|enc| image.windows(DESC_BYTES).any(|w| w == enc.descriptor)).unwrap_or(false)
    })
}

/// A colour pass with one LOAD attachment: no draws, so the preload runs on every tile (ALWAYS, mode 1).
#[test]
fn load_colour_pass_emits_the_pre_frame_dcd_and_the_preload_texture() {
    let mut p = clear_pass();
    p.depth = Default::default();
    p.color[0].load_action = load::LOAD;
    let e = run(&pass_cmds(&p)).expect("LOAD lowers to the preload shader");
    let frag = e.fragment.as_ref().expect("fragment stream").words().to_vec();
    let rtd = reg64(&frag, sr::RTD_POINTER).unwrap();
    let fbd = rtd - render::DESC_BYTES;
    let layer = &e.upload[(fbd - e.upload_base) as usize..][..64];
    let flags0 = le32(layer, 16);
    assert_eq!(flags0 & 7, u32::from(mode::ALWAYS), "pre_frame_0 runs the colour preload on every tile");
    assert_eq!((flags0 >> 3) & 7, 0, "no depth/stencil preload");
    assert_eq!((flags0 >> 6) & 7, 0, "no post-frame shader");
    let dcd = le64(layer, 32);
    assert_ne!(dcd, 0, "the layer state points at the frame shader DCDs");
    assert_eq!(reg64(&frag, sr::FRAME_SHADER_DCD_POINTER), Some(dcd), "the fragment job loads the same DCD array");

    // DCD slot 0: the colour preload DRAW (Draw words: 1 flags_1, 10 depth/stencil, 12 blend, 24 SRT, 26 shader, 28 TSD, 30 FAU).
    let draw = &e.upload[(dcd - e.upload_base) as usize..][..DRAW_DESC];
    assert_eq!(le64(draw, 26 * 4), PRELOAD_COLOR_SPD, "fragment shader is the preload program");
    assert_eq!(le32(draw, 12 * 4) & 0xf, 1, "one blend descriptor (the colour target)");
    assert_eq!((le32(draw, 4) >> 16) & 0xfff, 1, "render target mask: colour 0");
    assert_ne!(le64(draw, 24 * 4), 0, "fragment resources hold the texture table");
    assert_ne!(le64(draw, 10 * 4), 0, "depth/stencil descriptor");
    // The preload TEXTURE descriptor of the attachment's current contents (view 30, BGRA8 linear).
    assert!(holds_texture(&e.upload, e.upload_base, &view(BGRA8, BGRA8, plj110nm_image_layout::LINEAR), COLOR_VA, false), "preload texture descriptor");
}

/// A depth-only LOAD: the depth/stencil preload is DRAW slot 1 and pre_frame_1 runs it in PREPASS_ALWAYS mode.
#[test]
fn load_depth_pass_emits_the_pre_frame_1_depth_preload() {
    let mut p = clear_pass();
    p.color_count = 0;
    p.color[0] = Default::default();
    p.depth = attachment(31, load::LOAD, store::STORE, [0.0; 4]);
    let e = run(&pass_cmds(&p)).expect("depth LOAD lowers to the depth preload");
    let frag = e.fragment.as_ref().expect("fragment stream").words().to_vec();
    let dbd = reg64(&frag, sr::DBD_POINTER).unwrap();
    let layer = &e.upload[(dbd - render::DESC_BYTES - e.upload_base) as usize..][..64];
    let flags0 = le32(layer, 16);
    assert_eq!(flags0 & 7, 0, "no colour preload");
    assert_eq!((flags0 >> 3) & 7, u32::from(mode::PREPASS_ALWAYS), "pre_frame_1 is the depth/stencil preload");
    let dcd = le64(layer, 32);
    let slot1 = &e.upload[(dcd + render::DRAW_DESC_BYTES - e.upload_base) as usize..][..DRAW_DESC];
    assert_eq!(le64(slot1, 26 * 4), PRELOAD_ZS_SPD, "slot 1 runs the depth/stencil preload program");
    assert_eq!(le32(slot1, 12 * 4) & 0xf, 0, "no colour blend descriptor");
    assert!(holds_texture(&e.upload, e.upload_base, &view(DEPTH32, DEPTH32, plj110nm_image_layout::LINEAR), DEPTH_VA, true), "depth preload texture");
}

/// A pass with draws preloads only the tiles its primitives cover: INTERSECT, as PanVK does.
#[test]
fn load_pass_with_draws_intersects_the_preload() {
    let mut p = clear_pass();
    p.depth = Default::default();
    p.color[0].load_action = load::LOAD;
    let e = run(&frame(5, p, vec![direct(3, 3)])).expect("draws with a LOAD pass");
    let frag = e.fragment.as_ref().expect("fragment stream").words().to_vec();
    let rtd = reg64(&frag, sr::RTD_POINTER).unwrap();
    let layer = &e.upload[(rtd - render::DESC_BYTES - e.upload_base) as usize..][..64];
    assert_eq!(le32(layer, 16) & 7, u32::from(mode::INTERSECT));
}

/// LOAD on colour attachment 1 alone: one multi-output preload (mask 0b10) whose DRAW writes only output 1. Its blend
/// array has one descriptor per colour attachment of the pass, and its one texture is the attachment-1 view.
#[test]
fn load_on_a_second_colour_attachment_is_lowered_as_a_multi_output_preload() {
    let mut p = clear_pass();
    p.depth = Default::default();
    p.color_count = 2;
    p.color[1] = attachment(32, load::LOAD, store::STORE, [0.0; 4]);
    let e = run(&pass_cmds(&p)).expect("LOAD on colour 1 lowers to the multi-output preload");
    let frag = e.fragment.as_ref().expect("fragment stream").words().to_vec();
    let rtd = reg64(&frag, sr::RTD_POINTER).unwrap();
    let layer = &e.upload[(rtd - render::DESC_BYTES - e.upload_base) as usize..][..64];
    assert_eq!(le32(layer, 16) & 7, u32::from(mode::ALWAYS), "pre_frame_0 preloads every tile");
    let dcd = le64(layer, 32);
    let draw = &e.upload[(dcd - e.upload_base) as usize..][..DRAW_DESC];
    assert_eq!(le64(draw, 26 * 4), PRELOAD_MRT_SPD, "fragment shader is the multi-output preload program");
    assert_eq!((le32(draw, 4) >> 16) & 0xfff, 0b10, "render target mask: colour 1 only");
    assert_eq!(le32(draw, 12 * 4) & 0xf, 2, "one blend descriptor per colour attachment of the pass");
    assert!(holds_texture(&e.upload, e.upload_base, &view(BGRA8, BGRA8, plj110nm_image_layout::U_INTERLEAVED_16X16), COLOR_VA + 0x10_0000, false), "preload texture of attachment 1");
}

#[test]
fn load_on_colour_0_and_colour_2_writes_only_those_outputs() {
    let mut p = clear_pass();
    p.depth = Default::default();
    p.color_count = 3;
    p.color[0].load_action = load::LOAD;
    p.color[1] = attachment(30, load::CLEAR, store::STORE, [0.0; 4]);
    p.color[2] = attachment(32, load::LOAD, store::STORE, [0.0; 4]);
    let e = run(&pass_cmds(&p)).expect("two loaded outputs lower to one preload");
    let frag = e.fragment.as_ref().expect("fragment stream").words().to_vec();
    let rtd = reg64(&frag, sr::RTD_POINTER).unwrap();
    let layer = &e.upload[(rtd - render::DESC_BYTES - e.upload_base) as usize..][..64];
    let dcd = le64(layer, 32);
    let draw = &e.upload[(dcd - e.upload_base) as usize..][..DRAW_DESC];
    assert_eq!(le64(draw, 26 * 4), PRELOAD_MRT_SPD);
    assert_eq!((le32(draw, 4) >> 16) & 0xfff, 0b101, "render target mask: colours 0 and 2");
    assert_eq!(le32(draw, 12 * 4) & 0xf, 3, "three blend descriptors, the unloaded one off");
}

#[test]
fn msaa_and_store_and_resolve_are_refused() {
    // Single-sample views in a 4x pass: the attachment sample counts disagree (multisample passes are in the tests below).
    let mut p = clear_pass();
    p.sample_count = 4;
    assert!(matches!(run(&pass_cmds(&p)), Err(PlanError::Malformed(_))));
    let mut p = clear_pass();
    p.color[0].store_action = store::STORE_AND_MULTISAMPLE_RESOLVE;
    assert!(matches!(run(&pass_cmds(&p)), Err(PlanError::Unsupported(_))));
}

#[test]
fn combined_depth_stencil_and_bad_depth_formats_are_refused() {
    let mut p = clear_pass();
    p.depth.view = 31;
    p.depth.load_action = load::DONT_CARE;
    // a Depth32Float_Stencil8 view in the depth slot is not split into planes
    let mut m = Mock::new();
    m.images.push((40, ImageView { desc: view(DEPTH32, 260, plj110nm_image_layout::LINEAR), resource_va: DEPTH_VA }));
    p.depth.view = 40;
    let bytes = batch(&pass_cmds(&p));
    let view = BatchView::parse(&bytes).unwrap();
    let mut up = Upload::new(UP_BASE, UP_CAP);
    assert!(matches!(emit_with(&view, &mut m, &mut up), Err(PlanError::Unsupported(_))));
}

#[test]
fn draws_and_compute_inside_or_around_the_pass_are_refused() {
    let mut cmds = vec![(plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&clear_pass()))];
    cmds.push((plj110nm_opcode::DRAW, Vec::new()));
    cmds.push((plj110nm_opcode::END_RENDER_PASS, Vec::new()));
    assert!(matches!(run(&cmds), Err(PlanError::Malformed(_))), "draw without a pipeline");
    let cmds = vec![(plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&clear_pass())), (plj110nm_opcode::DISPATCH, Vec::new())];
    assert!(matches!(run(&cmds), Err(PlanError::Malformed(_))), "compute inside the pass");
    let cmds = vec![(plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&clear_pass()))];
    assert!(matches!(run(&cmds), Err(PlanError::Malformed(_))), "pass left open");
    let fill = PLJ110NmFillBufferPayload { dst: tok(7), offset: 0, bytes: 16, value: 0, ..Default::default() };
    let cmds = vec![(plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&clear_pass())), (plj110nm_opcode::END_RENDER_PASS, Vec::new()), (plj110nm_opcode::BLIT_FILL_BUFFER, as_bytes(&fill))];
    let e = run(&cmds).expect("a blit after the pass is ordered through the counters");
    assert!(e.compute.is_none() && e.subqueue == csf::SUBQUEUE_COMPUTE, "no draws: one compute-main batch");
}


#[test]
fn tile_dispatch_splits_the_pass_and_materializes_attachments() {
    // Clear + tile kernel + end: the first segment stores the clear, the tile
    // kernel runs as compute, the reopened segment loads and stores again.
    let mut pass = clear_pass();
    pass.tile_width = 16;
    pass.tile_height = 16;
    pass.color[0].store_action = store::DONT_CARE;
    let tile = PLJ110NmDispatchTilePayload {
        pipeline: 3,
        groups: [64, 48, 1],
        group_size: [1, 1, 1],
        ..Default::default()
    };
    let cmds = vec![
        (plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&pass)),
        (plj110nm_opcode::DISPATCH_TILE, as_bytes(&tile)),
        (plj110nm_opcode::END_RENDER_PASS, Vec::new()),
    ];
    let e = run(&cmds).expect("tile dispatch inside a render pass lowers");
    assert!(e.fragment.is_some(), "fragment stream emitted for the split pass");
    assert!(e.compute.is_some() || !e.stream.words().is_empty(), "tile kernel work emitted");
    // Tile dispatch outside a pass is malformed.
    let cmds = vec![(plj110nm_opcode::DISPATCH_TILE, as_bytes(&tile))];
    assert!(matches!(run(&cmds), Err(PlanError::Malformed(_))), "tile dispatch outside a pass");
}

fn tok(id: u64) -> PLJ110NmResourceToken {
    PLJ110NmResourceToken { id, generation: 1, kind: plj110nm_resource_kind::BUFFER, flags: 0 }
}

fn layer_strides(c: &TextureDesc) -> (u64, u64) {
    let tl = crate::resource::texture_layout(c).unwrap();
    (tl.levels[0].row_stride, tl.levels[0].surface_stride)
}

#[test]
fn tiled_attachment_selects_its_block_format() {
    let mut p = clear_pass();
    p.color[0] = attachment(32, load::CLEAR, store::STORE, [0.0, 0.5, 0.0, 1.0]);
    let e = run(&pass_cmds(&p)).unwrap();
    let w = e.fragment.as_ref().unwrap().words().to_vec();
    let rtd = written_pair(&w, sr::RTD_POINTER);
    let image = e.upload.clone();
    let at = (rtd - UP_BASE) as usize;
    let rt = &image[at..at + 64];
    let got: Vec<u32> = rt.chunks(4).map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]])).collect();
    let f = *crate::formats::lookup(BGRA8).unwrap();
    let cw = crate::render::clear_words(&f, [0.0, 0.5, 0.0, 1.0]).unwrap();
    let (row, surf) = layer_strides(&view(BGRA8, BGRA8, plj110nm_image_layout::U_INTERLEAVED_16X16).texture);
    let mut expect = RGBRenderTarget {
        write_enable: true,
        writeback_block_format: block_format::TILED_U_INTERLEAVED,
        writeback_format: f.rt_writeback,
        internal_format: f.rt_internal,
        swizzle: f.rt_swizzle,
        dithering_enable: true,
        writeback_msaa: msaa::SINGLE,
        clean_tile_write_enable: true,
        clear: RTClear { color_0: cw[0], color_1: cw[1], color_2: cw[2], color_3: cw[3] },
        writeback_buffer: RTBuffer { base: COLOR_VA + 0x10_0000, row_stride: row as u32, surface_stride_hi: 0, surface_stride: surf as u32 },
        ..Default::default()
    };
    expect.srgb = false;
    let mut ew = [0u32; 16];
    expect.pack_into(&mut ew).unwrap();
    assert_eq!(got, ew.to_vec(), "tiled RENDER_TARGET matches the packer");
    // 0.5 green packs to 0x80 in the G byte; alpha 1 to 0xff in the A byte.
    assert_eq!(cw[0], 0xff00_8000);
}

#[test]
fn clear_only_pass_without_depth_is_one_color_rt() {
    let mut p = clear_pass();
    p.depth = PLJ110NmAttachment::default();
    let e = run(&pass_cmds(&p)).unwrap();
    let w = e.fragment.as_ref().unwrap().words().to_vec();
    assert_eq!(written(&w, sr::DBD_POINTER), Some(0), "no ZS extension");
    let rtd = written_pair(&w, sr::RTD_POINTER);
    let image = e.upload.clone();
    let at = (rtd - UP_BASE) as usize;
    // Layer state: rtd points at the first RT right after the 64-byte layer state.
    let layer = &image[at - 64..at - 64 + 56];
    assert_eq!(u64::from_le_bytes(layer[48..56].try_into().unwrap()), rtd);
    assert_eq!(u64::from_le_bytes(layer[40..48].try_into().unwrap()), 0);
    let flags1 = FragmentFlags1 { sample_count: 1, effective_tile_size: 4096, first_provoking_vertex: true, render_target_count: 1, color_buffer_allocation: 16384, ..Default::default() };
    assert_eq!(written(&w, sr::FLAGS_1), Some(u64::from(word_of(|x| flags1.pack_into(x), ()))));
}

// ---- IDVS with varyings, draw sysvals, indirect draws, mixed batches, pass count ----

fn compute_bind() -> (u16, Vec<u8>) {
    (plj110nm_opcode::BIND_COMPUTE_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 3 }))
}

fn dispatch_cmd(groups: [u32; 3]) -> (u16, Vec<u8>) {
    (plj110nm_opcode::DISPATCH, as_bytes(&PLJ110NmDispatchPayload { groups, group_size: [1, 1, 1], grid: [0; 3], reserved: 0 }))
}

fn draw_with_sysvals(base_instance: u32) -> (u16, Vec<u8>) {
    (plj110nm_opcode::DRAW, as_bytes(&PLJ110NmDrawPayload { primitive: 3, vertex_start: 4, vertex_count: 3, instance_count: 1, base_instance, reserved: 0 }))
}

/// The FAU block of the vertex stage (absolute GPU address from VERTEX_FAU) as an upload offset.
fn vertex_fau_offset(e: &Emitted) -> usize {
    let fau = reg64(e.stream.words(), idvs_sr::VERTEX_FAU).unwrap();
    ((fau & 0x00ff_ffff_ffff_ffff) - e.upload_base) as usize
}

fn sparse_core_props() -> ComputeProps {
    ComputeProps::from_caps(0x3300ff, 2048, 1024, (4 << 24) | 65536, 2048)
}

fn add_core_max_pipeline(m: &mut Mock, handle: u64) -> (usize, usize) {
    let vs_at = 512 + 88;
    let fs_at = 512 + 96;
    let mut pipe = m.render_pipeline(5).unwrap();
    pipe.vertex.sh.sysvals =
        vec![SysvalSlot { id: draw_emit::sysval::CORE_MAX_ID, fau_offset: vs_at as u32, size: 4 }];
    pipe.fragment.as_mut().unwrap().sh.sysvals =
        vec![SysvalSlot { id: draw_emit::sysval::CORE_MAX_ID, fau_offset: fs_at as u32, size: 4 }];
    m.pipes.push((handle, pipe));
    (vs_at, fs_at)
}

#[test]
fn vertex_shader_with_varyings_sets_the_secondary_flag_and_vary_size() {
    let e = run(&frame(11, clear_pass(), vec![direct(3, 3)])).unwrap();
    let vt = e.stream.words();
    assert_eq!(count_op(vt, cs_opcode::RUN_IDVS2), 1, "the secondary section runs inside the position draw");
    let tri = dr::draw_mode(dr::prim::TRIANGLE).unwrap();
    let with = dr::primitive_flags(tri, crate::mali_v14::enums::index_type::NONE, true, true, false, false).unwrap().0;
    let without = dr::primitive_flags(tri, crate::mali_v14::enums::index_type::NONE, true, false, false, false).unwrap().0;
    assert_ne!(with, without, "the secondary_shader bit is set");
    assert_eq!(written(vt, idvs_sr::TILER_FLAGS), Some(u64::from(with)));
    assert_eq!(written(vt, idvs_sr::VARY_SIZE), Some(32), "generic varying bytes per vertex");
    assert!(reg64(vt, idvs_sr::VERTEX_SPD).unwrap_or(0) != 0, "the triangle position program");
}

#[test]
fn primitive_flags_match_shader_reflection_and_draw_topology() {
    use crate::mali_v14::enums::fifo_format;
    use pipeline::refl;
    for (primitive, vs_flags, expected_fifo) in [
        (dr::prim::POINT, refl::WRITES_POINT_SIZE, fifo_format::EXTENDED),
        (dr::prim::TRIANGLE, refl::WRITES_POINT_SIZE, fifo_format::BASIC),
        (dr::prim::TRIANGLE, refl::NEEDS_EXT_FIFO, fifo_format::EXTENDED),
    ] {
        let mut resolver = Mock::new();
        let pipe = &mut resolver.pipes.iter_mut().find(|(id, _)| *id == 5).unwrap().1;
        pipe.vertex.flags = vs_flags;
        pipe.fragment.as_mut().unwrap().flags = refl::READS_PRIMITIVE_ID;
        let bytes = batch(&frame(5, clear_pass(), vec![direct(primitive, 3)]));
        let view = BatchView::parse(&bytes).unwrap();
        let e = emit_with(&view, &mut resolver, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
        let flags = written(e.stream.words(), idvs_sr::TILER_FLAGS).unwrap() as u32;
        assert_eq!((flags >> 22) & 3, expected_fifo);
        assert_eq!((flags >> 13) & 1, 1, "primitive index enabled for the fragment shader");
    }
}

#[test]
fn fragment_shader_reading_varyings_through_descriptors_lowers_an_attribute_table() {
    let e = run(&frame(13, clear_pass(), vec![direct(3, 3)])).unwrap();
    let vt = e.stream.words();
    // The fragment resource table's entry 0 is the attribute table (RESOURCE: address, contains, size).
    let srt = reg64(vt, idvs_sr::FRAGMENT_SRT).unwrap();
    let srt_at = ((srt & !0x3f) - e.upload_base) as usize;
    let entry0 = le64(&e.upload, srt_at);
    assert_eq!((entry0 >> 56) & 1, 1, "the attribute table contains descriptors");
    assert_eq!(le64(&e.upload, srt_at + 8), 3 * 32, "indices 0..=2, 32 bytes each");
    let table = ((entry0 & ((1 << 56) - 1)) - e.upload_base) as usize;
    // Index 0: RGBA32Float at offset 0; index 1 unused; index 2: RGBA16Float at offset 16.
    assert_eq!(&e.upload[table..table + 32], &attribute_bytes(0x0bf000, 0)[..], "index 0");
    assert!(e.upload[table + 32..table + 64].iter().all(|b| *b == 0), "unused index stays zero");
    assert_eq!(&e.upload[table + 64..table + 96], &attribute_bytes(0x0df000, 16)[..], "index 2");
}

/// The 32-byte attribute descriptor of a varying: VERTEX_PACKET on the hardware varying table (61) at 1024 + offset,
/// buffer 1, the vertex stage's stride (32) and packet stride (48).
fn attribute_bytes(format: u32, offset: i32) -> [u8; 32] {
    let a = crate::mali_v14::Attribute {
        attribute_type: crate::mali_v14::enums::attribute_type::VERTEX_PACKET,
        format,
        table: 61,
        frequency: crate::mali_v14::enums::attribute_frequency::VERTEX,
        offset: 1024 + offset,
        buffer_index: 1,
        attribute_stride: 32,
        packet_stride: 48,
        ..Default::default()
    };
    let mut w = [0u32; 8];
    a.pack_into(&mut w).unwrap();
    let mut out = [0u8; 32];
    for (k, v) in w.iter().enumerate() {
        out[4 * k..4 * k + 4].copy_from_slice(&v.to_le_bytes());
    }
    out
}

#[test]
fn fragment_varying_the_vertex_stage_does_not_write_is_refused() {
    let r = run(&frame(14, clear_pass(), vec![direct(3, 3)]));
    assert!(matches!(r, Err(PlanError::Unsupported(_))), "an LD_VAR input without a vertex offset is not lowered");
}

#[test]
fn varying_formats_map_to_their_mali_attribute_words() {
    assert_eq!(formats::varying_hw(24), Some(0x0bf000), "R32G32B32A32_FLOAT");
    assert_eq!(formats::varying_hw(56), Some(0x0df000), "R16G16B16A16_FLOAT");
    assert_eq!(formats::varying_hw(0), None, "PIPE_FORMAT_NONE has no varying word");
}

#[test]
fn direct_draw_writes_the_draw_sysvals_into_the_vertex_fau() {
    let e = run(&frame(12, clear_pass(), vec![draw_with_sysvals(7)])).unwrap();
    let off = vertex_fau_offset(&e);
    assert_eq!(le32(&e.upload, off + 512 + 48), 4, "first vertex = vertex_start");
    assert_eq!(le32(&e.upload, off + 512 + 52), 0, "base vertex of a direct draw");
    assert_eq!(le32(&e.upload, off + 512 + 56), 7, "base instance");
    assert_eq!(le32(&e.upload, off + 512 + 60), 0, "not an indexed draw");
}

#[test]
fn direct_draw_writes_sparse_core_max_id_to_vs_and_fs_faus() {
    let mut m = Mock::new();
    m.props = sparse_core_props();
    let (vs_at, fs_at) = add_core_max_pipeline(&mut m, 100);
    m.pipes.iter_mut().find(|(h, _)| *h == 100).unwrap().1.vertex.sh.sysvals.push(
        SysvalSlot { id: draw_emit::sysval::FIRST_VERTEX, fau_offset: 512 + 48, size: 4 },
    );
    let bytes = batch(&frame(100, clear_pass(), vec![draw_with_sysvals(7), direct(3, 3)]));
    let view = BatchView::parse(&bytes).unwrap();
    let e = emit_with(&view, &mut m, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
    let draws = draw_fau_addresses(&e);
    assert_eq!(draws.len(), 2);
    for (i, (vs_fau, fs_fau)) in draws.into_iter().enumerate() {
        let vs_off = ((vs_fau & 0x00ff_ffff_ffff_ffff) - e.upload_base) as usize;
        let fs_off = ((fs_fau & 0x00ff_ffff_ffff_ffff) - e.upload_base) as usize;
        assert_eq!(le32(&e.upload, vs_off + vs_at), 21, "VS core max id, draw {i}");
        assert_eq!(le32(&e.upload, fs_off + fs_at), 21, "FS core max id, draw {i}");
    }
}

#[test]
fn fragment_sampler_table_keeps_inline_runtime_and_dummy_slots_distinct() {
    let mut resolver = Mock::new();
    let pipe = &mut resolver.pipes.iter_mut().find(|(id, _)| *id == 5).unwrap().1;
    let sh = &mut pipe.fragment.as_mut().unwrap().sh;
    let inline = [0xa5; DESC_BYTES];
    sh.inline_samplers.push((18, inline));
    sh.sampler_count = 19;
    let sampler_table = sh.sampler_table;
    let runtime = resolver.sampler(40).unwrap();
    let dummy = resolver.dummy_sampler().unwrap();
    let bytes = batch(&frame(5, clear_pass(), vec![direct(3, 3)]));
    let view = BatchView::parse(&bytes).unwrap();
    let e = emit_with(&view, &mut resolver, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
    let srt = reg64(e.stream.words(), idvs_sr::FRAGMENT_SRT).unwrap() & !0x3f;
    let entry = (srt - e.upload_base) as usize + sampler_table as usize * 16;
    let table = ((le64(&e.upload, entry) & 0x00ff_ffff_ffff_ffff) - e.upload_base) as usize;
    let sampler = |slot: usize| &e.upload[table + slot * DESC_BYTES..][..DESC_BYTES];
    assert_eq!(sampler(0), runtime);
    assert_eq!(sampler(17), [0; DESC_BYTES]);
    assert_eq!(sampler(18), inline);
    assert_eq!(sampler(DUMMY_SAMPLER_ENTRY as usize), dummy);
}

#[test]
fn vertex_fau_uses_the_linked_fragment_shaders_noperspective_slots() {
    let mut resolver = Mock::new();
    let pipe = &mut resolver.pipes.iter_mut().find(|(id, _)| *id == 12).unwrap().1;
    let mask_at = 512 + 96;
    pipe.vertex.sh.sysvals.push(SysvalSlot { id: 9, fau_offset: mask_at, size: 4 });
    pipe.fragment.as_mut().unwrap().varyings = vec![
        VaryingAttr { index: 0, format: 24, offset: 0, noperspective: false },
        VaryingAttr { index: 2, format: 56, offset: 16, noperspective: true },
        VaryingAttr { index: 31, format: 56, offset: 24, noperspective: true },
    ];
    let bytes = batch(&frame(12, clear_pass(), vec![draw_with_sysvals(0)]));
    let view = BatchView::parse(&bytes).unwrap();
    let e = emit_with(&view, &mut resolver, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
    assert_eq!(le32(&e.upload, vertex_fau_offset(&e) + mask_at as usize), (1 << 2) | (1 << 31));
}

#[test]
fn indirect_draw_loads_the_arguments_and_patches_the_sysvals_on_the_gpu() {
    let args = PLJ110NmDrawIndirectPayload { primitive: 3, reserved: 0, indirect: tok(7), indirect_offset: 16 };
    let e = run(&frame(12, clear_pass(), vec![(plj110nm_opcode::DRAW_INDIRECT, as_bytes(&args))])).unwrap();
    let vt = after_heap_set(e.stream.words());
    assert_eq!(count_op(vt, cs_opcode::RUN_IDVS2), 1);
    assert_eq!(count_op(vt, cs_opcode::LOAD_MULTIPLE), 1, "the arguments load into SR33..37");
    assert_eq!(reg64(vt, crate::cs::SCRATCH), Some(0x2000_0010), "from the argument address");
    assert_eq!(count_op(vt, cs_opcode::STORE_MULTIPLE), 2, "first vertex and base instance are patched into the FAU block");
    assert_eq!(le32(&e.upload, vertex_fau_offset(&e) + 512 + 60), 0, "is-indexed is 0 for DRAW_INDIRECT");
}

#[test]
fn indirect_draw_writes_sparse_core_max_id_to_vs_and_fs_faus_without_a_store() {
    let mut m = Mock::new();
    m.props = sparse_core_props();
    let (vs_at, fs_at) = add_core_max_pipeline(&mut m, 100);
    let args = PLJ110NmDrawIndirectPayload { primitive: 3, reserved: 0, indirect: tok(7), indirect_offset: 16 };
    let bytes = batch(&frame(100, clear_pass(), vec![(plj110nm_opcode::DRAW_INDIRECT, as_bytes(&args))]));
    let view = BatchView::parse(&bytes).unwrap();
    let e = emit_with(&view, &mut m, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
    let vt = after_heap_set(e.stream.words());
    assert_eq!(count_op(vt, cs_opcode::LOAD_MULTIPLE), 1, "indirect arguments are still loaded");
    assert_eq!(count_op(vt, cs_opcode::STORE_MULTIPLE), 0, "core max id is constant, not patched on the GPU");
    let (vs_fau, fs_fau) = draw_fau_addresses(&e).into_iter().next().unwrap();
    let vs_off = ((vs_fau & 0x00ff_ffff_ffff_ffff) - e.upload_base) as usize;
    let fs_off = ((fs_fau & 0x00ff_ffff_ffff_ffff) - e.upload_base) as usize;
    assert_eq!(le32(&e.upload, vs_off + vs_at), 21);
    assert_eq!(le32(&e.upload, fs_off + fs_at), 21);
}

#[test]
fn other_render_sysvals_remain_refused() {
    let mut m = Mock::new();
    let mut pipe = m.render_pipeline(5).unwrap();
    pipe.fragment.as_mut().unwrap().sh.sysvals =
        vec![SysvalSlot { id: draw_emit::sysval::FIRST_VERTEX, fau_offset: 512 + 48, size: 4 }];
    m.pipes.push((100, pipe));
    let bytes = batch(&frame(100, clear_pass(), vec![direct(3, 3)]));
    let view = BatchView::parse(&bytes).unwrap();
    let result = emit_with(&view, &mut m, &mut Upload::new(UP_BASE, UP_CAP));
    assert!(matches!(result, Err(PlanError::Unsupported("draw system value read by the fragment stage is not lowered"))));
}

#[test]
fn indexed_indirect_draw_folds_the_index_offset_and_patches_the_base_vertex() {
    let args = PLJ110NmDrawIndexedIndirectPayload {
        primitive: 3,
        index_type: 0,
        index_buffer: tok(7),
        index_offset: 8,
        indirect: tok(7),
        indirect_offset: 0,
    };
    let e = run(&frame(12, clear_pass(), vec![(plj110nm_opcode::DRAW_INDEXED_INDIRECT, as_bytes(&args))])).unwrap();
    let vt = after_heap_set(e.stream.words());
    assert_eq!(count_op(vt, cs_opcode::LOAD_MULTIPLE), 1);
    assert_eq!(count_op(vt, cs_opcode::STORE_MULTIPLE), 3, "first vertex, base vertex and base instance");
    assert_eq!(reg64(vt, idvs_sr::INDEX_BUFFER), Some(0x2000_0008), "index offset folded into the buffer address");
    assert_eq!(written(vt, idvs_sr::INDEX_BUFFER_SIZE), Some(4088));
    assert_eq!(le32(&e.upload, vertex_fau_offset(&e) + 512 + 60), u32::MAX, "is-indexed");
}

#[test]
fn mixed_batch_orders_compute_and_render_through_the_counters() {
    let mut cmds = vec![compute_bind(), dispatch_cmd([2, 1, 1])];
    cmds.extend(frame(11, clear_pass(), vec![direct(3, 3)]));
    cmds.push(dispatch_cmd([1, 1, 1]));
    let e = run(&cmds).unwrap();
    assert_eq!(e.subqueue, csf::SUBQUEUE_VERTEX_TILER);
    let comp = e.compute.as_ref().expect("compute stream of a mixed batch").words();
    let vt = e.stream.words();
    let frag = e.fragment.as_ref().expect("fragment stream").words();
    assert_eq!(count_op(comp, cs_opcode::RUN_COMPUTE), 2, "two dispatches");
    assert_eq!(count_op(comp, cs_opcode::SYNC_ADD64), 1, "the segment before the pass signals compute-done");
    assert_eq!(count_op(comp, cs_opcode::SYNC_WAIT64), 1, "the segment after the pass waits for the fragment job");
    // The last write of the wait's data register is the wait (the signal wrote 1 to the same register first).
    let last = comp.iter().rev().find_map(|w| (((w >> 48) & 0xff) as u32 == crate::cs::SCRATCH + 18 && (w >> 56) as u8 == (csf::move48(0, 0) >> 56) as u8).then_some(w & 0xffff_ffff_ffff));
    assert_eq!(last, Some(0), "waits until one pass is done (value - 1)");
    assert_eq!(count_op(vt, cs_opcode::SYNC_WAIT64), 1, "the pass's draws wait for the compute segment");
    assert_eq!(count_op(frag, cs_opcode::SYNC_WAIT64), 2, "compute-done and tiler-done");
    assert_eq!(count_op(frag, cs_opcode::SYNC_ADD64), 1, "fragment-done");
}

#[test]
fn compute_before_and_after_a_clear_pass_is_ordered_without_a_vertex_stream() {
    let mut cmds = vec![compute_bind(), dispatch_cmd([1, 1, 1])];
    cmds.extend(pass_cmds(&clear_pass()));
    cmds.push(dispatch_cmd([1, 1, 1]));
    let e = run(&cmds).unwrap();
    assert_eq!(e.subqueue, csf::SUBQUEUE_COMPUTE, "no draws: the compute stream is the main stream");
    assert!(e.compute.is_none());
    let main = e.stream.words();
    let frag = e.fragment.as_ref().expect("fragment stream").words();
    assert_eq!(count_op(main, cs_opcode::SYNC_ADD64), 1, "compute-done before the pass");
    assert_eq!(count_op(main, cs_opcode::SYNC_WAIT64), 1, "compute after the pass waits for the fragment job");
    assert_eq!(count_op(frag, cs_opcode::SYNC_WAIT64), 1, "the clear pass waits for the compute segment");
    assert_eq!(count_op(frag, cs_opcode::SYNC_ADD64), 1);
}

#[test]
fn sixty_four_draw_passes_share_one_heap_in_one_batch() {
    let mut cmds = Vec::new();
    for _ in 0..64 {
        cmds.extend(frame(11, clear_pass(), vec![direct(3, 3)]));
    }
    let bytes = batch(&cmds);
    let view = BatchView::parse(&bytes).unwrap();
    let mut m = Mock::new();
    let mut up = Upload::new(UP_BASE, UP_CAP);
    let e = emit_with(&view, &mut m, &mut up).unwrap();
    assert_eq!(count_op(e.stream.words(), cs_opcode::RUN_IDVS2), 64);
    assert_eq!(count_op(e.stream.words(), cs_opcode::FINISH_TILING), 64);
    assert_eq!(count_op(e.fragment.as_ref().unwrap().words(), cs_opcode::RUN_FRAGMENT2), 64);
    assert_eq!(m.scratch_calls, 1, "the tiler heap and geometry area are allocated once per batch");
}

#[test]
fn render_passes_beyond_the_batch_cap_are_refused() {
    let mut cmds = Vec::new();
    for _ in 0..=MAX_RENDER_PASSES {
        cmds.extend(pass_cmds(&clear_pass()));
    }
    assert!(matches!(run(&cmds), Err(PlanError::Exhausted(_))));
}

#[test]
fn stencil_only_pass_lowers_to_the_s_target() {
    let mut p = clear_pass();
    p.depth = PLJ110NmAttachment::default();
    p.stencil = attachment(33, load::CLEAR, store::STORE, [3.0, 0.0, 0.0, 0.0]);
    let e = run(&pass_cmds(&p)).unwrap();
    assert_eq!(count_op(e.fragment.as_ref().unwrap().words(), cs_opcode::RUN_FRAGMENT2), 1);
}

#[test]
fn depth_and_stencil_in_separate_planes_lower_together() {
    let mut p = clear_pass();
    p.stencil = attachment(33, load::CLEAR, store::STORE, [3.0, 0.0, 0.0, 0.0]);
    let e = run(&pass_cmds(&p)).unwrap();
    assert_eq!(count_op(e.fragment.as_ref().unwrap().words(), cs_opcode::RUN_FRAGMENT2), 1);
}

#[test]
fn combined_depth_stencil_pass_lowers_through_its_plane_views() {
    // The frontend passes the Z32 plane view (depth) and the S8 plane view (stencil) of one combined texture.
    let mut p = clear_pass();
    p.depth = attachment(34, load::CLEAR, store::STORE, [1.0, 0.0, 0.0, 0.0]);
    p.stencil = attachment(35, load::CLEAR, store::STORE, [3.0, 0.0, 0.0, 0.0]);
    let bytes = batch(&pass_cmds(&p));
    let batch_view = BatchView::parse(&bytes).unwrap();
    let mut m = Mock::new();
    m.images.push((34, ImageView { desc: view(260, DEPTH32, plj110nm_image_layout::LINEAR), resource_va: DEPTH_VA }));
    m.images.push((35, ImageView { desc: view(260, STENCIL8, plj110nm_image_layout::LINEAR), resource_va: DEPTH_VA }));
    let mut up = Upload::new(UP_BASE, UP_CAP);
    let e = emit_with(&batch_view, &mut m, &mut up).expect("a combined depth/stencil pass with its plane views lowers");
    assert!(e.upload.len() > 0, "the framebuffer descriptors were written");
}

// ---- triangle line fill and line primitives ----

fn fill_lines() -> (u16, Vec<u8>) {
    (plj110nm_opcode::SET_RASTER, as_bytes(&PLJ110NmRasterPayload { cull_mode: 0, front_winding: 1, fill_mode: 1, depth_clip_mode: 0 }))
}

/// The little-endian u32 indices of the upload image at a GPU address.
fn uploaded_indices(e: &Emitted, va: u64, count: usize) -> Vec<u32> {
    let at = (va - e.upload_base) as usize;
    e.upload[at..at + 4 * count].chunks_exact(4).map(|c| u32::from_le_bytes(c.try_into().unwrap())).collect()
}

#[test]
fn line_fill_direct_triangles_draw_their_edges_as_lines() {
    let e = run(&frame(5, clear_pass(), vec![fill_lines(), direct(3, 6)])).unwrap();
    let vt = e.stream.words();
    assert_eq!(count_op(vt, cs_opcode::RUN_IDVS2), 1);
    assert_eq!(written(vt, idvs_sr::INDEX_COUNT), Some(12));
    assert_eq!(written(vt, idvs_sr::INDEX_BUFFER_SIZE), Some(48));
    assert_eq!(written(vt, idvs_sr::INDEX_OFFSET), Some(0));
    let (lines, uint32) = (dr::draw_mode(dr::prim::LINE).unwrap(), dr::index_type(dr::mtl::INDEX_UINT32).unwrap().0);
    assert_eq!(written(vt, idvs_sr::TILER_FLAGS), Some(u64::from(dr::primitive_flags(lines, uint32, true, false, false, false).unwrap().0)));
    assert_eq!(written(vt, idvs_sr::LINE_WIDTH), Some(u64::from(dr::LINE_WIDTH_ONE)));
    let va = reg64(vt, idvs_sr::INDEX_BUFFER).unwrap();
    assert_eq!(uploaded_indices(&e, va, 12), vec![0, 1, 1, 2, 2, 0, 3, 4, 4, 5, 5, 3]);
}

#[test]
fn line_fill_indexed_triangles_read_the_index_contents() {
    let call = (
        plj110nm_opcode::DRAW_INDEXED,
        as_bytes(&PLJ110NmDrawIndexedPayload { primitive: 3, index_type: 0, index_buffer: tok(7), index_offset: 0, index_count: 6, instance_count: 1, base_vertex: 0, base_instance: 0 }),
    );
    let e = run(&frame(5, clear_pass(), vec![fill_lines(), call])).unwrap();
    let vt = e.stream.words();
    assert_eq!(written(vt, idvs_sr::INDEX_COUNT), Some(12));
    let va = reg64(vt, idvs_sr::INDEX_BUFFER).unwrap();
    assert_eq!(uploaded_indices(&e, va, 12), vec![0, 1, 1, 2, 2, 0, 2, 3, 3, 0, 0, 2]);
}

#[test]
fn line_fill_refuses_indirect_and_culled_draws() {
    let args = PLJ110NmDrawIndirectPayload { primitive: 3, reserved: 0, indirect: tok(7), indirect_offset: 0 };
    let r = run(&frame(5, clear_pass(), vec![fill_lines(), (plj110nm_opcode::DRAW_INDIRECT, as_bytes(&args))]));
    assert!(matches!(r, Err(PlanError::Unsupported(_))), "the vertex count of an indirect draw is only known on the GPU");
    let culled = (plj110nm_opcode::SET_RASTER, as_bytes(&PLJ110NmRasterPayload { cull_mode: 2, front_winding: 1, fill_mode: 1, depth_clip_mode: 0 }));
    let r = run(&frame(5, clear_pass(), vec![culled, direct(3, 3)]));
    assert!(matches!(r, Err(PlanError::Unsupported(_))), "culled edges need vertex positions");
}

#[test]
fn line_draws_set_line_width_and_triangle_draws_do_not() {
    let lines = run(&frame(5, clear_pass(), vec![direct(1, 4)])).unwrap();
    assert_eq!(written(lines.stream.words(), idvs_sr::LINE_WIDTH), Some(u64::from(dr::LINE_WIDTH_ONE)));
    let strip = run(&frame(5, clear_pass(), vec![direct(2, 4)])).unwrap();
    assert_eq!(written(strip.stream.words(), idvs_sr::LINE_WIDTH), Some(u64::from(dr::LINE_WIDTH_ONE)));
    let tris = run(&frame(5, clear_pass(), vec![direct(3, 3)])).unwrap();
    assert_eq!(written(tris.stream.words(), idvs_sr::LINE_WIDTH), None);
}

/// Runs a pass whose colour and depth views (30, 31) have `samples` samples.
fn ms_run(p: &PLJ110NmRenderPassPayload, samples: u32) -> Result<Emitted, PlanError> {
    let bytes = batch(&pass_cmds(p));
    let view_ = BatchView::parse(&bytes)?;
    let mut m = Mock::new();
    for (id, iv) in m.images.iter_mut() {
        if *id == 30 || *id == 31 {
            iv.desc.texture.samples = samples;
        }
    }
    let mut up = Upload::new(UP_BASE, UP_CAP);
    emit_with(&view_, &mut m, &mut up)
}

#[test]
fn multisampled_pass_stores_every_sample_with_the_pattern_and_lut() {
    let mut p = clear_pass();
    p.sample_count = 4;
    let e = ms_run(&p, 4).unwrap();
    let w = e.fragment.as_ref().unwrap().words().to_vec();
    // Four samples, rotated 4x grid; the tile holds 16 B per pixel (4 B x 4 samples; Mali-G1 budget 32768 >> 4 =
    // 2048 on rt and z), so the tile is 2048 px and the colour allocation is 16 B x 2048 px.
    let mut want = [0u32; 16];
    FragmentFlags1 { sample_count: 4, sample_pattern: crate::mali_v14::enums::sample_pattern::ROTATED_4X_GRID, effective_tile_size: 2048, first_provoking_vertex: true, render_target_count: 1, color_buffer_allocation: 32768, ..Default::default() }
        .pack_into(&mut want)
        .unwrap();
    assert_eq!(written(&w, sr::FLAGS_1), Some(u64::from(want[0])));
    // The colour attachment writes back LAYERED (every sample stored): writeback_msaa is bits 44..46 of the RT.
    let rtd = written_pair(&w, sr::RTD_POINTER);
    let rt = &e.upload[(rtd - UP_BASE) as usize..][..64];
    assert_eq!((le32(rt, 4) >> 12) & 3, msaa::LAYERED);
    // SAMPLE_POSITION_ARRAY_POINTER: the rotated 4x block of the LUT uploaded with the pass (two positions shown).
    let spp = written_pair(&w, sr::SAMPLE_POSITION_ARRAY_POINTER);
    assert_eq!(&e.upload[(spp - UP_BASE) as usize..][..8], &[96, 0, 32, 0, 224, 0, 96, 0]);
}

#[test]
fn multisample_draw_uses_the_same_pattern_for_tiler_and_fragment() {
    for samples in [2, 4] {
        let mut m = Mock::new();
        m.pipes.iter_mut().find(|(id, _)| *id == 5).unwrap().1.sample_count = samples;
        for (id, iv) in &mut m.images {
            if *id == 30 || *id == 31 {
                iv.desc.texture.samples = samples;
            }
        }
        let mut pass = clear_pass();
        pass.sample_count = samples;
        let bytes = batch(&frame(5, pass, vec![direct(3, 3)]));
        let view = BatchView::parse(&bytes).unwrap();
        let e = emit_with(&view, &mut m, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
        let tiler = written_pair(e.stream.words(), idvs_sr::TILER_CTX);
        let frag = e.fragment.as_ref().unwrap();
        let pattern = render::sample_pattern_of(samples).unwrap();
        assert_eq!((le32(&e.upload, (tiler - UP_BASE) as usize + 8) >> 13) & 7, pattern);
        assert_eq!((written(frag.words(), sr::FLAGS_1).unwrap() >> 3) & 7, u64::from(pattern));
    }
}

#[test]
fn multisample_resolve_writes_the_resolve_view_with_average() {
    let mut p = clear_pass();
    p.sample_count = 4;
    p.color[0].store_action = store::MULTISAMPLE_RESOLVE;
    p.color[0].resolve_view = 32;
    let e = ms_run(&p, 4).unwrap();
    let w = e.fragment.as_ref().unwrap().words().to_vec();
    let rtd = written_pair(&w, sr::RTD_POINTER);
    let rt = &e.upload[(rtd - UP_BASE) as usize..][..64];
    assert_eq!((le32(rt, 4) >> 12) & 3, msaa::AVERAGE, "MultisampleResolve averages the samples at writeback");
}

#[test]
fn depth_multisample_resolve_writes_sample0_to_the_resolve_view() {
    let mut p = clear_pass();
    p.sample_count = 4;
    p.depth.store_action = store::MULTISAMPLE_RESOLVE;
    p.depth.resolve_view = 34;
    let e = ms_run(&p, 4).unwrap();
    let w = e.fragment.as_ref().unwrap().words().to_vec();
    let dbd = written_pair(&w, sr::DBD_POINTER);
    let zs = &e.upload[(dbd - UP_BASE) as usize..][..64];
    assert_eq!((le32(zs, 0) >> 8) & 3, msaa::SINGLE, "depth resolve is sample 0 (SINGLE), not AVERAGE or LAYERED");
    assert_eq!(u64::from_le_bytes(zs[32..40].try_into().unwrap()), DEPTH_VA + 0x8_0000, "the resolve view is the ZS writeback target");
    // Two samples resolve the same way.
    p.sample_count = 2;
    assert!(ms_run(&p, 2).is_ok(), "2x depth MultisampleResolve");
}

#[test]
fn multisample_refusals_are_unsupported_or_malformed() {
    let mut p = clear_pass();
    p.sample_count = 8;
    assert!(matches!(ms_run(&p, 8), Err(PlanError::Unsupported(_))), "8x is refused");
    let mut p = clear_pass();
    p.sample_count = 4;
    p.color[0].store_action = store::STORE_AND_MULTISAMPLE_RESOLVE;
    assert!(matches!(ms_run(&p, 4), Err(PlanError::Unsupported(_))), "StoreAndMultisampleResolve");
    let mut p = clear_pass();
    p.sample_count = 4;
    p.color[0].load_action = load::LOAD;
    assert!(ms_run(&p, 4).is_ok(), "colour LOAD in a multisampled pass is preloaded per sample");
    let mut p = clear_pass();
    p.sample_count = 4;
    p.color[0].store_action = store::MULTISAMPLE_RESOLVE;
    assert!(matches!(ms_run(&p, 4), Err(PlanError::Unsupported(_))), "MultisampleResolve without a resolve view");
    let mut p = clear_pass();
    p.sample_count = 4;
    p.depth.store_action = store::MULTISAMPLE_RESOLVE;
    assert!(matches!(ms_run(&p, 4), Err(PlanError::Unsupported(_))), "depth MultisampleResolve without a resolve view");
    let mut p = clear_pass();
    p.sample_count = 4;
    p.depth.store_action = store::STORE_AND_MULTISAMPLE_RESOLVE;
    p.depth.resolve_view = 34;
    assert!(matches!(ms_run(&p, 4), Err(PlanError::Unsupported(_))), "depth StoreAndMultisampleResolve");
    let mut p = clear_pass();
    p.color[0].store_action = store::MULTISAMPLE_RESOLVE;
    p.color[0].resolve_view = 32;
    assert!(matches!(ms_run(&p, 1), Err(PlanError::Unsupported(_))), "resolve view on a single-sample pass");
    let mut p = clear_pass();
    p.sample_count = 4;
    assert!(matches!(run(&pass_cmds(&p)), Err(PlanError::Malformed(_))), "single-sample views in a 4x pass");
}

#[test]
fn store_and_multisample_resolve_runs_a_resolve_job_after_the_store() {
    let mut p = clear_pass();
    p.sample_count = 4;
    p.color[0].store_action = store::STORE_AND_MULTISAMPLE_RESOLVE;
    p.color[0].resolve_view = 32;
    let e = ms_run(&p, 4).unwrap();
    let words = e.fragment.as_ref().expect("fragment stream").words().to_vec();
    let jobs = words.iter().filter(|w| (**w >> 56) as u32 == cs_opcode::RUN_FRAGMENT2).count();
    assert_eq!(jobs, 2, "the store job, then the resolve job");
    let lut_pointers: Vec<_> = words.iter().copied()
        .filter(|w| crate::cs::opcode(*w) == cs_opcode::MOVE48
            && (w >> 48) & 0xff == u64::from(sr::SAMPLE_POSITION_ARRAY_POINTER))
        .map(|w| w & 0xffff_ffff_ffff)
        .collect();
    let rotated = render::sample_positions_offset(render::sample_pattern_of(4).unwrap());
    let single = render::sample_positions_offset(render::sample_pattern_of(1).unwrap());
    assert!(lut_pointers[1] >= UP_BASE);
    assert_eq!(lut_pointers, [lut_pointers[1] - single + rotated, lut_pointers[1]]);
    // The resolve job's pre-frame DRAW names the RESOLVE_COLOR program.
    assert!(e.upload.windows(8).any(|w| w == RESOLVE_SPD.to_le_bytes()), "RESOLVE_COLOR program in the frame DCD");
    // Refused: StoreAndMultisampleResolve without a resolve view, and on a colour attachment after the first.
    let mut no_view = p.clone();
    no_view.color[0].resolve_view = 0;
    assert!(matches!(ms_run(&no_view, 4), Err(PlanError::Unsupported(_))));
}

#[test]
fn multisample_colour_load_is_preloaded_per_sample() {
    let mut p = clear_pass();
    p.sample_count = 4;
    p.color[0].load_action = load::LOAD;
    let e = ms_run(&p, 4).unwrap();
    assert!(e.upload.windows(8).any(|w| w == PRELOAD_COLOR_SPD.to_le_bytes()), "colour preload program in the frame DCD");
    let frag = e.fragment.as_ref().expect("fragment stream").words().to_vec();
    assert_eq!(frag.iter().filter(|w| (**w >> 56) as u32 == cs_opcode::RUN_FRAGMENT2).count(), 1);
}

#[test]
fn promoted_fau_constants_are_written_to_stage_fau_block() {
    let mut m = Mock::new();
    m.pipes[0].1.fragment.as_mut().unwrap().sh.fau_words = 2;
    m.pipes[0].1.fragment.as_mut().unwrap().sh.fau_const_offset = 0;
    m.pipes[0].1.fragment.as_mut().unwrap().sh.fau_consts = vec![0x0000_0020, 0x0800_1020];
    let mut p = clear_pass();
    p.depth = PLJ110NmAttachment::default();
    let cmds = vec![
        (plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&p)),
        (plj110nm_opcode::BIND_RENDER_PIPELINE, as_bytes(&5u64)),
        (plj110nm_opcode::DRAW, as_bytes(&PLJ110NmDrawPayload { primitive: dr::prim::TRIANGLE, vertex_start: 0, vertex_count: 3, instance_count: 1, base_instance: 0, reserved: 0 })),
        (plj110nm_opcode::END_RENDER_PASS, Vec::new()),
    ];
    let bytes = batch(&cmds);
    let bv = BatchView::parse(&bytes).unwrap();
    let mut up = Upload::new(UP_BASE, UP_CAP);
    let e = emit_with(&bv, &mut m, &mut up).unwrap();
    let mut want = [0u8; 8];
    want[..4].copy_from_slice(&0x0000_0020u32.to_le_bytes());
    want[4..].copy_from_slice(&0x0800_1020u32.to_le_bytes());
    assert!(e.upload.windows(8).any(|w| w == want), "fragment FAU block must carry promoted fau_consts");
}

#[test]
fn raw_blit_encodes_bgra8_texture_as_r32_uint_with_identity_swizzle() {
    let copy = PLJ110NmCopyBufferTexturePayload {
        buffer: PLJ110NmResourceToken { id: 7, generation: 0, kind: 0, flags: 0 },
        buffer_offset: 0,
        bytes_per_row: 256,
        bytes_per_image: 256 * 48,
        texture: 30,
        slice: 0,
        level: 0,
        origin: [0, 0, 0],
        size: [64, 48, 1],
        options: 0,
        reserved: 0,
    };
    let e = run(&[(plj110nm_opcode::BLIT_COPY_BUFFER_TO_TEXTURE, as_bytes(&copy))]).unwrap();
    let want = desc::texture(&view(BGRA8, 53, plj110nm_image_layout::LINEAR), COLOR_VA, UP_BASE).unwrap().descriptor;
    let bgra = desc::texture(&view(BGRA8, BGRA8, plj110nm_image_layout::LINEAR), COLOR_VA, UP_BASE).unwrap().descriptor;
    assert!(e.upload.windows(8).any(|w| w == &want[..8]), "raw blit should encode R32_UINT Texture descriptor");
    assert!(!e.upload.windows(8).any(|w| w == &bgra[..8]), "raw blit must not encode BGRA8_UNORM Texture descriptor");
}

#[test]
fn direct_triangle_draw_pads_partial_vertex_group_with_limit() {
    let mut resolver = Mock::new();
    let pipe = &mut resolver.pipes.iter_mut().find(|(id, _)| *id == 12).unwrap().1;
    let limit_at = 512 + 144;
    pipe.vertex.sh.sysvals.push(SysvalSlot { id: 12, fau_offset: limit_at, size: 4 });

    let emit_direct = |r: &mut Mock, start: u32, count: u32| {
        let p = PLJ110NmDrawPayload { primitive: 3, reserved: 0, vertex_start: start, vertex_count: count, instance_count: 1, base_instance: 0 };
        let bytes = batch(&frame(12, clear_pass(), vec![(plj110nm_opcode::DRAW, as_bytes(&p))]));
        let view = BatchView::parse(&bytes).unwrap();
        emit_with(&view, r, &mut Upload::new(UP_BASE, UP_CAP)).unwrap()
    };

    // 9-vertex triangle list (partial 12-vertex group) -> padded to 12, limit = 4 + 9 = 13.
    let e_pad = emit_direct(&mut resolver, 4, 9);
    assert_eq!(written(e_pad.stream.words(), idvs_sr::INDEX_COUNT), Some(12));
    assert_eq!(le32(&e_pad.upload, vertex_fau_offset(&e_pad) + limit_at as usize), 13);

    // 12-vertex triangle list (full 12-vertex group) -> unpadded, limit = 0 (disabled).
    let e_full = emit_direct(&mut resolver, 4, 12);
    assert_eq!(written(e_full.stream.words(), idvs_sr::INDEX_COUNT), Some(12));
    assert_eq!(le32(&e_full.upload, vertex_fau_offset(&e_full) + limit_at as usize), 0);

    // Indexed 9-vertex triangle list -> unpadded, limit = 0 (disabled).
    let ix = PLJ110NmDrawIndexedPayload { primitive: 3, index_type: 0, index_count: 9, index_buffer: tok(7), index_offset: 0, instance_count: 1, base_vertex: 4, base_instance: 0 };
    let bytes_ix = batch(&frame(12, clear_pass(), vec![(plj110nm_opcode::DRAW_INDEXED, as_bytes(&ix))]));
    let view_ix = BatchView::parse(&bytes_ix).unwrap();
    let e_ix = emit_with(&view_ix, &mut resolver, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
    assert_eq!(written(e_ix.stream.words(), idvs_sr::INDEX_COUNT), Some(9));
    assert_eq!(le32(&e_ix.upload, vertex_fau_offset(&e_ix) + limit_at as usize), 0);
}

#[test]
#[ignore]
fn bench_multi_draw_render_pass() {
    use std::time::Instant;
    const DRAWS: usize = 200;
    const ITERS: usize = 1000;
    const BENCH_UP_CAP: u64 = 16 * 1024 * 1024;

    let bytes_one = batch(&frame(12, clear_pass(), vec![direct(3, 6)]));
    let view_one = BatchView::parse(&bytes_one).unwrap();

    let mut body_same = Vec::with_capacity(DRAWS);
    for _ in 0..DRAWS {
        body_same.push(direct(3, 6));
    }
    let bytes_same = batch(&frame(12, clear_pass(), body_same));
    let view_same = BatchView::parse(&bytes_same).unwrap();

    let mut body_rebind = Vec::with_capacity(DRAWS * 3);
    for i in 0..DRAWS {
        body_rebind.push((
            plj110nm_opcode::SET_BINDINGS,
            as_bytes(&PLJ110NmBindPayload {
                stage: plj110nm_bind_stage::VERTEX,
                kind: plj110nm_bind_kind::BUFFER,
                index: 0,
                resource: tok(7),
                offset: ((i & 7) * 64) as u64,
                ..Default::default()
            }),
        ));
        body_rebind.push((
            plj110nm_opcode::SET_BINDINGS,
            as_bytes(&PLJ110NmBindPayload {
                stage: plj110nm_bind_stage::FRAGMENT,
                kind: plj110nm_bind_kind::TEXTURE,
                index: 0,
                handle: 30,
                ..Default::default()
            }),
        ));
        body_rebind.push(direct(3, 6));
    }
    let bytes_rebind = batch(&frame(12, clear_pass(), body_rebind));
    let view_rebind = BatchView::parse(&bytes_rebind).unwrap();

    let mut body_rebind_tex = Vec::with_capacity(DRAWS * 3);
    for i in 0..DRAWS {
        body_rebind_tex.push((
            plj110nm_opcode::SET_BINDINGS,
            as_bytes(&PLJ110NmBindPayload {
                stage: plj110nm_bind_stage::VERTEX,
                kind: plj110nm_bind_kind::BUFFER,
                index: 0,
                resource: tok(7),
                offset: ((i & 7) * 64) as u64,
                ..Default::default()
            }),
        ));
        body_rebind_tex.push((
            plj110nm_opcode::SET_BINDINGS,
            as_bytes(&PLJ110NmBindPayload {
                stage: plj110nm_bind_stage::FRAGMENT,
                kind: plj110nm_bind_kind::TEXTURE,
                index: 0,
                handle: if (i & 1) == 0 { 30 } else { 99 },
                ..Default::default()
            }),
        ));
        body_rebind_tex.push(direct(3, 6));
    }
    let bytes_rebind_tex = batch(&frame(12, clear_pass(), body_rebind_tex));
    let view_rebind_tex = BatchView::parse(&bytes_rebind_tex).unwrap();

    let mut body_indexed = Vec::with_capacity(DRAWS * 3);
    for i in 0..DRAWS {
        body_indexed.push((
            plj110nm_opcode::SET_BINDINGS,
            as_bytes(&PLJ110NmBindPayload {
                stage: plj110nm_bind_stage::VERTEX,
                kind: plj110nm_bind_kind::BUFFER,
                index: 0,
                resource: tok(7),
                offset: ((i & 7) * 64) as u64,
                ..Default::default()
            }),
        ));
        body_indexed.push((
            plj110nm_opcode::SET_BINDINGS,
            as_bytes(&PLJ110NmBindPayload {
                stage: plj110nm_bind_stage::FRAGMENT,
                kind: plj110nm_bind_kind::TEXTURE,
                index: 0,
                handle: if (i & 1) == 0 { 30 } else { 99 },
                ..Default::default()
            }),
        ));
        body_indexed.push((
            plj110nm_opcode::DRAW_INDEXED,
            as_bytes(&PLJ110NmDrawIndexedPayload {
                primitive: 3,
                index_type: 0,
                index_buffer: tok(7),
                index_offset: 0,
                index_count: 6,
                instance_count: 1,
                base_vertex: 0,
                base_instance: 0,
            }),
        ));
    }
    let bytes_indexed = batch(&frame(12, clear_pass(), body_indexed));
    let view_indexed = BatchView::parse(&bytes_indexed).unwrap();

    let mut resolver = Mock::new();
    if let Some((_, img)) = resolver.images.iter().find(|(h, _)| *h == 30).cloned() {
        resolver.images.push((99, img));
    }
    let mut scratch = Vec::new();
    // Warmup CPU frequency + allocator
    for _ in 0..200 {
        let mut up = Upload::with_buffer(UP_BASE, BENCH_UP_CAP, scratch);
        let e = emit_with(&view_same, &mut resolver, &mut up).unwrap();
        scratch = e.upload;
    }

    let t_one = Instant::now();
    for _ in 0..ITERS {
        let mut up = Upload::with_buffer(UP_BASE, BENCH_UP_CAP, scratch);
        let e = emit_with(&view_one, &mut resolver, &mut up).unwrap();
        scratch = e.upload;
    }
    let dt_one = t_one.elapsed();

    let mut same_upload_bytes = 0;
    let t0 = Instant::now();
    for _ in 0..ITERS {
        let mut up = Upload::with_buffer(UP_BASE, BENCH_UP_CAP, scratch);
        let e = emit_with(&view_same, &mut resolver, &mut up).unwrap();
        same_upload_bytes = e.upload.len();
        scratch = e.upload;
    }
    let dt_same = t0.elapsed();

    let mut up = Upload::with_buffer(UP_BASE, BENCH_UP_CAP, scratch);
    let e = emit_with(&view_rebind, &mut resolver, &mut up).unwrap();
    let rebind_upload_bytes = e.upload.len();
    scratch = e.upload;

    let t1 = Instant::now();
    for _ in 0..ITERS {
        let mut up = Upload::with_buffer(UP_BASE, BENCH_UP_CAP, scratch);
        let e = emit_with(&view_rebind, &mut resolver, &mut up).unwrap();
        scratch = e.upload;
    }
    let dt_rebind = t1.elapsed();
    let mut rebind_tex_upload_bytes = 0usize;
    let t2 = Instant::now();
    for _ in 0..ITERS {
        let mut up = Upload::with_buffer(UP_BASE, BENCH_UP_CAP, scratch);
        let e = emit_with(&view_rebind_tex, &mut resolver, &mut up).unwrap();
        rebind_tex_upload_bytes = e.upload.len();
        scratch = e.upload;
    }
    let dt_rebind_tex = t2.elapsed();
    let mut indexed_upload_bytes = 0usize;
    let t3 = Instant::now();
    for _ in 0..ITERS {
        let mut up = Upload::with_buffer(UP_BASE, BENCH_UP_CAP, scratch);
        let e = emit_with(&view_indexed, &mut resolver, &mut up).unwrap();
        indexed_upload_bytes = e.upload.len();
        scratch = e.upload;
    }
    let dt_indexed = t3.elapsed();
    let _ = scratch;

    println!(
        "1-draw     (  1 draw ): {:.1} us/pass",
        dt_one.as_secs_f64() * 1e6 / ITERS as f64,
    );
    println!(
        "same-bind  (200 draws): {:.1} us/pass ({:.0} ns/draw), upload={} B",
        dt_same.as_secs_f64() * 1e6 / ITERS as f64,
        (dt_same.as_secs_f64() - dt_one.as_secs_f64()) * 1e9 / (ITERS * (DRAWS - 1)) as f64,
        same_upload_bytes
    );
    println!(
        "rebind     (200 draws): {:.1} us/pass ({:.0} ns/draw), upload={} B",
        dt_rebind.as_secs_f64() * 1e6 / ITERS as f64,
        (dt_rebind.as_secs_f64() - dt_one.as_secs_f64()) * 1e9 / (ITERS * (DRAWS - 1)) as f64,
        rebind_upload_bytes
    );
    println!(
        "rebind-tex (200 draws): {:.1} us/pass ({:.0} ns/draw), upload={} B",
        dt_rebind_tex.as_secs_f64() * 1e6 / ITERS as f64,
        (dt_rebind_tex.as_secs_f64() - dt_one.as_secs_f64()) * 1e9 / (ITERS * (DRAWS - 1)) as f64,
        rebind_tex_upload_bytes
    );
    println!(
        "idx-rebind (200 draws): {:.1} us/pass ({:.0} ns/draw), upload={} B",
        dt_indexed.as_secs_f64() * 1e6 / ITERS as f64,
        (dt_indexed.as_secs_f64() - dt_one.as_secs_f64()) * 1e9 / (ITERS * (DRAWS - 1)) as f64,
        indexed_upload_bytes
    );
}


// ---- r55 icon filter command buffer replay dump (offline pandecode) ----

fn icon_view(format: u32, w: u32, h: u32, layout: u16) -> TextureViewDesc {
    let mut v = view(format, format, layout);
    v.texture.width = w;
    v.texture.height = h;
    v.usage = mtl::USAGE_RENDER_TARGET | mtl::USAGE_SHADER_READ;
    v
}

fn icon_pipe(fmt: u32, textures: u32, spd: u64) -> RenderPipeline {
    let blend = pipeline::blend_state(
        &BlendTarget {
            pixel_format: fmt,
            write_mask: 0xf,
            blend_enabled: true,
            rgb_op: pipeline::mtl::blend_operation::ADD,
            alpha_op: pipeline::mtl::blend_operation::ADD,
            src_rgb: pipeline::mtl::blend_factor::ONE,
            dst_rgb: pipeline::mtl::blend_factor::ONE_MINUS_SOURCE_ALPHA,
            src_alpha: pipeline::mtl::blend_factor::ONE,
            dst_alpha: pipeline::mtl::blend_factor::ONE_MINUS_SOURCE_ALPHA,
        },
        formats::lookup(fmt),
        0,
    )
    .unwrap();
    let vertex = GfxShader { sh: render_shader(0x1_1000, 0, 0), points_spd_va: 0x1_1800, varying_size: 16, secondary: false, ld_var: false, blend_descriptors: false, fb_fetch_mask: 0, color_outputs: 0, flags: 0, varyings: Vec::new() };
    let fragment = GfxShader { sh: render_shader(spd, textures, textures), points_spd_va: 0, varying_size: 0, secondary: false, ld_var: false, blend_descriptors: false, fb_fetch_mask: 0, color_outputs: 1, flags: 0, varyings: Vec::new() };
    RenderPipeline { vertex, fragment: Some(fragment), targets: vec![(fmt, blend)], sample_count: 1, rasterization_enabled: true, sample_shading: false, alpha_to_coverage: false, alpha_to_one: false }
}

fn icon_frame(pipe: u64, view_h: u64, w: u32, h: u32, load_: u32, tex: Option<u64>, draws: u32) -> Vec<(u16, Vec<u8>)> {
    let mut p = PLJ110NmRenderPassPayload { width: w, height: h, sample_count: 1, color_count: 1, flags: 1, ..Default::default() };
    p.color[0] = attachment(view_h, load_, store::STORE, [0.0, 0.0, 0.0, if load_ == load::CLEAR { 0.0 } else { 1.0 }]);
    let vp = PLJ110NmViewportScissorPayload {
        viewport: [0.0, 0.0, w as f32, h as f32, 0.0, 1.0],
        scissor: [0, 0, w, h],
        flags: plj110nm_viewport_scissor_flags::VIEWPORT_VALID | plj110nm_viewport_scissor_flags::SCISSOR_VALID,
        reserved: 0,
    };
    let mut c = vec![
        (plj110nm_opcode::BIND_RENDER_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: pipe })),
        (plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&p)),
        (plj110nm_opcode::SET_VIEWPORT_SCISSOR, as_bytes(&vp)),
        (plj110nm_opcode::SET_RASTER, as_bytes(&PLJ110NmRasterPayload { cull_mode: 0, front_winding: 1, fill_mode: 0, depth_clip_mode: 0 })),
        (plj110nm_opcode::SET_DEPTH_STENCIL_STATE, as_bytes(&PLJ110NmDepthStencilPayload { state: 6, front_ref: 0, back_ref: 0 })),
        (plj110nm_opcode::SET_BINDINGS, as_bytes(&PLJ110NmBindPayload { stage: plj110nm_bind_stage::VERTEX, kind: plj110nm_bind_kind::BUFFER, index: 0, resource: tok(7), ..Default::default() })),
    ];
    if let Some(t) = tex {
        c.push((plj110nm_opcode::SET_BINDINGS, as_bytes(&PLJ110NmBindPayload { stage: plj110nm_bind_stage::FRAGMENT, kind: plj110nm_bind_kind::TEXTURE, index: 0, handle: t, ..Default::default() })));
        c.push((plj110nm_opcode::SET_BINDINGS, as_bytes(&PLJ110NmBindPayload { stage: plj110nm_bind_stage::FRAGMENT, kind: plj110nm_bind_kind::SAMPLER, index: 0, handle: 40, lod_min: f32::NAN, lod_max: f32::NAN, ..Default::default() })));
    }
    for _ in 0..draws {
        c.push(direct(4, 4));
    }
    c.push((plj110nm_opcode::END_RENDER_PASS, Vec::new()));
    c
}

fn write_plj110pd(path: &str, cs_va: u64, cs: &[u64], blocks: &[(u64, Vec<u8>)]) {
    let mut out = Vec::new();
    out.extend_from_slice(b"PLJ110PD");
    out.extend_from_slice(&0xE000_0000u64.to_le_bytes());
    out.extend_from_slice(&cs_va.to_le_bytes());
    out.extend_from_slice(&((cs.len() * 8) as u32).to_le_bytes());
    out.extend_from_slice(&0u32.to_le_bytes());
    for (va, b) in blocks {
        out.extend_from_slice(&va.to_le_bytes());
        out.extend_from_slice(&(b.len() as u32).to_le_bytes());
        out.extend_from_slice(b);
    }
    std::fs::write(path, out).unwrap();
}

/// Writes /tmp/plj110pd-<name>-{vt,frag}.bin for pandecode. Ignored: run by hand
/// (PLJ110PD_DIR=dir cargo test -p plj110nm-plan dump_icon -- --ignored --nocapture).
fn dump_icon_case(name: &str, passes: &[(u64, u64, u32, u32, u32, Option<u64>, u32)]) {
    let mut m = Mock::new();
    let base = 0x6100_0000u64;
    let views: [(u64, u32, u32, u32, u16); 5] = [
        (100, 115, 194, 194, plj110nm_image_layout::U_INTERLEAVED_16X16),
        (101, 115, 272, 272, plj110nm_image_layout::U_INTERLEAVED_16X16),
        (102, 65, 272, 272, plj110nm_image_layout::U_INTERLEAVED_16X16),
        (103, 65, 272, 272, plj110nm_image_layout::U_INTERLEAVED_16X16),
        (104, 90, 194, 194, plj110nm_image_layout::LINEAR),
    ];
    for (i, (h, f, w, hh, l)) in views.iter().enumerate() {
        m.images.push((*h, ImageView { desc: icon_view(*f, *w, *hh, *l), resource_va: base + 0x10_0000 * i as u64 }));
    }
    // BGRA8 linear and u-interleaved controls (backboardd-like).
    m.images.push((105, ImageView { desc: icon_view(80, 194, 194, plj110nm_image_layout::LINEAR), resource_va: base + 0x50_0000 }));
    m.images.push((106, ImageView { desc: icon_view(80, 272, 272, plj110nm_image_layout::U_INTERLEAVED_16X16), resource_va: base + 0x60_0000 }));
    m.pipes.push((50, icon_pipe(115, 0, 0x1_4000)));
    m.pipes.push((51, icon_pipe(65, 1, 0x1_4100)));
    m.pipes.push((52, icon_pipe(65, 1, 0x1_4200)));
    m.pipes.push((53, icon_pipe(115, 1, 0x1_4300)));
    m.pipes.push((54, icon_pipe(90, 1, 0x1_4400)));
    m.pipes.push((55, icon_pipe(80, 0, 0x1_4500)));
    let mut cmds = Vec::new();
    for (pipe, v, w, h, ld, tex, draws) in passes {
        cmds.extend(icon_frame(*pipe, *v, *w, *h, *ld, *tex, *draws));
    }
    let bytes = batch(&cmds);
    let bv = BatchView::parse(&bytes).unwrap();
    let mut up = Upload::new(UP_BASE, 16 << 20);
    let e = emit_with(&bv, &mut m, &mut up).unwrap();
    let mut blocks: Vec<(u64, Vec<u8>)> = vec![(e.upload_base, e.upload.clone())];
    blocks.push((0x1_0000, vec![0u8; 0x1_0000]));            // mock shader programs (zero SPDs)
    blocks.push((0x2000_0000, vec![0u8; 0x1000]));           // vertex buffer
    blocks.push((0x5000_0000, vec![0u8; 0x10_0000]));        // scratch / heap
    blocks.push((COLOR_VA, vec![0u8; 0x20_0000]));
    blocks.push((base, vec![0u8; 0x70_0000]));               // icon attachments
    const VT_VA: u64 = 0x9000_0000;
    const FRAG_VA: u64 = 0x9100_0000;
    let vt: Vec<u64> = e.stream.words().to_vec();
    let frag: Vec<u64> = e.fragment.as_ref().map(|f| f.words().to_vec()).unwrap_or_default();
    let vt_bytes: Vec<u8> = vt.iter().flat_map(|w| w.to_le_bytes()).collect();
    let frag_bytes: Vec<u8> = frag.iter().flat_map(|w| w.to_le_bytes()).collect();
    blocks.push((VT_VA, vt_bytes));
    blocks.push((FRAG_VA, frag_bytes));
    let dir = std::env::var("PLJ110PD_DIR").unwrap_or_else(|_| "/tmp".into());
    write_plj110pd(&format!("{dir}/plj110pd-{name}-vt.bin"), VT_VA, &vt, &blocks);
    write_plj110pd(&format!("{dir}/plj110pd-{name}-frag.bin"), FRAG_VA, &frag, &blocks);
    println!("{name}: upload {} B, vt {} words, frag {} words, subqueue {}", e.upload.len(), vt.len(), frag.len(), e.subqueue);
}

#[test]
#[ignore]
fn dump_icon_filter_cb() {
    let (l, c) = (load::LOAD, load::CLEAR);
    // r55 iconservicesagent cb 0x103d781c0 (13 passes), in order.
    let passes = [
        (50, 100, 194, 194, l, None, 3),
        (50, 101, 272, 272, l, None, 1),
        (51, 102, 272, 272, l, Some(101), 1),
        (51, 103, 272, 272, l, Some(102), 1),
        (51, 102, 272, 272, l, Some(103), 1),
        (51, 103, 272, 272, l, Some(102), 1),
        (51, 102, 272, 272, l, Some(103), 1),
        (51, 103, 272, 272, l, Some(102), 1),
        (51, 102, 272, 272, l, Some(103), 2),
        (52, 103, 272, 272, l, Some(102), 1),
        (52, 102, 272, 272, l, Some(103), 1),
        (53, 101, 272, 272, l, Some(102), 1),
        (54, 104, 194, 194, c, Some(101), 1),
    ];
    dump_icon_case("icon13", &passes);
    // Controls: one LOAD pass each.
    dump_icon_case("ctl-bgra-linear-load", &[(55, 105, 194, 194, l, None, 1)]);
    dump_icon_case("ctl-bgra-ui-load", &[(55, 106, 272, 272, l, None, 1)]);
    dump_icon_case("one-rgba16f-ui-load", &[(50, 101, 272, 272, l, None, 1)]);
    dump_icon_case("one-rg16f-ui-load", &[(51, 102, 272, 272, l, Some(101), 1)]);
}


#[test]
#[ignore]
fn dump_icon_first_pass_sizes() {
    let l = load::LOAD;
    dump_icon_case("p0-194", &[(50, 100, 194, 194, l, None, 3)]);
}

#[test]
fn dirty_bbox_tracks_scissor_union_and_resets_across_passes() {
    let extract_bboxes = |frag: &[u64]| -> Vec<(u32, u32, u32, u32)> {
        let (mut bmin, mut bmax) = (0u32, 0u32);
        let mut out = Vec::new();
        for &w in frag {
            let op = (w >> 56) as u32;
            let reg = ((w >> 48) & 0xff) as u32;
            if op == cs_opcode::MOVE32 && reg == sr::BBOX_MIN {
                bmin = w as u32;
            } else if op == cs_opcode::MOVE32 && reg == sr::BBOX_MAX {
                bmax = w as u32;
            } else if op == cs_opcode::RUN_FRAGMENT2 {
                out.push((bmin & 0xffff, bmin >> 16, bmax & 0xffff, bmax >> 16));
            }
        }
        out
    };

    // 256x256 BGRA8 target so 64x64 tile alignment is observable.
    let mut m = Mock::new();
    let img = ImageView {
        resource_va: 0x3000_0000,
        desc: TextureViewDesc {
            byte_offset: 0,
            texture: TextureDesc {
                format: BGRA8,
                width: 256,
                height: 256,
                depth: 1,
                layers: 1,
                levels: 1,
                samples: 1,
                layout: plj110nm_image_layout::LINEAR,
                row_stride: 1024,
            },
            pixel_format: BGRA8,
            texture_type: desc::mtl::TEXTURE_TYPE_2D,
            base_level: 0,
            level_count: 1,
            base_layer: 0,
            layer_count: 1,
            swizzle: [2, 3, 4, 5],
            usage: desc::mtl::USAGE_RENDER_TARGET | desc::mtl::USAGE_SHADER_READ,
        },
    };
    m.images.push((701, img));
    let mut load_pass = PLJ110NmRenderPassPayload { width: 256, height: 256, sample_count: 1, color_count: 1, ..Default::default() };
    load_pass.color[0] = PLJ110NmAttachment { view: 701, load_action: load::LOAD, store_action: store::STORE, ..Default::default() };
    let mut clr_pass = load_pass;
    clr_pass.color[0].load_action = load::CLEAR;
    let vp = [0.0f32, 0.0, 256.0, 256.0, 0.0, 1.0];

    // Pass 1: LOAD with two draws at [70..110, 70..100] and [90..120, 80..125] => aligned to [64..127, 64..127].
    // Pass 2: LOAD with no setScissorRect => MUST NOT inherit Pass 1's scissor; gets full [0..255, 0..255].
    // Pass 3: CLEAR with small scissor => MUST keep full [0..255, 0..255].
    // Pass 4: empty LOAD pass (0 draws) => keeps full [0..255, 0..255].
    let mut cmds = Vec::new();
    cmds.push((plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&load_pass)));
    cmds.push((plj110nm_opcode::BIND_RENDER_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 5 })));
    cmds.push((plj110nm_opcode::SET_VIEWPORT_SCISSOR, as_bytes(&PLJ110NmViewportScissorPayload { viewport: vp, scissor: [70, 70, 40, 30], flags: 3, reserved: 0 })));
    cmds.push(direct(dr::prim::TRIANGLE, 3));
    cmds.push((plj110nm_opcode::SET_VIEWPORT_SCISSOR, as_bytes(&PLJ110NmViewportScissorPayload { viewport: vp, scissor: [90, 80, 30, 45], flags: 2, reserved: 0 })));
    cmds.push(direct(dr::prim::TRIANGLE, 3));
    cmds.push((plj110nm_opcode::END_RENDER_PASS, Vec::new()));

    cmds.push((plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&load_pass)));
    cmds.push((plj110nm_opcode::BIND_RENDER_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 5 })));
    cmds.push(direct(dr::prim::TRIANGLE, 3));
    cmds.push((plj110nm_opcode::END_RENDER_PASS, Vec::new()));

    cmds.push((plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&clr_pass)));
    cmds.push((plj110nm_opcode::BIND_RENDER_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 5 })));
    cmds.push((plj110nm_opcode::SET_VIEWPORT_SCISSOR, as_bytes(&PLJ110NmViewportScissorPayload { viewport: vp, scissor: [70, 70, 40, 30], flags: 3, reserved: 0 })));
    cmds.push(direct(dr::prim::TRIANGLE, 3));
    cmds.push((plj110nm_opcode::END_RENDER_PASS, Vec::new()));

    cmds.push((plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&load_pass)));
    cmds.push((plj110nm_opcode::END_RENDER_PASS, Vec::new()));

    let bytes = batch(&cmds);
    let e = emit_with(&BatchView::parse(&bytes).unwrap(), &mut m, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
    let bboxes = extract_bboxes(e.fragment.as_ref().unwrap().words());
    assert_eq!(bboxes, vec![
        (64, 64, 127, 127),
        (0, 0, 255, 255),
        (0, 0, 255, 255),
        (0, 0, 255, 255),
    ]);
}

#[test]
fn emit_scratch_reuses_buffers_and_isolates_state_across_errors_and_handle_recreation() {
    use crate::emit::{emit_with_scratch, EmitScratch};

    let mut scratch = EmitScratch::new();
    let mut m1 = Mock::new();
    let mut p = clear_pass();
    p.depth = Default::default();
    let bind_buf = PLJ110NmBindPayload {
        stage: u32::from(plj110nm_bind_stage::VERTEX),
        kind: u32::from(plj110nm_bind_kind::BUFFER),
        index: 0,
        resource: PLJ110NmResourceToken { id: 7, generation: 0, kind: plj110nm_resource_kind::BUFFER, flags: 0 },
        ..Default::default()
    };
    let bind_tex = PLJ110NmBindPayload {
        stage: u32::from(plj110nm_bind_stage::FRAGMENT),
        kind: u32::from(plj110nm_bind_kind::TEXTURE),
        index: 0,
        handle: 30,
        ..Default::default()
    };
    let cmds_ok = frame(
        5,
        p,
        vec![
            (plj110nm_opcode::SET_BINDINGS, as_bytes(&bind_buf)),
            (plj110nm_opcode::SET_BINDINGS, as_bytes(&bind_tex)),
            direct(dr::prim::TRIANGLE, 6),
            direct(dr::prim::TRIANGLE, 6),
        ],
    );
    let bytes_ok = batch(&cmds_ok);
    let view_ok = BatchView::parse(&bytes_ok).unwrap();

    // 1. First batch succeeds, populating bindings + caches inside EmitScratch.
    let e1 = emit_with_scratch(&view_ok, &mut m1, &mut Upload::new(UP_BASE, UP_CAP), &mut scratch).unwrap();
    scratch.recycle_stream(e1.subqueue, e1.stream.into_words());
    if let Some(f) = e1.fragment {
        scratch.recycle_stream(crate::csf::SUBQUEUE_FRAGMENT, f.into_words());
    }

    // 2. Second batch fails mid-pass due to upload window exhaustion; scratch must stay clean.
    let err = emit_with_scratch(&view_ok, &mut m1, &mut Upload::new(UP_BASE, 128), &mut scratch);
    assert!(matches!(err, Err(PlanError::Exhausted(_))));

    // 3. Third batch reuses the same handle IDs with different VAs on a mutated resolver and MUST
    // produce byte-for-byte identical streams & upload image to a fresh emit_with().
    let mutate_mock = |m: &mut Mock| {
        if let Some((_, g)) = m.buffers.iter_mut().find(|(id, _)| *id == 7) {
            *g = GpuRange { va: 0x9900_0000, bytes: 8192 };
        } else {
            m.buffers.push((7, GpuRange { va: 0x9900_0000, bytes: 8192 }));
        }
        if let Some((_, img)) = m.images.iter_mut().find(|(id, _)| *id == 30) {
            img.resource_va = 0x8800_0000;
        }
    };
    let mut m2 = Mock::new();
    mutate_mock(&mut m2);
    let e_reused = emit_with_scratch(&view_ok, &mut m2, &mut Upload::new(UP_BASE, UP_CAP), &mut scratch).unwrap();
    let mut m3 = Mock::new();
    mutate_mock(&mut m3);
    let e_fresh = emit_with(&view_ok, &mut m3, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();

    assert_eq!(e_reused.subqueue, e_fresh.subqueue);
    assert_eq!(e_reused.stream.words(), e_fresh.stream.words());
    assert_eq!(
        e_reused.fragment.as_ref().map(|f| f.words()),
        e_fresh.fragment.as_ref().map(|f| f.words())
    );
    assert_eq!(e_reused.upload, e_fresh.upload);
}

/// A new Metal encoder records only the setters it receives. In particular there is no
/// SET_SAMPLE_MASK, SET_RASTER, depth state or explicit unbind for the default state.
fn fresh_encoder_draw() -> Vec<(u16, Vec<u8>)> {
    vec![
        (plj110nm_opcode::BEGIN_RENDER_PASS, as_bytes(&clear_pass())),
        (plj110nm_opcode::BIND_RENDER_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 5 })),
        direct(3, 3),
        (plj110nm_opcode::END_RENDER_PASS, Vec::new()),
    ]
}

#[test]
fn fresh_encoder_does_not_inherit_visibility_queries() {
    let mut pass = clear_pass();
    pass.visibility_buffer = tok(7);
    let count = (plj110nm_opcode::SET_VISIBILITY_RESULT,
                 as_bytes(&PLJ110NmVisibilityPayload { mode: 2, reserved: 0, offset: 8 }));
    let mut cmds = frame(5, pass, vec![count, direct(3, 3)]);
    cmds.extend(fresh_encoder_draw());
    let e = run(&cmds).expect("the second pass does not use a visibility result buffer");
    let mut draws = e.stream.words().split(|w| (w >> 56) as u32 == cs_opcode::RUN_IDVS2);
    assert_eq!(reg64(draws.next().unwrap(), idvs_sr::OQ), Some(0x2000_0008));
    assert_eq!(reg64(draws.next().unwrap(), idvs_sr::OQ), Some(0));
    assert_eq!(count_op(e.stream.words(), cs_opcode::RUN_IDVS2), 2);
}

#[test]
fn fresh_encoder_draw_uses_its_own_default_state() {
    let mut cmds = frame(5, clear_pass(), vec![
        (plj110nm_opcode::SET_SAMPLE_MASK, as_bytes(&PLJ110NmSampleMaskPayload { mask: 0 })),
        (plj110nm_opcode::SET_RASTER, as_bytes(&PLJ110NmRasterPayload {
            cull_mode: dr::mtl::CULL_BACK, front_winding: 1, fill_mode: 0, depth_clip_mode: 0,
        })),
        (plj110nm_opcode::SET_DEPTH_BIAS, as_bytes(&PLJ110NmDepthBiasPayload {
            bias: 1.5, slope: 1.0, clamp: 1.0, ..Default::default()
        })),
        direct(3, 3),
    ]);
    let fresh = fresh_encoder_draw();
    let isolated = run(&fresh).unwrap();
    cmds.extend(fresh);
    let combined = run(&cmds).unwrap();
    let mut draws = combined.stream.words().split(|w| (w >> 56) as u32 == cs_opcode::RUN_IDVS2);
    let a = draws.next().unwrap();
    let b = draws.next().unwrap();
    assert_eq!(written(a, idvs_sr::DCD1).unwrap() & 0xffff, 0);
    assert_eq!(written(b, idvs_sr::DCD1).unwrap() & 0xffff, 0xffff, "all samples enabled");
    for reg in [idvs_sr::DCD0, idvs_sr::DCD1, idvs_sr::DCD2] {
        assert_eq!(written(b, reg), written(isolated.stream.words(), reg), "DCD register {reg}");
    }
    let zsd = (reg64(b, idvs_sr::ZSD).unwrap() - combined.upload_base) as usize;
    let reference = (reg64(isolated.stream.words(), idvs_sr::ZSD).unwrap() - isolated.upload_base) as usize;
    assert_eq!(&combined.upload[zsd..zsd + 32], &isolated.upload[reference..reference + 32]);
    let fau = ((reg64(b, idvs_sr::VERTEX_FAU).unwrap() & 0x00ff_ffff_ffff_ffff) - combined.upload_base) as usize;
    assert_eq!(le64(&combined.upload, fau), 0, "previous encoder's vertex buffer");
    assert_eq!(le32(&combined.upload, fau + 256), 0);
}

#[test]
fn fast_draw_unbinds_template_buffers_in_both_stages() {
    let buffer = |stage, id| (plj110nm_opcode::SET_BINDINGS, as_bytes(&PLJ110NmBindPayload {
        stage, kind: plj110nm_bind_kind::BUFFER, index: 0,
        resource: if id == 0 { Default::default() } else { tok(id) },
        ..Default::default()
    }));
    let vs = plj110nm_bind_stage::VERTEX;
    let fs = plj110nm_bind_stage::FRAGMENT;
    let e = run(&frame(5, clear_pass(), vec![
        buffer(fs, 7), direct(3, 3),
        buffer(vs, 0), buffer(fs, 0), direct(3, 3),
        buffer(vs, 7), buffer(fs, 7), direct(3, 3),
    ])).unwrap();
    let mut draws = e.stream.words().split(|w| (w >> 56) as u32 == cs_opcode::RUN_IDVS2);
    for (i, expected) in [(0x2000_0000, 4096), (0, 0), (0x2000_0000, 4096)].into_iter().enumerate() {
        let words = draws.next().unwrap();
        for reg in [idvs_sr::VERTEX_FAU, idvs_sr::FRAGMENT_FAU] {
            let off = ((reg64(words, reg).unwrap() & 0x00ff_ffff_ffff_ffff) - e.upload_base) as usize;
            assert_eq!((le64(&e.upload, off), le32(&e.upload, off + 256)), expected, "draw {i}, FAU register {reg}");
        }
    }
}

#[test]
fn isolated_load_requires_plain_view_and_valid_pass() {
    let mut p = clear_pass();
    p.depth = Default::default();
    p.color[0].load_action = load::LOAD;
    let mut plain = view(BGRA8, BGRA8, plj110nm_image_layout::LINEAR);
    plain.usage |= mtl::USAGE_SHADER_READ;
    assert!(plain_color_reload(&p, &plain));

    let mut changed = plain.clone();
    changed.texture.layout = plj110nm_image_layout::U_INTERLEAVED_16X16;
    assert!(!plain_color_reload(&p, &changed));
    changed = plain.clone();
    changed.swizzle.swap(0, 2);
    assert!(!plain_color_reload(&p, &changed));
    changed = plain.clone();
    changed.pixel_format = 70;
    assert!(!plain_color_reload(&p, &changed));
    changed = plain.clone();
    changed.texture.format = 81;
    changed.pixel_format = 81;
    assert!(!plain_color_reload(&p, &changed), "sRGB is not an identity view");
    changed = plain.clone();
    changed.texture.samples = 4;
    assert!(!plain_color_reload(&p, &changed));

    let run_plain = |cmds: &[(u16, Vec<u8>)]| {
        let bytes = batch(cmds);
        let mut m = Mock::new();
        m.images[0].1.desc = plain.clone();
        emit_with(&BatchView::parse(&bytes).unwrap(), &mut m, &mut Upload::new(UP_BASE, UP_CAP))
    };
    let jobs = |e: Emitted| count_op(e.fragment.unwrap().words(), cs_opcode::RUN_FRAGMENT2);
    assert_eq!(jobs(run_plain(&pass_cmds(&p)).unwrap()), 0);
    assert_eq!(jobs(run_plain(&frame(5, p, vec![direct(3, 3)])).unwrap()), 1);
    let mut pair = pass_cmds(&p);
    pair.extend(pass_cmds(&p));
    assert_eq!(jobs(run_plain(&pair).unwrap()), 2);
    let mut clear = p;
    clear.color[0].load_action = load::CLEAR;
    assert_eq!(jobs(run_plain(&pass_cmds(&clear)).unwrap()), 1);
    let mut depth = p;
    depth.depth = clear_pass().depth;
    assert_eq!(jobs(run_plain(&pass_cmds(&depth)).unwrap()), 1);
    let mut query = p;
    query.visibility_buffer.id = 7;
    assert_eq!(jobs(run_plain(&pass_cmds(&query)).unwrap()), 1);
    let mut resolve = p;
    resolve.color[0].resolve_view = 32;
    assert_eq!(jobs(run_plain(&pass_cmds(&resolve)).unwrap()), 1);

    let mut bad = p;
    bad.color[0].view = 0xdead;
    assert!(matches!(run_plain(&pass_cmds(&bad)), Err(PlanError::Malformed(_))));
    bad = p;
    bad.color[0].level = 1;
    assert!(matches!(run_plain(&pass_cmds(&bad)), Err(PlanError::Malformed(_))));
    bad = p;
    bad.tile_width = 16;
    bad.tile_height = 16;
    assert_eq!(jobs(run_plain(&pass_cmds(&bad)).unwrap()), 0, "explicit tile size is accepted (tile kernel dims)");
}

fn local_storage_fields(e: &Emitted, va: u64) -> (u32, u64, u32) {
    let at = (va - e.upload_base) as usize;
    let shift = le32(&e.upload, at) & 0x1f;
    let ptr = (le64(&e.upload, at + 8) & 0x0000_ffff_ffff_ffff) << 8;
    let mode = (le32(&e.upload, at + 12) >> 28) & 0xf;
    (shift, ptr, mode)
}

fn dcd_for_program<'a>(e: &'a Emitted, spd: u64) -> &'a [u8] {
    for at in (0..=e.upload.len().saturating_sub(DRAW_DESC)).step_by(8) {
        if le64(&e.upload, at + 26 * 4) == spd {
            return &e.upload[at..at + DRAW_DESC];
        }
    }
    panic!("no frame-shader DCD for program {spd:#x}");
}

#[test]
fn render_short_tls_packs_pointer_with_zero_shift() {
    let mut m = Mock::new();
    let mut pipe = m.render_pipeline(5).unwrap();
    pipe.vertex.sh.tls_size = 8;
    m.pipes.push((100, pipe));

    let bytes = batch(&frame(100, clear_pass(), vec![direct(3, 3)]));
    let view = BatchView::parse(&bytes).unwrap();
    let mut up = Upload::new(UP_BASE, UP_CAP);
    let e = emit_with(&view, &mut m, &mut up).unwrap();
    let vt = e.stream.words();
    let vtsd = reg64(vt, idvs_sr::VERTEX_TSD).unwrap();
    assert_ne!(vtsd, 0);
    assert_eq!(reg64(vt, idvs_sr::FRAGMENT_TSD), Some(vtsd), "VS and FS share the batch TSD");
    assert_eq!(local_storage_fields(&e, vtsd), (0, SCRATCH_HEAP, 1), "8-byte TLS has shift 0 but still packs its pointer and packed mode");
    let expected = crate::dispatch::total_tls_bytes(8, 2048, 4);
    assert_eq!(expected, 16 * 2048 * 4);
    assert_eq!(m.scratch_requests.iter().filter(|r| r.0 == expected).count(), 1);
}

#[test]
fn render_tls_is_allocated_once_at_the_batch_stage_maximum() {
    let mut m = Mock::new();
    let mut first = m.render_pipeline(5).unwrap();
    first.vertex.sh.tls_size = 32;
    m.pipes.push((100, first));
    let mut second = m.render_pipeline(5).unwrap();
    second.fragment.as_mut().unwrap().sh.tls_size = 104;
    m.pipes.push((101, second));

    let mut cmds = frame(100, clear_pass(), vec![direct(3, 3), direct(3, 3)]);
    cmds.extend(frame(101, clear_pass(), vec![direct(3, 3), direct(3, 3)]));
    let bytes = batch(&cmds);
    let view = BatchView::parse(&bytes).unwrap();
    let mut up = Upload::new(UP_BASE, UP_CAP);
    let e = emit_with(&view, &mut m, &mut up).unwrap();
    let vt = e.stream.words();
    assert_eq!(count_op(vt, cs_opcode::RUN_IDVS2), 4);
    let vtsd = reg64(vt, idvs_sr::VERTEX_TSD).unwrap();
    assert_ne!(vtsd, 0);
    assert_eq!(reg64(vt, idvs_sr::FRAGMENT_TSD), Some(vtsd));
    for reg in [idvs_sr::VERTEX_TSD, idvs_sr::FRAGMENT_TSD] {
        for w in vt.iter().filter(|w| (((**w >> 48) & 0xff) as u32 == reg) && ((**w >> 56) as u8 == (csf::move48(0, 0) >> 56) as u8)) {
            assert_eq!(w & 0xffff_ffff_ffff, vtsd, "every draw reuses the same batch TSD");
        }
    }
    assert_eq!(local_storage_fields(&e, vtsd), (3, SCRATCH_HEAP, 1), "104 bytes per thread encodes shift 3");
    let expected = crate::dispatch::total_tls_bytes(104, 2048, 4);
    let smaller = crate::dispatch::total_tls_bytes(32, 2048, 4);
    assert_eq!(expected, 128 * 2048 * 4);
    assert_eq!(m.scratch_requests.iter().filter(|r| r.0 == expected).count(), 1, "one TLS allocation at the batch maximum");
    assert!(!m.scratch_requests.iter().any(|r| r.0 == smaller), "the earlier 32-byte stage does not allocate its own TLS");
    assert_eq!(m.scratch_calls, 2, "one tiler heap allocation plus one TLS allocation");
}

#[test]
fn render_stage_wls_is_explicitly_refused() {
    let mut m = Mock::new();
    let mut pipe = m.render_pipeline(5).unwrap();
    pipe.fragment.as_mut().unwrap().sh.wls_size = 128;
    m.pipes.push((100, pipe));
    let bytes = batch(&frame(100, clear_pass(), vec![direct(3, 3)]));
    let view = BatchView::parse(&bytes).unwrap();
    let mut up = Upload::new(UP_BASE, UP_CAP);
    let result = emit_with(&view, &mut m, &mut up);
    assert!(matches!(result, Err(PlanError::Unsupported("render-stage WLS is not lowered"))));
}

#[test]
fn preload_and_resolve_reuse_the_batch_render_tsd() {
    let mut p = clear_pass();
    p.sample_count = 4;
    p.color[0].load_action = load::LOAD;
    p.color[0].store_action = store::STORE_AND_MULTISAMPLE_RESOLVE;
    p.color[0].resolve_view = 32;
    let mut m = Mock::new();
    m.preload_tls = 24;
    for (id, img) in &mut m.images {
        if *id == 30 || *id == 31 {
            img.desc.texture.samples = 4;
        }
    }
    let bytes = batch(&pass_cmds(&p));
    let view = BatchView::parse(&bytes).unwrap();
    let mut up = Upload::new(UP_BASE, UP_CAP);
    let e = emit_with(&view, &mut m, &mut up).unwrap();

    let preload = dcd_for_program(&e, PRELOAD_COLOR_SPD);
    let resolve = dcd_for_program(&e, RESOLVE_SPD);
    let preload_tsd = le64(preload, 28 * 4);
    let resolve_tsd = le64(resolve, 28 * 4);
    assert_ne!(preload_tsd, 0);
    assert_eq!(preload_tsd, resolve_tsd, "preload and resolve DCDs name the same batch TSD");
    assert_eq!(local_storage_fields(&e, preload_tsd), (1, SCRATCH_HEAP, 1));
    let expected = crate::dispatch::total_tls_bytes(24, 2048, 4);
    assert_eq!(expected, 32 * 2048 * 4);
    assert_eq!(m.scratch_requests.iter().filter(|r| r.0 == expected).count(), 1);
    assert_eq!(m.scratch_calls, 1, "no tiler heap; one shared render TLS allocation");
}

#[test]
fn preload_writes_sparse_core_max_id_to_the_actual_fau_slot() {
    let mut p = clear_pass();
    p.color[0].load_action = load::LOAD;
    let at = 512 + 96;
    let mut m = Mock::new();
    m.props = sparse_core_props();
    m.preload_sysvals = vec![SysvalSlot { id: draw_emit::sysval::CORE_MAX_ID, fau_offset: at as u32, size: 4 }];
    let bytes = batch(&pass_cmds(&p));
    let view = BatchView::parse(&bytes).unwrap();
    let e = emit_with(&view, &mut m, &mut Upload::new(UP_BASE, UP_CAP)).unwrap();
    let preload = dcd_for_program(&e, PRELOAD_COLOR_SPD);
    let fau = le64(preload, 30 * 4) & 0x00ff_ffff_ffff_ffff;
    let off = ((fau - e.upload_base) as usize) + at;
    assert_eq!(le64(&e.upload, off), 21, "CORE_MAX_ID writes only the 4-byte value at its reflected slot");
}

#[test]
fn preload_other_sysvals_remain_refused() {
    let mut p = clear_pass();
    p.color[0].load_action = load::LOAD;
    let mut m = Mock::new();
    m.preload_sysvals = vec![SysvalSlot { id: draw_emit::sysval::FIRST_VERTEX, fau_offset: 512 + 48, size: 4 }];
    let bytes = batch(&pass_cmds(&p));
    let view = BatchView::parse(&bytes).unwrap();
    let result = emit_with(&view, &mut m, &mut Upload::new(UP_BASE, UP_CAP));
    assert!(matches!(result, Err(PlanError::Unsupported("preload shader with system values"))));
}

#[test]
fn preload_rejects_invalid_core_id_slots_before_allocating_the_fau() {
    let mut p = clear_pass();
    p.color[0].load_action = load::LOAD;
    let bytes = batch(&pass_cmds(&p));
    let view = BatchView::parse(&bytes).unwrap();
    for (fau_offset, size) in [(612, 1), (FAU_MAX_WORDS * 8, 4)] {
        let mut m = Mock::new();
        m.preload_sysvals = vec![SysvalSlot { id: draw_emit::sysval::CORE_MAX_ID, fau_offset, size }];
        let result = emit_with(&view, &mut m, &mut Upload::new(UP_BASE, UP_CAP));
        if size == 4 {
            assert!(matches!(result, Err(PlanError::Unsupported("FAU block larger than the 8-bit count"))));
        } else {
            assert!(matches!(result, Err(PlanError::Malformed("CORE_MAX_ID must occupy one 32-bit word"))));
        }
    }
}

#[test]
fn counter_timestamps_land_on_their_stage_streams() {
    // Stage-boundary samples around a clear-only pass, as the encoder records them:
    // start-of-vertex before BEGIN (compute stream), start/end-of-fragment inside the pass
    // (fragment stream, around the fragment job), a draw-boundary sample inside the pass
    // (vertex/tiler stream), and one after END (compute stream again). The batch has no
    // draws and no compute work, so this also covers the ordered-counters allocation for
    // timestamp+pass batches.
    let ts = |offset: u64| as_bytes(&PLJ110NmTimestampPayload { dst: tok(7), offset });
    let cmds: Vec<(u16, u16, Vec<u8>)> = vec![
        (plj110nm_opcode::WRITE_TIMESTAMP, 1, ts(0)),
        (plj110nm_opcode::BEGIN_RENDER_PASS, 0, as_bytes(&clear_pass())),
        (plj110nm_opcode::WRITE_TIMESTAMP, 1 | (1 << 1), ts(8)),
        (plj110nm_opcode::WRITE_TIMESTAMP, 1, ts(16)),
        (plj110nm_opcode::WRITE_TIMESTAMP, 1 | (2 << 1), ts(24)),
        (plj110nm_opcode::END_RENDER_PASS, 0, Vec::new()),
        (plj110nm_opcode::WRITE_TIMESTAMP, 1, ts(32)),
    ];
    let mut b = BatchBuilder::new();
    for (op, flags, payload) in &cmds {
        b.push_recorded(*op, *flags, 0, payload).unwrap();
    }
    let bytes = b.finish(1, 1, 0).unwrap();
    let view = BatchView::parse(&bytes).unwrap();
    let mut m = Mock::new();
    let mut up = Upload::new(UP_BASE, UP_CAP);
    let e = emit_with(&view, &mut m, &mut up).unwrap();
    let stores = |words: &[u64]| words.iter().filter(|&&w| (w >> 56) as u32 == cs_opcode::STORE_STATE).count();
    assert_eq!(e.subqueue, csf::SUBQUEUE_VERTEX_TILER, "the in-pass sample starts the vertex stream");
    assert_eq!(stores(e.stream.words()), 1, "draw-boundary sample on the vertex/tiler stream");
    let frag = e.fragment.expect("fragment stream");
    let fw = frag.words();
    assert_eq!(stores(fw), 2, "fragment start/end samples on the fragment stream");
    let job = fw.iter().position(|&w| (w >> 56) as u32 == cs_opcode::RUN_FRAGMENT2).unwrap();
    let first = fw.iter().position(|&w| (w >> 56) as u32 == cs_opcode::STORE_STATE).unwrap();
    let last = fw.iter().rposition(|&w| (w >> 56) as u32 == cs_opcode::STORE_STATE).unwrap();
    assert!(first < job && job < last, "fragment samples bracket the fragment job");
    let comp = e.compute.expect("compute stream carries the before/after samples");
    assert_eq!(stores(comp.words()), 2, "start-of-vertex and after-pass samples on the compute stream");
}

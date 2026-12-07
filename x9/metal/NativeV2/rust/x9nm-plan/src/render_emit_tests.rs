// SPDX-License-Identifier: MIT
//! Plan-level tests of the render pass lowering (no draws): a mock resolver supplies the attachment
//! views, the fragment stream is checked against the FRAGMENT registers and the framebuffer
//! descriptor bytes in the upload image are checked against the generated v14 packers.

use super::*;
use crate::batch::{BatchBuilder, BatchView};
use crate::csf;
use crate::desc::{mtl, TextureViewDesc, DESC_BYTES};
use crate::render;
use crate::dispatch::ComputeProps;
use crate::mali_v14::enums::{block_format, cs_opcode, fragment_sr as sr, msaa, zs_format};
use crate::mali_v14::*;
use crate::render::{load, store};
use crate::resource::TextureDesc;

use x9nm_schema::x9nm_image_layout;

const UP_BASE: u64 = 0x8000_0000;
const UP_CAP: u64 = 1 << 20;
const COLOR_VA: u64 = 0x6000_0000;
const DEPTH_VA: u64 = 0x7000_0000;
const BGRA8: u32 = 80;
const DEPTH32: u32 = 252;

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
    images: Vec<(u64, ImageView)>,
    buffers: Vec<(u64, GpuRange)>,
}

impl Mock {
    fn new() -> Self {
        Self {
            images: vec![
                (30, ImageView { desc: view(BGRA8, BGRA8, x9nm_image_layout::LINEAR), resource_va: COLOR_VA }),
                (31, ImageView { desc: view(DEPTH32, DEPTH32, x9nm_image_layout::LINEAR), resource_va: DEPTH_VA }),
                (32, ImageView { desc: view(BGRA8, BGRA8, x9nm_image_layout::U_INTERLEAVED_16X16), resource_va: COLOR_VA + 0x10_0000 }),
            ],
            buffers: vec![(7, GpuRange { va: 0x2000_0000, bytes: 4096 })],
        }
    }
}

impl Resolver for Mock {
    fn compute_pipeline(&mut self, _: u64) -> Result<ComputeShader, PlanError> {
        Err(PlanError::Malformed("no pipeline in render tests"))
    }
    fn buffer(&mut self, t: X9nmResourceToken) -> Result<GpuRange, PlanError> {
        self.buffers.iter().find(|b| b.0 == t.id).map(|b| b.1).ok_or(PlanError::Malformed("unknown resource"))
    }
    fn image(&mut self, v: u64) -> Result<ImageView, PlanError> {
        self.images.iter().find(|i| i.0 == v).map(|i| i.1.clone()).ok_or(PlanError::Malformed("unknown view"))
    }
    fn sampler(&mut self, _: u64) -> Result<[u8; DESC_BYTES], PlanError> {
        Err(PlanError::Unsupported("no samplers in render tests"))
    }
    fn dummy_sampler(&mut self) -> Result<[u8; DESC_BYTES], PlanError> {
        Ok([0; DESC_BYTES])
    }
    fn linear_sampler(&mut self) -> Result<[u8; DESC_BYTES], PlanError> {
        Ok([0; DESC_BYTES])
    }
    fn meta_shader(&mut self, _: u32, _: u32, _: u32, _: u32) -> Result<ComputeShader, PlanError> {
        Err(PlanError::Unsupported("no meta shader in render tests"))
    }
    fn props(&self) -> ComputeProps {
        ComputeProps::unverified(4)
    }
    fn scratch(&mut self, _: u64, _: u64) -> Result<u64, PlanError> {
        Err(PlanError::Exhausted("no scratch in render tests"))
    }
}

fn attachment(view: u64, load: u32, store: u32, clear: [f64; 4]) -> X9nmAttachment {
    X9nmAttachment { view, load_action: load, store_action: store, clear, ..Default::default() }
}

/// A clear-only pass: BGRA8 colour cleared to (1,0,0,1) and Depth32Float cleared to 1.0.
fn clear_pass() -> X9nmRenderPassPayload {
    let mut p = X9nmRenderPassPayload { width: 64, height: 48, sample_count: 1, color_count: 1, flags: 1, ..Default::default() };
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

fn pass_cmds(p: &X9nmRenderPassPayload) -> Vec<(u16, Vec<u8>)> {
    vec![(x9nm_opcode::BEGIN_RENDER_PASS, as_bytes(p)), (x9nm_opcode::END_RENDER_PASS, Vec::new())]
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
    // 64x48 frame, bounding box 0..63 x 0..47, one 32x32 tile (BGRA8 4 B/px: 2048 >> 2 = 512 px, z 1024 px -> 1024).
    assert_eq!(written(w, sr::FRAME_SIZE), Some(u64::from(word_of(|x| FrameSize { width: 64, height: 48 }.pack_into(x), ()))));
    assert_eq!(written(w, sr::BBOX_MIN), Some(u64::from(word_of(|x| FragmentBoundingBox { bound_min_x: 0, bound_min_y: 0, bound_max_x: 63, bound_max_y: 47 }.pack_into(x), ()))));
    let flags1 = FragmentFlags1 { sample_count: 1, sample_pattern: 0, effective_tile_size: 1024, render_target_count: 1, color_buffer_allocation: 4096, ..Default::default() };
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
    let (lrow, lsurf) = layer_strides(&view(BGRA8, BGRA8, x9nm_image_layout::LINEAR).texture);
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
        clear: RTClear { color_0: 0xffff_0000, ..Default::default() },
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
    let (lrow2, lsurf2) = layer_strides(&view(DEPTH32, DEPTH32, x9nm_image_layout::LINEAR).texture);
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

#[test]
fn load_preserve_is_refused_with_the_preload_reason() {
    let mut p = clear_pass();
    p.color[0].load_action = load::LOAD;
    match run(&pass_cmds(&p)) {
        Err(PlanError::Unsupported(s)) => assert!(s.contains("preload"), "{s}"),
        other => panic!("expected refusal, got {:?}", other.err()),
    }
}

#[test]
fn msaa_and_store_and_resolve_are_refused() {
    let mut p = clear_pass();
    p.sample_count = 4;
    assert!(matches!(run(&pass_cmds(&p)), Err(PlanError::Unsupported(_))));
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
    m.images.push((40, ImageView { desc: view(DEPTH32, 260, x9nm_image_layout::LINEAR), resource_va: DEPTH_VA }));
    p.depth.view = 40;
    let bytes = batch(&pass_cmds(&p));
    let view = BatchView::parse(&bytes).unwrap();
    let mut up = Upload::new(UP_BASE, UP_CAP);
    assert!(matches!(emit_with(&view, &mut m, &mut up), Err(PlanError::Unsupported(_))));
}

#[test]
fn draws_and_compute_inside_or_around_the_pass_are_refused() {
    let mut cmds = vec![(x9nm_opcode::BEGIN_RENDER_PASS, as_bytes(&clear_pass()))];
    cmds.push((x9nm_opcode::DRAW, Vec::new()));
    cmds.push((x9nm_opcode::END_RENDER_PASS, Vec::new()));
    assert!(matches!(run(&cmds), Err(PlanError::Unsupported(_))), "draw refused");
    let cmds = vec![(x9nm_opcode::BEGIN_RENDER_PASS, as_bytes(&clear_pass())), (x9nm_opcode::DISPATCH, Vec::new())];
    assert!(matches!(run(&cmds), Err(PlanError::Malformed(_))), "compute inside the pass");
    let cmds = vec![(x9nm_opcode::BEGIN_RENDER_PASS, as_bytes(&clear_pass()))];
    assert!(matches!(run(&cmds), Err(PlanError::Malformed(_))), "pass left open");
    let fill = X9nmFillBufferPayload { dst: tok(7), offset: 0, bytes: 16, value: 0, ..Default::default() };
    let cmds = vec![(x9nm_opcode::BEGIN_RENDER_PASS, as_bytes(&clear_pass())), (x9nm_opcode::END_RENDER_PASS, Vec::new()), (x9nm_opcode::BLIT_FILL_BUFFER, as_bytes(&fill))];
    assert!(matches!(run(&cmds), Err(PlanError::Unsupported(_))), "compute after the pass in one batch");
}

fn tok(id: u64) -> X9nmResourceToken {
    X9nmResourceToken { id, generation: 1, kind: x9nm_resource_kind::BUFFER, flags: 0 }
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
    let (row, surf) = layer_strides(&view(BGRA8, BGRA8, x9nm_image_layout::U_INTERLEAVED_16X16).texture);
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
    p.depth = X9nmAttachment::default();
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
    let flags1 = FragmentFlags1 { sample_count: 1, effective_tile_size: 1024, render_target_count: 1, color_buffer_allocation: 4096, ..Default::default() };
    assert_eq!(written(&w, sr::FLAGS_1), Some(u64::from(word_of(|x| flags1.pack_into(x), ()))));
}

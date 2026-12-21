// SPDX-License-Identifier: MIT
//! Reproducible host benchmark & lifecycle regression suite for NativeMetal V2.
//!
//! IMPORTANT: All timings here are host CPU microbenchmarks (mock PLJ110Render backend, no real
//! Mali-G925 GPU execution). GPU work & bandwidth numbers are exact counts/analytical proxies
//! extracted from the real emitted Mali v14 CSF streams and descriptors, NOT real-device metrics.

use super::*;
use crate::tests::{open, Mock};
use std::time::Instant;
use plj110nm_plan::csf::{SUBQUEUE_COMPUTE, SUBQUEUE_FRAGMENT, SUBQUEUE_VERTEX_TILER};
use plj110nm_plan::desc as plan;
use plj110nm_plan::draw as dr;
use plj110nm_plan::mali_v14::enums::{cs_opcode, fragment_sr};
use plj110nm_plan::pipeline::{mtl, refl, stage};
use plj110nm_plan::render::{load, store};

#[derive(Default)]
struct Rec {
    cmds: Vec<PLJ110NmCommand>,
    payload: Vec<u8>,
}

impl Rec {
    fn push(&mut self, opcode: u16, payload: &[u8]) {
        let (payload_offset, payload_bytes) = if payload.is_empty() {
            (0, 0)
        } else {
            let at = (self.payload.len() + 7) & !7;
            self.payload.resize(at, 0);
            self.payload.extend_from_slice(payload);
            (at as u32, payload.len() as u32)
        };
        self.cmds.push(PLJ110NmCommand { opcode, flags: 0, payload_offset, payload_bytes, pass_id: 0 });
    }

    fn push_bind_bytes(&mut self, stage_id: u32, index: u32, data: &[u8]) {
        let p = PLJ110NmBindPayload {
            stage: stage_id,
            kind: plj110nm_bind_kind::BYTES,
            index,
            tail_bytes: data.len() as u32,
            ..Default::default()
        };
        let mut buf = Vec::with_capacity(core::mem::size_of::<PLJ110NmBindPayload>() + data.len());
        buf.extend_from_slice(bytes_of(&p));
        buf.extend_from_slice(data);
        self.push(plj110nm_opcode::SET_BINDINGS, &buf);
    }

    fn view(&self) -> PLJ110NmRecorder {
        PLJ110NmRecorder {
            cmds: self.cmds.as_ptr(),
            cmd_count: self.cmds.len() as u32,
            cmd_cap: self.cmds.capacity() as u32,
            payload: self.payload.as_ptr(),
            payload_bytes: self.payload.len() as u32,
            payload_cap: self.payload.capacity() as u32,
            resources: core::ptr::null(),
            resource_count: 0,
            resource_cap: 0,
            ranges: core::ptr::null(),
            range_count: 0,
            range_cap: 0,
            pass_id: 0,
            error: 0,
        }
    }
}

fn bytes_of<T: Copy>(v: &T) -> &[u8] {
    unsafe { core::slice::from_raw_parts((v as *const T).cast::<u8>(), core::mem::size_of::<T>()) }
}

fn create_buf(dev: *mut PLJ110NmDevice, bytes: u64) -> PLJ110NmResourceToken {
    let mut info: PLJ110NmResourceInfo = unsafe { std::mem::zeroed() };
    assert_eq!(unsafe { plj110nm_buffer_create(dev, bytes, &mut info) }, OK);
    PLJ110NmResourceToken { id: info.id, generation: 0, kind: plj110nm_resource_kind::BUFFER, flags: 0 }
}

fn create_tex(dev: *mut PLJ110NmDevice, w: u32, h: u32, fmt: u32, bpp: u64, usage: u32) -> (PLJ110NmResourceToken, u64) {
    let row = ((u64::from(w) * bpp) + 63) & !63;
    let tok = create_buf(dev, (row * u64::from(h)).max(4096));
    let v = PLJ110NmTextureViewDesc {
        resource: tok.id,
        byte_offset: 0,
        texture: PLJ110NmTextureDesc {
            pixel_format: fmt,
            width: w,
            height: h,
            depth: 1,
            layers: 1,
            levels: 1,
            samples: 1,
            layout: u32::from(plj110nm_schema::plj110nm_image_layout::LINEAR),
            row_stride: row,
        },
        pixel_format: fmt,
        texture_type: plan::mtl::TEXTURE_TYPE_2D,
        base_level: 0,
        level_count: 1,
        base_layer: 0,
        layer_count: 1,
        swizzle: [2, 3, 4, 5],
        usage,
    };
    let (mut hnd, mut desc) = (0u64, [0u8; 32]);
    assert_eq!(unsafe { plj110nm_texture_view_create(dev, &v, &mut hnd, desc.as_mut_ptr()) }, OK);
    (tok, hnd)
}

fn create_sampler(dev: *mut PLJ110NmDevice) -> u64 {
    let d = PLJ110NmSamplerDesc {
        min_filter: plan::mtl::FILTER_LINEAR,
        mag_filter: plan::mtl::FILTER_LINEAR,
        mip_filter: plan::mtl::MIP_NOT_MIPMAPPED,
        s: plan::mtl::ADDRESS_CLAMP_TO_EDGE,
        t: plan::mtl::ADDRESS_CLAMP_TO_EDGE,
        r: plan::mtl::ADDRESS_CLAMP_TO_EDGE,
        max_anisotropy: 1,
        lod_min: 0.0,
        lod_max: 1000.0,
        ..Default::default()
    };
    let (mut h, mut raw) = (0u64, [0u8; 32]);
    assert_eq!(unsafe { plj110nm_sampler_create(dev, &d, &mut h, raw.as_mut_ptr()) }, OK);
    h
}

fn create_shader(dev: *mut PLJ110NmDevice, info: &PLJ110NmShaderInfo, salt: u8) -> u64 {
    let bin: Vec<u8> = (0..512).map(|i| ((i * 13 + salt as usize) & 0xff) as u8).collect();
    let mut h = 0u64;
    assert_eq!(unsafe { plj110nm_shader_create(dev, bin.as_ptr(), bin.len() as u64, info, &mut h) }, OK);
    h
}

fn create_render_pipe(dev: *mut PLJ110NmDevice, color_fmt: u32, blend_on: bool, with_tex: bool, salt: u8) -> u64 {
    let vs_info = PLJ110NmShaderInfo {
        stage: stage::VERTEX,
        flags: refl::IDVS | refl::IDVS_SECONDARY,
        work_reg_count: 32,
        secondary_offset: 256,
        secondary_work_reg_count: 32,
        secondary_preload: 1 << 48,
        no_psiz_offset: 128,
        fau_words: 16,
        buffer_addr_mask: 1,
        buffer_len_mask: 1,
        ..Default::default()
    };
    let mut fs_info = PLJ110NmShaderInfo {
        stage: stage::FRAGMENT,
        flags: 0,
        work_reg_count: 32,
        fau_words: 8,
        buffer_addr_mask: 1,
        buffer_len_mask: 1,
        texture_count: if with_tex { 1 } else { 0 },
        sampler_count: if with_tex { 1 } else { 0 },
        texture_table: 0,
        sampler_table: 1,
        ..Default::default()
    };
    fs_info.color[0] = PLJ110NmShaderColor { written: 1, alu_type: 0, ncomps: 4, format: 0 };
    let vs = create_shader(dev, &vs_info, salt);
    let fs = create_shader(dev, &fs_info, salt.wrapping_add(1));
    let mut d = PLJ110NmRenderPipelineDesc {
        vertex_shader: vs,
        fragment_shader: fs,
        color_count: 1,
        sample_count: 1,
        rasterization_enabled: 1,
        ..Default::default()
    };
    d.color[0] = PLJ110NmBlendTarget {
        pixel_format: color_fmt,
        write_mask: mtl::color_write_mask::ALL,
        blend_enabled: u32::from(blend_on),
        rgb_op: mtl::blend_operation::ADD,
        alpha_op: mtl::blend_operation::ADD,
        src_rgb: mtl::blend_factor::SOURCE_ALPHA,
        dst_rgb: mtl::blend_factor::ONE_MINUS_SOURCE_ALPHA,
        src_alpha: mtl::blend_factor::ONE,
        dst_alpha: mtl::blend_factor::ONE_MINUS_SOURCE_ALPHA,
    };
    let mut p = 0u64;
    assert_eq!(unsafe { plj110nm_render_pipeline_create(dev, &d, &mut p) }, OK);
    p
}

fn create_compute_pipe(dev: *mut PLJ110NmDevice, salt: u8) -> u64 {
    let info = PLJ110NmShaderInfo {
        stage: stage::COMPUTE,
        work_reg_count: 32,
        fau_words: 8,
        buffer_addr_mask: 0b11,
        buffer_len_mask: 0b11,
        ..Default::default()
    };
    let cs = create_shader(dev, &info, salt);
    let desc = PLJ110NmComputePipelineDesc { shader: cs, max_threads_per_group: 64, reserved: [0; 3] };
    let mut p = 0u64;
    assert_eq!(unsafe { plj110nm_compute_pipeline_create(dev, &desc, &mut p) }, OK);
    p
}

fn create_queue(dev: *mut PLJ110NmDevice) -> u32 {
    let mut q = 0;
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    q
}

#[derive(Default, Debug)]
struct StreamMetrics {
    vt_words: usize,
    frag_words: usize,
    compute_words: usize,
    flush_ops: usize,
    l2_flush_ops: usize,
    wait_ops: usize,
    run_idvs: usize,
    bbox_pixels: u64,
    bbox_tiles: u64,
    fragment_bounds: Vec<[u32; 4]>, // inclusive x0, y0, x1, y1 in submission order
}

fn analyze_streams(streams: &[Vec<u64>], indices: &[u32]) -> StreamMetrics {
    assert_eq!(streams.len(), indices.len(), "missing subqueue metadata");
    let mut m = StreamMetrics::default();
    for (words, &idx) in streams.iter().zip(indices.iter()) {
        match idx {
            SUBQUEUE_VERTEX_TILER => m.vt_words += words.len(),
            SUBQUEUE_FRAGMENT => m.frag_words += words.len(),
            SUBQUEUE_COMPUTE => m.compute_words += words.len(),
            _ => {}
        }
        let (mut bbox_min, mut bbox_max) = (None, None);
        for &w in words {
            let op = (w >> 56) as u32;
            if op == cs_opcode::FLUSH_CACHE2 {
                m.flush_ops += 1;
                if (w & 0xf) != 0 {
                    m.l2_flush_ops += 1;
                }
            } else if op == cs_opcode::WAIT {
                m.wait_ops += 1;
            } else if op == cs_opcode::RUN_IDVS2 {
                m.run_idvs += 1;
            } else if op == cs_opcode::RUN_FRAGMENT2 {
                assert_eq!(idx, SUBQUEUE_FRAGMENT);
                let lo: u32 = bbox_min.expect("no BBOX_MIN before fragment submission");
                let hi: u32 = bbox_max.expect("no BBOX_MAX before fragment submission");
                let bounds = [lo & 0xffff, lo >> 16, hi & 0xffff, hi >> 16];
                let [min_x, min_y, max_x, max_y] = bounds.map(u64::from);
                assert!(max_x >= min_x && max_y >= min_y, "inverted fragment bounds");
                m.fragment_bounds.push(bounds);
                m.bbox_pixels += (max_x - min_x + 1) * (max_y - min_y + 1);
                // Uniform 16x16 accounting grid; not the hardware's chosen tile size.
                m.bbox_tiles += (max_x / 16 - min_x / 16 + 1) * (max_y / 16 - min_y / 16 + 1);
            } else if op == cs_opcode::MOVE32 && idx == SUBQUEUE_FRAGMENT {
                let reg = ((w >> 48) & 0xff) as u32;
                let imm = (w & 0xffff_ffff) as u32;
                if reg == fragment_sr::BBOX_MIN {
                    bbox_min = Some(imm);
                } else if reg == fragment_sr::BBOX_MAX {
                    bbox_max = Some(imm);
                }
            }
        }
    }
    m
}

fn percentile(sorted: &[f64], p: f64) -> f64 {
    if sorted.is_empty() {
        return 0.0;
    }
    let idx = ((sorted.len() - 1) as f64 * p).round() as usize;
    sorted[idx.min(sorted.len() - 1)]
}

fn run_scenario<F>(name: &str, dev: *mut PLJ110NmDevice, q: u32, mock: &std::sync::Mutex<Mock>, warmup: usize, iters: usize, build: F)
where
    F: Fn(usize) -> Rec,
{
    // 1. Capture exact stream metrics on a clean frame.
    {
        let mut m = mock.lock().unwrap();
        m.streams.clear();
        m.indices.clear();
        m.cache_ops.clear();
    }
    let rec0 = build(0);
    let v0 = rec0.view();
    let mut fence: PLJ110NmFenceToken = unsafe { std::mem::zeroed() };
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &v0, core::ptr::null(), 0, 0, &mut fence) }, OK);
    let metrics = {
        let m = mock.lock().unwrap();
        analyze_streams(&m.streams, &m.indices)
    };

    // 2. Warmup.
    for i in 0..warmup {
        let rec = build(i);
        let v = rec.view();
        let mut f: PLJ110NmFenceToken = unsafe { std::mem::zeroed() };
        assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &v, core::ptr::null(), 0, 0, &mut f) }, OK);
        let mut m = mock.lock().unwrap();
        m.streams.clear();
        m.indices.clear();
        m.cache_ops.clear();
    }

    // 3. Timed frames (only recording + commit; mock buffer clear is outside timing).
    let mut samples_us = Vec::with_capacity(iters);
    for i in 0..iters {
        let t0 = Instant::now();
        let rec = build(i);
        let v = rec.view();
        let mut f: PLJ110NmFenceToken = unsafe { std::mem::zeroed() };
        let rc = unsafe { plj110nm_batch_commit_recorded(dev, q, &v, core::ptr::null(), 0, 0, &mut f) };
        let dt_us = t0.elapsed().as_secs_f64() * 1_000_000.0;
        assert_eq!(rc, OK);
        samples_us.push(dt_us);
        let mut m = mock.lock().unwrap();
        m.streams.clear();
        m.indices.clear();
        m.cache_ops.clear();
    }

    samples_us.sort_by(|a, b| a.partial_cmp(b).unwrap());
    let mean = samples_us.iter().sum::<f64>() / samples_us.len() as f64;
    let p50 = percentile(&samples_us, 0.50);
    let p95 = percentile(&samples_us, 0.95);
    let p99 = percentile(&samples_us, 0.99);
    let max = *samples_us.last().unwrap_or(&0.0);
    let stutter_2x = samples_us.iter().filter(|&&x| x > p50 * 2.0).count();
    let total_words = metrics.vt_words + metrics.frag_words + metrics.compute_words;
    println!(
        "[BENCH] {:24} | cpu_us mean={:7.1} p50={:7.1} p95={:7.1} p99={:7.1} max={:7.1} stutter2x={:2} | csf_w={:5} (vt={:5} fg={:3} cp={:3}) | idvs={:3} frag={:2} flush={:2}(l2={:2}) wait={:2} | bbox_tiles={:6} ({:8} px)",
        name,
        mean,
        p50,
        p95,
        p99,
        max,
        stutter_2x,
        total_words,
        metrics.vt_words,
        metrics.frag_words,
        metrics.compute_words,
        metrics.run_idvs,
        metrics.fragment_bounds.len(),
        metrics.flush_ops,
        metrics.l2_flush_ops,
        metrics.wait_ops,
        metrics.bbox_tiles,
        metrics.bbox_pixels
    );
}

static BENCH_META_BIN: [u8; 128] = [0x5a; 128];

unsafe extern "C" fn bench_meta_build(_ctx: *mut std::ffi::c_void, kind: u32, _pf: u32, _dim: u32, _flags: u32, out: *mut PLJ110NmMetaBlob) -> i32 {
    let info = match kind {
        1 | 2 | 3 => PLJ110NmShaderInfo {
            stage: stage::COMPUTE,
            work_reg_count: 16,
            local_size: [64, 1, 1],
            fau_words: 8,
            buffer_addr_mask: 0b11,
            buffer_len_mask: 0b11,
            ..Default::default()
        },
        _ => PLJ110NmShaderInfo {
            stage: stage::FRAGMENT,
            work_reg_count: 16,
            texture_table: 1,
            texture_count: if kind == 8 { 2 } else { 1 },
            ..Default::default()
        },
    };
    unsafe {
        (*out).binary = BENCH_META_BIN.as_ptr();
        (*out).size = BENCH_META_BIN.len() as u64;
        (*out).info = info;
    }
    OK
}

unsafe extern "C" fn bench_meta_release(_ctx: *mut std::ffi::c_void, _blob: *mut PLJ110NmMetaBlob) {}

fn install_meta(dev: *mut PLJ110NmDevice) {
    let ops = PLJ110NmMetaOps {
        abi: PLJ110NM_META_OPS_ABI,
        reserved: 0,
        ctx: core::ptr::null_mut(),
        build: Some(bench_meta_build),
        release: Some(bench_meta_release),
        build_preload_mrt: None,
        build_blend: None,
    };
    assert_eq!(unsafe { plj110nm_device_set_meta_ops(dev, &ops) }, OK);
}

#[test]
#[ignore]
fn perf_ffi_baseline() {
    let (mock, dev) = open(Mock::default());
    install_meta(dev);
    let q = create_queue(dev);

    // 1254x2760 BGRA8 screen target (PLJ110 native resolution) + 24 UI textures + 192x192 RGBA16F icon target.
    let (_rt_tok, rt_view) = create_tex(dev, 1254, 2760, 80, 4, plan::mtl::USAGE_RENDER_TARGET | plan::mtl::USAGE_SHADER_READ);
    let (_icon_tok, icon_view) = create_tex(dev, 192, 192, 115, 8, plan::mtl::USAGE_RENDER_TARGET | plan::mtl::USAGE_SHADER_READ);
    let mut ui_texs = Vec::with_capacity(24);
    for _ in 0..24 {
        let (_t, v) = create_tex(dev, 128, 128, 80, 4, plan::mtl::USAGE_SHADER_READ);
        ui_texs.push(v);
    }
    let smp = create_sampler(dev);
    let pipe_tex = create_render_pipe(dev, 80, true, true, 1);
    let pipe_solid = create_render_pipe(dev, 80, true, false, 11);
    let pipe_icon = create_render_pipe(dev, 115, true, true, 21);
    let pipe_comp = create_compute_pipe(dev, 31);
    let idx_buf = create_buf(dev, 65536);
    let comp_a = create_buf(dev, 262144);
    let comp_b = create_buf(dev, 262144);

    println!("=== NativeMetal V2 Host Benchmark (Mock PLJ110Render, NOT real device) ===");

    // S1: Synthetic UI compositing (120 layers, per-layer scissor + two pipelines in a 1:3 pattern)
    run_scenario("S1_ui_scissor_120", dev, q, &mock, 20, 200, |frame| {
        let mut r = Rec::default();
        let mut pass = PLJ110NmRenderPassPayload { width: 1254, height: 2760, sample_count: 1, color_count: 1, ..Default::default() };
        pass.color[0] = PLJ110NmAttachment { view: rt_view, load_action: load::CLEAR, store_action: store::STORE, clear: [0.0, 0.0, 0.0, 1.0], ..Default::default() };
        r.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&pass));
        let smp_bind = PLJ110NmBindPayload { stage: u32::from(plj110nm_bind_stage::FRAGMENT), kind: u32::from(plj110nm_bind_kind::SAMPLER), index: 0, handle: smp, lod_min: f32::NAN, lod_max: f32::NAN, ..Default::default() };
        r.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&smp_bind));
        let mut ubo = [0u8; 64];
        for i in 0..120u32 {
            let pipe = if i % 4 == 0 { pipe_solid } else { pipe_tex };
            r.push(plj110nm_opcode::BIND_RENDER_PIPELINE, bytes_of(&PLJ110NmBindPipelinePayload { pipeline: pipe }));
            let sx = (i * 37) % 1000;
            let sy = (i * 53) % 2500;
            let vp = PLJ110NmViewportScissorPayload {
                viewport: [0.0, 0.0, 1254.0, 2760.0, 0.0, 1.0],
                scissor: [sx, sy, 200, 160],
                flags: 3,
                reserved: 0,
            };
            r.push(plj110nm_opcode::SET_VIEWPORT_SCISSOR, bytes_of(&vp));
            ubo[0..4].copy_from_slice(&(i + frame as u32).to_le_bytes());
            r.push_bind_bytes(u32::from(plj110nm_bind_stage::VERTEX), 0, &ubo);
            if pipe == pipe_tex {
                let tb = PLJ110NmBindPayload { stage: u32::from(plj110nm_bind_stage::FRAGMENT), kind: u32::from(plj110nm_bind_kind::TEXTURE), index: 0, handle: ui_texs[(i as usize) % ui_texs.len()], ..Default::default() };
                r.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&tb));
            }
            let draw = PLJ110NmDrawPayload { primitive: dr::prim::TRIANGLE, vertex_start: 0, vertex_count: 6, instance_count: 1, base_instance: 0, reserved: 0 };
            r.push(plj110nm_opcode::DRAW, bytes_of(&draw));
        }
        r.push(plj110nm_opcode::END_RENDER_PASS, &[]);
        r
    });

    // S2: Partial-damage UI update (LOAD + STORE, 8 draws inside a 180x110 dirty rect on 1254x2760 screen)
    run_scenario("S2_ui_partial_damage", dev, q, &mock, 20, 200, |frame| {
        let mut r = Rec::default();
        let mut pass = PLJ110NmRenderPassPayload { width: 1254, height: 2760, sample_count: 1, color_count: 1, ..Default::default() };
        pass.color[0] = PLJ110NmAttachment { view: rt_view, load_action: load::LOAD, store_action: store::STORE, ..Default::default() };
        r.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&pass));
        r.push(plj110nm_opcode::BIND_RENDER_PIPELINE, bytes_of(&PLJ110NmBindPipelinePayload { pipeline: pipe_tex }));
        let smp_bind = PLJ110NmBindPayload { stage: u32::from(plj110nm_bind_stage::FRAGMENT), kind: u32::from(plj110nm_bind_kind::SAMPLER), index: 0, handle: smp, lod_min: f32::NAN, lod_max: f32::NAN, ..Default::default() };
        r.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&smp_bind));
        let mut ubo = [0u8; 64];
        for i in 0..8u32 {
            let vp = PLJ110NmViewportScissorPayload {
                viewport: [0.0, 0.0, 1254.0, 2760.0, 0.0, 1.0],
                scissor: [100 + (i % 4) * 20, 200 + (i / 4) * 30, 120, 80],
                flags: 3,
                reserved: 0,
            };
            r.push(plj110nm_opcode::SET_VIEWPORT_SCISSOR, bytes_of(&vp));
            ubo[0..4].copy_from_slice(&(i + frame as u32).to_le_bytes());
            r.push_bind_bytes(u32::from(plj110nm_bind_stage::VERTEX), 0, &ubo);
            let tb = PLJ110NmBindPayload { stage: u32::from(plj110nm_bind_stage::FRAGMENT), kind: u32::from(plj110nm_bind_kind::TEXTURE), index: 0, handle: ui_texs[(i as usize) % ui_texs.len()], ..Default::default() };
            r.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&tb));
            let draw = PLJ110NmDrawPayload { primitive: dr::prim::TRIANGLE, vertex_start: 0, vertex_count: 6, instance_count: 1, base_instance: 0, reserved: 0 };
            r.push(plj110nm_opcode::DRAW, bytes_of(&draw));
        }
        r.push(plj110nm_opcode::END_RENDER_PASS, &[]);
        r
    });

    // S3: Same-state indexed batch (200 indexed draws, same pipeline & scissor)
    run_scenario("S3_same_state_idx200", dev, q, &mock, 20, 200, |frame| {
        let mut r = Rec::default();
        let mut pass = PLJ110NmRenderPassPayload { width: 1254, height: 2760, sample_count: 1, color_count: 1, ..Default::default() };
        pass.color[0] = PLJ110NmAttachment { view: rt_view, load_action: load::CLEAR, store_action: store::STORE, clear: [0.0, 0.0, 0.0, 1.0], ..Default::default() };
        r.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&pass));
        r.push(plj110nm_opcode::BIND_RENDER_PIPELINE, bytes_of(&PLJ110NmBindPipelinePayload { pipeline: pipe_tex }));
        let smp_bind = PLJ110NmBindPayload { stage: u32::from(plj110nm_bind_stage::FRAGMENT), kind: u32::from(plj110nm_bind_kind::SAMPLER), index: 0, handle: smp, lod_min: f32::NAN, lod_max: f32::NAN, ..Default::default() };
        r.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&smp_bind));
        let tb = PLJ110NmBindPayload { stage: u32::from(plj110nm_bind_stage::FRAGMENT), kind: u32::from(plj110nm_bind_kind::TEXTURE), index: 0, handle: ui_texs[0], ..Default::default() };
        r.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&tb));
        let mut ubo = [0u8; 64];
        for i in 0..200u32 {
            ubo[0..4].copy_from_slice(&(i + frame as u32).to_le_bytes());
            r.push_bind_bytes(u32::from(plj110nm_bind_stage::VERTEX), 0, &ubo);
            let draw = PLJ110NmDrawIndexedPayload {
                primitive: dr::prim::TRIANGLE,
                index_type: dr::mtl::INDEX_UINT16,
                index_buffer: idx_buf,
                index_offset: 0,
                index_count: 36,
                instance_count: 1,
                base_vertex: 0,
                base_instance: 0,
            };
            r.push(plj110nm_opcode::DRAW_INDEXED, bytes_of(&draw));
        }
        r.push(plj110nm_opcode::END_RENDER_PASS, &[]);
        r
    });

    // S4: Multi-pass render + compute + blit chain (3 icon passes + 1 screen pass + 2 compute + 1 blit)
    run_scenario("S4_multipass_postfx", dev, q, &mock, 20, 200, |frame| {
        let mut r = Rec::default();
        let mut ubo = [0u8; 64];
        ubo[0..4].copy_from_slice(&(frame as u32).to_le_bytes());
        for p in 0..3u32 {
            let mut pass = PLJ110NmRenderPassPayload { width: 192, height: 192, sample_count: 1, color_count: 1, ..Default::default() };
            pass.color[0] = PLJ110NmAttachment {
                view: icon_view,
                load_action: if p == 0 { load::CLEAR } else { load::LOAD },
                store_action: store::STORE,
                ..Default::default()
            };
            r.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&pass));
            r.push(plj110nm_opcode::BIND_RENDER_PIPELINE, bytes_of(&PLJ110NmBindPipelinePayload { pipeline: pipe_icon }));
            let smp_bind = PLJ110NmBindPayload { stage: u32::from(plj110nm_bind_stage::FRAGMENT), kind: u32::from(plj110nm_bind_kind::SAMPLER), index: 0, handle: smp, lod_min: f32::NAN, lod_max: f32::NAN, ..Default::default() };
            r.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&smp_bind));
            let tb = PLJ110NmBindPayload { stage: u32::from(plj110nm_bind_stage::FRAGMENT), kind: u32::from(plj110nm_bind_kind::TEXTURE), index: 0, handle: ui_texs[p as usize], ..Default::default() };
            r.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&tb));
            r.push_bind_bytes(u32::from(plj110nm_bind_stage::VERTEX), 0, &ubo);
            let draw = PLJ110NmDrawPayload { primitive: dr::prim::TRIANGLE, vertex_start: 0, vertex_count: 6, instance_count: 1, base_instance: 0, reserved: 0 };
            r.push(plj110nm_opcode::DRAW, bytes_of(&draw));
            r.push(plj110nm_opcode::END_RENDER_PASS, &[]);
        }
        r.push(plj110nm_opcode::BEGIN_COMPUTE_PASS, &[]);
        r.push(plj110nm_opcode::BIND_COMPUTE_PIPELINE, bytes_of(&PLJ110NmBindPipelinePayload { pipeline: pipe_comp }));
        let b0 = PLJ110NmBindPayload { stage: u32::from(plj110nm_bind_stage::COMPUTE), kind: u32::from(plj110nm_bind_kind::BUFFER), index: 0, resource: comp_a, ..Default::default() };
        let b1 = PLJ110NmBindPayload { stage: u32::from(plj110nm_bind_stage::COMPUTE), kind: u32::from(plj110nm_bind_kind::BUFFER), index: 1, resource: comp_b, ..Default::default() };
        r.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&b0));
        r.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&b1));
        let disp = PLJ110NmDispatchPayload { groups: [16, 16, 1], group_size: [8, 8, 1], grid: [128, 128, 1], reserved: 0 };
        r.push(plj110nm_opcode::DISPATCH, bytes_of(&disp));
        r.push(plj110nm_opcode::DISPATCH, bytes_of(&disp));
        r.push(plj110nm_opcode::END_COMPUTE_PASS, &[]);

        r.push(plj110nm_opcode::BEGIN_BLIT_PASS, &[]);
        let copy = PLJ110NmCopyBufferPayload { src: comp_a, dst: comp_b, src_offset: 0, dst_offset: 0, bytes: 4096 };
        r.push(plj110nm_opcode::BLIT_COPY_BUFFER, bytes_of(&copy));
        r.push(plj110nm_opcode::END_BLIT_PASS, &[]);

        let mut pass = PLJ110NmRenderPassPayload { width: 1254, height: 2760, sample_count: 1, color_count: 1, ..Default::default() };
        pass.color[0] = PLJ110NmAttachment { view: rt_view, load_action: load::CLEAR, store_action: store::STORE, ..Default::default() };
        r.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&pass));
        r.push(plj110nm_opcode::BIND_RENDER_PIPELINE, bytes_of(&PLJ110NmBindPipelinePayload { pipeline: pipe_tex }));
        let smp_bind = PLJ110NmBindPayload { stage: u32::from(plj110nm_bind_stage::FRAGMENT), kind: u32::from(plj110nm_bind_kind::SAMPLER), index: 0, handle: smp, lod_min: f32::NAN, lod_max: f32::NAN, ..Default::default() };
        r.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&smp_bind));
        let tb = PLJ110NmBindPayload { stage: u32::from(plj110nm_bind_stage::FRAGMENT), kind: u32::from(plj110nm_bind_kind::TEXTURE), index: 0, handle: icon_view, ..Default::default() };
        r.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&tb));
        r.push_bind_bytes(u32::from(plj110nm_bind_stage::VERTEX), 0, &ubo);
        let draw = PLJ110NmDrawPayload { primitive: dr::prim::TRIANGLE, vertex_start: 0, vertex_count: 6, instance_count: 1, base_instance: 0, reserved: 0 };
        r.push(plj110nm_opcode::DRAW, bytes_of(&draw));
        r.push(plj110nm_opcode::END_RENDER_PASS, &[]);
        r
    });

    // S5: No-op LOAD pass (0 draws, LOAD+STORE — e.g. empty UI layer pass)
    run_scenario("S5_noop_load_pass", dev, q, &mock, 20, 200, |_frame| {
        let mut r = Rec::default();
        let mut pass = PLJ110NmRenderPassPayload { width: 1254, height: 2760, sample_count: 1, color_count: 1, ..Default::default() };
        pass.color[0] = PLJ110NmAttachment { view: rt_view, load_action: load::LOAD, store_action: store::STORE, ..Default::default() };
        r.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&pass));
        r.push(plj110nm_opcode::END_RENDER_PASS, &[]);
        r
    });

    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn lifecycle_first_frame_resize_rotate_surface_recreate_sync_soak() {
    let (mock, dev) = open(Mock::default());
    install_meta(dev);
    let q1 = create_queue(dev);
    let q2 = create_queue(dev);
    let mut ev = 0u32;
    assert_eq!(unsafe { plj110nm_event_create(dev, 0, &mut ev) }, OK);
    let pipe = create_render_pipe(dev, 80, true, false, 77);

    // 1. First frame (portrait 1254x2760), resize/rotate (landscape 2760x1254), surface recreate (640x480).
    let sizes = [(1254u32, 2760u32), (2760u32, 1254u32), (640u32, 480u32)];
    for (step, &(w, h)) in sizes.iter().enumerate() {
        let (tok, view) = create_tex(dev, w, h, 80, 4, plan::mtl::USAGE_RENDER_TARGET);
        let mut r = Rec::default();
        let mut pass = PLJ110NmRenderPassPayload { width: w, height: h, sample_count: 1, color_count: 1, ..Default::default() };
        pass.color[0] = PLJ110NmAttachment { view, load_action: load::CLEAR, store_action: store::STORE, clear: [0.1, 0.2, 0.3, 1.0], ..Default::default() };
        r.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&pass));
        r.push(plj110nm_opcode::BIND_RENDER_PIPELINE, bytes_of(&PLJ110NmBindPipelinePayload { pipeline: pipe }));
        let ubo = [step as u8; 64];
        r.push_bind_bytes(u32::from(plj110nm_bind_stage::VERTEX), 0, &ubo);
        let draw = PLJ110NmDrawPayload { primitive: dr::prim::TRIANGLE, vertex_start: 0, vertex_count: 3, instance_count: 1, base_instance: 0, reserved: 0 };
        r.push(plj110nm_opcode::DRAW, bytes_of(&draw));
        r.push(plj110nm_opcode::END_RENDER_PASS, &[]);
        let sig = PLJ110NmFencePayload {
            dependency: PLJ110NmFenceDependency {
                token: PLJ110NmFenceToken { queue_id: ev, value: (step + 1) as u64, ..Default::default() },
                op_kind: plj110nm_fence_op_kind::EVENT_SIGNAL,
                ..Default::default()
            },
        };
        r.push(plj110nm_opcode::SIGNAL_FENCE, bytes_of(&sig));
        let v = r.view();
        let mut f: PLJ110NmFenceToken = unsafe { std::mem::zeroed() };
        assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q1, &v, core::ptr::null(), 0, 0, &mut f) }, OK);
        assert_eq!(unsafe { plj110nm_fence_wait(dev, f, 5000) }, OK);

        // Cross-queue wait on q2 to verify sync & fence ordering.
        let mut r2 = Rec::default();
        let wt = PLJ110NmFencePayload {
            dependency: PLJ110NmFenceDependency {
                token: PLJ110NmFenceToken { queue_id: ev, value: (step + 1) as u64, ..Default::default() },
                op_kind: plj110nm_fence_op_kind::EVENT_WAIT,
                ..Default::default()
            },
        };
        r2.push(plj110nm_opcode::WAIT_FENCE, bytes_of(&wt));
        let v2 = r2.view();
        let mut f2: PLJ110NmFenceToken = unsafe { std::mem::zeroed() };
        assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q2, &v2, core::ptr::null(), 0, 0, &mut f2) }, OK);
        assert_eq!(unsafe { plj110nm_fence_wait(dev, f2, 5000) }, OK);

        // Simulate background/sleep purgeable discard + surface destroy/recreate.
        let mut prev = 0u32;
        let mut freed = 0u64;
        assert_eq!(unsafe { plj110nm_resource_set_purgeable(dev, tok.id, 3, &mut prev) }, OK);
        assert_eq!(unsafe { plj110nm_device_trim(dev, 1, &mut freed) }, OK);
        assert_eq!(unsafe { plj110nm_resource_set_purgeable(dev, tok.id, 2, &mut prev) }, OK);
        unsafe { plj110nm_texture_view_destroy(dev, view) };
        assert_eq!(unsafe { plj110nm_resource_release(dev, tok.id) }, OK);
    }

    // 2. Sustained 100-frame soak on recreated surface.
    let (_tok, view) = create_tex(dev, 320, 240, 80, 4, plan::mtl::USAGE_RENDER_TARGET);
    for i in 0..100u32 {
        let mut r = Rec::default();
        let mut pass = PLJ110NmRenderPassPayload { width: 320, height: 240, sample_count: 1, color_count: 1, ..Default::default() };
        pass.color[0] = PLJ110NmAttachment {
            view,
            load_action: if i == 0 { load::CLEAR } else { load::LOAD },
            store_action: store::STORE,
            ..Default::default()
        };
        r.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&pass));
        r.push(plj110nm_opcode::BIND_RENDER_PIPELINE, bytes_of(&PLJ110NmBindPipelinePayload { pipeline: pipe }));
        let ubo = [i as u8; 64];
        r.push_bind_bytes(u32::from(plj110nm_bind_stage::VERTEX), 0, &ubo);
        let draw = PLJ110NmDrawPayload { primitive: dr::prim::TRIANGLE, vertex_start: 0, vertex_count: 3, instance_count: 1, base_instance: 0, reserved: 0 };
        r.push(plj110nm_opcode::DRAW, bytes_of(&draw));
        r.push(plj110nm_opcode::END_RENDER_PASS, &[]);
        let v = r.view();
        let mut f: PLJ110NmFenceToken = unsafe { std::mem::zeroed() };
        assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q1, &v, core::ptr::null(), 0, 0, &mut f) }, OK);
        let mut m = mock.lock().unwrap();
        m.streams.clear();
        m.indices.clear();
    }

    unsafe { plj110nm_device_close(dev) };
}

/// Exercise the recorded ABI, not just the encoder: consecutive submissions reuse
/// the device scratch and upload ring. A successful commit alone says nothing about
/// whether a stale scissor clipped the new surface. A full-frame fallback is valid.
#[test]
fn recorded_damage_survives_async_rotation_and_surface_recreation() {
    let mut backend = Mock::default();
    backend.async_submit = true;
    let (mock, dev) = open(backend);
    install_meta(dev);
    let q = create_queue(dev);
    let pipe = create_render_pipe(dev, 80, true, false, 79);
    for (w, h) in [(1254, 2760), (2760, 1254), (321, 239)] {
        let (tok, view) = create_tex(dev, w, h, 80, 4, plan::mtl::USAGE_RENDER_TARGET);
        let full = [0, 0, w - 1, h - 1];
        let origin = [0, 0, 1, 1];
        let corner = [w - 1, h - 1, 1, 1];
        let frames = [
            (load::CLEAR, Some(origin), full),
            (load::LOAD, Some(corner), [w - 1, h - 1, w - 1, h - 1]),
            (load::LOAD, None, full),
            (load::LOAD, Some(origin), [0, 0, 0, 0]),
            (load::CLEAR, Some(corner), full),
            (load::LOAD, Some([63, 63, 2, 2]), [63, 63, 64, 64]),
        ];
        for pair in frames.chunks_exact(2) {
            let mut fences = [PLJ110NmFenceToken::default(); 2];
            for (&(load_action, scissor, _), f) in pair.iter().zip(&mut fences) {
                let mut r = Rec::default();
                let mut pass = PLJ110NmRenderPassPayload { width: w, height: h, sample_count: 1, color_count: 1, ..Default::default() };
                pass.color[0] = PLJ110NmAttachment { view, load_action, store_action: store::STORE, ..Default::default() };
                r.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&pass));
                r.push(plj110nm_opcode::BIND_RENDER_PIPELINE, bytes_of(&PLJ110NmBindPipelinePayload { pipeline: pipe }));
                if let Some(rect) = scissor {
                    let vp = PLJ110NmViewportScissorPayload {
                        viewport: [0.0, 0.0, w as f32, h as f32, 0.0, 1.0],
                        scissor: rect,
                        flags: plj110nm_viewport_scissor_flags::VIEWPORT_VALID | plj110nm_viewport_scissor_flags::SCISSOR_VALID,
                        reserved: 0,
                    };
                    r.push(plj110nm_opcode::SET_VIEWPORT_SCISSOR, bytes_of(&vp));
                }
                r.push_bind_bytes(u32::from(plj110nm_bind_stage::VERTEX), 0, &[0; 64]);
                let draw = PLJ110NmDrawPayload { primitive: dr::prim::TRIANGLE, vertex_count: 3, instance_count: 1, ..Default::default() };
                r.push(plj110nm_opcode::DRAW, bytes_of(&draw));
                r.push(plj110nm_opcode::END_RENDER_PASS, &[]);
                assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &r.view(), core::ptr::null(), 0, 0, f) }, OK);
            }
            for f in fences {
                assert_eq!(unsafe { plj110nm_fence_wait(dev, f, 5000) }, OK);
            }
            let mut m = mock.lock().unwrap();
            let metrics = analyze_streams(&m.streams, &m.indices);
            assert_eq!(metrics.run_idvs, 2);
            assert_eq!(metrics.fragment_bounds.len(), 2);
            for (b, (_, scissor, need)) in metrics.fragment_bounds.iter().zip(pair) {
                assert!(
                    b[0] <= need[0] && b[1] <= need[1] && b[2] >= need[2] && b[3] >= need[3] && b[2] < w && b[3] < h,
                    "{w}x{h} scissor={scissor:?} bounds={b:?} must cover {need:?} within surface"
                );
            }
            m.streams.clear();
            m.indices.clear();
        }
        unsafe { plj110nm_texture_view_destroy(dev, view) };
        assert_eq!(unsafe { plj110nm_resource_release(dev, tok.id) }, OK);
    }
    unsafe { plj110nm_device_close(dev) };
}

/// Pre-recorded resource lists, through the same FFI entry as the renderer. The recorder
/// appends every reference (including repeats). Exclude allocation and buffer creation.
#[test]
#[ignore]
fn perf_ffi_resource_lists() {
    let (mock, dev) = open(Mock::default());
    let q = create_queue(dev);
    let rec = Rec::default();
    let mut v = rec.view();
    let buffers: Vec<_> = (0..8192).map(|_| create_buf(dev, 64)).collect();
    for (n, repeats, iters) in [(8, 64, 200), (128, 4, 200), (1024, 2, 40), (8192, 2, 8)] {
        let tokens = buffers[..n].repeat(repeats);
        v.resources = tokens.as_ptr();
        v.resource_count = tokens.len() as u32;
        v.resource_cap = v.resource_count;
        let mut times = Vec::with_capacity(iters);
        for frame in 0..iters + 2 {
            let mut f: PLJ110NmFenceToken = unsafe { std::mem::zeroed() };
            let start = Instant::now();
            let rc = unsafe { plj110nm_batch_commit_recorded(dev, q, &v, core::ptr::null(), 0, 0, &mut f) };
            let us = start.elapsed().as_secs_f64() * 1e6;
            assert_eq!(rc, OK);
            if frame >= 2 {
                times.push(us);
            }
            let mut m = mock.lock().unwrap();
            m.streams.clear();
            m.indices.clear();
            m.cache_ops.clear();
        }
        times.sort_by(|a, b| a.total_cmp(b));
        println!("[RES] n={n} repeats={repeats} p50={:.2} p95={:.2} us",
                 percentile(&times, 0.50), percentile(&times, 0.95));
    }
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn recorded_resource_index_preserves_full_tokens_and_resets() {
    let mut scratch = RecorderScratch::default();
    let token = |id| PLJ110NmResourceToken { id, ..Default::default() };
    let collisions: Vec<_> = (0..16).map(|i| token(1 + i * 256)).collect();
    assert!(scratch.collect_resources(&collisions.repeat(20)).is_ok());
    assert_eq!(scratch.resources, collisions);
    for n in [0, 1, 31, 32, 33, 1024, 2, 64] {
        let mut expected: Vec<_> = (1..=n).rev().map(token).collect();
        if n > 0 {
            expected.extend([
                PLJ110NmResourceToken { flags: 1, ..token(1) },
                PLJ110NmResourceToken { generation: 1, ..token(1) },
                PLJ110NmResourceToken { kind: 1, ..token(1) },
            ]);
        }
        let mut input = expected.repeat(2);
        input.push(token(0));
        assert_eq!(scratch.collect_resources(&input).unwrap_err().code, ERR_INVALID_ARG);
        input.pop();
        assert!(scratch.collect_resources(&input).is_ok());
        assert_eq!(scratch.resources, expected);
    }
}

#[test]
fn recorded_uses_validate_before_retirement_and_keep_the_fence() {
    let mut backend = Mock::default();
    backend.async_submit = true;
    let (_, dev) = open(backend);
    let q = create_queue(dev);
    let table: Vec<_> = (0..40).map(|_| create_buf(dev, 64)).collect();
    let refs = table.repeat(3);
    let explicit = create_buf(dev, 64);
    let commit = |r: &Rec| {
        let mut v = r.view();
        v.resources = refs.as_ptr();
        v.resource_count = refs.len() as u32;
        v.resource_cap = v.resource_count;
        let mut f = PLJ110NmFenceToken::default();
        let rc = unsafe { plj110nm_batch_commit_recorded(dev, q, &v, core::ptr::null(), 0, 0, &mut f) };
        (rc, f)
    };
    let mut malformed = Rec::default();
    malformed.push(plj110nm_opcode::USE_RESOURCE, &[0; 8]);
    assert_eq!(commit(&malformed).0, ERR_PLAN);

    let usage = |resource| PLJ110NmUseResourcePayload { resource, access: plj110nm_access::WRITE, stages: 0 };
    let spare = create_buf(dev, 64);
    let mut rejected = Rec::default();
    rejected.push(plj110nm_opcode::USE_RESOURCE, bytes_of(&usage(spare)));
    rejected.push(plj110nm_opcode::USE_RESOURCE, bytes_of(&usage(PLJ110NmResourceToken { id: u64::MAX, ..spare })));
    assert_eq!(commit(&rejected).0, ERR_INVALID_ARG);
    assert_eq!(unsafe { plj110nm_resource_release(dev, spare.id) }, OK);
    assert_eq!(crate::tests::stats(dev).retired_pending, 0, "no phantom use on failure");

    let mut r = Rec::default();
    r.push(plj110nm_opcode::USE_RESOURCE, bytes_of(&usage(table[0])));
    r.push(plj110nm_opcode::NOP, &[]);
    r.push(plj110nm_opcode::USE_RESOURCE, bytes_of(&usage(explicit)));
    let (rc, f) = commit(&r);
    assert_eq!(rc, OK);
    for t in table.iter().chain([&explicit]) {
        assert_eq!(unsafe { plj110nm_resource_release(dev, t.id) }, OK);
    }
    assert_eq!(crate::tests::stats(dev).retired_pending, 41);
    assert_eq!(commit(&r).0, ERR_INVALID_ARG, "released IDs still in flight are not live");
    assert_eq!(unsafe { plj110nm_fence_wait(dev, f, 0) }, OK);
    assert_eq!(crate::tests::stats(dev).retired_pending, 0);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn empty_recorded_reload_keeps_submission_and_never_swallows_present_or_signal() {
    let mut backend = Mock::default();
    backend.async_submit = true;
    let (mock, dev) = open(backend);
    install_meta(dev);
    let q = create_queue(dev);
    let mut event = 0;
    assert_eq!(unsafe { plj110nm_event_create(dev, 0, &mut event) }, OK);
    let (token, view) = create_tex(dev, 1254, 2760, 80, 4, plan::mtl::USAGE_RENDER_TARGET | plan::mtl::USAGE_SHADER_READ);
    let mut p = PLJ110NmRenderPassPayload {
        width: 1254, height: 2760, color_count: 1, sample_count: 1,
        flags: plj110nm_render_pass_flags::DEFAULT_RASTER_SIZE, ..Default::default()
    };
    p.color[0] = PLJ110NmAttachment { view, load_action: load::LOAD, store_action: store::STORE, ..Default::default() };
    let mut r = Rec::default();
    r.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&p));
    r.push(plj110nm_opcode::END_RENDER_PASS, &[]);
    let hints = plj110nm_batch_flags::NEEDS_FRAGMENT | plj110nm_batch_flags::NEEDS_TILER;
    let submit = |r: &Rec, flags| {
        let mut v = r.view();
        v.resources = &token;
        v.resource_count = 1;
        v.resource_cap = 1;
        let mut fence = PLJ110NmFenceToken::default();
        assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &v, core::ptr::null(), 0, flags, &mut fence) }, OK);
        assert_eq!(unsafe { plj110nm_fence_wait(dev, fence, 5000) }, OK);
        let mut m = mock.lock().unwrap();
        let metrics = analyze_streams(&m.streams, &m.indices);
        m.streams.clear();
        m.indices.clear();
        (fence.value, metrics)
    };
    let (f1, idle) = submit(&r, hints);
    assert!(f1 > 0 && idle.frag_words > 0 && idle.compute_words > 0);
    assert_eq!((idle.run_idvs, idle.fragment_bounds.len(), idle.bbox_pixels), (0, 0, 0));
    assert_eq!((idle.flush_ops, idle.wait_ops), (0, 0));
    let (f2, present) = submit(&r, hints | plj110nm_batch_flags::HAS_PRESENT);
    assert!(f2 > f1);
    assert_eq!(present.fragment_bounds, [[0, 0, 1253, 2759]]);
    let sig = PLJ110NmFencePayload {
        dependency: PLJ110NmFenceDependency {
            token: PLJ110NmFenceToken { queue_id: event, value: 7, ..Default::default() },
            op_kind: plj110nm_fence_op_kind::EVENT_SIGNAL,
            ..Default::default()
        },
    };
    r.push(plj110nm_opcode::SIGNAL_FENCE, bytes_of(&sig));
    let (f3, signalled) = submit(&r, hints);
    assert!(f3 > f2);
    assert_eq!(signalled.fragment_bounds, present.fragment_bounds);
    let mut value = 0;
    assert_eq!(unsafe { plj110nm_event_value(dev, event, &mut value) }, OK);
    assert_eq!(value, 7);
    unsafe { plj110nm_device_close(dev) };
}

// SPDX-License-Identifier: MIT
//! Render passes without draws through the C ABI: texture views of device buffers are the
//! attachments, the recorded batch commits through plj110nm_batch_commit_recorded to the mock kernel,
//! and the submission must carry the fragment stream on the fragment subqueue.

use super::*;
use crate::tests::{open, Mock};
use plj110nm_plan::desc as plan;
use plj110nm_plan::mali_v14::enums::{cs_opcode, idvs_sr};
use plj110nm_plan::render::{load, store};
use plj110nm_plan::csf::{SUBQUEUE_COMPUTE, SUBQUEUE_FRAGMENT, SUBQUEUE_VERTEX_TILER};

/// Recorder arrays built the way objc/plj110nm_record.h does (8-byte aligned payloads).
#[derive(Default)]
struct Built {
    cmds: Vec<PLJ110NmCommand>,
    payload: Vec<u8>,
}

impl Built {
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

fn buffer(dev: *mut PLJ110NmDevice, bytes: u64) -> u64 {
    let mut info: PLJ110NmResourceInfo = unsafe { std::mem::zeroed() };
    assert_eq!(unsafe { plj110nm_buffer_create(dev, bytes, &mut info) }, OK);
    info.id
}

fn view(resource: u64, format: u32, pixel: u32) -> PLJ110NmTextureViewDesc {
    PLJ110NmTextureViewDesc {
        resource,
        byte_offset: 0,
        texture: PLJ110NmTextureDesc {
            pixel_format: format,
            width: 64,
            height: 48,
            depth: 1,
            layers: 1,
            levels: 1,
            samples: 1,
            layout: u32::from(plj110nm_schema::plj110nm_image_layout::LINEAR),
            row_stride: 0,
        },
        pixel_format: pixel,
        texture_type: plan::mtl::TEXTURE_TYPE_2D,
        base_level: 0,
        level_count: 1,
        base_layer: 0,
        layer_count: 1,
        swizzle: [2, 3, 4, 5],
        usage: plan::mtl::USAGE_RENDER_TARGET,
    }
}

fn texture_view(dev: *mut PLJ110NmDevice, v: &PLJ110NmTextureViewDesc) -> u64 {
    let (mut h, mut desc) = (0u64, [0u8; 32]);
    assert_eq!(unsafe { plj110nm_texture_view_create(dev, v, &mut h, desc.as_mut_ptr()) }, OK);
    h
}

fn attachment(view: u64, load: u32, store: u32, clear: [f64; 4]) -> PLJ110NmAttachment {
    PLJ110NmAttachment { view, load_action: load, store_action: store, clear, ..Default::default() }
}

/// BGRA8 colour cleared to (1,0,0,1) and Depth32Float cleared to 1.0, both written back.
fn clear_pass(color: u64, depth: u64) -> PLJ110NmRenderPassPayload {
    let mut p = PLJ110NmRenderPassPayload { width: 64, height: 48, sample_count: 1, color_count: 1, flags: 1, ..Default::default() };
    p.color[0] = attachment(color, load::CLEAR, store::STORE, [1.0, 0.0, 0.0, 1.0]);
    p.depth = attachment(depth, load::CLEAR, store::STORE, [1.0, 0.0, 0.0, 0.0]);
    p
}

fn queue(dev: *mut PLJ110NmDevice) -> u32 {
    let mut q = 0;
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    q
}

#[test]
fn submissions_wait_across_subqueues_and_keep_same_subqueue_fifo() {
    let mut mock = Mock::default();
    mock.async_submit = true;
    let (m, dev) = open(mock);
    let q = queue(dev);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let depth = texture_view(dev, &view(buffer(dev, 1 << 20), 252, 252));
    let mut clear = Built::default();
    clear.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&clear_pass(color, depth)));
    clear.push(plj110nm_opcode::END_RENDER_PASS, &[]);
    let mut compute = Built::default();
    compute.push(plj110nm_opcode::NOP, &[]);
    let mut token = PLJ110NmFenceToken::default();
    for rec in [&compute, &compute, &clear, &clear, &compute, &compute] {
        assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut token) }, OK);
    }
    assert_eq!(m.lock().unwrap().waited_submissions, [1, 2, 3, 4]);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, token, 0) }, OK);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn clear_pass_commits_its_fragment_stream_on_the_fragment_subqueue() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let depth = texture_view(dev, &view(buffer(dev, 1 << 20), 252, 252));
    let mut rec = Built::default();
    rec.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&clear_pass(color, depth)));
    rec.push(plj110nm_opcode::END_RENDER_PASS, &[]);
    let mut t = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    let mm = m.lock().unwrap();
    assert_eq!(mm.indices, vec![SUBQUEUE_COMPUTE, SUBQUEUE_FRAGMENT], "main stream then fragment stream in one submission");
    let frag = &mm.streams[1];
    assert!(frag.iter().any(|w| (w >> 56) as u32 == cs_opcode::RUN_FRAGMENT2), "RUN_FRAGMENT2 reached the GPU");
    assert_eq!(mm.streams[0], vec![0u64], "no compute work: the main stream is a NOP");
}

#[test]
fn unsupported_pass_is_refused_and_the_device_survives() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let mut p = clear_pass(color, 0);
    p.color[0].load_action = load::LOAD;
    let mut rec = Built::default();
    rec.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&p));
    rec.push(plj110nm_opcode::END_RENDER_PASS, &[]);
    let mut t = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, ERR_UNSUPPORTED);
    assert_eq!(m.lock().unwrap().streams.len(), 0, "nothing reached the kernel");

    let mut good = Built::default();
    p.color[0].load_action = load::CLEAR;
    good.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&p));
    good.push(plj110nm_opcode::END_RENDER_PASS, &[]);
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &good.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    assert_eq!(m.lock().unwrap().streams.len(), 2, "the valid pass reaches the GPU");
    unsafe { plj110nm_device_close(dev) };
}

// ---- draws through the C ABI ----

use plj110nm_plan::pipeline::{mtl as pmtl, refl, stage};

fn gfx_shader(dev: *mut PLJ110NmDevice, bin_len: usize, info: &PLJ110NmShaderInfo) -> u64 {
    let bin: Vec<u8> = (0..bin_len).map(|i| (i * 7 + 3) as u8).collect();
    let mut h = 0u64;
    assert_eq!(unsafe { plj110nm_shader_create(dev, bin.as_ptr(), bin.len() as u64, info, &mut h) }, OK);
    h
}

/// A triangle pipeline: a vertex shader without a secondary (varying) section, a fragment shader, one
/// BGRA8 target with alpha blending.
fn triangle_pipeline(dev: *mut PLJ110NmDevice) -> u64 {
    let vs = gfx_shader(dev, 256, &PLJ110NmShaderInfo { stage: stage::VERTEX, flags: refl::IDVS, work_reg_count: 32, ..Default::default() });
    let fs = gfx_shader(dev, 128, &PLJ110NmShaderInfo { stage: stage::FRAGMENT, work_reg_count: 16, ..Default::default() });
    let mut d = PLJ110NmRenderPipelineDesc { vertex_shader: vs, fragment_shader: fs, color_count: 1, sample_count: 1, rasterization_enabled: 1, ..Default::default() };
    d.color[0] = PLJ110NmBlendTarget {
        pixel_format: 80,
        write_mask: pmtl::color_write_mask::ALL,
        blend_enabled: 1,
        rgb_op: pmtl::blend_operation::ADD,
        alpha_op: pmtl::blend_operation::ADD,
        src_rgb: pmtl::blend_factor::SOURCE_ALPHA,
        dst_rgb: pmtl::blend_factor::ONE_MINUS_SOURCE_ALPHA,
        src_alpha: pmtl::blend_factor::ONE,
        dst_alpha: pmtl::blend_factor::ONE_MINUS_SOURCE_ALPHA,
    };
    let mut p = 0u64;
    assert_eq!(unsafe { plj110nm_render_pipeline_create(dev, &d, &mut p) }, OK);
    p
}

fn depth_state(dev: *mut PLJ110NmDevice) -> u64 {
    let d = PLJ110NmDepthStencilDesc { depth_compare: plan::mtl::COMPARE_ALWAYS, ..Default::default() };
    let mut h = 0u64;
    assert_eq!(unsafe { plj110nm_depth_stencil_create(dev, &d, &mut h) }, OK);
    h
}

/// The recorded body of a triangle draw: pipeline, pass, state, the vertex buffer, and the draw itself.
fn triangle_batch(pipe: u64, state: u64, vertex_buf: u64, color: u64, depth: u64, draw: (u16, Vec<u8>)) -> Built {
    triangle_batch_fill(pipe, state, vertex_buf, color, depth, 0, draw)
}

/// `triangle_batch` with the triangle fill mode of SET_RASTER (1 = Lines).
fn triangle_batch_fill(pipe: u64, state: u64, vertex_buf: u64, color: u64, depth: u64, fill_mode: u32, draw: (u16, Vec<u8>)) -> Built {
    let vp = PLJ110NmViewportScissorPayload {
        viewport: [0.0, 0.0, 64.0, 48.0, 0.0, 1.0],
        scissor: [0, 0, 64, 48],
        flags: plj110nm_viewport_scissor_flags::VIEWPORT_VALID | plj110nm_viewport_scissor_flags::SCISSOR_VALID,
        reserved: 0,
    };
    let vb = PLJ110NmResourceToken { id: vertex_buf, generation: 0, kind: plj110nm_resource_kind::BUFFER, flags: 0 };
    let mut rec = Built::default();
    rec.push(plj110nm_opcode::BIND_RENDER_PIPELINE, bytes_of(&PLJ110NmBindPipelinePayload { pipeline: pipe }));
    rec.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&clear_pass(color, depth)));
    rec.push(plj110nm_opcode::SET_VIEWPORT_SCISSOR, bytes_of(&vp));
    rec.push(plj110nm_opcode::SET_RASTER, bytes_of(&PLJ110NmRasterPayload { cull_mode: 0, front_winding: 1, fill_mode, depth_clip_mode: 0 }));
    rec.push(plj110nm_opcode::SET_DEPTH_STENCIL_STATE, bytes_of(&PLJ110NmDepthStencilPayload { state, front_ref: 0, back_ref: 0 }));
    rec.push(plj110nm_opcode::SET_BINDINGS, bytes_of(&PLJ110NmBindPayload { stage: plj110nm_bind_stage::VERTEX, kind: plj110nm_bind_kind::BUFFER, index: 0, resource: vb, ..Default::default() }));
    rec.push(draw.0, &draw.1);
    rec.push(plj110nm_opcode::END_RENDER_PASS, &[]);
    rec
}

#[test]
fn triangle_draw_commits_idvs_on_the_vertex_tiler_subqueue_and_the_fragment_job_after_it() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let pipe = triangle_pipeline(dev);
    let state = depth_state(dev);
    let vertex_buf = buffer(dev, 4096);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let depth = texture_view(dev, &view(buffer(dev, 1 << 20), 252, 252));
    let draw = (plj110nm_opcode::DRAW, bytes_of(&PLJ110NmDrawPayload { primitive: 3, vertex_start: 0, vertex_count: 3, instance_count: 1, base_instance: 0, reserved: 0 }).to_vec());
    let rec = triangle_batch(pipe, state, vertex_buf, color, depth, draw);
    let mut t = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    let mm = m.lock().unwrap();
    assert_eq!(mm.indices, vec![SUBQUEUE_VERTEX_TILER, SUBQUEUE_FRAGMENT], "vertex/tiler stream then fragment stream in one submission");
    let vt = &mm.streams[0];
    assert!(vt.iter().any(|w| (w >> 56) as u32 == cs_opcode::RUN_IDVS2), "RUN_IDVS2 reached the GPU");
    assert!(vt.iter().any(|w| (w >> 56) as u32 == cs_opcode::FINISH_TILING), "FINISH_TILING reached the GPU");
    let frag = &mm.streams[1];
    assert!(frag.iter().any(|w| (w >> 56) as u32 == cs_opcode::RUN_FRAGMENT2), "RUN_FRAGMENT2 reached the GPU");
    drop(mm);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn vertex_shader_with_varyings_commits_its_idvs_through_the_kernel() {
    // A position shader with a secondary IDVS section (its varyings), a fragment shader and one colour target.
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let vs = gfx_shader(dev, 512, &PLJ110NmShaderInfo { stage: stage::VERTEX, flags: refl::IDVS | refl::IDVS_SECONDARY, work_reg_count: 32, secondary_offset: 256, secondary_work_reg_count: 64, ..Default::default() });
    let fs = gfx_shader(dev, 128, &PLJ110NmShaderInfo { stage: stage::FRAGMENT, work_reg_count: 16, ..Default::default() });
    let mut d = PLJ110NmRenderPipelineDesc { vertex_shader: vs, fragment_shader: fs, color_count: 1, sample_count: 1, rasterization_enabled: 1, ..Default::default() };
    d.color[0].pixel_format = 80;
    d.color[0].write_mask = pmtl::color_write_mask::ALL;
    let mut pipe = 0u64;
    assert_eq!(unsafe { plj110nm_render_pipeline_create(dev, &d, &mut pipe) }, OK);
    let state = depth_state(dev);
    let vertex_buf = buffer(dev, 4096);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let depth = texture_view(dev, &view(buffer(dev, 1 << 20), 252, 252));
    let draw = (plj110nm_opcode::DRAW, bytes_of(&PLJ110NmDrawPayload { primitive: 3, vertex_start: 0, vertex_count: 3, instance_count: 1, base_instance: 0, reserved: 0 }).to_vec());
    let rec = triangle_batch(pipe, state, vertex_buf, color, depth, draw);
    let mut t = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    let mm = m.lock().unwrap();
    assert_eq!(mm.indices, vec![SUBQUEUE_VERTEX_TILER, SUBQUEUE_FRAGMENT]);
    assert!(mm.streams[0].iter().any(|w| (w >> 56) as u32 == cs_opcode::RUN_IDVS2));
    drop(mm);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn indirect_draw_commits_its_argument_load_on_the_vertex_tiler_stream() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let pipe = triangle_pipeline(dev);
    let state = depth_state(dev);
    let vertex_buf = buffer(dev, 4096);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let depth = texture_view(dev, &view(buffer(dev, 1 << 20), 252, 252));
    let args = PLJ110NmDrawIndirectPayload { primitive: 3, reserved: 0, indirect: PLJ110NmResourceToken { id: vertex_buf, generation: 0, kind: plj110nm_resource_kind::BUFFER, flags: 0 }, indirect_offset: 0 };
    let rec = triangle_batch(pipe, state, vertex_buf, color, depth, (plj110nm_opcode::DRAW_INDIRECT, bytes_of(&args).to_vec()));
    let mut t = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    let mm = m.lock().unwrap();
    assert_eq!(mm.indices, vec![SUBQUEUE_VERTEX_TILER, SUBQUEUE_FRAGMENT]);
    let vt = &mm.streams[0];
    assert!(vt.iter().any(|w| (w >> 56) as u32 == cs_opcode::LOAD_MULTIPLE), "the draw arguments load on the GPU");
    assert!(vt.iter().any(|w| (w >> 56) as u32 == cs_opcode::RUN_IDVS2));
    drop(mm);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn indirect_draw_outside_its_buffer_is_refused_before_the_kernel() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let pipe = triangle_pipeline(dev);
    let state = depth_state(dev);
    let vertex_buf = buffer(dev, 4096);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let depth = texture_view(dev, &view(buffer(dev, 1 << 20), 252, 252));
    let args = PLJ110NmDrawIndirectPayload { primitive: 3, reserved: 0, indirect: PLJ110NmResourceToken { id: vertex_buf, generation: 0, kind: plj110nm_resource_kind::BUFFER, flags: 0 }, indirect_offset: 4090 };
    let rec = triangle_batch(pipe, state, vertex_buf, color, depth, (plj110nm_opcode::DRAW_INDIRECT, bytes_of(&args).to_vec()));
    let mut t = PLJ110NmFenceToken::default();
    assert_ne!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(m.lock().unwrap().streams.len(), 0, "nothing reached the kernel");
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn render_then_compute_commits_three_streams_in_one_submission() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let pipe = triangle_pipeline(dev);
    let state = depth_state(dev);
    let vertex_buf = buffer(dev, 4096);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let depth = texture_view(dev, &view(buffer(dev, 1 << 20), 252, 252));
    let draw = (plj110nm_opcode::DRAW, bytes_of(&PLJ110NmDrawPayload { primitive: 3, vertex_start: 0, vertex_count: 3, instance_count: 1, base_instance: 0, reserved: 0 }).to_vec());
    let mut rec = triangle_batch(pipe, state, vertex_buf, color, depth, draw);
    // A compute dispatch after the pass: its stream waits for the fragment job (counter ordering).
    let cinfo = PLJ110NmShaderInfo { stage: stage::COMPUTE, work_reg_count: 32, local_size: [1, 1, 1], ..Default::default() };
    let bin: Vec<u8> = (0..256).map(|i| (i * 5 + 1) as u8).collect();
    let mut sh = 0u64;
    assert_eq!(unsafe { plj110nm_shader_create(dev, bin.as_ptr(), bin.len() as u64, &cinfo, &mut sh) }, OK);
    let mut cp = 0u64;
    assert_eq!(unsafe { plj110nm_compute_pipeline_create(dev, &PLJ110NmComputePipelineDesc { shader: sh, ..Default::default() }, &mut cp) }, OK);
    rec.push(plj110nm_opcode::BIND_COMPUTE_PIPELINE, bytes_of(&PLJ110NmBindPipelinePayload { pipeline: cp }));
    rec.push(plj110nm_opcode::DISPATCH, bytes_of(&PLJ110NmDispatchPayload { groups: [1, 1, 1], group_size: [1, 1, 1], grid: [0; 3], reserved: 0 }));
    let mut t = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    let mm = m.lock().unwrap();
    assert_eq!(mm.indices, vec![SUBQUEUE_VERTEX_TILER, SUBQUEUE_FRAGMENT, SUBQUEUE_COMPUTE], "one submission, three subqueues");
    drop(mm);
    unsafe { plj110nm_device_close(dev) };
}

/// A preload meta provider: fragment shaders for the LOAD kinds, one texture (two for depth/stencil).
static PRELOAD_BIN: [u8; 128] = [0x5a; 128];
static PRELOAD_BUILDS: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);

unsafe extern "C" fn preload_build(_ctx: *mut std::ffi::c_void, kind: u32, _pf: u32, _dim: u32, _flags: u32, out: *mut PLJ110NmMetaBlob) -> i32 {
    PRELOAD_BUILDS.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
    let texture_count = if kind == 8 { 2 } else { 1 }; // PLJ110NM_META_KIND_PRELOAD_ZS
    unsafe {
        (*out).binary = PRELOAD_BIN.as_ptr();
        (*out).size = PRELOAD_BIN.len() as u64;
        (*out).info = PLJ110NmShaderInfo { stage: stage::FRAGMENT, work_reg_count: 16, texture_table: 1, texture_count, ..Default::default() };
    }
    0
}

unsafe extern "C" fn preload_release(_ctx: *mut std::ffi::c_void, _blob: *mut PLJ110NmMetaBlob) {}

/// A LOAD (preserve) colour pass commits once the device has the preload provider: the preload shader is built
/// for the colour kind and the fragment stream runs on the fragment subqueue.
static MRT_BUILDS: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
static MRT_LAST_MASK: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);

/// The multi-output preload provider (kind 9): one fragment shader with one texture per loaded output.
unsafe extern "C" fn preload_build_mrt(_ctx: *mut std::ffi::c_void, key: *const PLJ110NmMetaKeyMrt, out: *mut PLJ110NmMetaBlob) -> i32 {
    let k = unsafe { *key };
    MRT_BUILDS.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
    MRT_LAST_MASK.store(k.loaded_mask, std::sync::atomic::Ordering::SeqCst);
    if k.kind != 9 {
        return ERR_INVALID_ARG;
    }
    unsafe {
        (*out).binary = PRELOAD_BIN.as_ptr();
        (*out).size = PRELOAD_BIN.len() as u64;
        (*out).info = PLJ110NmShaderInfo { stage: stage::FRAGMENT, work_reg_count: 16, texture_table: 1, texture_count: k.loaded_mask.count_ones(), ..Default::default() };
    }
    0
}

/// LOAD on colour attachments 0 and 2 of a three-target pass: one multi-output preload (mask 0b101) is built through
/// the ABI-2 callback, and the pass commits with its fragment stream.
#[test]
fn load_on_several_colour_attachments_builds_one_multi_output_preload() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let ops = PLJ110NmMetaOps { abi: PLJ110NM_META_OPS_ABI, reserved: 0, ctx: core::ptr::null_mut(), build: Some(preload_build), release: Some(preload_release), build_preload_mrt: Some(preload_build_mrt), build_blend: None };
    assert_eq!(unsafe { plj110nm_device_set_meta_ops(dev, &ops) }, OK);
    let c0 = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let c1 = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let c2 = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let mut p = clear_pass(c0, 0);
    p.depth = Default::default();
    p.color_count = 3;
    p.color[0].load_action = load::LOAD;
    p.color[1] = attachment(c1, load::CLEAR, store::STORE, [0.0; 4]);
    p.color[2] = attachment(c2, load::LOAD, store::STORE, [0.0; 4]);
    let mut rec = Built::default();
    rec.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&p));
    rec.push(plj110nm_opcode::END_RENDER_PASS, &[]);
    let mut t = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    assert_eq!(MRT_BUILDS.load(std::sync::atomic::Ordering::SeqCst), 1, "one multi-output preload built");
    assert_eq!(MRT_LAST_MASK.load(std::sync::atomic::Ordering::SeqCst), 0b101, "loaded outputs 0 and 2");
    let mm = m.lock().unwrap();
    assert!(mm.streams[1].iter().any(|w| (w >> 56) as u32 == cs_opcode::RUN_FRAGMENT2), "RUN_FRAGMENT2 reached the GPU");
    drop(mm);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn load_pass_commits_with_the_preload_provider() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let ops = PLJ110NmMetaOps { abi: PLJ110NM_META_OPS_ABI, reserved: 0, ctx: core::ptr::null_mut(), build: Some(preload_build), release: Some(preload_release), build_preload_mrt: None, build_blend: None };
    assert_eq!(unsafe { plj110nm_device_set_meta_ops(dev, &ops) }, OK);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let mut p = clear_pass(color, 0);
    p.color[0].load_action = load::LOAD;
    let mut rec = Built::default();
    rec.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&p));
    rec.push(plj110nm_opcode::END_RENDER_PASS, &[]);
    let mut t = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    assert_eq!(PRELOAD_BUILDS.load(std::sync::atomic::Ordering::SeqCst), 1, "one preload shader built (colour kind)");
    let mm = m.lock().unwrap();
    assert_eq!(mm.indices, vec![SUBQUEUE_COMPUTE, SUBQUEUE_FRAGMENT], "main stream then fragment stream in one submission");
    assert!(mm.streams[1].iter().any(|w| (w >> 56) as u32 == cs_opcode::RUN_FRAGMENT2), "RUN_FRAGMENT2 reached the GPU");
    drop(mm);
    unsafe { plj110nm_device_close(dev) };
}


#[test]
fn combined_depth_stencil_pass_lowers_through_its_plane_views() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let zs = buffer(dev, 1 << 20);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let depth = texture_view(dev, &view(zs, 260, 252));
    let stencil = texture_view(dev, &view(zs, 260, 253));
    let mut p = clear_pass(color, depth);
    p.stencil = attachment(stencil, load::CLEAR, store::STORE, [3.0, 0.0, 0.0, 0.0]);
    let mut rec = Built::default();
    rec.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&p));
    rec.push(plj110nm_opcode::END_RENDER_PASS, &[]);
    let mut t = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    let mm = m.lock().unwrap();
    assert!(mm.streams[1].iter().any(|w| (w >> 56) as u32 == cs_opcode::RUN_FRAGMENT2), "both planes reach the fragment job");
    drop(mm);
    unsafe { plj110nm_device_close(dev) };
}

/// A buffer whose contents are `data` (written through its CPU mapping).
fn buffer_with(dev: *mut PLJ110NmDevice, data: &[u8]) -> u64 {
    let mut info: PLJ110NmResourceInfo = unsafe { std::mem::zeroed() };
    assert_eq!(unsafe { plj110nm_buffer_create(dev, data.len() as u64, &mut info) }, OK);
    unsafe { core::ptr::copy_nonoverlapping(data.as_ptr(), info.cpu.cast::<u8>(), data.len()) };
    info.id
}

#[test]
fn line_fill_indexed_draw_expands_the_index_contents_read_at_commit() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let pipe = triangle_pipeline(dev);
    let state = depth_state(dev);
    let vertex_buf = buffer(dev, 4096);
    let index_bytes: Vec<u8> = [0u16, 1, 2, 2, 3, 0].iter().flat_map(|v| v.to_le_bytes()).collect();
    let index_buf = buffer_with(dev, &index_bytes);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let depth = texture_view(dev, &view(buffer(dev, 1 << 20), 252, 252));
    let index_token = PLJ110NmResourceToken { id: index_buf, generation: 0, kind: plj110nm_resource_kind::BUFFER, flags: 0 };
    let draw = (
        plj110nm_opcode::DRAW_INDEXED,
        bytes_of(&PLJ110NmDrawIndexedPayload { primitive: 3, index_type: 0, index_buffer: index_token, index_offset: 0, index_count: 6, instance_count: 1, base_vertex: 0, base_instance: 0 }).to_vec(),
    );
    let rec = triangle_batch_fill(pipe, state, vertex_buf, color, depth, 1, draw);
    let mut t = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    let mm = m.lock().unwrap();
    let vt = &mm.streams[0];
    let move32 = (plj110nm_plan::csf::move32(0, 0) >> 56) as u32;
    assert!(vt.iter().any(|w| (w >> 56) as u32 == cs_opcode::RUN_IDVS2), "RUN_IDVS2 reached the GPU");
    assert!(
        vt.iter().any(|w| (w >> 56) as u32 == move32 && ((w >> 48) & 0xff) as u32 == idvs_sr::INDEX_COUNT && (w & 0xffff_ffff) == 12),
        "six indices of the contents read at commit expand to twelve line indices"
    );
    assert!(vt.iter().any(|w| (w >> 56) as u32 == move32 && ((w >> 48) & 0xff) as u32 == idvs_sr::LINE_WIDTH && (w & 0xffff_ffff) == 0x3f80_0000), "line width 1.0");
    drop(mm);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn tight_rgba16f_heap_pair_encodes_linear_views_and_load_store() {
    // The earlier r62a trace has a real 86x86 RGBA16Float render target. The r92
    // heap trace has byte sizes but not dimensions; this is a representative replay.
    unsafe extern "C" fn preload(_ctx: *mut std::ffi::c_void, kind: u32, pf: u32, _dim: u32, _flags: u32, out: *mut PLJ110NmMetaBlob) -> i32 {
        if kind != plj110nm_plan::emit::META_PRELOAD_COLOR || pf != 115 { return ERR_INVALID_ARG; }
        unsafe {
            (*out).binary = PRELOAD_BIN.as_ptr();
            (*out).size = PRELOAD_BIN.len() as u64;
            (*out).info = PLJ110NmShaderInfo { stage: stage::FRAGMENT, work_reg_count: 16, texture_table: 1, texture_count: 1, ..Default::default() };
        }
        OK
    }
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let ops = PLJ110NmMetaOps { abi: PLJ110NM_META_OPS_ABI, reserved: 0, ctx: core::ptr::null_mut(), build: Some(preload), release: Some(preload_release), build_preload_mrt: None, build_blend: None };
    assert_eq!(unsafe { plj110nm_device_set_meta_ops(dev, &ops) }, OK);
    let mut heap = PLJ110NmResourceInfo::default();
    assert_eq!(unsafe { plj110nm_heap_create(dev, 131_072, 0, &mut heap) }, OK);
    let mut v = view(0, 115, 115);
    v.texture.width = 86;
    v.texture.height = 86;
    v.usage = plan::mtl::USAGE_SHADER_READ | plan::mtl::USAGE_RENDER_TARGET;
    let linear = plan_texture_view(&v).unwrap();
    let mut tiled = linear.clone();
    tiled.texture.layout = plj110nm_image_layout::U_INTERLEAVED_16X16;
    assert_eq!(plan::texture_footprint(&tiled).unwrap(), 73_728);
    let bytes = plan::texture_footprint(&linear).unwrap();
    assert_eq!(bytes, 61_440);
    let mut pair = [PLJ110NmResourceInfo::default(); 2];
    for info in &mut pair {
        assert_eq!(unsafe { plj110nm_heap_alloc(dev, heap.id, bytes, 4096, u64::MAX, plj110nm_resource_kind::TEXTURE, info) }, OK);
        assert_eq!(info.bo_handle, heap.bo_handle);
        v.resource = info.id;
        let (mut h, mut desc) = (0u64, [0u8; 32]);
        assert_eq!(unsafe { plj110nm_texture_view_create(dev, &v, &mut h, desc.as_mut_ptr()) }, OK);
        let surfaces = u64::from_le_bytes(desc[16..24].try_into().unwrap());
        let (pool, _) = unsafe { (*dev).0.heap_probe(2, 0, 0) };
        let (_, plane) = unsafe { (*dev).0.heap_probe(2, surfaces - pool, 32) };
        assert_eq!(plane[1] & 15, plj110nm_plan::mali_v14::enums::clump_ordering::LINEAR as u8);
        assert_eq!(u32::from_le_bytes(plane[4..8].try_into().unwrap()), 704 * 86);
        assert_eq!(u64::from_le_bytes(plane[8..16].try_into().unwrap()), info.gpu_va);
        assert_eq!(u32::from_le_bytes(plane[16..20].try_into().unwrap()), 704);
        // Exercise both the attachment writer and the sampled colour preload path.
        for action in [load::CLEAR, load::LOAD] {
            let mut p = PLJ110NmRenderPassPayload { width: 86, height: 86, sample_count: 1, color_count: 1, flags: 1, ..Default::default() };
            p.color[0] = attachment(h, action, store::STORE, [0.0; 4]);
            let mut rec = Built::default();
            rec.push(plj110nm_opcode::BEGIN_RENDER_PASS, bytes_of(&p));
            rec.push(plj110nm_opcode::END_RENDER_PASS, &[]);
            let mut t = PLJ110NmFenceToken::default();
            assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
            assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
        }
        unsafe { plj110nm_texture_view_destroy(dev, h) };
    }
    assert!(pair[0].offset + bytes <= pair[1].offset);
    assert_eq!(m.lock().unwrap().streams.iter().filter(|s| s.iter().any(|w| (w >> 56) as u32 == cs_opcode::RUN_FRAGMENT2)).count(), 4);
    for id in [pair[0].id, pair[1].id, heap.id] {
        assert_eq!(unsafe { plj110nm_resource_release(dev, id) }, OK);
    }
    unsafe { plj110nm_device_close(dev) };
}

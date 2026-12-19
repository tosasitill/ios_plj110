// SPDX-License-Identifier: MIT
//! C-ABI tests of shaders, render and compute pipelines and the meta-shader provider against the
//! tests.rs mock device: the shader BO is executable and its descriptors decode to the right
//! address and register count, pipeline stages and blend state are checked, and destroys are
//! deferred behind live pipelines and pending commits.

use super::*;
use crate::tests::{open, Mock};
use crate::v1;
use std::ffi::c_void;
use std::sync::atomic::{AtomicU32, Ordering};
use plj110nm_plan::pipeline::{mtl, refl, stage, ProgramRole};

fn binary(n: usize) -> Vec<u8> {
    (0..n).map(|i| (i * 7 + 3) as u8).collect()
}

fn info(stage_id: u32, flags: u32, work: u32) -> PLJ110NmShaderInfo {
    PLJ110NmShaderInfo { stage: stage_id, flags, work_reg_count: work, ..PLJ110NmShaderInfo::default() }
}

fn vertex_info() -> PLJ110NmShaderInfo {
    PLJ110NmShaderInfo {
        secondary_offset: 256,
        secondary_work_reg_count: 64,
        secondary_preload: 1 << 48,
        no_psiz_offset: 128,
        ..info(stage::VERTEX, refl::IDVS | refl::IDVS_SECONDARY, 32)
    }
}

fn create(dev: *mut PLJ110NmDevice, bin: &[u8], i: &PLJ110NmShaderInfo) -> u64 {
    let mut h = 0u64;
    assert_eq!(unsafe { plj110nm_shader_create(dev, bin.as_ptr(), bin.len() as u64, i, &mut h) }, OK);
    h
}

fn word(bytes: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(bytes[at..at + 4].try_into().unwrap())
}

fn va_of(bytes: &[u8], at: usize) -> u64 {
    u64::from(word(bytes, at)) | (u64::from(word(bytes, at + 4)) << 32)
}

fn blend_target(pixel_format: u32, src: u32, dst: u32) -> PLJ110NmBlendTarget {
    PLJ110NmBlendTarget {
        pixel_format,
        write_mask: mtl::color_write_mask::ALL,
        blend_enabled: 1,
        rgb_op: mtl::blend_operation::ADD,
        alpha_op: mtl::blend_operation::ADD,
        src_rgb: src,
        dst_rgb: dst,
        src_alpha: src,
        dst_alpha: dst,
    }
}

fn render_desc(vs: u64, fs: u64, color: PLJ110NmBlendTarget) -> PLJ110NmRenderPipelineDesc {
    let mut d = PLJ110NmRenderPipelineDesc { vertex_shader: vs, fragment_shader: fs, color_count: 1, sample_count: 1, rasterization_enabled: 1, ..PLJ110NmRenderPipelineDesc::default() };
    d.color[0] = color;
    d
}

fn render_create(dev: *mut PLJ110NmDevice, d: &PLJ110NmRenderPipelineDesc) -> core::result::Result<u64, i32> {
    let mut p = 0u64;
    match unsafe { plj110nm_render_pipeline_create(dev, d, &mut p) } {
        OK => Ok(p),
        e => Err(e),
    }
}

#[test]
fn fragment_shader_bo_is_executable_and_descriptor_decodes() {
    let (m, dev) = open(Mock::default());
    let bin = binary(256);
    let h = create(dev, &bin, &info(stage::FRAGMENT, 0, 32));
    let (info, fau) = unsafe { (*dev).0.shader_info_probe(h) }.map_err(|e| e.message).unwrap();
    assert_eq!((info.stage, info.work_reg_count, fau.len()), (stage::FRAGMENT, 32, 0));
    let (bo, va, bytes, progs) = unsafe { (*dev).0.shader_probe(h) }.map_err(|e| e.message).unwrap();
    let flags = m.lock().unwrap().flags_of(bo).expect("kernel BO");
    assert_ne!(flags & v1::GPU_EXECUTE, 0, "shader BO is mapped executable");
    assert_eq!(va % 128, 0, "binary is 128-byte aligned");
    assert_eq!(&bytes[..256], &bin[..], "binary copied at offset 0");
    assert_eq!(progs.len(), 1);
    assert_eq!(progs[0].0, ProgramRole::Main);
    let off = (progs[0].1 - va) as usize;
    assert_eq!(off, 256, "SHADER_PROGRAM follows the binary");
    assert_eq!(word(&bytes, off) >> 30, 2, "32 registers per thread");
    assert_eq!((word(&bytes, off) >> 4) & 0xf, 2, "fragment stage");
    assert_eq!((word(&bytes, off) >> 8) & 1, 1, "GL coverage bitmask");
    assert_eq!(word(&bytes, off) & 0xf, 8, "SHADER descriptor type");
    assert_eq!(va_of(&bytes, off + 8), va, "binary address field");
    unsafe { plj110nm_shader_destroy(dev, h) };
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn fragment_pc_swap_only_changes_spd_binary_fields_and_restores_them() {
    let (_m, dev) = open(Mock::default());
    let bin = binary(128);
    let fs_info = info(stage::FRAGMENT, 0, 32);
    let a = create(dev, &bin, &fs_info);
    let b = create(dev, &bin, &fs_info);
    let mut different = bin.clone();
    different[0] ^= 1;
    let c = create(dev, &different, &fs_info);
    let probe = |h| unsafe { (*dev).0.shader_probe(h) }.map_err(|e| e.message).unwrap();
    let (_, a_va, a_before, a_programs) = probe(a);
    let (_, b_va, b_before, b_programs) = probe(b);
    let a_pc = (a_programs[0].1 - a_va + 8) as usize;
    let b_pc = (b_programs[0].1 - b_va + 8) as usize;
    assert_eq!(unsafe { plj110nm_debug_fragment_pc_swap(dev, a, c, 1) }, ERR_INVALID_ARG);
    assert_eq!(probe(a).2, a_before);
    assert_eq!(unsafe { plj110nm_debug_fragment_pc_swap(dev, a, b, 1) }, OK);
    let mut a_swapped = a_before.clone();
    let mut b_swapped = b_before.clone();
    a_swapped[a_pc..a_pc + 8].copy_from_slice(&b_va.to_le_bytes());
    b_swapped[b_pc..b_pc + 8].copy_from_slice(&a_va.to_le_bytes());
    assert_eq!(probe(a).2, a_swapped);
    assert_eq!(probe(b).2, b_swapped);
    assert_eq!(unsafe { plj110nm_debug_fragment_pc_swap(dev, a, b, 0) }, OK);
    assert_eq!(probe(a).2, a_before);
    assert_eq!(probe(b).2, b_before);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn vertex_idvs_shader_builds_position_and_varying_programs() {
    let (_m, dev) = open(Mock::default());
    let bin = binary(512);
    let h = create(dev, &bin, &vertex_info());
    let (_, va, bytes, progs) = unsafe { (*dev).0.shader_probe(h) }.map_err(|e| e.message).unwrap();
    let roles: Vec<_> = progs.iter().map(|p| p.0).collect();
    assert_eq!(roles, [ProgramRole::Points, ProgramRole::Triangles, ProgramRole::Varying]);
    let at = |i: usize| (progs[i].1 - va) as usize;
    assert_eq!(va_of(&bytes, at(0) + 8), va, "points program runs the full section");
    assert_eq!(va_of(&bytes, at(1) + 8), va + 128, "triangles program starts at no_psiz_offset");
    assert_eq!(va_of(&bytes, at(2) + 8), va + 256, "varying program starts at the secondary section");
    assert_eq!(word(&bytes, at(2)) >> 30, 0, "64 registers: register allocation 64 per thread");
    assert_eq!(word(&bytes, at(2) + 4) & 0xffff, 1, "secondary preload r48-r63");
    assert_eq!((word(&bytes, at(0)) >> 4) & 0xf, 3, "vertex stage");
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn compute_shader_has_one_program_and_bad_inputs_are_refused() {
    let (_m, dev) = open(Mock::default());
    let bin = binary(256);
    let h = create(dev, &bin, &info(stage::COMPUTE, 0, 48));
    let (_, va, bytes, progs) = unsafe { (*dev).0.shader_probe(h) }.map_err(|e| e.message).unwrap();
    assert_eq!(progs.len(), 1);
    let off = (progs[0].1 - va) as usize;
    assert_eq!((word(&bytes, off) >> 4) & 0xf, 1, "compute stage");
    assert_eq!(word(&bytes, off) >> 30, 0, "48 registers: 64 per thread");

    let mut out = 0u64;
    let empty = unsafe { plj110nm_shader_create(dev, bin.as_ptr(), 0, &info(stage::COMPUTE, 0, 1), &mut out) };
    assert_eq!(empty, ERR_INVALID_ARG);
    let no_idvs = unsafe { plj110nm_shader_create(dev, bin.as_ptr(), 256, &info(stage::VERTEX, 0, 32), &mut out) };
    assert_eq!(no_idvs, ERR_UNSUPPORTED, "vertex shader without IDVS");
    let bad_stage = unsafe { plj110nm_shader_create(dev, bin.as_ptr(), 256, &info(7, 0, 32), &mut out) };
    assert_eq!(bad_stage, ERR_INVALID_ARG);
    let mut fau = info(stage::COMPUTE, 0, 32);
    fau.fau_const_count = 2;
    fau.fau_words = 1;
    assert_eq!(unsafe { plj110nm_shader_create(dev, bin.as_ptr(), 256, &fau, &mut out) }, ERR_INVALID_ARG, "FAU block past fau_words");
    let words = [0x1111_1111u32, 0x2222_2222];
    let mut with_fau = info(stage::COMPUTE, 0, 32);
    with_fau.fau_words = 8;
    with_fau.fau_const_offset = 4;
    with_fau.fau_const_count = 2;
    with_fau.fau_consts = words.as_ptr();
    let h = create(dev, &bin, &with_fau);
    let (_, fau_copy) = unsafe { (*dev).0.shader_info_probe(h) }.map_err(|e| e.message).unwrap();
    assert_eq!(fau_copy, words, "FAU constants copied by the shader");
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn pipelines_refuse_stage_mismatch() {
    let (_m, dev) = open(Mock::default());
    let bin = binary(512);
    let vs = create(dev, &bin, &vertex_info());
    let fs = create(dev, &bin, &info(stage::FRAGMENT, 0, 32));
    let cs = create(dev, &bin, &info(stage::COMPUTE, 0, 32));
    let color = blend_target(70, mtl::blend_factor::ONE, mtl::blend_factor::ZERO);
    assert_eq!(render_create(dev, &render_desc(fs, fs, color)).unwrap_err(), ERR_INVALID_ARG, "fragment used as vertex");
    assert_eq!(render_create(dev, &render_desc(vs, vs, color)).unwrap_err(), ERR_INVALID_ARG, "vertex used as fragment");
    assert_eq!(render_create(dev, &render_desc(cs, 0, color)).unwrap_err(), ERR_INVALID_ARG, "compute used as vertex");
    assert!(render_create(dev, &render_desc(vs, 0, color)).is_ok(), "no fragment stage is allowed");

    let mut p = 0u64;
    let c_desc = PLJ110NmComputePipelineDesc { shader: vs, max_threads_per_group: 64, reserved: [0; 3] };
    assert_eq!(unsafe { plj110nm_compute_pipeline_create(dev, &c_desc, &mut p) }, ERR_INVALID_ARG);
    let c_ok = PLJ110NmComputePipelineDesc { shader: cs, max_threads_per_group: 64, reserved: [0; 3] };
    assert_eq!(unsafe { plj110nm_compute_pipeline_create(dev, &c_ok, &mut p) }, OK);
    assert_ne!(p, 0);
    assert_eq!(unsafe { (*dev).0.compute_probe(p) }.map_err(|e| e.message).unwrap(), 64);
    unsafe { plj110nm_device_close(dev) };
}

/// A MIN blend needs a blend shader: the predicate asks for the flagged fragment, the plain one is refused, and the
/// flagged one with a blend provider is accepted.
#[test]
fn shader_blend_pipeline_needs_a_flagged_fragment_and_is_accepted_with_one() {
    let (_m, dev) = open(Mock::default());
    let bin = binary(512);
    let vs = create(dev, &bin, &vertex_info());
    let fs_plain = create(dev, &bin, &info(stage::FRAGMENT, 0, 32));
    let fs_blend = create(dev, &bin, &info(stage::FRAGMENT, refl::BLEND_DESCRIPTORS, 32));
    let mut min = blend_target(70, mtl::blend_factor::ONE, mtl::blend_factor::ONE);
    min.rgb_op = mtl::blend_operation::MIN;
    min.alpha_op = mtl::blend_operation::MIN;
    let plain = render_desc(vs, fs_plain, min);
    let flagged = render_desc(vs, fs_blend, min);
    assert_eq!(unsafe { plj110nm_render_needs_blend_shader(&plain) }, 1, "MIN needs a blend shader");
    assert_eq!(unsafe { plj110nm_render_needs_blend_shader(&render_desc(vs, fs_plain, blend_target(70, mtl::blend_factor::SOURCE_ALPHA, mtl::blend_factor::ONE_MINUS_SOURCE_ALPHA))) }, 0, "alpha blending is fixed-function");
    assert_eq!(unsafe { plj110nm_render_needs_blend_shader(core::ptr::null()) }, 0);
    assert_eq!(render_create(dev, &plain).unwrap_err(), ERR_UNSUPPORTED, "plain fragment cannot take a shader blend");

    let f = meta_fixture(binary(256));
    let ops = PLJ110NmMetaOps {
        abi: PLJ110NM_META_OPS_ABI, reserved: 0, ctx: (f as *const MetaFixture).cast_mut().cast(),
        build: Some(meta_build), release: Some(meta_release), build_preload_mrt: None, build_blend: Some(blend_build),
    };
    assert_eq!(unsafe { plj110nm_device_set_meta_ops(dev, &ops) }, OK);
    let p = render_create(dev, &flagged).expect("shader blend with a flagged fragment");
    assert_ne!(p, 0);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn alpha_blending_is_fixed_function_with_checked_words() {
    let (_m, dev) = open(Mock::default());
    let bin = binary(512);
    let vs = create(dev, &bin, &vertex_info());
    let fs = create(dev, &bin, &info(stage::FRAGMENT, 0, 32));
    let color = blend_target(70, mtl::blend_factor::SOURCE_ALPHA, mtl::blend_factor::ONE_MINUS_SOURCE_ALPHA);
    let p = render_create(dev, &render_desc(vs, fs, color)).expect("SrcAlpha/OneMinusSrcAlpha is fixed function");
    assert_eq!(unsafe { (*dev).0.blend_probe(p, 0) }.map_err(|e| e.message).unwrap(), [0xa01, 0xf050_3503, 0x1a, 0x000e_d000]);
    let (desc, targets) = unsafe { (*dev).0.render_probe(p) }.map_err(|e| e.message).unwrap();
    assert_eq!((desc.vertex_shader, desc.fragment_shader, desc.color_count), (vs, fs, 1));
    assert_eq!(targets[0], (Some(70), false), "R8G8B8A8 target, no constant");
    assert_eq!(targets[1], (None, false), "unused target 1");
    assert_eq!(unsafe { (*dev).0.blend_probe(p, 1) }.map_err(|e| e.message).unwrap(), [0; 4], "unused target 1 is zero words");
    let mut unused = blend_target(70, 0, 0);
    unused.write_mask = 0;
    let q = render_create(dev, &render_desc(vs, fs, unused)).unwrap();
    assert_eq!(unsafe { (*dev).0.blend_probe(q, 0) }.map_err(|e| e.message).unwrap(), [0, 0, 3, 0], "write mask 0 is mode OFF");
    unsafe { plj110nm_pipeline_destroy(dev, p) };
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn unrepresentable_blend_states_are_refused() {
    let (_m, dev) = open(Mock::default());
    let bin = binary(512);
    let vs = create(dev, &bin, &vertex_info());
    let fs = create(dev, &bin, &info(stage::FRAGMENT, 0, 32));
    let mut min = blend_target(70, mtl::blend_factor::ONE, mtl::blend_factor::ONE);
    min.rgb_op = mtl::blend_operation::MIN;
    assert_eq!(render_create(dev, &render_desc(vs, fs, min)).unwrap_err(), ERR_UNSUPPORTED, "min blending needs a blend shader");
    let dual = blend_target(70, mtl::blend_factor::SOURCE1_COLOR, mtl::blend_factor::ONE);
    assert_eq!(render_create(dev, &render_desc(vs, fs, dual)).unwrap_err(), ERR_UNSUPPORTED, "dual-source");
    let float_dst = blend_target(25, mtl::blend_factor::SOURCE_ALPHA, mtl::blend_factor::DESTINATION_COLOR);
    assert_eq!(render_create(dev, &render_desc(vs, fs, float_dst)).unwrap_err(), ERR_UNSUPPORTED, "float target, destination-colour factor");
    let unknown = blend_target(1234, mtl::blend_factor::ONE, mtl::blend_factor::ZERO);
    assert_eq!(render_create(dev, &render_desc(vs, fs, unknown)).unwrap_err(), ERR_UNSUPPORTED, "pixel format without a Mali format");
    unsafe { plj110nm_device_close(dev) };
}

fn meta_fixture(bin: Vec<u8>) -> &'static MetaFixture {
    Box::leak(Box::new(MetaFixture { builds: AtomicU32::new(0), releases: AtomicU32::new(0), bin, info: info(stage::FRAGMENT, 0, 32) }))
}

struct MetaFixture {
    builds: AtomicU32,
    releases: AtomicU32,
    bin: Vec<u8>,
    info: PLJ110NmShaderInfo,
}

unsafe extern "C" fn meta_build(ctx: *mut c_void, _kind: u32, _pf: u32, _dim: u32, _flags: u32, out: *mut PLJ110NmMetaBlob) -> i32 {
    let f = unsafe { &*(ctx as *const MetaFixture) };
    f.builds.fetch_add(1, Ordering::SeqCst);
    unsafe {
        (*out).binary = f.bin.as_ptr();
        (*out).size = f.bin.len() as u64;
        (*out).info = f.info;
    }
    0
}

unsafe extern "C" fn meta_release(ctx: *mut c_void, _blob: *mut PLJ110NmMetaBlob) {
    let f = unsafe { &*(ctx as *const MetaFixture) };
    f.releases.fetch_add(1, Ordering::SeqCst);
}

static BLEND_BUILDS: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
static BLEND_BIN: [u8; 128] = [0x5a; 128];

unsafe extern "C" fn blend_build(_ctx: *mut c_void, key: *const crate::PLJ110NmMetaKeyBlend, out: *mut PLJ110NmMetaBlob) -> i32 {
    let k = unsafe { *key };
    if k.sample_count > 1 {
        return ERR_INVALID_ARG;
    }
    BLEND_BUILDS.fetch_add(1, Ordering::SeqCst);
    unsafe {
        (*out).binary = BLEND_BIN.as_ptr();
        (*out).size = BLEND_BIN.len() as u64;
        (*out).info = PLJ110NmShaderInfo { stage: plj110nm_plan::pipeline::stage::FRAGMENT, work_reg_count: 16, ..Default::default() };
    }
    0
}

#[test]
fn blend_provider_builds_once_per_key() {
    let (_m, dev) = open(Mock::default());
    let f = meta_fixture(binary(256));
    let d = unsafe { &(*dev).0 };
    let key = crate::PLJ110NmMetaKeyBlend {
        rt: 0, pixel_format: 70, src0_type: 0, src1_type: 0, blend_enable: 1, rgb_op: 0, rgb_src: 10, rgb_dst: 1,
        alpha_op: 0, alpha_src: 10, alpha_dst: 1, color_mask: 0xf, sample_count: 1, internal_desc: 0x2_0000_0000, flags: 0,
    };
    assert_eq!(d.blend_shader(&key).unwrap_err().code, ERR_UNSUPPORTED, "no provider installed");
    let ops = PLJ110NmMetaOps {
        abi: PLJ110NM_META_OPS_ABI, reserved: 0, ctx: (f as *const MetaFixture).cast_mut().cast(),
        build: Some(meta_build), release: Some(meta_release), build_preload_mrt: None, build_blend: Some(blend_build),
    };
    assert_eq!(unsafe { plj110nm_device_set_meta_ops(dev, &ops) }, OK);
    let before = BLEND_BUILDS.load(Ordering::SeqCst);
    let a = d.blend_shader(&key).map_err(|e| e.message).unwrap();
    let b = d.blend_shader(&key).map_err(|e| e.message).unwrap();
    assert_eq!(a, b, "same key is the cached handle");
    assert_eq!(BLEND_BUILDS.load(Ordering::SeqCst) - before, 1);
    let other = crate::PLJ110NmMetaKeyBlend { internal_desc: 0x3_0000_0000, ..key };
    let c = d.blend_shader(&other).map_err(|e| e.message).unwrap();
    assert_ne!(a, c, "a different descriptor is a different key");
    assert_eq!(BLEND_BUILDS.load(Ordering::SeqCst) - before, 2);
    let ms = crate::PLJ110NmMetaKeyBlend { sample_count: 4, ..key };
    assert_eq!(d.blend_shader(&ms).unwrap_err().code, ERR_UNSUPPORTED, "multisampled blend is refused");
    let bad_rt = crate::PLJ110NmMetaKeyBlend { rt: 8, ..key };
    assert_eq!(d.blend_shader(&bad_rt).unwrap_err().code, ERR_INVALID_ARG);
}

#[test]
fn meta_provider_builds_once_per_key_and_releases_each_build() {
    let (_m, dev) = open(Mock::default());
    let f = meta_fixture(binary(256));
    let d = unsafe { &(*dev).0 };
    assert_eq!(d.meta_shader(1, 70, 1, 0).unwrap_err().code, ERR_UNSUPPORTED, "no provider installed");

    let ops = PLJ110NmMetaOps { abi: PLJ110NM_META_OPS_ABI, reserved: 0, ctx: (f as *const MetaFixture).cast_mut().cast(), build: Some(meta_build), release: Some(meta_release), build_preload_mrt: None, build_blend: None };
    assert_eq!(unsafe { plj110nm_device_set_meta_ops(dev, &ops) }, OK);
    let bad_abi = PLJ110NmMetaOps { abi: 1, ..ops };
    assert_eq!(unsafe { plj110nm_device_set_meta_ops(dev, &bad_abi) }, ERR_INVALID_ARG);
    let no_build = PLJ110NmMetaOps { build: None, ..ops };
    assert_eq!(unsafe { plj110nm_device_set_meta_ops(dev, &no_build) }, ERR_INVALID_ARG);

    let a = d.meta_shader(1, 70, 1, 0).map_err(|e| e.message).unwrap();
    let b = d.meta_shader(1, 70, 1, 0).map_err(|e| e.message).unwrap();
    assert_eq!(a, b, "same key is the cached handle");
    assert_eq!(f.builds.load(Ordering::SeqCst), 1);
    assert_eq!(f.releases.load(Ordering::SeqCst), 1);
    let c = d.meta_shader(2, 70, 2, 0).map_err(|e| e.message).unwrap();
    assert_ne!(a, c);
    assert_eq!((f.builds.load(Ordering::SeqCst), f.releases.load(Ordering::SeqCst)), (2, 2));
    assert_eq!(d.meta_shader(0, 70, 1, 0).unwrap_err().code, ERR_INVALID_ARG, "kind 0");
    assert_eq!(d.meta_shader(9, 70, 1, 0).unwrap_err().code, ERR_INVALID_ARG, "kind 9");
    assert_eq!(d.meta_shader(1, 70, 5, 0).unwrap_err().code, ERR_INVALID_ARG, "dimension 5");
    assert_eq!(f.builds.load(Ordering::SeqCst), 2, "refused keys do not build");
    let (bo, _, _, _) = unsafe { (*dev).0.shader_probe(a) }.map_err(|e| e.message).unwrap();
    assert!(_m.lock().unwrap().flags_of(bo).is_some());
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn destroy_is_deferred_behind_pipelines_and_pending_commits() {
    let (m, dev) = open(Mock::default());
    let base = m.lock().unwrap().mappings_len();
    let bin = binary(512);
    let vs = create(dev, &bin, &vertex_info());
    let fs = create(dev, &bin, &info(stage::FRAGMENT, 0, 32));
    assert_eq!(m.lock().unwrap().mappings_len(), base + 2, "one BO per shader");
    let p = render_create(dev, &render_desc(vs, fs, blend_target(70, mtl::blend_factor::ONE, mtl::blend_factor::ZERO))).unwrap();

    // The pipeline holds the fragment shader: destroy marks it and keeps the BO.
    unsafe { plj110nm_shader_destroy(dev, fs) };
    assert_eq!(unsafe { (*dev).0.pipes_probe(fs) }.0, Some((1, true)));
    assert_eq!(m.lock().unwrap().mappings_len(), base + 2);
    assert_eq!(render_create(dev, &render_desc(vs, fs, blend_target(70, 1, 0))).unwrap_err(), ERR_INVALID_ARG, "destroyed shader refused");

    // Destroying the pipeline releases the last reference; no commit is pending, so the BO goes now.
    unsafe { plj110nm_pipeline_destroy(dev, p) };
    assert_eq!(m.lock().unwrap().mappings_len(), base + 1);

    // A pending commit holds the vertex shader's BO until it completes.
    let pin = unsafe { (*dev).0.pin_seq() };
    unsafe { plj110nm_shader_destroy(dev, vs) };
    assert_eq!(m.lock().unwrap().mappings_len(), base + 1, "BO kept while the commit is pending");
    assert_eq!(unsafe { (*dev).0.pipes_probe(vs) }.1, 1, "one deferred BO");
    unsafe { (*dev).0.unpin_seq(pin) };
    assert_eq!(m.lock().unwrap().mappings_len(), base, "released when the commit completed");
    assert_eq!(unsafe { (*dev).0.pipes_probe(vs) }.1, 0);
    unsafe { plj110nm_device_close(dev) };
}

/// Sample counts 1, 2 and 4 are accepted (the planner lowers them); 8 is refused at creation.
#[test]
fn render_pipeline_accepts_sample_counts_one_two_four_and_refuses_eight() {
    let (_m, dev) = open(Mock::default());
    let bin = binary(512);
    let vs = create(dev, &bin, &vertex_info());
    let fs = create(dev, &bin, &info(stage::FRAGMENT, 0, 32));
    let color = blend_target(70, mtl::blend_factor::ONE, mtl::blend_factor::ZERO);
    let mut d = render_desc(vs, fs, color);
    for n in [1u32, 2, 4] {
        d.sample_count = n;
        let p = render_create(dev, &d).unwrap_or_else(|e| panic!("sample count {n} refused: {e}"));
        let (desc, _) = unsafe { (*dev).0.render_probe(p) }.map_err(|e| e.message).unwrap();
        assert_eq!(desc.sample_count, n);
    }
    d.sample_count = 8;
    assert_eq!(render_create(dev, &d).unwrap_err(), ERR_INVALID_ARG, "8x is not lowered");
    unsafe { plj110nm_device_close(dev) };
}

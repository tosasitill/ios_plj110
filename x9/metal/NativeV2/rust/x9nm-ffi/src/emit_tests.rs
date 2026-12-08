// SPDX-License-Identifier: MIT
//! Compute and blit commits through the emitter (contract section 4 meta shaders, upload window,
//! lifetime extension, refusals). Uses the mock kernel of tests.rs and a Rust meta provider double.

use super::*;
use crate::tests::{open, stats, Mock};
use x9nm_plan::pipeline::stage;
use std::ffi::c_void;
use std::sync::atomic::{AtomicU32, Ordering};

struct Meta {
    builds: AtomicU32,
    releases: AtomicU32,
    bin: Vec<u8>,
    info: X9nmShaderInfo,
}

unsafe extern "C" fn meta_build(ctx: *mut c_void, _kind: u32, _pf: u32, _dim: u32, _flags: u32, out: *mut X9nmMetaBlob) -> i32 {
    let m = unsafe { &*(ctx as *const Meta) };
    m.builds.fetch_add(1, Ordering::SeqCst);
    unsafe {
        (*out).binary = m.bin.as_ptr();
        (*out).size = m.bin.len() as u64;
        (*out).info = m.info;
    }
    0
}

unsafe extern "C" fn meta_release(ctx: *mut c_void, _blob: *mut X9nmMetaBlob) {
    let m = unsafe { &*(ctx as *const Meta) };
    m.releases.fetch_add(1, Ordering::SeqCst);
}

/// A compute provider whose every kind is one 8x8x1 workgroup shader.
fn provider() -> &'static Meta {
    let info = X9nmShaderInfo { stage: stage::COMPUTE, work_reg_count: 48, local_size: [8, 8, 1], ..X9nmShaderInfo::default() };
    Box::leak(Box::new(Meta { builds: AtomicU32::new(0), releases: AtomicU32::new(0), bin: (0..256).map(|i| i as u8).collect(), info }))
}

fn install(dev: *mut X9nmDevice, m: &'static Meta) {
    let ops = X9nmMetaOps { abi: X9NM_META_OPS_ABI, reserved: 0, ctx: (m as *const Meta).cast_mut().cast(), build: Some(meta_build), release: Some(meta_release), build_preload_mrt: None, build_blend: None };
    assert_eq!(unsafe { x9nm_device_set_meta_ops(dev, &ops) }, OK);
}

fn token(id: u64) -> X9nmResourceToken {
    X9nmResourceToken { id, generation: 0, kind: x9nm_resource_kind::BUFFER, flags: 0 }
}

fn payload<T>(v: &T) -> &[u8] {
    unsafe { core::slice::from_raw_parts((v as *const T).cast::<u8>(), core::mem::size_of::<T>()) }
}

/// One recorded batch: each command is (opcode, payload bytes), laid out like the recorder mirror.
fn batch(cmds: &[(u16, &[u8])]) -> (Vec<X9nmCommand>, Vec<u8>) {
    let mut out = Vec::new();
    let mut arena = Vec::new();
    for (op, p) in cmds {
        let at = (arena.len() + 7) & !7;
        arena.resize(at, 0);
        arena.extend_from_slice(p);
        out.push(X9nmCommand { opcode: *op, flags: 0, payload_offset: at as u32, payload_bytes: p.len() as u32, pass_id: 0 });
    }
    (out, arena)
}

fn commit_cmds(dev: *mut X9nmDevice, q: u32, cmds: &[(u16, &[u8])]) -> (i32, X9nmFenceToken) {
    let (c, arena) = batch(cmds);
    let rec = X9nmRecorder {
        cmds: c.as_ptr(),
        cmd_count: c.len() as u32,
        cmd_cap: c.len() as u32,
        payload: arena.as_ptr(),
        payload_bytes: arena.len() as u32,
        payload_cap: arena.len() as u32,
        resources: core::ptr::null(),
        resource_count: 0,
        resource_cap: 0,
        ranges: core::ptr::null(),
        range_count: 0,
        range_cap: 0,
        pass_id: 0,
        error: 0,
    };
    let mut t = X9nmFenceToken::default();
    let rc = unsafe { x9nm_batch_commit_recorded(dev, q, &rec, core::ptr::null(), 0, 0, &mut t) };
    (rc, t)
}

fn queue(dev: *mut X9nmDevice) -> u32 {
    let mut q = 0;
    assert_eq!(unsafe { x9nm_queue_create(dev, &mut q) }, OK);
    q
}

fn buffer(dev: *mut X9nmDevice, bytes: u64) -> X9nmResourceInfo {
    let mut info: X9nmResourceInfo = unsafe { std::mem::zeroed() };
    assert_eq!(unsafe { x9nm_buffer_create(dev, bytes, &mut info) }, OK);
    info
}

fn fill(dst: u64, bytes: u64) -> X9nmFillBufferPayload {
    X9nmFillBufferPayload { dst: token(dst), offset: 0, bytes, value: 0xab, reserved: 0 }
}

fn copy(src: u64, dst: u64, bytes: u64) -> X9nmCopyBufferPayload {
    X9nmCopyBufferPayload { src: token(src), dst: token(dst), src_offset: 0, dst_offset: 0, bytes }
}

#[test]
fn fill_and_copy_commit_reaches_the_kernel_through_the_upload_window() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let meta = provider();
    install(dev, meta);
    let a = buffer(dev, 4096);
    let b = buffer(dev, 4096);
    let (streams, cache) = { let k = m.lock().unwrap(); (k.streams.len(), k.cache_ops.len()) };

    let f = fill(a.id, 1024);
    let c = copy(a.id, b.id, 64);
    let (rc, t) = commit_cmds(dev, q, &[(x9nm_opcode::BLIT_FILL_BUFFER, payload(&f)), (x9nm_opcode::BLIT_COPY_BUFFER, payload(&c))]);
    assert_eq!(rc, OK);
    assert_eq!(unsafe { x9nm_fence_wait(dev, t, 0) }, OK);
    assert_eq!(meta.builds.load(Ordering::SeqCst), 2, "one build per meta kind (fill, copy)");
    let k = m.lock().unwrap();
    assert_eq!(k.streams.len(), streams + 1, "one submission for the batch");
    assert!(k.cache_ops.len() > cache, "upload image and ranges are maintained");
    drop(k);
    unsafe { x9nm_device_close(dev) };
}

#[test]
fn destroyed_buffer_stays_mapped_until_the_batch_completes() {
    // Asynchronous submission: the batch is still in flight when the buffer is released.
    let mut mock = Mock::default();
    mock.async_submit = true;
    let (m, dev) = open(mock);
    let q = queue(dev);
    install(dev, provider());
    let big = buffer(dev, 1 << 20);
    let f = fill(big.id, 4096);
    let (rc, t) = commit_cmds(dev, q, &[(x9nm_opcode::BLIT_FILL_BUFFER, payload(&f))]);
    assert_eq!(rc, OK);
    let held = m.lock().unwrap().mappings_len();
    assert_eq!(unsafe { x9nm_resource_release(dev, big.id) }, OK);
    assert_eq!(m.lock().unwrap().mappings_len(), held, "lifetime extended past destroy");
    assert_eq!(stats(dev).retired_pending, 1, "released while the batch is in flight");
    assert_eq!(unsafe { x9nm_fence_wait(dev, t, 0) }, OK);
    assert_eq!(stats(dev).retired_pending, 0, "memory returned once the batch completed");
    unsafe { x9nm_device_close(dev) };
}

#[test]
fn bad_handles_are_refused_and_nothing_reaches_the_kernel() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    install(dev, provider());
    let a = buffer(dev, 4096);
    let unknown = fill(0xdead_beef, 64);
    let (rc, _) = commit_cmds(dev, q, &[(x9nm_opcode::BLIT_FILL_BUFFER, payload(&unknown))]);
    assert_eq!(rc, ERR_PLAN, "unknown buffer");

    let released = buffer(dev, 4096);
    assert_eq!(unsafe { x9nm_resource_release(dev, released.id) }, OK);
    let before = { let k = m.lock().unwrap(); (k.streams.len(), k.cache_ops.len(), k.mappings_len()) };
    let gone = copy(a.id, released.id, 64);
    let (rc, _) = commit_cmds(dev, q, &[(x9nm_opcode::BLIT_COPY_BUFFER, payload(&gone))]);
    assert_eq!(rc, ERR_PLAN, "released buffer");

    let k = m.lock().unwrap();
    assert_eq!((k.streams.len(), k.cache_ops.len(), k.mappings_len()), before, "no submission, maintenance or mapping");
    drop(k);
    unsafe { x9nm_device_close(dev) };
}

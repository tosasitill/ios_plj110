// SPDX-License-Identifier: MIT
//! End-to-end tests of the C ABI against a mock SweetX9Render that enforces the v1 checks of
//! SweetX9RenderService.cpp (record sizes, abi fields, 16 KiB/4 KiB/256 B alignment, sequential
//! submission ids, mapped streams, <=1 MiB streams) and reads the submitted stream back from
//! "GPU memory" so the emitted words are checked too.

use super::*;
use crate::v1;
use std::collections::HashMap;
use std::ffi::c_void;
use std::sync::Mutex;

#[derive(Default)]
struct Mock {
    async_submit: bool,
    v2: bool,
    buffers: HashMap<u32, Vec<u8>>,
    flags: HashMap<u32, u32>,
    mappings: Vec<(u32, u64, u64, u64)>, // handle, buffer_offset, va, bytes
    next_handle: u32,
    groups: Vec<u32>,
    next_submission: u64,
    completed: u64,
    streams: Vec<Vec<u64>>,
    cache_ops: Vec<(u32, u32, u64, u64)>,
    closed: bool,
    fail_submit: bool,
}

unsafe fn rd<T: Copy>(p: *const c_void, n: usize) -> Option<T> {
    (n == core::mem::size_of::<T>() && !p.is_null()).then(|| unsafe { core::ptr::read_unaligned(p.cast::<T>()) })
}
unsafe fn wr<T: Copy>(p: *mut c_void, n: usize, v: T) -> bool {
    if n != core::mem::size_of::<T>() || p.is_null() {
        return false;
    }
    unsafe { core::ptr::write_unaligned(p.cast::<T>(), v) };
    true
}

const BAD: i32 = v1::KIO_RETURN_BAD_ARGUMENT;

unsafe extern "C" fn mock_call(ctx: *mut c_void, op: u32, i: *const c_void, il: usize, o: *mut c_void, ol: usize) -> i32 {
    let m = unsafe { &*(ctx as *const Mutex<Mock>) };
    let mut m = m.lock().unwrap();
    unsafe {
        match op {
            v1::OP_GET_CAPS => {
                let caps = v1::Caps {
                    abi: 1,
                    bytes: 160,
                    capabilities: v1::REQUIRED_CAPS | if m.async_submit { v1::CAP_ASYNC_SUBMIT } else { 0 },
                    host_page_bytes: 16384,
                    gpu_id: v1::MT6993_GPU_ID,
                    shader_present: 0x3ff,
                    timestamp_frequency: 26_000_000,
                    cs_registers: 96,
                    max_streams: 3,
                    max_mappings: 8192,
                    va_start: 0x4000_0000,
                    va_end: 0x4_0000_0000,
                    max_buffer_bytes: 128 << 20,
                    max_client_bytes: 1 << 30,
                    ..Default::default()
                };
                if il != 0 || !wr(o, ol, caps) { BAD } else { 0 }
            }
            20 => {
                if !m.v2 {
                    return v1::KIO_RETURN_UNSUPPORTED;
                }
                let c = X9RenderCaps2 { abi: 2, bytes: 64, ..Default::default() };
                if wr(o, ol, c) { 0 } else { BAD }
            }
            v1::OP_ALLOCATE => {
                let Some(r) = rd::<v1::Allocation>(i, il) else { return BAD };
                if r.abi != 1 || r.bytes == 0 || r.bytes % 16384 != 0 || r.host_address != 0 || r.flags & !7 != 0 || r.flags == 0 {
                    return BAD;
                }
                m.next_handle += 1;
                let h = m.next_handle;
                m.buffers.insert(h, vec![0xa5; r.bytes as usize]);
                m.flags.insert(h, r.flags);
                if wr(o, ol, v1::Buffer { abi: 1, handle: h, memory_type: h, flags: r.flags, bytes: r.bytes }) { 0 } else { BAD }
            }
            v1::OP_RELEASE => {
                let Some(r) = rd::<v1::Handle>(i, il) else { return BAD };
                if m.mappings.iter().any(|x| x.0 == r.handle) {
                    return v1::KIO_RETURN_BAD_ARGUMENT;
                }
                if m.buffers.remove(&r.handle).is_some() { 0 } else { BAD }
            }
            v1::OP_MAP | v1::OP_UNMAP => {
                let Some(r) = rd::<v1::Mapping>(i, il) else { return BAD };
                let Some(buf) = m.buffers.get(&r.handle) else { return BAD };
                if r.abi != 1 || r.reserved != 0 || (r.buffer_offset | r.gpu_address | r.bytes) % 4096 != 0 || r.bytes == 0
                    || r.buffer_offset + r.bytes > buf.len() as u64 || r.flags & !m.flags[&r.handle] != 0
                    || r.gpu_address < 0x4000_0000 || r.gpu_address + r.bytes > 0x4_0000_0000
                {
                    return BAD;
                }
                if op == v1::OP_UNMAP {
                    let before = m.mappings.len();
                    m.mappings.retain(|x| *x != (r.handle, r.buffer_offset, r.gpu_address, r.bytes));
                    return if m.mappings.len() < before { 0 } else { BAD };
                }
                if m.mappings.iter().any(|x| r.gpu_address < x.2 + x.3 && x.2 < r.gpu_address + r.bytes) {
                    return BAD;
                }
                m.mappings.push((r.handle, r.buffer_offset, r.gpu_address, r.bytes));
                0
            }
            v1::OP_CACHE => {
                let Some(r) = rd::<v1::CacheRequest>(i, il) else { return BAD };
                let Some(buf) = m.buffers.get(&r.handle) else { return BAD };
                if r.abi != 1 || r.operation == 0 || r.operation & !3 != 0 || r.bytes == 0 || (r.offset | r.bytes) % 256 != 0 || r.offset + r.bytes > buf.len() as u64 {
                    return BAD;
                }
                m.cache_ops.push((r.handle, r.operation, r.offset, r.bytes));
                0
            }
            v1::OP_CREATE_GROUP => {
                let Some(r) = rd::<v1::Group>(i, il) else { return BAD };
                if r.abi != 1 || r.handle != 0 || r.stream_count != 3 || r.priority > 1 || r.tiler_mask != 1 || r.max_tiler != 1
                    || r.compute_mask & !0x3ff != 0 || r.max_compute == 0 || r.max_compute > r.compute_mask.count_ones()
                    || r.tiler_heap_bytes == 0 || r.tiler_heap_bytes > v1::BUFFER_LIMIT || r.tiler_heap_bytes % 4096 != 0
                {
                    return BAD;
                }
                let h = 100 + m.groups.len() as u32;
                m.groups.push(h);
                if wr(o, ol, v1::Group { handle: h, ..r }) { 0 } else { BAD }
            }
            v1::OP_DESTROY_GROUP => {
                let Some(r) = rd::<v1::Handle>(i, il) else { return BAD };
                let before = m.groups.len();
                m.groups.retain(|g| *g != r.handle);
                if m.groups.len() < before { 0 } else { BAD }
            }
            v1::OP_SUBMIT | v1::OP_SUBMIT_ASYNC => {
                let Some(r) = rd::<v1::Submission>(i, il) else { return BAD };
                if op == v1::OP_SUBMIT_ASYNC && !m.async_submit {
                    return v1::KIO_RETURN_UNSUPPORTED;
                }
                if r.abi != 1 || !m.groups.contains(&r.group) || r.stream_count == 0 || r.stream_count > 3 || r.flags != 0 || r.submission_id != m.next_submission + 1 {
                    return BAD;
                }
                let mut seen = 0u32;
                for s in &r.streams[..r.stream_count as usize] {
                    if s.index >= 3 || seen & (1 << s.index) != 0 || s.bytes == 0 || s.bytes > v1::MAX_STREAM_BYTES {
                        return BAD;
                    }
                    seen |= 1 << s.index;
                    let Some(&(h, off, va, _)) = m.mappings.iter().find(|x| s.gpu_address >= x.2 && s.gpu_address + s.bytes <= x.2 + x.3) else { return BAD };
                    let start = (off + s.gpu_address - va) as usize;
                    let words = m.buffers[&h][start..start + s.bytes as usize].chunks(8).map(|c| u64::from_le_bytes(c.try_into().unwrap())).collect();
                    m.streams.push(words);
                }
                m.next_submission = r.submission_id;
                if m.fail_submit {
                    return v1::KIO_RETURN_NOT_READY;
                }
                let done = op == v1::OP_SUBMIT;
                if done {
                    m.completed = r.submission_id;
                }
                let c = v1::Completion { abi: 1, group: r.group, submission_id: r.submission_id, completed_id: if done { r.submission_id } else { 0 }, ..Default::default() };
                if wr(o, ol, c) { 0 } else { BAD }
            }
            v1::OP_WAIT | v1::OP_FENCE_WAIT => {
                let Some(r) = rd::<v1::WaitRequest>(i, il) else { return BAD };
                if r.abi != 1 || r.submission_id == 0 || r.submission_id > m.next_submission || r.timeout_ns > v1::MAX_WAIT_NS {
                    return BAD;
                }
                m.completed = m.completed.max(r.submission_id);
                let c = v1::Completion { abi: 1, group: r.group, submission_id: r.submission_id, completed_id: r.submission_id, ..Default::default() };
                if wr(o, ol, c) { 0 } else { BAD }
            }
            _ => v1::KIO_RETURN_UNSUPPORTED,
        }
    }
}

unsafe extern "C" fn mock_map(ctx: *mut c_void, memory_type: u32, bytes: *mut u64) -> *mut c_void {
    let m = unsafe { &*(ctx as *const Mutex<Mock>) };
    let mut m = m.lock().unwrap();
    match m.buffers.get_mut(&memory_type) {
        Some(b) => {
            unsafe { *bytes = b.len() as u64 };
            b.as_mut_ptr().cast()
        }
        None => core::ptr::null_mut(),
    }
}
unsafe extern "C" fn mock_unmap(_: *mut c_void, _: u32, _: *mut c_void) -> i32 {
    0
}
unsafe extern "C" fn mock_close(ctx: *mut c_void) {
    unsafe { &*(ctx as *const Mutex<Mock>) }.lock().unwrap().closed = true;
}

fn ops(m: &'static Mutex<Mock>) -> X9nmBackendOps {
    X9nmBackendOps {
        abi: BACKEND_OPS_ABI,
        reserved: 0,
        ctx: (m as *const Mutex<Mock>).cast_mut().cast(),
        call: Some(mock_call),
        map_cpu: Some(mock_map),
        unmap_cpu: Some(mock_unmap),
        close: Some(mock_close),
    }
}

fn open(mock: Mock) -> (&'static Mutex<Mock>, *mut X9nmDevice) {
    let m: &'static Mutex<Mock> = Box::leak(Box::new(Mutex::new(mock)));
    let o = ops(m);
    let mut dev = core::ptr::null_mut();
    assert_eq!(unsafe { x9nm_device_open(&o, core::ptr::null(), &mut dev) }, OK);
    (m, dev)
}

fn commit(dev: *mut X9nmDevice, q: u32, rec: impl FnOnce(*mut X9nmBatch)) -> (i32, X9nmFenceToken) {
    let mut b = core::ptr::null_mut();
    assert_eq!(unsafe { x9nm_batch_create(dev, q, &mut b) }, OK);
    rec(b);
    let mut t = X9nmFenceToken::default();
    let r = unsafe { x9nm_batch_commit(b, &mut t) };
    (r, t)
}

#[test]
fn empty_command_buffer_travels_the_real_submission_path() {
    for async_submit in [false, true] {
        let (m, dev) = open(Mock { async_submit, ..Default::default() });
        let mut info = X9nmDeviceInfo::default();
        assert_eq!(unsafe { x9nm_device_info(dev, &mut info) }, OK);
        assert_eq!((info.kernel_abi, info.shader_cores, info.fence_wait_timeout_ms), (1, 10, 30_000));
        let mut q = 0;
        assert_eq!(unsafe { x9nm_queue_create(dev, &mut q) }, OK);
        let (r, t) = commit(dev, q, |_| {});
        assert_eq!(r, OK);
        assert_eq!(unsafe { x9nm_fence_wait(dev, t, 0) }, OK);
        assert_eq!(unsafe { x9nm_fence_status(dev, t) }, x9nm_fence_status::COMPLETE);
        {
            let m = m.lock().unwrap();
            assert_eq!(m.streams, vec![vec![0u64]], "one NOP word reached the GPU");
            assert!(m.cache_ops.iter().any(|c| c.1 == v1::CACHE_CLEAN && c.3 == 1024), "CS slot cleaned before submit");
        }
        unsafe { x9nm_device_close(dev) };
        let m = m.lock().unwrap();
        assert!(m.closed && m.groups.is_empty() && m.mappings.is_empty() && m.buffers.is_empty(), "everything released");
    }
}

#[test]
fn many_queues_share_one_group() {
    let (m, dev) = open(Mock::default());
    let qs: Vec<u32> = (0..12).map(|_| { let mut q = 0; assert_eq!(unsafe { x9nm_queue_create(dev, &mut q) }, OK); q }).collect();
    for &q in &qs {
        let (r, t) = commit(dev, q, |b| { x9nm_batch_barrier(b, 8, 2); });
        assert_eq!(r, OK);
        assert_eq!(unsafe { x9nm_fence_wait(dev, t, 0) }, OK);
    }
    assert_eq!(m.lock().unwrap().groups.len(), 1, "queues are not CSG slots");
    unsafe { x9nm_device_close(dev) };
}

#[test]
fn event_wait_before_signal_holds_then_releases_in_queue_order() {
    let (m, dev) = open(Mock { async_submit: true, ..Default::default() });
    let (mut qa, mut qb) = (0, 0);
    unsafe { x9nm_queue_create(dev, &mut qa); x9nm_queue_create(dev, &mut qb) };
    let mut ev = 0;
    assert_eq!(unsafe { x9nm_event_create(dev, 0, &mut ev) }, OK);
    let (r1, waiter) = commit(dev, qb, |b| { x9nm_batch_wait_event(b, ev, 1); });
    assert_eq!(r1, OK);
    let (r2, behind) = commit(dev, qb, |_| {});
    assert_eq!(r2, OK);
    assert_eq!(unsafe { x9nm_fence_status(dev, waiter) }, x9nm_fence_status::PENDING);
    assert_eq!(unsafe { x9nm_fence_status(dev, behind) }, x9nm_fence_status::PENDING, "same queue stays in order");
    assert_eq!(unsafe { x9nm_device_held_count(dev) }, 2);
    assert_eq!(m.lock().unwrap().streams.len(), 0);
    let (r3, signaller) = commit(dev, qa, |b| { x9nm_batch_signal_event(b, ev, 1); });
    assert_eq!(r3, OK);
    assert_eq!(m.lock().unwrap().streams.len(), 3, "signal submitted, then both held buffers");
    for t in [signaller, waiter, behind] {
        assert_eq!(unsafe { x9nm_fence_wait(dev, t, 0) }, OK);
    }
    let mut v = 0;
    assert_eq!(unsafe { x9nm_event_value(dev, ev, &mut v) }, OK);
    assert_eq!(v, 1, "signal published at completion");
    unsafe { x9nm_device_close(dev) };
}

#[test]
fn cpu_signal_releases_shared_event_wait() {
    let (m, dev) = open(Mock::default());
    let mut q = 0;
    unsafe { x9nm_queue_create(dev, &mut q) };
    let mut ev = 0;
    unsafe { x9nm_event_create(dev, 1, &mut ev) };
    let (_, t) = commit(dev, q, |b| { x9nm_batch_wait_event(b, ev, 5); });
    assert_eq!(unsafe { x9nm_fence_wait(dev, t, 1) }, ERR_TIMEOUT, "bounded wait");
    assert_eq!(unsafe { x9nm_event_signal(dev, ev, 5) }, OK);
    assert_eq!(unsafe { x9nm_fence_wait(dev, t, 0) }, OK);
    assert_eq!(m.lock().unwrap().streams.len(), 1);
    unsafe { x9nm_device_close(dev) };
}

#[test]
fn draws_are_refused_not_dropped_and_ranges_are_maintained() {
    let (m, dev) = open(Mock::default());
    let mut q = 0;
    unsafe { x9nm_queue_create(dev, &mut q) };
    let (r, _) = commit(dev, q, |b| {
        assert_eq!(x9nm_batch_begin_pass(b, x9nm_opcode::DRAW), ERR_INVALID_ARG);
    });
    assert_eq!(r, ERR_PLAN, "a batch whose recording failed is refused at commit");
    let ring = 1; // first allocation of the device
    let (r, t) = commit(dev, q, |b| {
        assert_eq!(x9nm_batch_add_range(b, X9nmPhysRange { bo_handle: ring, op: x9nm_range_op::CLEAN, offset: 100, bytes: 10 }), OK);
    });
    assert_eq!(r, OK);
    assert_eq!(unsafe { x9nm_fence_wait(dev, t, 0) }, OK);
    assert!(m.lock().unwrap().cache_ops.iter().any(|c| *c == (ring, v1::CACHE_CLEAN, 0, 256)), "range rounded to cache atoms");
    let mut buf = [0 as c_char; 128];
    unsafe { x9nm_device_copy_last_error(dev, buf.as_mut_ptr(), 128) };
    unsafe { x9nm_device_close(dev) };
}

#[test]
fn submit_failure_poisons_the_device() {
    let (m, dev) = open(Mock::default());
    let mut q = 0;
    unsafe { x9nm_queue_create(dev, &mut q) };
    m.lock().unwrap().fail_submit = true;
    let (r, _) = commit(dev, q, |_| {});
    assert_eq!(r, ERR_BACKEND);
    m.lock().unwrap().fail_submit = false;
    let (r, _) = commit(dev, q, |_| {});
    assert_eq!(r, ERR_LOST, "no retry after an uncertain submission");
    unsafe { x9nm_device_close(dev) };
}

#[test]
fn ring_slots_recycle_after_completion() {
    let (m, dev) = open(Mock { async_submit: true, ..Default::default() });
    let mut q = 0;
    unsafe { x9nm_queue_create(dev, &mut q) };
    let mut last = X9nmFenceToken::default();
    for _ in 0..200 {
        let (r, t) = commit(dev, q, |_| {});
        assert_eq!(r, OK);
        last = t;
    }
    assert_eq!(unsafe { x9nm_fence_wait(dev, last, 0) }, OK);
    assert_eq!(m.lock().unwrap().streams.len(), 200);
    unsafe { x9nm_device_close(dev) };
}

#[test]
fn v2_kernel_is_detected_and_bad_caps_refused() {
    let (_, dev) = open(Mock { v2: true, ..Default::default() });
    let mut info = X9nmDeviceInfo::default();
    unsafe { x9nm_device_info(dev, &mut info) };
    assert_eq!(info.kernel_abi, 2);
    unsafe { x9nm_device_close(dev) };
    let bad = X9nmBackendOps { abi: 9, ..ops(Box::leak(Box::new(Mutex::new(Mock::default())))) };
    let mut d = core::ptr::null_mut();
    assert_eq!(unsafe { x9nm_device_open(&bad, core::ptr::null(), &mut d) }, ERR_INVALID_ARG);
    let env = c"7";
    assert_eq!(unsafe { x9nm_fence_wait_timeout_ms(env.as_ptr()) }, 1000);
}

// SPDX-License-Identifier: MIT
//! End-to-end tests of the C ABI against a mock PLJ110Render that enforces the v1 checks of
//! PLJ110RenderService.cpp (record sizes, abi fields, 16 KiB/4 KiB/256 B alignment, sequential
//! submission ids, mapped streams, <=1 MiB streams) and reads the submitted stream back from
//! "GPU memory" so the emitted words are checked too.

use super::*;
use crate::v1;
use std::collections::HashMap;
use std::ffi::c_void;
use std::sync::Mutex;

#[derive(Default)]
pub(crate) struct Mock {
    pub(crate) async_submit: bool,
    v2: bool,
    buffers: HashMap<u32, Vec<u8>>,
    flags: HashMap<u32, u32>,
    mappings: Vec<(u32, u64, u64, u64)>, // handle, buffer_offset, va, bytes
    next_handle: u32,
    groups: Vec<u32>,
    next_submission: u64,
    completed: u64,
    pub(crate) streams: Vec<Vec<u64>>,
    /// Subqueue index of each stream in `streams` (submission order).
    pub(crate) indices: Vec<u32>,
    pub(crate) waited_submissions: Vec<u64>,
    polled_submissions: Vec<u64>,
    poll_fault: bool,
    pub(crate) cache_ops: Vec<(u32, u32, u64, u64)>,
    closed: bool,
    fail_submit: bool,
    fail_cache_once: bool,
    imports: u32,
    root_imports: u32,
    residency_commits: u32,
    wait_gate: Option<(Arc<std::sync::atomic::AtomicBool>, Arc<(Mutex<bool>, std::sync::Condvar)>)>,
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
    let mock_mu = unsafe { &*(ctx as *const Mutex<Mock>) };
    let mut m = mock_mu.lock().unwrap();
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
            17 => {
                if !m.v2 {
                    return v1::KIO_RETURN_UNSUPPORTED;
                }
                let Some(r) = rd::<PLJ110RenderIOSurfaceRootRequest>(i, il) else { return BAD };
                if r.abi != 2 || r.surface_id != 33 {
                    return v1::KIO_RETURN_UNSUPPORTED;
                }
                m.next_handle += 1;
                let h = m.next_handle;
                m.buffers.insert(h, vec![0; 32768]);
                m.flags.insert(h, 3);
                m.root_imports += 1;
                let o2 = PLJ110RenderIOSurfaceRoot { abi: 2, handle: h, seed: 9, bytes: 32768, ..Default::default() };
                if wr(o, ol, o2) { 0 } else { BAD }
            }
            19 => {
                let Some(r) = rd::<PLJ110RenderResidencyCommit>(i, il) else { return BAD };
                let adds = core::slice::from_raw_parts(r.add_handles as *const u32, r.add_count as usize);
                if r.abi != 2 || adds.iter().any(|h| !m.buffers.contains_key(h)) {
                    return BAD;
                }
                m.residency_commits += 1;
                0
            }
            20 => {
                if !m.v2 {
                    return v1::KIO_RETURN_UNSUPPORTED;
                }
                let c = PLJ110RenderCaps2 { abi: 2, bytes: 64, ..Default::default() };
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
            v1::OP_IMPORT_HOST => {
                let Some(r) = rd::<v1::Allocation>(i, il) else { return BAD };
                if r.abi != 1 || r.bytes == 0 || r.bytes % 16384 != 0 || r.host_address == 0 || r.host_address % 16384 != 0 || r.flags == 0 {
                    return BAD;
                }
                m.next_handle += 1;
                let h = m.next_handle;
                m.buffers.insert(h, vec![0; r.bytes as usize]);
                m.flags.insert(h, r.flags);
                m.imports += 1;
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
                if core::mem::take(&mut m.fail_cache_once) {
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
                    m.indices.push(s.index);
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
                if op == v1::OP_FENCE_WAIT && r.timeout_ns == 0 {
                    m.polled_submissions.push(r.submission_id);
                    if r.submission_id > m.completed {
                        return v1::KIO_RETURN_TIMEOUT;
                    }
                    let c = v1::Completion { abi: 1, group: r.group, submission_id: r.submission_id, completed_id: r.submission_id,
                        fault_status: u32::from(m.poll_fault), ..Default::default() };
                    return if wr(o, ol, c) { 0 } else { BAD };
                }
                let gate = m.wait_gate.clone();
                if let Some((entered, gate)) = gate {
                    drop(m);
                    entered.store(true, std::sync::atomic::Ordering::Release);
                    let (mu, cv) = &*gate;
                    let mut go = mu.lock().unwrap();
                    while !*go {
                        go = cv.wait(go).unwrap();
                    }
                    let mut m = mock_mu.lock().unwrap();
                    m.waited_submissions.push(r.submission_id);
                    m.completed = m.completed.max(r.submission_id);
                    let c = v1::Completion { abi: 1, group: r.group, submission_id: r.submission_id, completed_id: r.submission_id, ..Default::default() };
                    return if wr(o, ol, c) { 0 } else { BAD };
                }
                m.waited_submissions.push(r.submission_id);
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

fn ops(m: &'static Mutex<Mock>) -> PLJ110NmBackendOps {
    PLJ110NmBackendOps {
        abi: BACKEND_OPS_ABI,
        reserved: 0,
        ctx: (m as *const Mutex<Mock>).cast_mut().cast(),
        call: Some(mock_call),
        map_cpu: Some(mock_map),
        unmap_cpu: Some(mock_unmap),
        close: Some(mock_close),
    }
}

pub(crate) fn open(mock: Mock) -> (&'static Mutex<Mock>, *mut PLJ110NmDevice) {
    let m: &'static Mutex<Mock> = Box::leak(Box::new(Mutex::new(mock)));
    let o = ops(m);
    let mut dev = core::ptr::null_mut();
    assert_eq!(unsafe { plj110nm_device_open(&o, core::ptr::null(), &mut dev) }, OK);
    (m, dev)
}

fn commit(dev: *mut PLJ110NmDevice, q: u32, rec: impl FnOnce(*mut PLJ110NmBatch)) -> (i32, PLJ110NmFenceToken) {
    let mut b = core::ptr::null_mut();
    assert_eq!(unsafe { plj110nm_batch_create(dev, q, &mut b) }, OK);
    rec(b);
    let mut t = PLJ110NmFenceToken::default();
    let r = unsafe { plj110nm_batch_commit(b, &mut t) };
    (r, t)
}

#[test]
fn empty_command_buffer_travels_the_real_submission_path() {
    for async_submit in [false, true] {
        let (m, dev) = open(Mock { async_submit, ..Default::default() });
        let mut info = PLJ110NmDeviceInfo::default();
        assert_eq!(unsafe { plj110nm_device_info(dev, &mut info) }, OK);
        assert_eq!((info.kernel_abi, info.shader_cores, info.fence_wait_timeout_ms), (1, 10, 30_000));
        let mut q = 0;
        assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
        let (r, t) = commit(dev, q, |_| {});
        assert_eq!(r, OK);
        assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
        assert_eq!(unsafe { plj110nm_fence_status(dev, t) }, plj110nm_fence_status::COMPLETE);
        {
            let m = m.lock().unwrap();
            assert_eq!(m.streams, vec![vec![0u64]], "one NOP word reached the GPU");
            assert!(m.cache_ops.iter().any(|c| c.1 == v1::CACHE_CLEAN && c.3 == v1::CACHE_ATOM), "CS slot cleaned before submit");
        }
        unsafe { plj110nm_device_close(dev) };
        let m = m.lock().unwrap();
        assert!(m.closed && m.groups.is_empty() && m.mappings.is_empty() && m.buffers.is_empty(), "everything released");
    }
}

#[test]
fn many_queues_share_one_group() {
    let (m, dev) = open(Mock::default());
    let qs: Vec<u32> = (0..12).map(|_| { let mut q = 0; assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK); q }).collect();
    for &q in &qs {
        let (r, t) = commit(dev, q, |b| { plj110nm_batch_barrier(b, 8, 2); });
        assert_eq!(r, OK);
        assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    }
    assert_eq!(m.lock().unwrap().groups.len(), 1, "queues are not CSG slots");
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn event_wait_before_signal_holds_then_releases_in_queue_order() {
    let (m, dev) = open(Mock { async_submit: true, ..Default::default() });
    let (mut qa, mut qb) = (0, 0);
    unsafe { plj110nm_queue_create(dev, &mut qa); plj110nm_queue_create(dev, &mut qb) };
    let mut ev = 0;
    assert_eq!(unsafe { plj110nm_event_create(dev, 0, &mut ev) }, OK);
    let (r1, waiter) = commit(dev, qb, |b| { plj110nm_batch_wait_event(b, ev, 1); });
    assert_eq!(r1, OK);
    let (r2, behind) = commit(dev, qb, |_| {});
    assert_eq!(r2, OK);
    assert_eq!(unsafe { plj110nm_fence_status(dev, waiter) }, plj110nm_fence_status::PENDING);
    assert_eq!(unsafe { plj110nm_fence_status(dev, behind) }, plj110nm_fence_status::PENDING, "same queue stays in order");
    assert_eq!(unsafe { plj110nm_device_held_count(dev) }, 2);
    assert_eq!(m.lock().unwrap().streams.len(), 0);
    let (r3, signaller) = commit(dev, qa, |b| { plj110nm_batch_signal_event(b, ev, 1); });
    assert_eq!(r3, OK);
    assert_eq!(m.lock().unwrap().streams.len(), 3, "signal submitted, then both held buffers");
    for t in [signaller, waiter, behind] {
        assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    }
    let mut v = 0;
    assert_eq!(unsafe { plj110nm_event_value(dev, ev, &mut v) }, OK);
    assert_eq!(v, 1, "signal published at completion");
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn cpu_signal_releases_shared_event_wait() {
    let (m, dev) = open(Mock::default());
    let mut q = 0;
    unsafe { plj110nm_queue_create(dev, &mut q) };
    let mut ev = 0;
    unsafe { plj110nm_event_create(dev, 1, &mut ev) };
    let (_, t) = commit(dev, q, |b| { plj110nm_batch_wait_event(b, ev, 5); });
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 1) }, ERR_TIMEOUT, "bounded wait");
    assert_eq!(unsafe { plj110nm_event_signal(dev, ev, 5) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    assert_eq!(m.lock().unwrap().streams.len(), 1);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn draws_are_refused_not_dropped_and_ranges_are_maintained() {
    let (m, dev) = open(Mock::default());
    let mut q = 0;
    unsafe { plj110nm_queue_create(dev, &mut q) };
    let (r, _) = commit(dev, q, |b| {
        assert_eq!(plj110nm_batch_begin_pass(b, plj110nm_opcode::DRAW), ERR_INVALID_ARG);
    });
    assert_eq!(r, ERR_PLAN, "a batch whose recording failed is refused at commit");
    let ring = 1; // first allocation of the device
    let (r, t) = commit(dev, q, |b| {
        assert_eq!(plj110nm_batch_add_range(b, PLJ110NmPhysRange { bo_handle: ring, op: plj110nm_range_op::CLEAN, offset: 100, bytes: 10 }), OK);
    });
    assert_eq!(r, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    assert!(m.lock().unwrap().cache_ops.iter().any(|c| *c == (ring, v1::CACHE_CLEAN, 0, 256)), "range rounded to cache atoms");
    let mut buf = [0 as c_char; 128];
    unsafe { plj110nm_device_copy_last_error(dev, buf.as_mut_ptr(), 128) };
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn submit_failure_poisons_the_device() {
    let (m, dev) = open(Mock::default());
    let mut q = 0;
    unsafe { plj110nm_queue_create(dev, &mut q) };
    m.lock().unwrap().fail_submit = true;
    let (r, _) = commit(dev, q, |_| {});
    assert_eq!(r, ERR_BACKEND);
    m.lock().unwrap().fail_submit = false;
    let (r, _) = commit(dev, q, |_| {});
    assert_eq!(r, ERR_LOST, "no retry after an uncertain submission");
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn ring_slots_recycle_after_completion() {
    let (m, dev) = open(Mock { async_submit: true, ..Default::default() });
    let mut q = 0;
    unsafe { plj110nm_queue_create(dev, &mut q) };
    let mut last = PLJ110NmFenceToken::default();
    for _ in 0..200 {
        let (r, t) = commit(dev, q, |_| {});
        assert_eq!(r, OK);
        last = t;
    }
    assert_eq!(unsafe { plj110nm_fence_wait(dev, last, 0) }, OK);
    assert_eq!(m.lock().unwrap().streams.len(), 200);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn v2_kernel_is_detected_and_bad_caps_refused() {
    let (_, dev) = open(Mock { v2: true, ..Default::default() });
    let mut info = PLJ110NmDeviceInfo::default();
    unsafe { plj110nm_device_info(dev, &mut info) };
    assert_eq!(info.kernel_abi, 2);
    unsafe { plj110nm_device_close(dev) };
    let bad = PLJ110NmBackendOps { abi: 9, ..ops(Box::leak(Box::new(Mutex::new(Mock::default())))) };
    let mut d = core::ptr::null_mut();
    assert_eq!(unsafe { plj110nm_device_open(&bad, core::ptr::null(), &mut d) }, ERR_INVALID_ARG);
    let env = c"7";
    assert_eq!(unsafe { plj110nm_fence_wait_timeout_ms(env.as_ptr()) }, 1000);
}


// ---------------------------------------------------------------- Phase 2 resources

fn tok(id: u64) -> PLJ110NmResourceToken {
    PLJ110NmResourceToken { id, generation: 0, kind: plj110nm_resource_kind::BUFFER, flags: 0 }
}
pub(crate) fn stats(dev: *mut PLJ110NmDevice) -> PLJ110NmMemoryStats {
    let mut s = PLJ110NmMemoryStats::default();
    assert_eq!(unsafe { plj110nm_device_memory_stats(dev, &mut s) }, OK);
    s
}

#[test]
fn index_buffer_tail_is_mapped_but_not_exposed() {
    let (m, dev) = open(Mock::default());
    let mut info = PLJ110NmResourceInfo::default();
    let mut first = None;
    for _ in 0..2 {
        assert_eq!(unsafe { plj110nm_buffer_create(dev, 0x40000, &mut info) }, OK);
        assert_eq!(info.bytes, 0x40000);
        assert!(m.lock().unwrap().mappings.contains(&(info.bo_handle, 0, info.gpu_va, 0x44000)));
        assert_eq!(*first.get_or_insert(info.bo_handle), info.bo_handle);
        assert_eq!(unsafe { plj110nm_resource_release(dev, info.id) }, OK);
    }
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn buffers_slab_pool_and_deferred_release() {
    let (m, dev) = open(Mock { async_submit: true, ..Default::default() });
    let mut q = 0;
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    let (mut a, mut b, mut big) = (PLJ110NmResourceInfo::default(), PLJ110NmResourceInfo::default(), PLJ110NmResourceInfo::default());
    assert_eq!(unsafe { plj110nm_buffer_create(dev, 100, &mut a) }, OK);
    assert_eq!(unsafe { plj110nm_buffer_create(dev, 300, &mut b) }, OK);
    assert_eq!(a.bo_handle, b.bo_handle, "small buffers share one slab mapping");
    assert_eq!(b.offset - a.offset, 256, "cache-atom isolated");
    assert_eq!(unsafe { *(a.cpu as *const u8) }, 0, "zero-filled");
    assert_eq!(unsafe { plj110nm_buffer_create(dev, 100_000, &mut big) }, OK);
    assert_eq!(big.gpu_va % 65536, 0);
    let first_handle = big.bo_handle;
    // GPU use in flight, then release: memory must not come back yet.
    let (r, t) = commit(dev, q, |bt| assert_eq!(plj110nm_batch_use_resource(bt, tok(big.id), plj110nm_access::WRITE, 0), OK));
    assert_eq!(r, OK);
    assert_eq!(unsafe { plj110nm_resource_release(dev, big.id) }, OK);
    assert_eq!(stats(dev).retired_pending, 1);
    assert_eq!(unsafe { plj110nm_buffer_create(dev, 100_000, &mut big) }, OK);
    assert_ne!(big.bo_handle, first_handle, "in-flight BO not reused");
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    let s = stats(dev);
    assert_eq!((s.retired_pending, s.pool_parked_bytes), (0, 131072), "completed release parks the BO");
    let mut again = PLJ110NmResourceInfo::default();
    unsafe { core::ptr::write_bytes(big.cpu as *mut u8, 7, 16) };
    assert_eq!(unsafe { plj110nm_buffer_create(dev, 120_000, &mut again) }, OK);
    assert_eq!(again.bo_handle, first_handle, "pool hit");
    assert_eq!(unsafe { *(again.cpu as *const u8) }, 0, "recycled memory is cleared");
    // A batch naming a released resource is refused.
    assert_eq!(unsafe { plj110nm_resource_release(dev, a.id) }, OK);
    let (r, _) = commit(dev, q, |bt| assert_eq!(plj110nm_batch_use_resource(bt, tok(a.id), plj110nm_access::READ, 0), OK));
    assert_eq!(r, ERR_INVALID_ARG);
    unsafe { plj110nm_device_close(dev) };
    let m = m.lock().unwrap();
    assert!(m.mappings.is_empty() && m.buffers.is_empty(), "close returns every BO and mapping");
}

#[test]
fn did_modify_ranges_are_cleaned_at_commit() {
    let (m, dev) = open(Mock::default());
    let mut q = 0;
    unsafe { plj110nm_queue_create(dev, &mut q) };
    let mut big = PLJ110NmResourceInfo::default();
    assert_eq!(unsafe { plj110nm_buffer_create(dev, 1 << 20, &mut big) }, OK);
    m.lock().unwrap().cache_ops.clear();
    assert_eq!(unsafe { plj110nm_resource_did_modify(dev, big.id, 10, 20) }, OK);
    assert_eq!(unsafe { plj110nm_resource_did_modify(dev, big.id, 4000, 200) }, OK);
    assert_eq!(unsafe { plj110nm_resource_did_modify(dev, big.id, 1 << 20, 1) }, ERR_INVALID_ARG);
    let (r, _) = commit(dev, q, |_| {});
    assert_eq!(r, OK);
    let ops: Vec<_> = m.lock().unwrap().cache_ops.iter().filter(|c| c.0 == big.bo_handle).copied().collect();
    assert_eq!(ops, vec![(big.bo_handle, 1, 0, 256), (big.bo_handle, 1, 3840, 512)]);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn automatic_heap_reuses_released_prefix_for_second_large_texture() {
    // r92 observed (capacity, used, largest aligned hole, request). The trace has no ownership
    // or order information; model one matching history: a transient prefix before a live texture.
    for (size, busy, largest, request) in [
        (393_216, 188_416, 176_128, 188_416),
        (65_536, 28_672, 20_480, 28_672),
        (28_311_552, 14_327_808, 9_887_744, 13_914_112),
    ] {
        let (_m, dev) = open(Mock { async_submit: true, ..Default::default() });
        let mut q = 0;
        let mut heap = PLJ110NmResourceInfo::default();
        assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
        assert_eq!(unsafe { plj110nm_heap_create(dev, size, 0, &mut heap) }, OK);
        let alloc = |bytes, out: &mut PLJ110NmResourceInfo| unsafe {
            plj110nm_heap_alloc(dev, heap.id, bytes, 4096, u64::MAX, plj110nm_resource_kind::TEXTURE, out)
        };
        let (mut prefix, mut live, mut next) = (PLJ110NmResourceInfo::default(), PLJ110NmResourceInfo::default(), PLJ110NmResourceInfo::default());
        let prefix_bytes = size - busy - largest;
        assert!(prefix_bytes.max(largest) < request && size - busy >= request);
        assert_eq!(alloc(prefix_bytes, &mut prefix), OK);
        assert_eq!(alloc(busy, &mut live), OK);
        let (r, fence) = commit(dev, q, |b| assert_eq!(plj110nm_batch_use_resource(b, tok(prefix.id), plj110nm_access::WRITE, 0), OK));
        assert_eq!(r, OK);
        assert_eq!(unsafe { plj110nm_resource_release(dev, prefix.id) }, OK);
        assert_ne!(alloc(request, &mut next), OK, "pending prefix must remain unavailable");
        assert_eq!(unsafe { plj110nm_fence_wait(dev, fence, 0) }, OK);
        let mut usage = [0u64; 3];
        assert_eq!(unsafe { plj110nm_heap_usage(dev, heap.id, 4096, &mut usage) }, OK);
        assert_eq!(usage, [busy, size, size - busy], "release should expose one span");
        assert_eq!(alloc(request, &mut next), OK);
        assert_eq!((next.bo_handle, live.bo_handle), (heap.bo_handle, heap.bo_handle));
        assert!(next.offset + request <= live.offset && live.offset + busy <= size);
        for id in [live.id, next.id, heap.id] {
            assert_eq!(unsafe { plj110nm_resource_release(dev, id) }, OK);
        }
        unsafe { plj110nm_device_close(dev) };
    }
}

#[test]
fn fullscreen_heap_reuse_waits_for_completion() {
    let (_m, dev) = open(Mock { async_submit: true, ..Default::default() });
    let mut q = 0;
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    let (mut heap, mut frame, mut next) = (PLJ110NmResourceInfo::default(), PLJ110NmResourceInfo::default(), PLJ110NmResourceInfo::default());
    assert_eq!(unsafe { plj110nm_heap_create(dev, 26_214_400, 0, &mut heap) }, OK);
    let allocate = |out: &mut PLJ110NmResourceInfo| unsafe {
        plj110nm_heap_alloc(dev, heap.id, 12_763_136, 4096, u64::MAX, plj110nm_resource_kind::TEXTURE, out)
    };
    let mut other = PLJ110NmResourceInfo::default();
    assert_eq!(allocate(&mut frame), OK);
    assert_eq!(allocate(&mut other), OK);
    let (r, fence) = commit(dev, q, |b| assert_eq!(plj110nm_batch_use_resource(b, tok(frame.id), plj110nm_access::WRITE, 0), OK));
    assert_eq!(r, OK);
    assert_eq!(unsafe { plj110nm_resource_release(dev, frame.id) }, OK);
    assert_eq!(stats(dev).retired_pending, 1);
    assert_ne!(allocate(&mut next), OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, fence, 0) }, OK);
    assert_eq!(allocate(&mut next), OK);
    assert_eq!(next.gpu_va, frame.gpu_va);
    assert_eq!(next.bo_handle, heap.bo_handle);
    for id in [next.id, other.id, heap.id] {
        assert_eq!(unsafe { plj110nm_resource_release(dev, id) }, OK);
    }
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn automatic_heap_pressure_recovers_completed_retirement_before_waiter() {
    // r2103 Settings return: 27 MiB heap, 388 KiB free, 6.64 MiB request.
    // The device log does NOT identify its owners; model a 7 MiB transient
    // whose GPU fence completes before the frontend's waiter observes it.
    const SIZE: u64 = 28_311_552;
    const USED: u64 = 27_914_240;
    const TRANSIENT: u64 = 7 << 20;
    const NEWER: u64 = 1 << 20;
    const REQUEST: u64 = 6_963_200;
    let (mock, dev) = open(Mock { async_submit: true, ..Default::default() });
    let mut q = 0;
    let (mut heap, mut live, mut old, mut next) = (PLJ110NmResourceInfo::default(), PLJ110NmResourceInfo::default(), PLJ110NmResourceInfo::default(), PLJ110NmResourceInfo::default());
    let mut newer = PLJ110NmResourceInfo::default();
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    assert_eq!(unsafe { plj110nm_heap_create(dev, SIZE, 0, &mut heap) }, OK);
    let alloc = |bytes, out: &mut PLJ110NmResourceInfo| unsafe {
        plj110nm_heap_alloc(dev, heap.id, bytes, 4096, u64::MAX, plj110nm_resource_kind::TEXTURE, out)
    };
    assert_eq!(alloc(USED - TRANSIENT - NEWER, &mut live), OK);
    assert_eq!(alloc(TRANSIENT, &mut old), OK);
    assert_eq!(alloc(NEWER, &mut newer), OK);
    let mut usage = [0; 3];
    assert_eq!(unsafe { plj110nm_heap_usage(dev, heap.id, 4096, &mut usage) }, OK);
    assert_eq!(usage, [USED, SIZE, SIZE - USED]);
    let (r, fence) = commit(dev, q, |b| assert_eq!(plj110nm_batch_use_resource(b, tok(old.id), plj110nm_access::WRITE, 0), OK));
    assert_eq!(r, OK);
    let (r, later) = commit(dev, q, |b| assert_eq!(plj110nm_batch_use_resource(b, tok(newer.id), plj110nm_access::WRITE, 0), OK));
    assert_eq!(r, OK);
    assert_eq!(alloc(REQUEST, &mut next), ERR_NO_MEMORY, "a live object is not reclaimable");
    assert!(mock.lock().unwrap().polled_submissions.is_empty());
    assert_eq!(unsafe { plj110nm_resource_release(dev, old.id) }, OK);
    assert_eq!(unsafe { plj110nm_resource_release(dev, newer.id) }, OK);
    assert_eq!(alloc(REQUEST, &mut next), ERR_NO_MEMORY, "in-flight bytes must stay owned");
    assert_eq!(stats(dev).retired_pending, 2);
    {
        let mut m = mock.lock().unwrap();
        m.completed = 1; // kernel observes the work stop, not necessarily successfully
        m.poll_fault = true;
    }
    assert_eq!(alloc(REQUEST, &mut next), ERR_NO_MEMORY, "a completion record with a fault does not free storage");
    assert_eq!(stats(dev).retired_pending, 2);
    mock.lock().unwrap().poll_fault = false; // isolate the successful completion case
    assert_eq!(alloc(REQUEST, &mut next), OK, "confirmed completion makes the same heap usable");
    assert_eq!((next.bo_handle, next.offset), (heap.bo_handle, old.offset));
    assert_eq!(unsafe { plj110nm_fence_status(dev, fence) }, plj110nm_fence_status::COMPLETE);
    assert_eq!(unsafe { plj110nm_fence_status(dev, later) }, plj110nm_fence_status::PENDING);
    assert_eq!(stats(dev).retired_pending, 1);
    let m = mock.lock().unwrap();
    assert_eq!(m.polled_submissions, [2, 1, 2, 1, 2, 1]);
    assert!(m.waited_submissions.is_empty(), "allocation may poll, never wait for GPU work");
    drop(m);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, later, 0) }, OK);
    for id in [next.id, live.id, heap.id] {
        assert_eq!(unsafe { plj110nm_resource_release(dev, id) }, OK);
    }
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn heaps_alias_and_outlive_their_resources() {
    let (_m, dev) = open(Mock::default());
    let mut h = PLJ110NmResourceInfo::default();
    assert_eq!(unsafe { plj110nm_heap_create(dev, 1 << 20, 0, &mut h) }, OK);
    let (mut a, mut b) = (PLJ110NmResourceInfo::default(), PLJ110NmResourceInfo::default());
    assert_eq!(unsafe { plj110nm_heap_alloc(dev, h.id, 65536, 4096, u64::MAX, plj110nm_resource_kind::BUFFER, &mut a) }, OK);
    assert_eq!(a.bo_handle, h.bo_handle);
    assert_eq!(a.gpu_va, h.gpu_va + a.offset);
    assert_eq!(unsafe { plj110nm_resource_make_aliasable(dev, a.id) }, OK);
    let mut flag = 0;
    assert_eq!(unsafe { plj110nm_resource_is_aliasable(dev, a.id, &mut flag) }, OK);
    assert_eq!(flag, 1);
    assert_eq!(unsafe { plj110nm_heap_alloc(dev, h.id, 65536, 4096, u64::MAX, plj110nm_resource_kind::TEXTURE, &mut b) }, OK);
    assert_eq!(b.offset, a.offset, "aliasable memory reused");
    let mut u = [0u64; 3];
    assert_eq!(unsafe { plj110nm_heap_usage(dev, h.id, 4096, &mut u) }, OK);
    assert_eq!(u[0], 65536);
    let before = stats(dev).kernel_bos;
    assert_eq!(unsafe { plj110nm_resource_release(dev, h.id) }, OK);
    assert_eq!(stats(dev).kernel_bos, before, "heap stays while suballocations live");
    unsafe { plj110nm_resource_release(dev, a.id) };
    unsafe { plj110nm_resource_release(dev, b.id) };
    let mut c = PLJ110NmResourceInfo::default();
    unsafe { plj110nm_buffer_create(dev, 16, &mut c) }; // any call that reaps
    unsafe { plj110nm_resource_release(dev, c.id) };
    let s = stats(dev);
    assert_eq!((s.kernel_bos, s.slabs), (1, 1), "heap BO released after its last suballocation; only the slab of c is left");
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn purgeable_empty_rebacks_at_the_same_va() {
    let (_m, dev) = open(Mock::default());
    let mut b = PLJ110NmResourceInfo::default();
    assert_eq!(unsafe { plj110nm_buffer_create(dev, 65536, &mut b) }, OK);
    let mut old = 0;
    assert_eq!(unsafe { plj110nm_resource_set_purgeable(dev, b.id, 3, &mut old) }, OK);
    assert_eq!(old, 2);
    let mut freed = 0;
    assert_eq!(unsafe { plj110nm_device_trim(dev, 1, &mut freed) }, OK);
    assert!(freed >= 65536);
    let mut i = PLJ110NmResourceInfo::default();
    assert_eq!(unsafe { plj110nm_resource_info(dev, b.id, &mut i) }, OK);
    assert!(i.cpu.is_null() && i.purgeable == 4);
    assert_eq!(unsafe { plj110nm_resource_set_purgeable(dev, b.id, 2, &mut old) }, OK);
    assert_eq!(old, 4, "contents were discarded");
    assert_eq!(unsafe { plj110nm_resource_info(dev, b.id, &mut i) }, OK);
    assert_eq!(i.gpu_va, b.gpu_va);
    assert!(!i.cpu.is_null());
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn failed_commit_quarantines_its_resources() {
    let (m, dev) = open(Mock::default());
    let mut q = 0;
    unsafe { plj110nm_queue_create(dev, &mut q) };
    let mut b = PLJ110NmResourceInfo::default();
    unsafe { plj110nm_buffer_create(dev, 65536, &mut b) };
    m.lock().unwrap().fail_submit = true;
    let (r, _) = commit(dev, q, |bt| assert_eq!(plj110nm_batch_use_resource(bt, tok(b.id), plj110nm_access::WRITE, 0), OK));
    assert_ne!(r, OK);
    unsafe { plj110nm_resource_release(dev, b.id) };
    assert!(stats(dev).quarantined >= 1);
    let handle = b.bo_handle;
    unsafe { plj110nm_device_close(dev) };
    assert!(m.lock().unwrap().buffers.contains_key(&handle), "uncertain memory is never released");
}

#[test]
fn residency_sets_extend_lifetime_through_the_queue() {
    let (_m, dev) = open(Mock { async_submit: true, ..Default::default() });
    let mut q = 0;
    unsafe { plj110nm_queue_create(dev, &mut q) };
    let mut b = PLJ110NmResourceInfo::default();
    unsafe { plj110nm_buffer_create(dev, 65536, &mut b) };
    let mut set = 0;
    assert_eq!(unsafe { plj110nm_residency_set_create(dev, &mut set) }, OK);
    let mut gen_ = 0;
    assert_eq!(unsafe { plj110nm_residency_set_op(dev, set, 1, b.id, &mut gen_) }, OK);
    assert_eq!(unsafe { plj110nm_residency_set_op(dev, set, 4, 0, &mut gen_) }, OK);
    assert_eq!(gen_, 1);
    let mut sz = [0u64; 2];
    assert_eq!(unsafe { plj110nm_residency_set_size(dev, set, &mut sz) }, OK);
    assert_eq!(sz, [1, 65536]);
    assert_eq!(unsafe { plj110nm_queue_residency_set(dev, q, set, 1) }, OK);
    let (r, t) = commit(dev, q, |_| {});
    assert_eq!(r, OK);
    unsafe { plj110nm_resource_release(dev, b.id) };
    assert_eq!(stats(dev).retired_pending, 1, "set member used by the in-flight commit");
    unsafe { plj110nm_fence_wait(dev, t, 0) };
    assert_eq!(stats(dev).retired_pending, 0);
    unsafe { plj110nm_residency_set_destroy(dev, set) };
    unsafe { plj110nm_device_close(dev) };
}

struct Pages(*mut u8, std::alloc::Layout);
impl Pages {
    fn new(bytes: usize) -> Self {
        let l = std::alloc::Layout::from_size_align(bytes, 16384).unwrap();
        Self(unsafe { std::alloc::alloc_zeroed(l) }, l)
    }
}
impl Drop for Pages {
    fn drop(&mut self) {
        unsafe { std::alloc::dealloc(self.0, self.1) }
    }
}

#[test]
fn iosurface_root_shadow_and_seed() {
    let (m, dev) = open(Mock { async_submit: true, ..Default::default() });
    let mut q = 0;
    unsafe { plj110nm_queue_create(dev, &mut q) };
    let mem = Pages::new(32768);
    // plane 0: aligned (zero-copy); plane 1: odd offset and stride (shadow)
    let planes = [
        PLJ110NmSurfacePlane { offset: 0, row_bytes: 256, width: 64, height: 16, bytes_per_element: 4, row_align: 64 },
        PLJ110NmSurfacePlane { offset: 4100, row_bytes: 100, width: 25, height: 8, bytes_per_element: 4, row_align: 64 },
    ];
    for y in 0..8 {
        for x in 0..100 {
            unsafe { *mem.0.add(4100 + y * 100 + x) = (y * 7 + x) as u8 };
        }
    }
    let mut imp = PLJ110NmSurfaceImport::default();
    assert_eq!(unsafe { plj110nm_iosurface_import(dev, 0, mem.0.cast(), 32768, planes.as_ptr(), 2, &mut imp) }, OK);
    assert_eq!(imp.root.cpu as *mut u8, mem.0, "root is the IOSurface's own pages");
    assert_eq!(imp.shadow_plane_mask, 0b10);
    assert_eq!(imp.plane_va[0], imp.root.gpu_va);
    assert_eq!(imp.plane_row_stride[1], 128);
    let mut copied = 0;
    assert_eq!(unsafe { plj110nm_iosurface_sync(dev, imp.root.id, 5, &mut copied) }, OK);
    assert_eq!(copied, 1);
    let sh = imp.shadow.cpu as *mut u8;
    assert_eq!(unsafe { *sh.add(128 * 3 + 9) }, (3 * 7 + 9) as u8);
    assert_eq!(unsafe { plj110nm_iosurface_sync(dev, imp.root.id, 5, &mut copied) }, OK);
    assert_eq!(copied, 0, "same seed: no copy");
    // GPU writes the shadow plane.
    let (r, t) = commit(dev, q, |bt| assert_eq!(plj110nm_batch_use_resource(bt, tok(imp.shadow.id), plj110nm_access::WRITE, 0), OK));
    assert_eq!(r, OK);
    unsafe { *sh.add(128 * 2) = 0xee };
    assert_eq!(unsafe { plj110nm_iosurface_writeback(dev, imp.root.id, &mut copied) }, ERR_TIMEOUT, "busy until the write completed");
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    m.lock().unwrap().fail_cache_once = true;
    assert_eq!(unsafe { plj110nm_iosurface_writeback(dev, imp.root.id, &mut copied) }, ERR_BACKEND);
    assert_ne!(unsafe { *mem.0.add(4100 + 200) }, 0xee, "failed invalidate did not copy stale bytes");
    assert_eq!(unsafe { plj110nm_iosurface_writeback(dev, imp.root.id, &mut copied) }, OK);
    assert_eq!(copied, 1);
    assert_eq!(unsafe { *mem.0.add(4100 + 200) }, 0xee);
    assert_eq!(unsafe { plj110nm_iosurface_writeback(dev, imp.root.id, &mut copied) }, OK);
    assert_eq!(copied, 0);
    unsafe { plj110nm_resource_release(dev, imp.root.id) };
    assert_eq!(stats(dev).live_resources, 0);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn texture_layout_and_ycbcr_exports() {
    let d = PLJ110NmTextureDesc { pixel_format: 80, width: 1256, height: 2760, depth: 1, layers: 1, levels: 1, samples: 1, layout: 0, row_stride: 0 };
    let mut o = core::mem::MaybeUninit::<PLJ110NmTextureLayout>::uninit();
    assert_eq!(unsafe { plj110nm_texture_layout(&d, o.as_mut_ptr()) }, OK);
    let o = unsafe { o.assume_init() };
    assert_eq!(o.level_row_stride[0], 5056, "1256*4 rounded to 64 B");
    let mut p = [PLJ110NmPlaneFormat::default(); 4];
    let mut n = 0;
    assert_eq!(unsafe { plj110nm_ycbcr_planes(0x3432_3076, 1920, 1080, p.as_mut_ptr(), &mut n) }, OK);
    assert_eq!((n, p[1].width, p[1].height, p[1].pixel_format), (2, 960, 540, 30));
    assert_eq!(unsafe { plj110nm_ycbcr_planes(1, 1, 1, p.as_mut_ptr(), &mut n) }, ERR_UNSUPPORTED);
}

#[test]
fn v2_kernel_imports_iosurface_roots_by_id_and_commits_residency() {
    let (m, dev) = open(Mock { v2: true, ..Default::default() });
    let mem = Pages::new(32768);
    let planes = [PLJ110NmSurfacePlane { offset: 0, row_bytes: 256, width: 64, height: 16, bytes_per_element: 4, row_align: 64 }];
    let mut imp = PLJ110NmSurfaceImport::default();
    assert_eq!(unsafe { plj110nm_iosurface_import(dev, 33, mem.0.cast(), 32768, planes.as_ptr(), 1, &mut imp) }, OK);
    {
        let g = m.lock().unwrap();
        assert_eq!((g.root_imports, g.imports), (1, 0), "v2 root import by surface id");
    }
    assert_eq!(unsafe { plj110nm_iosurface_import(dev, 34, mem.0.cast(), 32768, planes.as_ptr(), 1, &mut imp) }, OK);
    assert_eq!(m.lock().unwrap().imports, 1, "kernel refused the id: ImportHost fallback");
    let mut b = PLJ110NmResourceInfo::default();
    unsafe { plj110nm_buffer_create(dev, 65536, &mut b) };
    let mut set = 0;
    let mut gen_ = 0;
    unsafe { plj110nm_residency_set_create(dev, &mut set) };
    unsafe { plj110nm_residency_set_op(dev, set, 1, b.id, &mut gen_) };
    assert_eq!(unsafe { plj110nm_residency_set_op(dev, set, 4, 0, &mut gen_) }, OK);
    assert_eq!(m.lock().unwrap().residency_commits, 1);
    unsafe { plj110nm_device_close(dev) };
}

impl Mock {
    /// GPU mapping flags the mock recorded for a kernel BO handle.
    pub(crate) fn flags_of(&self, handle: u32) -> Option<u32> {
        self.flags.get(&handle).copied()
    }

    /// Number of live GPU mappings.
    pub(crate) fn mappings_len(&self) -> usize {
        self.mappings.len()
    }
}

#[test]
fn host_subrange_preserves_cpu_gpu_offsets_and_releases_full_pages() {
    let (m, dev) = open(Mock::default());
    let mut info = PLJ110NmResourceInfo::default();
    let mut q = 0;
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    for (delta, span) in [(0, 16384), (64, 16384), (4096, 16384), (8192, 32768)] {
        let ptr = (0x10000usize + delta) as *mut core::ffi::c_void;
        assert_eq!(unsafe { plj110nm_buffer_import_host(dev, ptr, 10752, &mut info) }, OK);
        assert_eq!(info.cpu, ptr);
        assert_eq!((info.bytes, info.offset), (10752, delta as u64));
        assert!(m.lock().unwrap().mappings.contains(&(info.bo_handle, 0, info.gpu_va - info.offset, span)));
        assert_eq!(unsafe { plj110nm_resource_did_modify(dev, info.id, 10752, 1) }, ERR_INVALID_ARG);
        assert_eq!(unsafe { plj110nm_resource_did_modify(dev, info.id, 5, 1) }, OK);
        assert_eq!(commit(dev, q, |_| {}).0, OK);
        assert!(m.lock().unwrap().cache_ops.contains(&(info.bo_handle, 1, info.offset & !255, 256)));
        assert_eq!(unsafe { plj110nm_resource_release(dev, info.id) }, OK);
        assert!(!m.lock().unwrap().buffers.contains_key(&info.bo_handle));
    }
    for (ptr, len) in [(0usize, 16), (65536, 0), (usize::MAX - 10, 16), (65536, u64::MAX)] {
        assert_eq!(unsafe { plj110nm_buffer_import_host(dev, ptr as *mut _, len, &mut info) }, ERR_INVALID_ARG);
    }
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn fence_wait_releases_device_lock_for_concurrent_work() {
    let entered = Arc::new(std::sync::atomic::AtomicBool::new(false));
    let gate = Arc::new((Mutex::new(false), std::sync::Condvar::new()));
    let mock = Mock {
        async_submit: true,
        wait_gate: Some((entered.clone(), gate.clone())),
        ..Mock::default()
    };
    let (_m, dev) = open(mock);
    let mut q = 0;
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    let (r1, tok1) = commit(dev, q, |_| {});
    assert_eq!(r1, OK);
    let dev_addr = dev as usize;
    let waiter = std::thread::spawn(move || unsafe { plj110nm_fence_wait(dev_addr as *mut PLJ110NmDevice, tok1, 5000) });
    while !entered.load(std::sync::atomic::Ordering::Acquire) {
        std::thread::yield_now();
    }
    let st = unsafe { plj110nm_fence_status(dev, tok1) };
    assert_eq!(st, plj110nm_fence_status::PENDING);
    let mut buf = PLJ110NmResourceInfo::default();
    assert_eq!(unsafe { plj110nm_buffer_create(dev, 4096, &mut buf) }, OK);
    assert_eq!(unsafe { plj110nm_resource_release(dev, buf.id) }, OK);
    let (r2, _tok2) = commit(dev, q, |_| {});
    assert_eq!(r2, OK);
    {
        let (mu, cv) = &*gate;
        *mu.lock().unwrap() = true;
        cv.notify_all();
    }
    assert_eq!(waiter.join().unwrap(), OK);
    unsafe { plj110nm_device_close(dev) };
}

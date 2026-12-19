// SPDX-License-Identifier: MIT
//! Phase 5 present / scan-out against a mock PLJ110Render: the v1 operations the device needs
//! plus v2 QUERY_CAPS2 (ext reply), ALLOC_SCANOUT, PRESENT_SCANOUT, RELEASE_SCANOUT and the
//! display timeline, with the kernel's rules (lease, bound submission <= queued, disabled context
//! refuses, release refused while mapped / on the panel).

use super::*;
use crate::present::*;
use crate::v1;
use std::collections::HashMap;
use std::ffi::c_void;
use std::sync::Mutex;

#[derive(Default)]
struct K {
    async_submit: bool,
    fail_submit: bool,
    scanout_off: bool,
    queue_full: bool,
    disabled: bool,
    buffers: HashMap<u32, u64>,
    scanouts: Vec<u32>,
    mappings: Vec<(u32, u64, u64)>,
    next_handle: u32,
    groups: u32,
    next_submission: u64,
    completed: u64,
    presents: Vec<PLJ110RenderPresentRequest>,
    fence: u64,
    shown: u32,
    flipped: u64,
}

unsafe fn rd<T: Copy>(p: *const c_void, n: usize) -> Option<T> {
    (n == core::mem::size_of::<T>() && !p.is_null()).then(|| unsafe { core::ptr::read_unaligned(p.cast::<T>()) })
}
unsafe fn wr<T: Copy>(p: *mut c_void, n: usize, v: T) -> i32 {
    if n != core::mem::size_of::<T>() || p.is_null() {
        return BAD;
    }
    unsafe { core::ptr::write_unaligned(p.cast::<T>(), v) };
    0
}
const BAD: i32 = v1::KIO_RETURN_BAD_ARGUMENT;
const BUSY: i32 = 0xe00002d5_u32 as i32;
const SLOT_BYTES: u64 = 5120 * 2784;

unsafe extern "C" fn call(ctx: *mut c_void, op: u32, i: *const c_void, il: usize, o: *mut c_void, ol: usize) -> i32 {
    let mut k = unsafe { &*(ctx as *const Mutex<K>) }.lock().unwrap();
    unsafe {
        match op {
            v1::OP_GET_CAPS => wr(o, ol, v1::Caps {
                abi: 1,
                bytes: 160,
                capabilities: v1::REQUIRED_CAPS | if k.async_submit { v1::CAP_ASYNC_SUBMIT } else { 0 },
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
            }),
            v1::OP_ALLOCATE => {
                let Some(r) = rd::<v1::Allocation>(i, il) else { return BAD };
                k.next_handle += 1;
                let h = k.next_handle;
                k.buffers.insert(h, r.bytes);
                wr(o, ol, v1::Buffer { abi: 1, handle: h, memory_type: h, flags: r.flags, bytes: r.bytes })
            }
            v1::OP_RELEASE => {
                let Some(r) = rd::<v1::Handle>(i, il) else { return BAD };
                if k.scanouts.contains(&r.handle) {
                    return 0xe00002e2_u32 as i32; // NotPermitted: RELEASE_SCANOUT only
                }
                if k.buffers.remove(&r.handle).is_some() { 0 } else { BAD }
            }
            v1::OP_MAP | v1::OP_UNMAP => {
                let Some(r) = rd::<v1::Mapping>(i, il) else { return BAD };
                let Some(&bytes) = k.buffers.get(&r.handle) else { return BAD };
                if r.abi != 1 || (r.gpu_address | r.bytes) % 4096 != 0 || r.bytes > bytes || r.gpu_address < 0x4000_0000 {
                    return BAD;
                }
                if op == v1::OP_UNMAP {
                    let n = k.mappings.len();
                    k.mappings.retain(|m| *m != (r.handle, r.gpu_address, r.bytes));
                    return if k.mappings.len() < n { 0 } else { BAD };
                }
                if k.mappings.iter().any(|m| r.gpu_address < m.1 + m.2 && m.1 < r.gpu_address + r.bytes) {
                    return BAD;
                }
                k.mappings.push((r.handle, r.gpu_address, r.bytes));
                0
            }
            v1::OP_CACHE => 0,
            v1::OP_CREATE_GROUP => {
                let Some(r) = rd::<v1::Group>(i, il) else { return BAD };
                k.groups += 1;
                wr(o, ol, v1::Group { handle: 100, ..r })
            }
            v1::OP_DESTROY_GROUP => 0,
            v1::OP_SUBMIT | v1::OP_SUBMIT_ASYNC => {
                let Some(r) = rd::<v1::Submission>(i, il) else { return BAD };
                if r.submission_id != k.next_submission + 1 {
                    return BAD;
                }
                k.next_submission = r.submission_id;
                if k.fail_submit {
                    k.disabled = true;
                    return v1::KIO_RETURN_NOT_READY;
                }
                let done = op == v1::OP_SUBMIT;
                if done {
                    k.completed = r.submission_id;
                }
                wr(o, ol, v1::Completion { abi: 1, group: r.group, submission_id: r.submission_id, completed_id: if done { r.submission_id } else { 0 }, ..Default::default() })
            }
            v1::OP_WAIT | v1::OP_FENCE_WAIT => {
                let Some(r) = rd::<v1::WaitRequest>(i, il) else { return BAD };
                k.completed = k.completed.max(r.submission_id);
                wr(o, ol, v1::Completion { abi: 1, group: r.group, submission_id: r.submission_id, completed_id: r.submission_id, ..Default::default() })
            }
            20 => {
                let base = PLJ110RenderCaps2 { abi: 2, bytes: 64, ..Default::default() };
                if ol == 96 {
                    let mut e = PLJ110RenderCaps2Ext { base, ..Default::default() };
                    e.base.bytes = 96;
                    if !k.scanout_off {
                        (e.scanout_count, e.scanout_width, e.scanout_height, e.scanout_stride, e.scanout_bytes, e.scanout_format, e.display_hz) = (2, 1256, 2760, 5120, SLOT_BYTES, 80, 120);
                    }
                    wr(o, ol, e)
                } else {
                    wr(o, ol, base)
                }
            }
            16 => {
                let Some(r) = rd::<PLJ110RenderScanoutRequest>(i, il) else { return BAD };
                if k.scanout_off {
                    return v1::KIO_RETURN_UNSUPPORTED;
                }
                if r.abi != 2 || r.pixel_format != 80 || r.width != 1256 || r.height != 2760 || r.layout != 0 {
                    return v1::KIO_RETURN_UNSUPPORTED;
                }
                if k.scanouts.len() == 2 {
                    return v1::KIO_RETURN_NO_RESOURCES;
                }
                k.next_handle += 1;
                let h = k.next_handle;
                k.buffers.insert(h, SLOT_BYTES);
                k.scanouts.push(h);
                wr(o, ol, PLJ110RenderScanout { abi: 2, handle: h, stride_bytes: 5120, layout: 0, bytes: SLOT_BYTES, seed: 0, slot: 4 - k.scanouts.len() as u32 })
            }
            21 => {
                let Some(r) = rd::<PLJ110RenderPresentRequest>(i, il) else { return BAD };
                let sub = if r.submission_id != 0 { r.submission_id } else { k.next_submission };
                if r.abi != 2 || !k.scanouts.contains(&r.scanout) || sub == 0 || sub > k.next_submission {
                    return BAD;
                }
                if k.disabled {
                    return v1::KIO_RETURN_NOT_READY;
                }
                let mut rep = PLJ110RenderPresentReply { abi: 2, bound_submission: sub, flipped: k.flipped, shown_scanout: k.shown, ..Default::default() };
                if k.queue_full {
                    return if wr(o, ol, rep) == 0 { v1::KIO_RETURN_NO_RESOURCES } else { BAD };
                }
                k.fence += 1;
                rep.display_fence = k.fence;
                rep.queued = k.fence;
                k.presents.push(PLJ110RenderPresentRequest { submission_id: sub, ..r });
                wr(o, ol, rep)
            }
            22 => {
                let Some(r) = rd::<PLJ110RenderScanoutRelease>(i, il) else { return BAD };
                if r.abi != 2 || !k.scanouts.contains(&r.handle) {
                    return BAD;
                }
                if k.mappings.iter().any(|m| m.0 == r.handle) || (k.shown == r.handle && k.scanouts.len() > 1) {
                    return BUSY;
                }
                k.scanouts.retain(|&h| h != r.handle);
                k.buffers.remove(&r.handle);
                0
            }
            18 => {
                let Some(r) = rd::<PLJ110RenderTimelineRequest>(i, il) else { return BAD };
                if r.timeline_id != 1 {
                    return v1::KIO_RETURN_UNSUPPORTED;
                }
                wr(o, ol, PLJ110RenderTimelineReply { abi: 2, timeline_id: 1, completed_value: k.flipped, gpu_timestamp: 4242, ..Default::default() })
            }
            _ => v1::KIO_RETURN_UNSUPPORTED,
        }
    }
}

static RING: Mutex<Vec<Box<[u8; 65536]>>> = Mutex::new(Vec::new());
unsafe extern "C" fn map(_: *mut c_void, _: u32, bytes: *mut u64) -> *mut c_void {
    let mut b = Box::new([0u8; 65536]);
    let p = b.as_mut_ptr().cast();
    RING.lock().unwrap().push(b);
    unsafe { *bytes = 65536 };
    p
}
unsafe extern "C" fn unmap(_: *mut c_void, _: u32, _: *mut c_void) -> i32 {
    0
}

fn open(k: K) -> (&'static Mutex<K>, *mut PLJ110NmDevice) {
    let m: &'static Mutex<K> = Box::leak(Box::new(Mutex::new(k)));
    let ops = PLJ110NmBackendOps { abi: BACKEND_OPS_ABI, reserved: 0, ctx: (m as *const Mutex<K>).cast_mut().cast(), call: Some(call), map_cpu: Some(map), unmap_cpu: Some(unmap), close: None };
    let mut dev = core::ptr::null_mut();
    assert_eq!(unsafe { plj110nm_device_open(&ops, core::ptr::null(), &mut dev) }, OK);
    (m, dev)
}

fn commit(dev: *mut PLJ110NmDevice, q: u32, wait: Option<(u32, u64)>) -> (i32, PLJ110NmFenceToken) {
    let mut b = core::ptr::null_mut();
    assert_eq!(unsafe { plj110nm_batch_create(dev, q, &mut b) }, OK);
    if let Some((e, v)) = wait {
        assert_eq!(plj110nm_batch_wait_event(b, e, v), OK);
    }
    let mut t = PLJ110NmFenceToken::default();
    let r = unsafe { plj110nm_batch_commit(b, &mut t) };
    (r, t)
}

fn scanout(dev: *mut PLJ110NmDevice) -> PLJ110NmScanoutInfo {
    let mut s = PLJ110NmScanoutInfo::default();
    assert_eq!(unsafe { plj110nm_scanout_create(dev, 80, 1256, 2760, &mut s) }, OK);
    s
}

fn payload(s: &PLJ110NmScanoutInfo, id: u64) -> PLJ110NmPresentPayload {
    PLJ110NmPresentPayload { scanout: s.id, present_id: id, ..Default::default() }
}

fn stats(dev: *mut PLJ110NmDevice) -> PLJ110NmPresentStats {
    let mut st = PLJ110NmPresentStats::default();
    assert_eq!(unsafe { plj110nm_present_stats(dev, &mut st) }, OK);
    st
}

#[test]
fn caps_and_scanout_lifecycle() {
    let (k, dev) = open(K::default());
    let mut c = PLJ110NmPresentCaps::default();
    assert_eq!(unsafe { plj110nm_present_caps(dev, &mut c) }, OK);
    assert_eq!((c.scanout_count, c.width, c.height, c.stride, c.pixel_format, c.afbc_scanout, c.cpu_copy), (2, 1256, 2760, 5120, 80, 0, 0));
    let mut s = PLJ110NmScanoutInfo::default();
    assert_eq!(unsafe { plj110nm_scanout_create(dev, 70, 1256, 2760, &mut s) }, ERR_UNSUPPORTED, "RGBA8 is resolved, never scanned out");
    let a = scanout(dev);
    let b = scanout(dev);
    assert!(a.id & SCANOUT_ID_BIT != 0 && a.gpu_va >= 0x4000_0000 && a.gpu_va % (2 << 20) == 0 && a.bytes == SLOT_BYTES && a.stride == 5120);
    assert_eq!(unsafe { plj110nm_scanout_create(dev, 80, 1256, 2760, &mut s) }, ERR_NO_MEMORY, "two LK slots");
    {
        let k = k.lock().unwrap();
        assert!(k.mappings.iter().any(|m| m.0 == a.kernel_handle && m.1 == a.gpu_va) && k.mappings.iter().any(|m| m.0 == b.kernel_handle));
    }
    let d = present::device(dev).unwrap();
    assert_eq!(present::scanout_target(&d, a.id).map(|t| (t.gpu_va, t.stride, t.width)), Some((a.gpu_va, 5120, 1256)));
    assert_eq!(present::scanout_target(&d, 5), None);
    // b on the panel while a exists: unmapped now, released by a later pump once it is replaced
    k.lock().unwrap().shown = b.kernel_handle;
    assert_eq!(unsafe { plj110nm_scanout_destroy(dev, b.id) }, 0);
    assert_eq!(present::scanout_target(&d, b.id), None);
    assert!(!k.lock().unwrap().mappings.iter().any(|m| m.0 == b.kernel_handle), "unmapped at once");
    k.lock().unwrap().shown = a.kernel_handle;
    assert_eq!(unsafe { plj110nm_present_pump(dev) }, 0);
    assert!(!k.lock().unwrap().scanouts.contains(&b.kernel_handle), "released once replaced");
    assert_eq!(unsafe { plj110nm_scanout_destroy(dev, a.id) }, 1, "last one may leave the panel");
    assert_eq!(unsafe { plj110nm_scanout_destroy(dev, a.id) }, ERR_INVALID_ARG);
    unsafe { plj110nm_present_detach(dev) };
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn classification() {
    let t = PLJ110NmScanoutInfo { width: 1256, height: 2760, ..Default::default() };
    let src = |fmt, w, h, samples, flags| PLJ110NmPresentSource { pixel_format: fmt, width: w, height: h, layout: 0, sample_count: samples, flags, resource: 0 };
    assert_eq!(classify_source(false, Some(&t), &src(80, 1256, 2760, 1, SOURCE_IS_SCANOUT)), PATH_ZERO_COPY);
    assert_eq!(classify_source(false, Some(&t), &src(81, 1256, 2760, 1, SOURCE_IS_SCANOUT)), PATH_ZERO_COPY);
    assert_eq!(classify_source(false, Some(&t), &src(80, 1256, 2760, 1, 0)), PATH_RESOLVE, "a private BGRA8 texture is copied");
    assert_eq!(classify_source(false, Some(&t), &src(70, 1256, 2760, 1, 0)), PATH_RESOLVE);
    assert_eq!(classify_source(false, Some(&t), &src(115, 1256, 2760, 1, 0)), PATH_RESOLVE, "RGBA16F");
    assert_eq!(classify_source(false, Some(&t), &src(80, 1242, 2760, 1, 0)), PATH_RESOLVE, "narrower drawable resolves 1:1, never stretched");
    assert_eq!(classify_source(false, Some(&t), &src(80, 1254, 2760, 1, 0)), PATH_RESOLVE, "canvas-width drawable resolves 1:1");
    assert_eq!(classify_source(false, Some(&t), &src(80, 1256, 2700, 1, 0)), PATH_RESOLVE, "shorter source resolves 1:1");
    assert_eq!(classify_source(false, Some(&t), &src(80, 1257, 2760, 1, 0)), PATH_REFUSE, "wider than the scan-out would crop");
    assert_eq!(classify_source(false, Some(&t), &src(80, 1256, 2761, 1, 0)), PATH_REFUSE, "taller than the scan-out would crop");
    assert_eq!(classify_source(false, Some(&t), &src(80, 0, 2760, 1, 0)), PATH_REFUSE, "empty source");
    assert_eq!(classify_source(false, Some(&t), &src(80, 1256, 2760, 4, 0)), PATH_REFUSE, "single-sample policy: resolve in the pass");
    assert_eq!(classify_source(false, Some(&t), &src(130, 1256, 2760, 1, 0)), PATH_REFUSE, "BC1");
    assert_eq!(classify_source(false, Some(&t), &src(80, 1256, 2760, 1, SOURCE_IS_SCANOUT | 0)), PATH_ZERO_COPY);
    assert_eq!(classify_source(true, Some(&t), &src(80, 1256, 2760, 1, SOURCE_IS_SCANOUT)), PATH_CPU_COPY, "plj110_present_cpu_copy=1");
    assert_eq!(classify_source(false, None, &src(80, 1256, 2760, 1, 0)), PATH_CPU_COPY, "no kernel scan-out");
}

#[test]
fn smaller_drawable_allocates_panel_scanout_and_resolves() {
    // The desktop drawable is narrower than the panel; ALLOC_SCANOUT only
    // accepts the panel extent, so scanout_create must ask the kernel for
    // 1256x2760 and report that geometry, not the requested 1242x2760.
    let (k, dev) = open(K::default());
    let mut si = PLJ110NmScanoutInfo::default();
    assert_eq!(unsafe { plj110nm_scanout_create(dev, 80, 1242, 2760, &mut si) }, OK);
    assert_eq!((si.width, si.height, si.stride), (1256, 2760, 5120), "panel geometry, not drawable geometry");
    let src = PLJ110NmPresentSource { pixel_format: 80, width: 1242, height: 2760, sample_count: 1, ..Default::default() };
    let mut path = 9;
    assert_eq!(unsafe { plj110nm_present_classify(dev, si.id, &src, &mut path) }, OK);
    assert_eq!(path, PATH_RESOLVE, "GPU resolve instead of the CPU full-screen copy");
    // Larger than the panel is refused before the kernel is asked.
    assert_eq!(unsafe { plj110nm_scanout_create(dev, 80, 1257, 2760, &mut si) }, ERR_UNSUPPORTED);
    assert_eq!(k.lock().unwrap().scanouts.len(), 1, "only the panel scan-out was allocated");
    unsafe { plj110nm_present_detach(dev) };
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn display_fence_is_published_when_queued_not_when_complete() {
    let (k, dev) = open(K { async_submit: true, ..Default::default() });
    let mut q = 0;
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    let s = scanout(dev);
    let (r, t) = commit(dev, q, None);
    assert_eq!(r, OK);
    assert_eq!(unsafe { plj110nm_fence_status(dev, t) }, plj110nm_fence_status::PENDING, "GPU still running");
    let mut res = PLJ110NmPresentResult::default();
    assert_eq!(unsafe { plj110nm_present_queue(dev, &payload(&s, 1), t, PATH_ZERO_COPY, &mut res) }, OK);
    assert_eq!((res.status, res.display_fence), (STATUS_QUEUED, 1));
    let sub = k.lock().unwrap().next_submission;
    assert_eq!(res.bound_submission, sub, "bound to the frame's own kernel submission");
    assert_eq!(k.lock().unwrap().presents[0].submission_id, sub);
    // completed and retired commit: binds to the latest queued (never earlier than the frame)
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t, 0) }, OK);
    let (_, t2) = commit(dev, q, None);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t2, 0) }, OK);
    assert_eq!(unsafe { plj110nm_present_queue(dev, &payload(&s, 2), t2, PATH_RESOLVE, &mut res) }, OK);
    assert_eq!(res.status, STATUS_QUEUED);
    { let g = k.lock().unwrap(); assert_eq!(g.presents[1].submission_id, g.next_submission); }
    k.lock().unwrap().flipped = 2;
    let st = stats(dev);
    assert_eq!((st.zero_copy, st.resolved, st.queued, st.dropped_failed, st.display_fence, st.display_gpu_timestamp), (1, 1, 2, 0, 2, 4242));
    unsafe { plj110nm_present_detach(dev) };
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn failed_commit_never_presents() {
    let (k, dev) = open(K { async_submit: true, ..Default::default() });
    let mut q = 0;
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    let s = scanout(dev);
    k.lock().unwrap().fail_submit = true;
    let (r, t) = commit(dev, q, None);
    assert_ne!(r, OK);
    let mut res = PLJ110NmPresentResult::default();
    assert_eq!(unsafe { plj110nm_present_queue(dev, &payload(&s, 1), t, PATH_ZERO_COPY, &mut res) }, OK);
    assert_eq!(res.status, STATUS_DROPPED);
    assert!(k.lock().unwrap().presents.is_empty(), "the kernel never saw the frame");
    let st = stats(dev);
    assert_eq!((st.dropped_failed, st.queued, st.zero_copy), (1, 0, 0));
    unsafe { plj110nm_present_detach(dev) };
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn held_commit_defers_until_released_and_full_queue_retries() {
    let (k, dev) = open(K { async_submit: true, ..Default::default() });
    let mut q = 0;
    let mut ev = 0;
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    assert_eq!(unsafe { plj110nm_event_create(dev, 0, &mut ev) }, OK);
    let s = scanout(dev);
    let (r, t) = commit(dev, q, Some((ev, 1)));
    assert_eq!(r, OK);
    let mut res = PLJ110NmPresentResult::default();
    assert_eq!(unsafe { plj110nm_present_queue(dev, &payload(&s, 7), t, PATH_ZERO_COPY, &mut res) }, OK);
    assert_eq!(res.status, STATUS_DEFERRED, "nothing queued to the kernel yet: no display fence");
    assert!(k.lock().unwrap().presents.is_empty());
    assert_eq!(unsafe { plj110nm_present_pump(dev) }, 1);
    assert_eq!(unsafe { plj110nm_event_signal(dev, ev, 1) }, OK);
    k.lock().unwrap().queue_full = true;
    assert_eq!(unsafe { plj110nm_present_pump(dev) }, 1, "display queue full: still deferred, not dropped");
    k.lock().unwrap().queue_full = false;
    assert_eq!(unsafe { plj110nm_present_pump(dev) }, 0);
    let k2 = k.lock().unwrap();
    assert_eq!(k2.presents.len(), 1);
    assert_eq!(k2.presents[0].present_id, 7);
    assert_eq!(k2.presents[0].submission_id, k2.next_submission);
    drop(k2);
    let st = stats(dev);
    assert_eq!((st.deferred, st.queued, st.zero_copy), (1, 1, 1));
    unsafe { plj110nm_present_detach(dev) };
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn cpu_copy_fallback_and_refusals_are_counted() {
    let (k, dev) = open(K::default());
    let s = scanout(dev);
    let mut path = 9;
    let src = PLJ110NmPresentSource { pixel_format: 80, width: 1256, height: 2760, flags: SOURCE_IS_SCANOUT, sample_count: 1, ..Default::default() };
    assert_eq!(unsafe { plj110nm_present_classify(dev, s.id, &src, &mut path) }, OK);
    assert_eq!(path, PATH_ZERO_COPY);
    assert_eq!(unsafe { plj110nm_present_set_cpu_copy(dev, 1) }, OK);
    assert_eq!(unsafe { plj110nm_present_classify(dev, s.id, &src, &mut path) }, OK);
    assert_eq!(path, PATH_CPU_COPY);
    let mut c = PLJ110NmPresentCaps::default();
    assert_eq!(unsafe { plj110nm_present_caps(dev, &mut c) }, OK);
    assert_eq!(c.cpu_copy, 1);
    let mut si = PLJ110NmScanoutInfo::default();
    assert_eq!(unsafe { plj110nm_scanout_create(dev, 80, 1256, 2760, &mut si) }, ERR_UNSUPPORTED);
    let mut res = PLJ110NmPresentResult::default();
    let t = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_present_queue(dev, &payload(&s, 1), t, PATH_CPU_COPY, &mut res) }, OK);
    assert_eq!(res.status, STATUS_CPU_COPY);
    assert_eq!(unsafe { plj110nm_present_queue(dev, &payload(&s, 2), t, PATH_REFUSE, &mut res) }, OK);
    assert_eq!(res.status, STATUS_DROPPED);
    let st = stats(dev);
    assert_eq!((st.cpu_copied, st.dropped_refused, st.queued), (1, 1, 0));
    assert!(k.lock().unwrap().presents.is_empty());
    // kernel without scan-out (legacy line / plj110_present_cpu_copy in the kernel)
    let (_, dev2) = open(K { scanout_off: true, ..Default::default() });
    assert_eq!(unsafe { plj110nm_present_caps(dev2, &mut c) }, OK);
    assert_eq!(c.scanout_count, 0);
    assert_eq!(unsafe { plj110nm_scanout_create(dev2, 80, 1256, 2760, &mut si) }, ERR_UNSUPPORTED);
    unsafe { plj110nm_present_detach(dev) };
    unsafe { plj110nm_device_close(dev) };
    unsafe { plj110nm_present_detach(dev2) };
    unsafe { plj110nm_device_close(dev2) };
}

#[test]
fn cpu_copy_toggle_round_trip() {
    let (k, dev) = open(K { async_submit: true, ..Default::default() });
    let mut q = 0;
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    let s = scanout(dev);
    let src = PLJ110NmPresentSource { pixel_format: 80, width: 1256, height: 2760, flags: SOURCE_IS_SCANOUT, sample_count: 1, ..Default::default() };
    let mut path = 9;
    assert_eq!(unsafe { plj110nm_present_set_cpu_copy(dev, 1) }, OK);
    assert_eq!(unsafe { plj110nm_present_classify(dev, s.id, &src, &mut path) }, OK);
    assert_eq!(path, PATH_CPU_COPY, "boot token on: CPU-copy path");
    assert_eq!(unsafe { plj110nm_present_set_cpu_copy(dev, 0) }, OK);
    assert_eq!(unsafe { plj110nm_present_classify(dev, s.id, &src, &mut path) }, OK);
    assert_eq!(path, PATH_ZERO_COPY, "boot token off: zero copy again");
    let (r, t) = commit(dev, q, None);
    assert_eq!(r, OK);
    let mut res = PLJ110NmPresentResult::default();
    assert_eq!(unsafe { plj110nm_present_queue(dev, &payload(&s, 1), t, path, &mut res) }, OK);
    assert_eq!(res.status, STATUS_QUEUED);
    assert_eq!(stats(dev).queued, 1);
    assert_eq!(unsafe { plj110nm_present_set_cpu_copy(dev, 1) }, OK);
    assert_eq!(unsafe { plj110nm_present_queue(dev, &payload(&s, 2), t, PATH_CPU_COPY, &mut res) }, OK);
    assert_eq!(res.status, STATUS_CPU_COPY);
    let st = stats(dev);
    assert_eq!((st.zero_copy, st.cpu_copied, st.queued), (1, 1, 1));
    assert_eq!(k.lock().unwrap().presents.len(), 1, "the CPU-copy frame never reaches the kernel");
    unsafe { plj110nm_present_detach(dev) };
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn resolve_destination_is_the_scanout_view() {
    let (_k, dev) = open(K::default());
    let s = scanout(dev);
    let d = present::device(dev).unwrap();
    let v = present::scanout_image(&d, s.id).expect("scan-out view");
    assert_eq!(v.resource_va, s.gpu_va);
    assert_eq!((v.desc.texture.width, v.desc.texture.height, v.desc.pixel_format, v.desc.texture.row_stride), (1256, 2760, 80, 5120));
    assert!(present::scanout_image(&d, 5).is_none(), "not a scan-out id");
    assert!(present::scanout_image(&d, s.id + 1).is_none(), "unknown scan-out id");
    unsafe { plj110nm_present_detach(dev) };
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn resolve_is_queued_with_its_submission_and_dropped_when_it_fails() {
    let (k, dev) = open(K { async_submit: true, ..Default::default() });
    let mut q = 0;
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    let s = scanout(dev);
    let (r, t) = commit(dev, q, None);
    assert_eq!(r, OK);
    let mut res = PLJ110NmPresentResult::default();
    assert_eq!(unsafe { plj110nm_present_queue(dev, &payload(&s, 1), t, PATH_RESOLVE, &mut res) }, OK);
    assert_eq!((res.status, res.path), (STATUS_QUEUED, PATH_RESOLVE));
    {
        let g = k.lock().unwrap();
        assert_eq!(g.presents.len(), 1);
        assert_eq!(g.presents[0].submission_id, g.next_submission, "bound to the buffer that holds the copy");
    }
    assert_eq!(stats(dev).resolved, 1);
    // A failed submission: the copy never ran, so the present is dropped and never flips.
    k.lock().unwrap().fail_submit = true;
    let (r2, t2) = commit(dev, q, None);
    assert_ne!(r2, OK);
    assert_eq!(unsafe { plj110nm_present_queue(dev, &payload(&s, 2), t2, PATH_RESOLVE, &mut res) }, OK);
    assert_eq!(res.status, STATUS_DROPPED);
    assert_eq!(k.lock().unwrap().presents.len(), 1, "no second present reached the kernel");
    let st = stats(dev);
    assert_eq!((st.resolved, st.queued, st.dropped_failed), (1, 1, 1));
    unsafe { plj110nm_present_detach(dev) };
    unsafe { plj110nm_device_close(dev) };
}

// SPDX-License-Identifier: MIT
//! plj110nm_* C ABI v0. Coarse-grained: encoders record into a batch arena without crossing into the
//! device; only create/commit/wait/destroy reach shared state. Every export catches panics and
//! returns PLJ110NM_ERR_PANIC instead of unwinding into ObjC++.
//!
//! The matching C header is `objc/plj110nm.h`; keep both in step (checked by tests/header_check.py).

mod device;
mod v1;

pub use device::{PLJ110NmBackendOps, PLJ110NmDeviceInfo};
use device::*;
use std::ffi::c_char;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::Arc;
use plj110nm_plan::batch::BatchBuilder;
use plj110nm_schema::*;

pub const PLJ110NM_ABI_VERSION: u32 = 0;

pub struct PLJ110NmDevice(Arc<Device>);
pub struct PLJ110NmBatch {
    dev: Arc<Device>,
    queue: u32,
    builder: BatchBuilder,
    failed: Option<String>,
}

fn guard<F: FnOnce() -> i32>(f: F) -> i32 {
    catch_unwind(AssertUnwindSafe(f)).unwrap_or(ERR_PANIC)
}

fn record(dev: &Device, e: Error) -> i32 {
    *dev.last_error.lock().unwrap() = e.message;
    e.code
}

std::thread_local! {
    static OPEN_ERROR: std::cell::RefCell<String> = const { std::cell::RefCell::new(String::new()) };
}

#[unsafe(no_mangle)]
pub extern "C" fn plj110nm_abi_version() -> u32 {
    PLJ110NM_ABI_VERSION
}

/// CPU fence-wait bound for a NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS value (NULL: unset).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_fence_wait_timeout_ms(env_value: *const c_char) -> u64 {
    let s = if env_value.is_null() { None } else { unsafe { std::ffi::CStr::from_ptr(env_value) }.to_str().ok() };
    plj110nm_plan::fence::wait_timeout_ms(s)
}

/// Opens a device over the ops table. env_timeout: NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS or NULL.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_device_open(ops: *const PLJ110NmBackendOps, env_timeout: *const c_char, out: *mut *mut PLJ110NmDevice) -> i32 {
    guard(|| {
        if ops.is_null() || out.is_null() {
            return ERR_INVALID_ARG;
        }
        let timeout = unsafe { plj110nm_fence_wait_timeout_ms(env_timeout) };
        match Device::open(unsafe { *ops }, timeout) {
            Ok(d) => {
                unsafe { *out = Box::into_raw(Box::new(PLJ110NmDevice(Arc::new(d)))) };
                OK
            }
            Err(e) => {
                OPEN_ERROR.with(|s| *s.borrow_mut() = e.message);
                e.code
            }
        }
    })
}

/// Text of the last plj110nm_device_open failure on this thread.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_copy_open_error(buf: *mut c_char, len: u32) -> u32 {
    OPEN_ERROR.with(|s| unsafe { copy_str(&s.borrow(), buf, len) })
}

unsafe fn copy_str(s: &str, buf: *mut c_char, len: u32) -> u32 {
    let b = s.as_bytes();
    if !buf.is_null() && len > 0 {
        let n = b.len().min(len as usize - 1);
        unsafe {
            core::ptr::copy_nonoverlapping(b.as_ptr(), buf.cast(), n);
            *buf.add(n) = 0;
        }
    }
    b.len() as u32
}

/// Releases every kernel object, calls ops.close, frees the device. Batches still alive keep the
/// state alive but every later commit reports PLJ110NM_ERR_LOST.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_device_close(dev: *mut PLJ110NmDevice) {
    let _ = guard(|| {
        if !dev.is_null() {
            let d = unsafe { Box::from_raw(dev) };
            d.0.close();
        }
        OK
    });
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_device_copy_last_error(dev: *const PLJ110NmDevice, buf: *mut c_char, len: u32) -> u32 {
    if dev.is_null() {
        return 0;
    }
    let d = unsafe { &*dev };
    let s = d.0.last_error.lock().map(|s| s.clone()).unwrap_or_default();
    unsafe { copy_str(&s, buf, len) }
}

/// Pops one fault-triage line (written once, on the device's first GPU failure). Returns its length, 0 when none.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_device_take_dump_line(dev: *const PLJ110NmDevice, buf: *mut c_char, len: u32) -> u32 {
    if dev.is_null() {
        return 0;
    }
    let d = unsafe { &*dev };
    let line = d.0.dump.lock().ok().and_then(|mut q| q.pop_front());
    match line {
        Some(s) => unsafe { copy_str(&s, buf, len) }.max(1),
        None => 0,
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_device_info(dev: *const PLJ110NmDevice, out: *mut PLJ110NmDeviceInfo) -> i32 {
    guard(|| {
        if dev.is_null() || out.is_null() {
            return ERR_INVALID_ARG;
        }
        unsafe { *out = (*dev).0.info() };
        OK
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_queue_create(dev: *const PLJ110NmDevice, out_queue: *mut u32) -> i32 {
    guard(|| {
        if dev.is_null() || out_queue.is_null() {
            return ERR_INVALID_ARG;
        }
        let d = unsafe { &(*dev).0 };
        match d.queue_create() {
            Ok(q) => {
                unsafe { *out_queue = q };
                OK
            }
            Err(e) => record(d, e),
        }
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_queue_destroy(dev: *const PLJ110NmDevice, queue: u32) {
    let _ = guard(|| {
        if !dev.is_null() {
            unsafe { (*dev).0.queue_destroy(queue) };
        }
        OK
    });
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_event_create(dev: *const PLJ110NmDevice, shared: u32, out_event: *mut u32) -> i32 {
    guard(|| {
        if dev.is_null() || out_event.is_null() {
            return ERR_INVALID_ARG;
        }
        unsafe { *out_event = (*dev).0.event_create(shared != 0) };
        OK
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_event_destroy(dev: *const PLJ110NmDevice, event: u32) {
    let _ = guard(|| {
        if !dev.is_null() {
            unsafe { (*dev).0.event_destroy(event) };
        }
        OK
    });
}

/// Highest value the event has reached (CPU signal or retired GPU signal).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_event_value(dev: *const PLJ110NmDevice, event: u32, out_value: *mut u64) -> i32 {
    guard(|| {
        if dev.is_null() || out_value.is_null() {
            return ERR_INVALID_ARG;
        }
        match unsafe { (*dev).0.event_value(event) } {
            Some(v) => {
                unsafe { *out_value = v };
                OK
            }
            None => ERR_INVALID_ARG,
        }
    })
}

/// CPU signal of a (shared) event; releases command buffers held behind it.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_event_signal(dev: *const PLJ110NmDevice, event: u32, value: u64) -> i32 {
    guard(|| {
        if dev.is_null() {
            return ERR_INVALID_ARG;
        }
        let d = unsafe { &(*dev).0 };
        match d.event_signal(event, value) {
            Ok(()) => OK,
            Err(e) => record(d, e),
        }
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_batch_create(dev: *const PLJ110NmDevice, queue: u32, out: *mut *mut PLJ110NmBatch) -> i32 {
    guard(|| {
        if dev.is_null() || out.is_null() || queue == 0 {
            return ERR_INVALID_ARG;
        }
        let b = PLJ110NmBatch { dev: unsafe { (*dev).0.clone() }, queue, builder: BatchBuilder::new(), failed: None };
        unsafe { *out = Box::into_raw(Box::new(b)) };
        OK
    })
}

/// Frees an uncommitted batch (MTLCommandBuffer released without commit).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_batch_destroy(batch: *mut PLJ110NmBatch) {
    let _ = guard(|| {
        if !batch.is_null() {
            drop(unsafe { Box::from_raw(batch) });
        }
        OK
    });
}

fn with_batch(batch: *mut PLJ110NmBatch, f: impl FnOnce(&mut PLJ110NmBatch) -> core::result::Result<(), plj110nm_plan::PlanError>) -> i32 {
    guard(|| {
        if batch.is_null() {
            return ERR_INVALID_ARG;
        }
        let b = unsafe { &mut *batch };
        if b.failed.is_some() {
            return ERR_PLAN;
        }
        match f(b) {
            Ok(()) => OK,
            Err(e) => {
                let err: Error = e.into();
                b.failed = Some(err.message.clone());
                record(&b.dev, err)
            }
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn plj110nm_batch_begin_pass(batch: *mut PLJ110NmBatch, opcode: u16) -> i32 {
    with_batch(batch, |b| match opcode {
        plj110nm_opcode::BEGIN_COMPUTE_PASS | plj110nm_opcode::END_COMPUTE_PASS | plj110nm_opcode::BEGIN_BLIT_PASS | plj110nm_opcode::END_BLIT_PASS
        | plj110nm_opcode::BEGIN_RENDER_PASS | plj110nm_opcode::END_RENDER_PASS => b.builder.push::<PLJ110NmBarrierPayload>(opcode, None),
        _ => Err(plj110nm_plan::PlanError::InvalidArgument("pass opcode")),
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn plj110nm_batch_barrier(batch: *mut PLJ110NmBatch, before_stages: u32, after_stages: u32) -> i32 {
    with_batch(batch, |b| b.builder.push(plj110nm_opcode::BARRIER, Some(&PLJ110NmBarrierPayload { before_stages, after_stages })))
}

#[unsafe(no_mangle)]
pub extern "C" fn plj110nm_batch_use_resource(batch: *mut PLJ110NmBatch, resource: PLJ110NmResourceToken, access: u32, stages: u32) -> i32 {
    with_batch(batch, |b| b.builder.push(plj110nm_opcode::USE_RESOURCE, Some(&PLJ110NmUseResourcePayload { resource, access, stages })))
}

/// Records a range for cache maintenance at submission (only these ranges are maintained).
#[unsafe(no_mangle)]
pub extern "C" fn plj110nm_batch_add_range(batch: *mut PLJ110NmBatch, range: PLJ110NmPhysRange) -> i32 {
    with_batch(batch, |b| b.builder.add_range(range))
}

fn event_dep(b: &PLJ110NmBatch, event: u32, value: u64, op: u32, stages: u32) -> PLJ110NmFenceDependency {
    PLJ110NmFenceDependency {
        token: PLJ110NmFenceToken { backend_kind: plj110nm_backend_kind::KERNEL_V1, queue_id: event, generation: b.dev.generation(), value },
        op_kind: op,
        stage_mask: stages,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn plj110nm_batch_wait_event(batch: *mut PLJ110NmBatch, event: u32, value: u64) -> i32 {
    with_batch(batch, |b| {
        let dependency = event_dep(b, event, value, plj110nm_fence_op_kind::EVENT_WAIT, plj110nm_stage_mask::ALL);
        b.builder.push(plj110nm_opcode::WAIT_FENCE, Some(&PLJ110NmFencePayload { dependency }))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn plj110nm_batch_signal_event(batch: *mut PLJ110NmBatch, event: u32, value: u64) -> i32 {
    with_batch(batch, |b| {
        let dependency = event_dep(b, event, value, plj110nm_fence_op_kind::EVENT_SIGNAL, plj110nm_stage_mask::ALL);
        b.builder.push(plj110nm_opcode::SIGNAL_FENCE, Some(&PLJ110NmFencePayload { dependency }))
    })
}

/// MTLFence update/wait with MTLRenderStages-derived stage masks (in-queue ordering).
#[unsafe(no_mangle)]
pub extern "C" fn plj110nm_batch_fence(batch: *mut PLJ110NmBatch, fence_id: u32, update: u32, stages: u32) -> i32 {
    with_batch(batch, |b| {
        let op = if update != 0 { plj110nm_fence_op_kind::FENCE_UPDATE } else { plj110nm_fence_op_kind::FENCE_WAIT };
        let dependency = event_dep(b, fence_id, 0, op, stages);
        b.builder.push(if update != 0 { plj110nm_opcode::SIGNAL_FENCE } else { plj110nm_opcode::WAIT_FENCE }, Some(&PLJ110NmFencePayload { dependency }))
    })
}

/// Commits and frees the batch (whatever the outcome). out_fence receives the commit's token.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_batch_commit(batch: *mut PLJ110NmBatch, out_fence: *mut PLJ110NmFenceToken) -> i32 {
    guard(|| {
        if batch.is_null() || out_fence.is_null() {
            return ERR_INVALID_ARG;
        }
        let mut b = unsafe { Box::from_raw(batch) };
        if let Some(msg) = b.failed.take() {
            *b.dev.last_error.lock().unwrap() = format!("batch recording failed earlier: {msg}");
            return ERR_PLAN;
        }
        let dev = b.dev.clone();
        let bytes = match b.builder.finish(0, dev.generation(), b.queue) {
            Ok(v) => v,
            Err(e) => return record(&dev, e.into()),
        };
        match dev.commit(b.queue, &bytes) {
            Ok(t) => {
                unsafe { *out_fence = t };
                OK
            }
            Err(e) => record(&dev, e),
        }
    })
}

// ---- R: recorded commit (contract section 1; objc/plj110nm_record.h) ----
/// Mirror of the C `PLJ110NmRecorder` (objc/plj110nm_record.h). The frontend owns the arrays; this side only reads them.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct PLJ110NmRecorder {
    pub cmds: *const PLJ110NmCommand,
    pub cmd_count: u32,
    pub cmd_cap: u32,
    pub payload: *const u8,
    pub payload_bytes: u32,
    pub payload_cap: u32,
    pub resources: *const PLJ110NmResourceToken,
    pub resource_count: u32,
    pub resource_cap: u32,
    pub ranges: *const PLJ110NmPhysRange,
    pub range_count: u32,
    pub range_cap: u32,
    pub pass_id: u32,
    pub error: i32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmRecorder>() == 72);

/// Views `n` entries at `p` after checking the count against the recorder's capacity and the batch limit.
unsafe fn recorded_table<'a, T>(p: *const T, n: u32, cap: u32, max: u64) -> Result<&'a [T]> {
    if n > cap || u64::from(n) > max {
        return Err(Error::new(ERR_INVALID_ARG, "recorder: count exceeds capacity or batch limit"));
    }
    if n == 0 {
        return Ok(&[]);
    }
    if p.is_null() {
        return Err(Error::new(ERR_INVALID_ARG, "recorder: null table"));
    }
    Ok(unsafe { core::slice::from_raw_parts(p, n as usize) })
}

// plj110nm_rec_use appends every token, including repeated bindings. Keep first-use
// order and compare the entire token. For few distinct resources a linear scan
// is cheaper; after that, index the prefix once rather than rescan it per use.
#[derive(Default)]
struct RecorderScratch {
    resources: Vec<PLJ110NmResourceToken>,
    ranges: Vec<PLJ110NmPhysRange>,
    seen: std::collections::HashSet<(u64, u32, u16, u16)>,
}

impl RecorderScratch {
    fn collect_resources(&mut self, input: &[PLJ110NmResourceToken]) -> Result<()> {
        const LINEAR: usize = 32;
        let key = |t: &PLJ110NmResourceToken| (t.id, t.generation, t.kind, t.flags);
        self.resources.clear();
        // A short list of repeatedly bound textures can still name hundreds of tokens.
        // Treat the direct-mapped slots strictly as hints: verify all fields on a hit,
        // and fall back to the complete small list on collisions.
        let mut recent = [0u8; LINEAR];
        let mut tokens = input.iter().copied();
        for t in tokens.by_ref() {
            if t.id == 0 {
                return Err(Error::new(ERR_INVALID_ARG, "resource token id 0"));
            }
            let slot = &mut recent[t.id as usize % LINEAR];
            if self.resources.get(*slot as usize) == Some(&t) {
                continue;
            }
            if let Some(i) = self.resources.iter().position(|&x| x == t) {
                *slot = i as u8;
            } else {
                *slot = self.resources.len() as u8;
                self.resources.push(t);
                if self.resources.len() == LINEAR {
                    break;
                }
            }
        }
        if tokens.len() != 0 {
            self.seen.clear();
            self.seen.extend(self.resources.iter().map(key));
            for t in tokens {
                if t.id == 0 {
                    return Err(Error::new(ERR_INVALID_ARG, "resource token id 0"));
                }
                if self.seen.insert(key(&t)) {
                    self.resources.push(t);
                }
            }
        }
        Ok(())
    }
}

/// Validates and commits the recorder directly. Every table is checked against its count and capacity; every
/// command's payload must lie inside the arena and start on an 8-byte boundary.
fn commit_recorded_zero_copy(
    dev: &Device,
    queue: u32,
    r: &PLJ110NmRecorder,
    deps: *const PLJ110NmFenceDependency,
    dep_count: u32,
    flags: u32,
) -> Result<PLJ110NmFenceToken> {
    const KNOWN_FLAGS: u32 = plj110nm_batch_flags::HAS_PRESENT | plj110nm_batch_flags::NEEDS_TILER | plj110nm_batch_flags::NEEDS_FRAGMENT | plj110nm_batch_flags::NEEDS_COMPUTE;
    if r.error != 0 {
        return Err(Error::new(r.error, "recorder failed while recording (sticky error)"));
    }
    if flags & !KNOWN_FLAGS != 0 {
        return Err(Error::new(ERR_INVALID_ARG, "recorder: unknown batch flags"));
    }
    let cmds = unsafe { recorded_table(r.cmds, r.cmd_count, r.cmd_cap, PLJ110NM_BATCH_MAX_COMMANDS)? };
    let arena = unsafe { recorded_table(r.payload, r.payload_bytes, r.payload_cap, PLJ110NM_BATCH_MAX_BYTES / 2)? };
    let resources = unsafe { recorded_table(r.resources, r.resource_count, r.resource_cap, PLJ110NM_BATCH_MAX_RESOURCES)? };
    let ranges = unsafe { recorded_table(r.ranges, r.range_count, r.range_cap, PLJ110NM_BATCH_MAX_RANGES)? };
    let deps = unsafe { recorded_table(deps, dep_count, dep_count, PLJ110NM_BATCH_MAX_DEPENDENCIES)? };

    thread_local! {
        static SCRATCH: core::cell::RefCell<RecorderScratch> = core::cell::RefCell::default();
    }
    SCRATCH.with(|cell| {
        let mut scratch = cell.borrow_mut();
        scratch.collect_resources(resources)?;
        let RecorderScratch { resources: dedup_res, ranges: merged_ranges, .. } = &mut *scratch;
        merged_ranges.clear();
        for &rg in ranges {
            if rg.bytes == 0 || rg.op == plj110nm_range_op::NONE || rg.op > plj110nm_range_op::CLEAN_INVALIDATE {
                return Err(Error::new(ERR_INVALID_ARG, "range"));
            }
            let end = rg.offset.checked_add(rg.bytes).ok_or_else(|| Error::new(ERR_INVALID_ARG, "range overflow"))?;
            let mut merged = false;
            for e in merged_ranges.iter_mut() {
                if e.bo_handle == rg.bo_handle && e.op == rg.op && rg.offset <= e.offset + e.bytes && e.offset <= end {
                    let lo = e.offset.min(rg.offset);
                    let hi = (e.offset + e.bytes).max(end);
                    e.offset = lo;
                    e.bytes = hi - lo;
                    merged = true;
                    break;
                }
            }
            if !merged {
                merged_ranges.push(rg);
            }
        }
        let view = plj110nm_plan::batch::BatchView::from_recorded(
            0,
            dev.generation(),
            queue,
            flags,
            cmds,
            dedup_res,
            merged_ranges,
            deps,
            arena,
        ).map_err(Error::from)?;
        dev.commit_view(queue, &view)
    })
}

/// Commits a recorder as one batch: the same finish + commit path as plj110nm_batch_commit. rec is only read.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_batch_commit_recorded(dev: *const PLJ110NmDevice, queue: u32, rec: *const PLJ110NmRecorder, deps: *const PLJ110NmFenceDependency, dep_count: u32, flags: u32, out_fence: *mut PLJ110NmFenceToken) -> i32 {
    guard(|| {
        let (Some(d), Some(r)) = (unsafe { dev.as_ref() }, unsafe { rec.as_ref() }) else { return ERR_INVALID_ARG };
        if out_fence.is_null() || queue == 0 {
            return ERR_INVALID_ARG;
        }
        let dev = &d.0;
        match commit_recorded_zero_copy(dev, queue, r, deps, dep_count, flags) {
            Ok(t) => {
                unsafe { *out_fence = t };
                OK
            }
            Err(e) => record(dev, e),
        }
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_fence_status(dev: *const PLJ110NmDevice, fence: PLJ110NmFenceToken) -> u32 {
    if dev.is_null() {
        return plj110nm_fence_status::LOST;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe { (*dev).0.fence_status(&fence) })).unwrap_or(plj110nm_fence_status::ERROR)
}

/// Bounded wait; timeout_ms 0 = the device policy (30 s default, env-clamped 1..120 s).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_fence_wait(dev: *const PLJ110NmDevice, fence: PLJ110NmFenceToken, timeout_ms: u64) -> i32 {
    guard(|| {
        if dev.is_null() {
            return ERR_INVALID_ARG;
        }
        let d = unsafe { &(*dev).0 };
        match d.fence_wait(&fence, timeout_ms) {
            Ok(()) => OK,
            Err(e) => record(d, e),
        }
    })
}

/// Command buffers committed but held behind an unscheduled event wait (diagnostics).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_device_held_count(dev: *const PLJ110NmDevice) -> u32 {
    if dev.is_null() {
        return 0;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe { (*dev).0.held_count() } as u32)).unwrap_or(0)
}

// ---------------------------------------------------------------- Phase 2: resources

pub use device::{PLJ110NmMemoryStats, PLJ110NmResourceInfo};
use plj110nm_plan::resource as res;

fn with_dev<T>(dev: *const PLJ110NmDevice, out: *mut T, f: impl FnOnce(&Device) -> Result<T>) -> i32 {
    guard(|| {
        if dev.is_null() {
            return ERR_INVALID_ARG;
        }
        let d = unsafe { &(*dev).0 };
        match f(d) {
            Ok(v) => {
                if !out.is_null() {
                    unsafe { out.write(v) };
                }
                OK
            }
            Err(e) => record(d, e),
        }
    })
}

/// newBufferWithLength: zero-filled; small buffers share cache-atom isolated slabs.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_buffer_create(dev: *const PLJ110NmDevice, bytes: u64, out: *mut PLJ110NmResourceInfo) -> i32 {
    with_dev(dev, out, |d| d.buffer_create(bytes))
}

/// newBufferWithBytesNoCopy: imports whole 16 KiB host pages (no copy).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_buffer_import_host(dev: *const PLJ110NmDevice, host: *mut core::ffi::c_void, bytes: u64, out: *mut PLJ110NmResourceInfo) -> i32 {
    with_dev(dev, out, |d| d.buffer_import(host as u64, bytes))
}

/// newHeapWithDescriptor: placement != 0 for MTLHeapTypePlacement.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_heap_create(dev: *const PLJ110NmDevice, bytes: u64, placement: u32, out: *mut PLJ110NmResourceInfo) -> i32 {
    with_dev(dev, out, |d| d.heap_create(bytes, placement != 0))
}

/// Heap suballocation; offset = UINT64_MAX for automatic placement. kind: PLJ110NM_RESOURCE_KIND_*.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_heap_alloc(dev: *const PLJ110NmDevice, heap: u64, bytes: u64, align: u64, offset: u64, kind: u16, out: *mut PLJ110NmResourceInfo) -> i32 {
    with_dev(dev, out, |d| d.heap_alloc(heap, bytes, align, offset, kind))
}

/// usedSize / size / maxAvailableSizeWithAlignment: in one call; out = uint64_t[3].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_heap_usage(dev: *const PLJ110NmDevice, heap: u64, align: u64, out: *mut [u64; 3]) -> i32 {
    with_dev(dev, out, |d| d.heap_usage(heap, align).map(|(a, b, c)| [a, b, c]))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_resource_make_aliasable(dev: *const PLJ110NmDevice, id: u64) -> i32 {
    with_dev(dev, core::ptr::null_mut::<()>(), |d| d.make_aliasable(id))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_resource_is_aliasable(dev: *const PLJ110NmDevice, id: u64, out: *mut u32) -> i32 {
    with_dev(dev, out, |d| d.is_aliasable(id).map(u32::from))
}

/// Current GPU VA / CPU pointer (changes after purgeable re-backing).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_resource_info(dev: *const PLJ110NmDevice, id: u64, out: *mut PLJ110NmResourceInfo) -> i32 {
    with_dev(dev, out, |d| d.resource_info(id))
}

/// Frontend dealloc: memory returns after every commit that named the resource completed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_resource_release(dev: *const PLJ110NmDevice, id: u64) -> i32 {
    with_dev(dev, core::ptr::null_mut::<()>(), |d| d.resource_release(id))
}

/// 1 once a released resource's memory went back (newBufferWithBytesNoCopy deallocator timing).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_resource_retired(dev: *const PLJ110NmDevice, id: u64) -> u32 {
    if dev.is_null() {
        return 1;
    }
    catch_unwind(AssertUnwindSafe(|| u32::from(unsafe { &(*dev).0 }.resource_retired(id)))).unwrap_or(1)
}

/// didModifyRange: and other declared CPU writes; cleaned (256 B atoms) before the next submission.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_resource_did_modify(dev: *const PLJ110NmDevice, id: u64, offset: u64, bytes: u64) -> i32 {
    with_dev(dev, core::ptr::null_mut::<()>(), |d| d.did_modify(id, offset, bytes))
}

/// setPurgeableState: (MTLPurgeableState values); out = previous state.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_resource_set_purgeable(dev: *const PLJ110NmDevice, id: u64, state: u32, out_old: *mut u32) -> i32 {
    with_dev(dev, out_old, |d| d.set_purgeable(id, state))
}

/// Memory-pressure handler: everything != 0 also discards idle Volatile resources and empty slabs.
/// out = bytes returned to the kernel.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_device_trim(dev: *const PLJ110NmDevice, everything: u32, out: *mut u64) -> i32 {
    with_dev(dev, out, |d| Ok(d.memory_pressure(everything != 0)))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_device_memory_stats(dev: *const PLJ110NmDevice, out: *mut PLJ110NmMemoryStats) -> i32 {
    with_dev(dev, out, |d| Ok(d.memory_stats()))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_residency_set_create(dev: *const PLJ110NmDevice, out: *mut u32) -> i32 {
    with_dev(dev, out, |d| Ok(d.residency_set_create()))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_residency_set_destroy(dev: *const PLJ110NmDevice, set: u32) {
    let _ = with_dev(dev, core::ptr::null_mut::<()>(), |d| {
        d.residency_set_destroy(set);
        Ok(())
    });
}

/// op: 1 add, 2 remove, 3 remove all, 4 commit, 5 requestResidency, 6 endResidency; out = generation.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_residency_set_op(dev: *const PLJ110NmDevice, set: u32, op: u32, id: u64, out_generation: *mut u64) -> i32 {
    with_dev(dev, out_generation, |d| d.residency_set_op(set, op, id))
}

/// out = {allocationCount, allocatedSize}.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_residency_set_size(dev: *const PLJ110NmDevice, set: u32, out: *mut [u64; 2]) -> i32 {
    with_dev(dev, out, |d| d.residency_set_size(set).map(|(a, b)| [a, b]))
}

/// MTLCommandQueue addResidencySet / removeResidencySet.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_queue_residency_set(dev: *const PLJ110NmDevice, queue: u32, set: u32, add: u32) -> i32 {
    with_dev(dev, core::ptr::null_mut::<()>(), |d| d.queue_residency(queue, set, add != 0))
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmSurfacePlane {
    pub offset: u64,
    pub row_bytes: u64,
    pub width: u32,
    pub height: u32,
    pub bytes_per_element: u32,
    pub row_align: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmSurfacePlane>() == 32);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmSurfaceImport {
    pub root: PLJ110NmResourceInfo,
    pub shadow: PLJ110NmResourceInfo, // id 0 when every plane is zero-copy
    pub plane_va: [u64; 4],
    pub plane_row_stride: [u64; 4],
    pub plane_count: u32,
    pub shadow_plane_mask: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmSurfaceImport>() == 168);

/// IOSurface root BO import (whole mapping; ABI v2 kernels import by surface id) plus shadow for planes the GPU cannot address in place.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_iosurface_import(dev: *const PLJ110NmDevice, surface_id: u32, base: *mut core::ffi::c_void, alloc_size: u64, planes: *const PLJ110NmSurfacePlane, plane_count: u32, out: *mut PLJ110NmSurfaceImport) -> i32 {
    with_dev(dev, out, |d| {
        if planes.is_null() || plane_count == 0 || plane_count > 4 {
            return Err(Error::new(ERR_INVALID_ARG, "iosurface planes"));
        }
        let ps: Vec<res::SurfacePlane> = unsafe { core::slice::from_raw_parts(planes, plane_count as usize) }
            .iter()
            .map(|p| res::SurfacePlane { offset: p.offset, row_bytes: p.row_bytes, width: p.width, height: p.height, bytes_per_element: p.bytes_per_element, row_align: u64::from(p.row_align.max(1)) })
            .collect();
        let (root, shadow, pl) = d.iosurface_import(base as u64, alloc_size, &ps, surface_id)?;
        let mut o = PLJ110NmSurfaceImport { root, shadow, plane_count, ..Default::default() };
        for (i, (va, stride, sh)) in pl.into_iter().enumerate() {
            o.plane_va[i] = va;
            o.plane_row_stride[i] = stride;
            if sh {
                o.shadow_plane_mask |= 1 << i;
            }
        }
        Ok(o)
    })
}

/// Before GPU use with the current IOSurfaceGetSeed value; out = 1 when shadow planes were refreshed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_iosurface_sync(dev: *const PLJ110NmDevice, root: u64, seed: u32, out: *mut u32) -> i32 {
    with_dev(dev, out, |d| d.iosurface_sync(root, seed).map(u32::from))
}

/// After the writing command buffer completed; out = 1 when shadow planes were copied back.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_iosurface_writeback(dev: *const PLJ110NmDevice, root: u64, out: *mut u32) -> i32 {
    with_dev(dev, out, |d| d.iosurface_writeback(root).map(u32::from))
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmTextureDesc {
    pub pixel_format: u32,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub layers: u32,
    pub levels: u32,
    pub samples: u32,
    pub layout: u32,
    pub row_stride: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmTextureDesc>() == 40);

#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct PLJ110NmTextureLayout {
    pub size: u64,
    pub align: u64,
    pub array_stride: u64,
    pub level_count: u32,
    pub block_bytes: u32,
    pub block_width: u32,
    pub block_height: u32,
    pub level_offset: [u64; 16],
    pub level_row_stride: [u64; 16],
    pub level_surface_stride: [u64; 16],
}

const _: () = assert!(core::mem::size_of::<PLJ110NmTextureLayout>() == 424);

/// Mali v14 layout of a texture (sizeAndAlign, per-level offsets). Pure; no device needed.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_texture_layout(desc: *const PLJ110NmTextureDesc, out: *mut PLJ110NmTextureLayout) -> i32 {
    guard(|| {
        if desc.is_null() || out.is_null() {
            return ERR_INVALID_ARG;
        }
        let d = unsafe { *desc };
        let Ok(layout) = u16::try_from(d.layout) else { return ERR_INVALID_ARG };
        let td = res::TextureDesc { format: d.pixel_format, width: d.width, height: d.height, depth: d.depth, layers: d.layers, levels: d.levels, samples: d.samples, layout, row_stride: d.row_stride };
        match res::texture_layout(&td) {
            Ok(t) if t.levels.len() <= 16 => {
                let mut o = PLJ110NmTextureLayout { size: t.size, align: t.align, array_stride: t.array_stride, level_count: t.levels.len() as u32, block_bytes: t.block.0, block_width: t.block.1, block_height: t.block.2, level_offset: [0; 16], level_row_stride: [0; 16], level_surface_stride: [0; 16] };
                for (i, l) in t.levels.iter().enumerate() {
                    o.level_offset[i] = l.offset;
                    o.level_row_stride[i] = l.row_stride;
                    o.level_surface_stride[i] = l.surface_stride;
                }
                unsafe { out.write(o) };
                OK
            }
            Ok(_) => ERR_UNSUPPORTED,
            Err(e) => Error::from(e).code,
        }
    })
}


/// PVRTC1 software decode of one mip level to RGBA8 (Mali v14 has no PVRTC hardware
/// format; texture creation backs PVRTC with RGBA8/RGBA8_sRGB and upload decodes here).
/// src is the level's Morton-ordered word array; dst rows are dst_row_stride bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_pvrtc_decode(pixel_format: u32, width: u32, height: u32, src: *const u8, src_len: u64, dst: *mut u8, dst_len: u64, dst_row_stride: u64) -> i32 {
    guard(|| {
        if src.is_null() || dst.is_null() {
            return ERR_INVALID_ARG;
        }
        let (Ok(src_len), Ok(dst_len), Ok(dst_row_stride)) = (usize::try_from(src_len), usize::try_from(dst_len), usize::try_from(dst_row_stride)) else {
            return ERR_INVALID_ARG;
        };
        let src = unsafe { core::slice::from_raw_parts(src, src_len) };
        let dst = unsafe { core::slice::from_raw_parts_mut(dst, dst_len) };
        match plj110nm_plan::formats::pvrtc_decode_rgba8(pixel_format, width, height, src, dst, dst_row_stride) {
            Some(()) => OK,
            None => ERR_UNSUPPORTED,
        }
    })
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmPlaneFormat {
    pub pixel_format: u32,
    pub width: u32,
    pub height: u32,
    pub bytes_per_element: u32,
    pub row_align: u32,
    pub reserved: u32,
}

const _: () = assert!(core::mem::size_of::<PLJ110NmPlaneFormat>() == 24);

/// Native plane formats for an IOSurface FourCC (420v/420f/x420/xf20/422v/422f/BGRA); out[4].
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_ycbcr_planes(fourcc: u32, width: u32, height: u32, out: *mut PLJ110NmPlaneFormat, out_count: *mut u32) -> i32 {
    guard(|| {
        if out.is_null() || out_count.is_null() {
            return ERR_INVALID_ARG;
        }
        let Some(p) = res::ycbcr_planes(fourcc, width, height) else { return ERR_UNSUPPORTED };
        for (i, f) in p.iter().enumerate() {
            unsafe { out.add(i).write(PLJ110NmPlaneFormat { pixel_format: f.pixel_format, width: f.width, height: f.height, bytes_per_element: f.bytes_per_element, row_align: f.row_align as u32, reserved: 0 }) };
        }
        unsafe { *out_count = p.len() as u32 };
        OK
    })
}

// ---------------------------------------------------------------- Phase 4: descriptor objects (contract section 3)
// Owner R; declared in objc/plj110nm.h "Phase 4". Descriptor words come from plj110nm_plan::desc; the heaps
// and the handle table live in device/objects.rs.

use plj110nm_plan::desc as plan_desc;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmSamplerDesc {
    pub min_filter: u32,
    pub mag_filter: u32,
    pub mip_filter: u32,
    pub s: u32,
    pub t: u32,
    pub r: u32,
    pub border_color: u32,
    pub compare: u32,
    pub max_anisotropy: u32,
    pub normalized: u32,
    pub lod_average: u32,
    pub support_argument_buffers: u32,
    pub lod_min: f32,
    pub lod_max: f32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmSamplerDesc>() == 56);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmStencilDesc {
    pub compare: u32,
    pub fail: u32,
    pub depth_fail: u32,
    pub pass: u32,
    pub read_mask: u32,
    pub write_mask: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmStencilDesc>() == 24);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmDepthStencilDesc {
    pub depth_compare: u32,
    pub depth_write: u32,
    pub stencil_enabled: u32,
    pub reserved: u32,
    pub front: PLJ110NmStencilDesc,
    pub back: PLJ110NmStencilDesc,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmDepthStencilDesc>() == 64);

#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct PLJ110NmTextureViewDesc {
    pub resource: u64,
    pub byte_offset: u64,
    pub texture: PLJ110NmTextureDesc,
    pub pixel_format: u32,
    pub texture_type: u32,
    pub base_level: u32,
    pub level_count: u32,
    pub base_layer: u32,
    pub layer_count: u32,
    pub swizzle: [u8; 4],
    pub usage: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmTextureViewDesc>() == 88);

fn plan_sampler(s: &PLJ110NmSamplerDesc) -> plan_desc::SamplerDesc {
    plan_desc::SamplerDesc {
        min_filter: s.min_filter,
        mag_filter: s.mag_filter,
        mip_filter: s.mip_filter,
        address_s: s.s,
        address_t: s.t,
        address_r: s.r,
        border_color: s.border_color,
        compare: s.compare,
        max_anisotropy: s.max_anisotropy,
        normalized: s.normalized != 0,
        lod_average: s.lod_average != 0,
        lod_min: s.lod_min,
        lod_max: s.lod_max,
    }
}

fn plan_stencil(s: &PLJ110NmStencilDesc) -> plan_desc::StencilFace {
    plan_desc::StencilFace { compare: s.compare, fail: s.fail, depth_fail: s.depth_fail, pass: s.pass, read_mask: s.read_mask, write_mask: s.write_mask }
}

fn plan_depth_stencil(d: &PLJ110NmDepthStencilDesc) -> plan_desc::DepthStencilDesc {
    plan_desc::DepthStencilDesc { depth_compare: d.depth_compare, depth_write: d.depth_write != 0, stencil_enabled: d.stencil_enabled != 0, front: plan_stencil(&d.front), back: plan_stencil(&d.back) }
}

fn plan_texture_view(v: &PLJ110NmTextureViewDesc) -> Option<plan_desc::TextureViewDesc> {
    let t = v.texture;
    Some(plan_desc::TextureViewDesc {
        texture: res::TextureDesc { format: t.pixel_format, width: t.width, height: t.height, depth: t.depth, layers: t.layers, levels: t.levels, samples: t.samples, layout: u16::try_from(t.layout).ok()?, row_stride: t.row_stride },
        byte_offset: v.byte_offset,
        pixel_format: v.pixel_format,
        texture_type: v.texture_type,
        base_level: v.base_level,
        level_count: v.level_count,
        base_layer: v.base_layer,
        layer_count: v.layer_count,
        swizzle: v.swizzle,
        usage: v.usage,
    })
}

/// Creates a sampler: takes a SAMPLER heap slot (resource id = slot) and writes its 32-byte descriptor.
/// support_argument_buffers has no descriptor bits and is accepted for the Metal call shape.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_sampler_create(dev: *const PLJ110NmDevice, desc: *const PLJ110NmSamplerDesc, out: *mut u64, descriptor_out: *mut u8) -> i32 {
    guard(|| {
        if dev.is_null() || desc.is_null() || out.is_null() || descriptor_out.is_null() {
            return ERR_INVALID_ARG;
        }
        let d = unsafe { &(*dev).0 };
        let s = plan_sampler(unsafe { &*desc });
        match d.sampler_create(&s) {
            Ok((h, bytes)) => {
                unsafe {
                    out.write(h);
                    core::ptr::copy_nonoverlapping(bytes.as_ptr(), descriptor_out, bytes.len());
                }
                OK
            }
            Err(e) => record(d, e),
        }
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_sampler_destroy(dev: *const PLJ110NmDevice, sampler: u64) {
    let _ = guard(|| {
        if !dev.is_null() {
            unsafe { (*dev).0.sampler_destroy(sampler) };
        }
        OK
    });
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_sampler_resource_id(dev: *const PLJ110NmDevice, sampler: u64, out_id: *mut u64) -> i32 {
    with_dev(dev, out_id, |d| d.sampler_resource_id(sampler))
}

/// Creates a depth/stencil state (no heap slot; the encoder carries the stencil reference values).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_depth_stencil_create(dev: *const PLJ110NmDevice, desc: *const PLJ110NmDepthStencilDesc, out: *mut u64) -> i32 {
    if desc.is_null() {
        return ERR_INVALID_ARG;
    }
    let s = plan_depth_stencil(unsafe { &*desc });
    with_dev(dev, out, |d| d.depth_stencil_create(&s))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_depth_stencil_destroy(dev: *const PLJ110NmDevice, state: u64) {
    let _ = guard(|| {
        if !dev.is_null() {
            unsafe { (*dev).0.depth_stencil_destroy(state) };
        }
        OK
    });
}

/// Creates a texture view over a live resource: takes a TEXTURE heap slot (resource id = slot), writes
/// the 32-byte TEXTURE descriptor and its plane array. The resource must outlive the view.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_texture_view_create(dev: *const PLJ110NmDevice, desc: *const PLJ110NmTextureViewDesc, out: *mut u64, descriptor_out: *mut u8) -> i32 {
    guard(|| {
        if dev.is_null() || desc.is_null() || out.is_null() || descriptor_out.is_null() {
            return ERR_INVALID_ARG;
        }
        let d = unsafe { &(*dev).0 };
        let v = unsafe { &*desc };
        let Some(view) = plan_texture_view(v) else {
            return record(d, Error::new(ERR_INVALID_ARG, "texture layout"));
        };
        match d.texture_view_create(v.resource, &view) {
            Ok((h, bytes)) => {
                unsafe {
                    out.write(h);
                    core::ptr::copy_nonoverlapping(bytes.as_ptr(), descriptor_out, bytes.len());
                }
                OK
            }
            Err(e) => record(d, e),
        }
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_texture_view_destroy(dev: *const PLJ110NmDevice, view: u64) {
    let _ = guard(|| {
        if !dev.is_null() {
            unsafe { (*dev).0.texture_view_destroy(view) };
        }
        OK
    });
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_texture_view_resource_id(dev: *const PLJ110NmDevice, view: u64, out_id: *mut u64) -> i32 {
    with_dev(dev, out_id, |d| d.texture_view_resource_id(view))
}

/// out = {texture_table_va, sampler_table_va, texture_cap, sampler_cap}.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_descriptor_heap_info(dev: *const PLJ110NmDevice, out: *mut [u64; 4]) -> i32 {
    if out.is_null() {
        return ERR_INVALID_ARG;
    }
    with_dev(dev, out, |d| d.descriptor_heap_info())
}

#[cfg(test)]
mod objects_tests;

// ---------------------------------------------------------------- Phase 4b: shaders, pipelines, meta provider (contract sections 3, 4)
// Owner R; declared in objc/plj110nm.h "Phase 4b". Descriptor words come from plj110nm_plan::pipeline; the
// shader BOs and the handle tables live in device/pipelines.rs.

/// ABI of PLJ110NmMetaOps (contract section 4).
pub const PLJ110NM_META_OPS_ABI: u32 = 3;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmShaderSysval {
    pub id: u32,
    pub fau_offset: u32,
    pub size: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmShaderSysval>() == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmShaderVarying {
    pub slot: u32,
    pub metal_location: u32,
    pub format: u32,
    pub section: u32,
    pub offset: i32,
    pub ncomps: u32,
    pub interp: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmShaderVarying>() == 28);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmShaderColor {
    pub written: u32,
    pub alu_type: u32,
    pub ncomps: u32,
    pub format: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmShaderColor>() == 16);

/// Shader description filled from PLJ110NmReflection (cpp/include/plj110nm_compiler.h). fau_consts holds
/// fau_const_count words, copied by plj110nm_shader_create.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct PLJ110NmShaderInfo {
    pub stage: u32,
    pub flags: u32,
    pub work_reg_count: u32,
    pub tls_size: u32,
    pub wls_size: u32,
    pub local_size: [u32; 3],
    pub preload: u64,
    pub secondary_offset: u32,
    pub secondary_work_reg_count: u32,
    pub secondary_preload: u64,
    pub no_psiz_offset: u32,
    pub varying_generic_size: u32,
    pub fau_words: u32,
    pub buffer_addr_mask: u32,
    pub buffer_len_mask: u32,
    pub fau_const_offset: u32,
    pub fau_const_count: u32,
    pub texture_table: u32,
    pub sampler_table: u32,
    pub texture_count: u32,
    pub sampler_count: u32,
    pub fb_fetch_mask: u32,
    pub vertex_buffers_used: u32,
    pub sysval_count: u32,
    pub varying_count: u32,
    pub sysvals: [PLJ110NmShaderSysval; 16],
    pub varyings: [PLJ110NmShaderVarying; 32],
    pub color: [PLJ110NmShaderColor; 8],
    pub fau_consts: *const u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmShaderInfo>() == 1344);

impl Default for PLJ110NmShaderInfo {
    fn default() -> Self {
        // SAFETY: every field is an integer, an array of integers or a raw pointer; all-zero is valid.
        unsafe { core::mem::zeroed() }
    }
}

/// One render target of a render pipeline (Metal values, MTLRenderPipelineColorAttachmentDescriptor).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmBlendTarget {
    pub pixel_format: u32,
    pub write_mask: u32,
    pub blend_enabled: u32,
    pub rgb_op: u32,
    pub alpha_op: u32,
    pub src_rgb: u32,
    pub dst_rgb: u32,
    pub src_alpha: u32,
    pub dst_alpha: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmBlendTarget>() == 36);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmRenderPipelineDesc {
    pub vertex_shader: u64,
    /// 0 = no fragment stage (depth-only or rasterization disabled).
    pub fragment_shader: u64,
    pub color: [PLJ110NmBlendTarget; 8],
    pub color_count: u32,
    pub depth_format: u32,
    pub stencil_format: u32,
    pub sample_count: u32,
    pub alpha_to_coverage: u32,
    pub alpha_to_one: u32,
    pub rasterization_enabled: u32,
    pub topology_class: u32,
    pub reserved: [u32; 4],
}
const _: () = assert!(core::mem::size_of::<PLJ110NmRenderPipelineDesc>() == 352);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmComputePipelineDesc {
    pub shader: u64,
    pub max_threads_per_group: u32,
    pub reserved: [u32; 3],
}
const _: () = assert!(core::mem::size_of::<PLJ110NmComputePipelineDesc>() == 24);

/// A meta-shader build result: the binary (valid until release) and its shader description.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmMetaBlob {
    pub binary: *const u8,
    pub size: u64,
    pub info: PLJ110NmShaderInfo,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmMetaBlob>() == 1360);

/// Key of the multi-output colour preload (kind 9, PLJ110NmcMetaKeyMrt): loaded_mask bit i = colour output i,
/// pixel_format[i] = its MTLPixelFormat (0 when not loaded).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmMetaKeyMrt {
    pub kind: u32,
    pub loaded_mask: u32,
    pub pixel_format: [u32; 8],
    pub flags: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmMetaKeyMrt>() == 44);

/// ABI 3 blend shader key (objc/plj110nm.h PLJ110NmMetaKeyBlend): the Metal blend state of one colour target.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmMetaKeyBlend {
    pub rt: u32,
    pub pixel_format: u32,
    pub src0_type: u32,
    pub src1_type: u32,
    pub blend_enable: u32,
    pub rgb_op: u32,
    pub rgb_src: u32,
    pub rgb_dst: u32,
    pub alpha_op: u32,
    pub alpha_src: u32,
    pub alpha_dst: u32,
    pub color_mask: u32,
    pub sample_count: u32,
    pub internal_desc: u64,
    pub flags: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmMetaKeyBlend>() == 72);

/// Meta-shader provider installed once per device (contract section 4). ABI 2 adds build_preload_mrt, which
/// builds the multi-output colour preload (kind 9); the other kinds still go through build.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct PLJ110NmMetaOps {
    pub abi: u32,
    pub reserved: u32,
    pub ctx: *mut core::ffi::c_void,
    pub build: Option<unsafe extern "C" fn(*mut core::ffi::c_void, u32, u32, u32, u32, *mut PLJ110NmMetaBlob) -> i32>,
    pub release: Option<unsafe extern "C" fn(*mut core::ffi::c_void, *mut PLJ110NmMetaBlob)>,
    pub build_preload_mrt: Option<unsafe extern "C" fn(*mut core::ffi::c_void, *const PLJ110NmMetaKeyMrt, *mut PLJ110NmMetaBlob) -> i32>,
    /// ABI 3: blend shaders (PLJ110NmMetaKeyBlend); None = shader blends are refused.
    pub build_blend: Option<unsafe extern "C" fn(*mut core::ffi::c_void, *const PLJ110NmMetaKeyBlend, *mut PLJ110NmMetaBlob) -> i32>,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmMetaOps>() == 48);

/// Decoded AIR constexpr sampler state (the address modes use AIR's enumeration).
#[repr(C)]
pub struct PLJ110NmInlineSamplerDesc {
    pub index: u32,
    pub address_s: u32,
    pub address_t: u32,
    pub address_r: u32,
    pub mag_filter: u32,
    pub min_filter: u32,
    pub mip_filter: u32,
    pub unnormalized_coords: u32,
    pub compare_func: u32,
    pub max_anisotropy: u32,
    pub border_color: u32,
    pub lod_min: f32,
    pub lod_max: f32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmInlineSamplerDesc>() == 52);

impl PLJ110NmInlineSamplerDesc {
    fn pack(&self) -> Result<[u8; plan_desc::DESC_BYTES]> {
        use plan_desc::mtl;
        // AIR enums (metal_stdlib __METAL_*__ macros) differ from the MTL* runtime enums.
        // address: clamp_to_zero 0, clamp_to_edge 1, repeat 2, mirrored_repeat 3, clamp_to_border 4.
        // The compiler also emits clamp_to_border as 0 with the border colour in bits 56..57, so 0
        // keeps mapping to clamp-to-border-colour (clamp_to_zero always carries transparent black).
        let address = |v| match v {
            0 | 4 => Ok(mtl::ADDRESS_CLAMP_TO_BORDER_COLOR),
            1 => Ok(mtl::ADDRESS_CLAMP_TO_EDGE),
            2 => Ok(mtl::ADDRESS_REPEAT),
            3 => Ok(mtl::ADDRESS_MIRROR_REPEAT),
            _ => Err(Error::new(ERR_INVALID_ARG, "AIR inline sampler address mode")),
        };
        // filter: nearest 0, linear 1, bicubic 2. Mali has no bicubic; Metal itself falls back to
        // linear on GPUs without bicubic filtering (mediaserverd's fragmentTransformYYYY uses it).
        let filter = |v| match v {
            0 => Ok(mtl::FILTER_NEAREST),
            1 | 2 => Ok(mtl::FILTER_LINEAR),
            _ => Err(Error::new(ERR_INVALID_ARG, "AIR inline sampler filter")),
        };
        // compare_func: none 0, less 1, less_equal 2, greater 3, greater_equal 4, equal 5,
        // not_equal 6, always 7, never 8 (the default constexpr sampler carries 8).
        let compare = match self.compare_func {
            0 | 8 => mtl::COMPARE_NEVER,
            1 => mtl::COMPARE_LESS,
            2 => mtl::COMPARE_LESS_EQUAL,
            3 => mtl::COMPARE_GREATER,
            4 => mtl::COMPARE_GREATER_EQUAL,
            5 => mtl::COMPARE_EQUAL,
            6 => mtl::COMPARE_NOT_EQUAL,
            7 => mtl::COMPARE_ALWAYS,
            _ => return Err(Error::new(ERR_INVALID_ARG, "AIR inline sampler compare function")),
        };
        let d = plan_desc::SamplerDesc {
            min_filter: filter(self.min_filter)?,
            mag_filter: filter(self.mag_filter)?,
            mip_filter: self.mip_filter,
            address_s: address(self.address_s)?,
            address_t: address(self.address_t)?,
            address_r: address(self.address_r)?,
            border_color: self.border_color,
            compare,
            max_anisotropy: self.max_anisotropy,
            normalized: self.unnormalized_coords == 0,
            lod_average: false,
            lod_min: self.lod_min,
            lod_max: if self.lod_max == f32::INFINITY { f32::MAX } else { self.lod_max },
        };
        plan_desc::sampler(&d).map_err(Error::from)
    }
}

/// Compiles a shader binary into a GPU-executable BO. out receives the shader handle.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_shader_create(dev: *const PLJ110NmDevice, binary: *const u8, size: u64, info: *const PLJ110NmShaderInfo, out: *mut u64) -> i32 {
    unsafe { plj110nm_shader_create_with_inline_samplers(dev, binary, size, info, core::ptr::null(), 0, out) }
}

/// Like plj110nm_shader_create, also copying the compiler's constexpr samplers.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_shader_create_with_inline_samplers(
    dev: *const PLJ110NmDevice, binary: *const u8, size: u64, info: *const PLJ110NmShaderInfo,
    samplers: *const PLJ110NmInlineSamplerDesc, sampler_count: u32, out: *mut u64,
) -> i32 {
    use plj110nm_plan::emit::{DUMMY_SAMPLER_ENTRY, SAMPLER_SLOTS};
    guard(|| {
        if dev.is_null() || binary.is_null() || info.is_null() || out.is_null() || size == 0 || size > device::SHADER_MAX_BYTES
            || sampler_count > DUMMY_SAMPLER_ENTRY - SAMPLER_SLOTS
            || (sampler_count != 0 && samplers.is_null())
        {
            return ERR_INVALID_ARG;
        }
        let bytes = unsafe { core::slice::from_raw_parts(binary, size as usize) };
        let info = unsafe { &*info };
        let samplers = if sampler_count == 0 { &[] } else {
            unsafe { core::slice::from_raw_parts(samplers, sampler_count as usize) }
        };
        with_dev(dev, out, |d| d.shader_create(bytes, info, samplers))
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_shader_destroy(dev: *const PLJ110NmDevice, shader: u64) {
    let _ = guard(|| {
        if !dev.is_null() {
            unsafe { (*dev).0.shader_destroy(shader) };
        }
        OK
    });
}

/// Startup self-test: move the code pointers of two identical fragment shaders across their SPDs.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_debug_fragment_pc_swap(dev: *const PLJ110NmDevice, shader_a: u64, shader_b: u64, swap: u32) -> i32 {
    if swap > 1 {
        return ERR_INVALID_ARG;
    }
    with_dev(dev, core::ptr::null_mut(), |d| d.set_probe_fragment_pc_swap([shader_a, shader_b], swap != 0))
}

/// Enable the bounded draw and completion probes for this process.
#[unsafe(no_mangle)]
pub extern "C" fn plj110nm_debug_draw_probes(enabled: u32) {
    device::DRAW_PROBES.store(enabled != 0, core::sync::atomic::Ordering::Relaxed);
}

/// Diagnostics: dump the next count (at most 4) drawing submissions of this process in full (FT DUMP lines),
/// as the failure path does. Independent of the warmup probe setting.
#[unsafe(no_mangle)]
pub extern "C" fn plj110nm_debug_dump_next(count: u32) {
    device::DEBUG_DUMP_NEXT.store(count.min(4), core::sync::atomic::Ordering::Relaxed);
}

/// 1 when this render pipeline's fragment function must be compiled with PLJ110NMC_FLAG_BLEND_DESCRIPTORS (see
/// device::pipelines::render_needs_blend_shader); 0 otherwise and for a NULL descriptor.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_render_needs_blend_shader(desc: *const PLJ110NmRenderPipelineDesc) -> i32 {
    if desc.is_null() {
        return 0;
    }
    i32::from(device::render_needs_blend_shader(unsafe { &*desc }))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_render_pipeline_create(dev: *const PLJ110NmDevice, desc: *const PLJ110NmRenderPipelineDesc, out: *mut u64) -> i32 {
    if desc.is_null() {
        return ERR_INVALID_ARG;
    }
    let d = unsafe { *desc };
    with_dev(dev, out, |dv| dv.render_pipeline_create(&d))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_compute_pipeline_create(dev: *const PLJ110NmDevice, desc: *const PLJ110NmComputePipelineDesc, out: *mut u64) -> i32 {
    if desc.is_null() {
        return ERR_INVALID_ARG;
    }
    let d = unsafe { *desc };
    with_dev(dev, out, |dv| dv.compute_pipeline_create(&d))
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_pipeline_destroy(dev: *const PLJ110NmDevice, pipeline: u64) {
    let _ = guard(|| {
        if !dev.is_null() {
            unsafe { (*dev).0.pipeline_destroy(pipeline) };
        }
        OK
    });
}

/// Installs the meta-shader provider (copied; ctx must outlive the device).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_device_set_meta_ops(dev: *const PLJ110NmDevice, ops: *const PLJ110NmMetaOps) -> i32 {
    guard(|| {
        if dev.is_null() || ops.is_null() {
            return ERR_INVALID_ARG;
        }
        let d = unsafe { &(*dev).0 };
        match d.set_meta_ops(unsafe { *ops }) {
            Ok(()) => OK,
            Err(e) => record(d, e),
        }
    })
}

#[cfg(test)]
mod pipeline_tests;

// ---- KP: Phase 5 present / scan-out exports (device/present.rs; docs/present.md) ----
#[path = "device/present.rs"]
mod present;
pub use present::{PLJ110NmPresentCaps, PLJ110NmPresentResult, PLJ110NmPresentSource, PLJ110NmPresentStats, PLJ110NmScanoutInfo};

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_present_caps(dev: *const PLJ110NmDevice, out: *mut PLJ110NmPresentCaps) -> i32 {
    guard(|| {
        let (Some(d), Some(o)) = (present::device(dev), unsafe { out.as_mut() }) else { return ERR_INVALID_ARG };
        *o = present::caps(&d);
        OK
    })
}

/// Boot token plj110_present_cpu_copy=1 (read by the frontend): keep the CPU-copy present path.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_present_set_cpu_copy(dev: *const PLJ110NmDevice, on: u32) -> i32 {
    guard(|| {
        let Some(d) = present::device(dev) else { return ERR_INVALID_ARG };
        present::set_cpu_copy(&d, on != 0);
        OK
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_scanout_create(dev: *const PLJ110NmDevice, pixel_format: u32, width: u32, height: u32, out: *mut PLJ110NmScanoutInfo) -> i32 {
    guard(|| {
        let (Some(d), Some(o)) = (present::device(dev), unsafe { out.as_mut() }) else { return ERR_INVALID_ARG };
        match present::scanout_create(&d, pixel_format, width, height) {
            Ok(i) => { *o = i; OK }
            Err(e) => record(&d, e),
        }
    })
}

/// 1 = gone, 0 = still on the panel or queued (released later by plj110nm_present_pump).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_scanout_destroy(dev: *const PLJ110NmDevice, scanout: u64) -> i32 {
    guard(|| {
        let Some(d) = present::device(dev) else { return ERR_INVALID_ARG };
        match present::scanout_destroy(&d, scanout) {
            Ok(gone) => gone as i32,
            Err(e) => record(&d, e),
        }
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_present_classify(dev: *const PLJ110NmDevice, scanout: u64, src: *const PLJ110NmPresentSource, out_path: *mut u32) -> i32 {
    guard(|| {
        let (Some(d), Some(s), Some(o)) = (present::device(dev), unsafe { src.as_ref() }, unsafe { out_path.as_mut() }) else { return ERR_INVALID_ARG };
        *o = present::classify(&d, scanout, s);
        OK
    })
}

/// After plj110nm_batch_commit(_recorded) returned `fence` for the frame's final submission.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_present_queue(dev: *const PLJ110NmDevice, payload: *const PLJ110NmPresentPayload, fence: PLJ110NmFenceToken, path: u32, out: *mut PLJ110NmPresentResult) -> i32 {
    guard(|| {
        let (Some(d), Some(p), Some(o)) = (present::device(dev), unsafe { payload.as_ref() }, unsafe { out.as_mut() }) else { return ERR_INVALID_ARG };
        *o = present::queue(&d, p, fence, path);
        OK
    })
}

/// Returns the number of presents still deferred (held commits), or an error.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_present_pump(dev: *const PLJ110NmDevice) -> i32 {
    guard(|| {
        let Some(d) = present::device(dev) else { return ERR_INVALID_ARG };
        present::pump(&d) as i32
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_present_stats(dev: *const PLJ110NmDevice, out: *mut PLJ110NmPresentStats) -> i32 {
    guard(|| {
        let (Some(d), Some(o)) = (present::device(dev), unsafe { out.as_mut() }) else { return ERR_INVALID_ARG };
        *o = present::stats(&d);
        OK
    })
}

/// Before plj110nm_device_close.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn plj110nm_present_detach(dev: *const PLJ110NmDevice) {
    let _ = guard(|| {
        if let Some(d) = present::device(dev) {
            present::detach(&d);
        }
        OK
    });
}
#[cfg(test)]
#[path = "present_tests.rs"]
mod present_tests;
// ---- end KP: Phase 5 ----

#[cfg(test)]
mod tests;
#[cfg(test)]
mod record_tests;

#[cfg(test)]
mod emit_tests;
#[cfg(test)]
mod render_tests;
#[cfg(test)]
mod perf_bench;

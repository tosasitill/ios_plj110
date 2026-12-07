// SPDX-License-Identifier: MIT
//! x9nm_* C ABI v0. Coarse-grained: encoders record into a batch arena without crossing into the
//! device; only create/commit/wait/destroy reach shared state. Every export catches panics and
//! returns X9NM_ERR_PANIC instead of unwinding into ObjC++.
//!
//! The matching C header is `objc/x9nm.h`; keep both in step (checked by tests/header_check.py).

mod device;
mod v1;

pub use device::{X9nmBackendOps, X9nmDeviceInfo};
use device::*;
use std::ffi::c_char;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::Arc;
use x9nm_plan::batch::BatchBuilder;
use x9nm_schema::*;

pub const X9NM_ABI_VERSION: u32 = 0;

pub struct X9nmDevice(Arc<Device>);
pub struct X9nmBatch {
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
pub extern "C" fn x9nm_abi_version() -> u32 {
    X9NM_ABI_VERSION
}

/// CPU fence-wait bound for a NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS value (NULL: unset).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_fence_wait_timeout_ms(env_value: *const c_char) -> u64 {
    let s = if env_value.is_null() { None } else { unsafe { std::ffi::CStr::from_ptr(env_value) }.to_str().ok() };
    x9nm_plan::fence::wait_timeout_ms(s)
}

/// Opens a device over the ops table. env_timeout: NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS or NULL.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_device_open(ops: *const X9nmBackendOps, env_timeout: *const c_char, out: *mut *mut X9nmDevice) -> i32 {
    guard(|| {
        if ops.is_null() || out.is_null() {
            return ERR_INVALID_ARG;
        }
        let timeout = unsafe { x9nm_fence_wait_timeout_ms(env_timeout) };
        match Device::open(unsafe { *ops }, timeout) {
            Ok(d) => {
                unsafe { *out = Box::into_raw(Box::new(X9nmDevice(Arc::new(d)))) };
                OK
            }
            Err(e) => {
                OPEN_ERROR.with(|s| *s.borrow_mut() = e.message);
                e.code
            }
        }
    })
}

/// Text of the last x9nm_device_open failure on this thread.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_copy_open_error(buf: *mut c_char, len: u32) -> u32 {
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
/// state alive but every later commit reports X9NM_ERR_LOST.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_device_close(dev: *mut X9nmDevice) {
    let _ = guard(|| {
        if !dev.is_null() {
            let d = unsafe { Box::from_raw(dev) };
            d.0.close();
        }
        OK
    });
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_device_copy_last_error(dev: *const X9nmDevice, buf: *mut c_char, len: u32) -> u32 {
    if dev.is_null() {
        return 0;
    }
    let d = unsafe { &*dev };
    let s = d.0.last_error.lock().map(|s| s.clone()).unwrap_or_default();
    unsafe { copy_str(&s, buf, len) }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_device_info(dev: *const X9nmDevice, out: *mut X9nmDeviceInfo) -> i32 {
    guard(|| {
        if dev.is_null() || out.is_null() {
            return ERR_INVALID_ARG;
        }
        unsafe { *out = (*dev).0.info() };
        OK
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_queue_create(dev: *const X9nmDevice, out_queue: *mut u32) -> i32 {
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
pub unsafe extern "C" fn x9nm_queue_destroy(dev: *const X9nmDevice, queue: u32) {
    let _ = guard(|| {
        if !dev.is_null() {
            unsafe { (*dev).0.queue_destroy(queue) };
        }
        OK
    });
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_event_create(dev: *const X9nmDevice, shared: u32, out_event: *mut u32) -> i32 {
    guard(|| {
        if dev.is_null() || out_event.is_null() {
            return ERR_INVALID_ARG;
        }
        unsafe { *out_event = (*dev).0.event_create(shared != 0) };
        OK
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_event_destroy(dev: *const X9nmDevice, event: u32) {
    let _ = guard(|| {
        if !dev.is_null() {
            unsafe { (*dev).0.event_destroy(event) };
        }
        OK
    });
}

/// Highest value the event has reached (CPU signal or retired GPU signal).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_event_value(dev: *const X9nmDevice, event: u32, out_value: *mut u64) -> i32 {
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
pub unsafe extern "C" fn x9nm_event_signal(dev: *const X9nmDevice, event: u32, value: u64) -> i32 {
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
pub unsafe extern "C" fn x9nm_batch_create(dev: *const X9nmDevice, queue: u32, out: *mut *mut X9nmBatch) -> i32 {
    guard(|| {
        if dev.is_null() || out.is_null() || queue == 0 {
            return ERR_INVALID_ARG;
        }
        let b = X9nmBatch { dev: unsafe { (*dev).0.clone() }, queue, builder: BatchBuilder::new(), failed: None };
        unsafe { *out = Box::into_raw(Box::new(b)) };
        OK
    })
}

/// Frees an uncommitted batch (MTLCommandBuffer released without commit).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_batch_destroy(batch: *mut X9nmBatch) {
    let _ = guard(|| {
        if !batch.is_null() {
            drop(unsafe { Box::from_raw(batch) });
        }
        OK
    });
}

fn with_batch(batch: *mut X9nmBatch, f: impl FnOnce(&mut X9nmBatch) -> core::result::Result<(), x9nm_plan::PlanError>) -> i32 {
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
pub extern "C" fn x9nm_batch_begin_pass(batch: *mut X9nmBatch, opcode: u16) -> i32 {
    with_batch(batch, |b| match opcode {
        x9nm_opcode::BEGIN_COMPUTE_PASS | x9nm_opcode::END_COMPUTE_PASS | x9nm_opcode::BEGIN_BLIT_PASS | x9nm_opcode::END_BLIT_PASS
        | x9nm_opcode::BEGIN_RENDER_PASS | x9nm_opcode::END_RENDER_PASS => b.builder.push::<X9nmBarrierPayload>(opcode, None),
        _ => Err(x9nm_plan::PlanError::InvalidArgument("pass opcode")),
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn x9nm_batch_barrier(batch: *mut X9nmBatch, before_stages: u32, after_stages: u32) -> i32 {
    with_batch(batch, |b| b.builder.push(x9nm_opcode::BARRIER, Some(&X9nmBarrierPayload { before_stages, after_stages })))
}

#[unsafe(no_mangle)]
pub extern "C" fn x9nm_batch_use_resource(batch: *mut X9nmBatch, resource: X9nmResourceToken, access: u32, stages: u32) -> i32 {
    with_batch(batch, |b| b.builder.push(x9nm_opcode::USE_RESOURCE, Some(&X9nmUseResourcePayload { resource, access, stages })))
}

/// Records a range for cache maintenance at submission (only these ranges are maintained).
#[unsafe(no_mangle)]
pub extern "C" fn x9nm_batch_add_range(batch: *mut X9nmBatch, range: X9nmPhysRange) -> i32 {
    with_batch(batch, |b| b.builder.add_range(range))
}

fn event_dep(b: &X9nmBatch, event: u32, value: u64, op: u32, stages: u32) -> X9nmFenceDependency {
    X9nmFenceDependency {
        token: X9nmFenceToken { backend_kind: x9nm_backend_kind::KERNEL_V1, queue_id: event, generation: b.dev.generation(), value },
        op_kind: op,
        stage_mask: stages,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn x9nm_batch_wait_event(batch: *mut X9nmBatch, event: u32, value: u64) -> i32 {
    with_batch(batch, |b| {
        let dependency = event_dep(b, event, value, x9nm_fence_op_kind::EVENT_WAIT, x9nm_stage_mask::ALL);
        b.builder.push(x9nm_opcode::WAIT_FENCE, Some(&X9nmFencePayload { dependency }))
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn x9nm_batch_signal_event(batch: *mut X9nmBatch, event: u32, value: u64) -> i32 {
    with_batch(batch, |b| {
        let dependency = event_dep(b, event, value, x9nm_fence_op_kind::EVENT_SIGNAL, x9nm_stage_mask::ALL);
        b.builder.push(x9nm_opcode::SIGNAL_FENCE, Some(&X9nmFencePayload { dependency }))
    })
}

/// MTLFence update/wait with MTLRenderStages-derived stage masks (in-queue ordering).
#[unsafe(no_mangle)]
pub extern "C" fn x9nm_batch_fence(batch: *mut X9nmBatch, fence_id: u32, update: u32, stages: u32) -> i32 {
    with_batch(batch, |b| {
        let op = if update != 0 { x9nm_fence_op_kind::FENCE_UPDATE } else { x9nm_fence_op_kind::FENCE_WAIT };
        let dependency = event_dep(b, fence_id, 0, op, stages);
        b.builder.push(if update != 0 { x9nm_opcode::SIGNAL_FENCE } else { x9nm_opcode::WAIT_FENCE }, Some(&X9nmFencePayload { dependency }))
    })
}

/// Commits and frees the batch (whatever the outcome). out_fence receives the commit's token.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_batch_commit(batch: *mut X9nmBatch, out_fence: *mut X9nmFenceToken) -> i32 {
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

#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_fence_status(dev: *const X9nmDevice, fence: X9nmFenceToken) -> u32 {
    if dev.is_null() {
        return x9nm_fence_status::LOST;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe { (*dev).0.fence_status(&fence) })).unwrap_or(x9nm_fence_status::ERROR)
}

/// Bounded wait; timeout_ms 0 = the device policy (30 s default, env-clamped 1..120 s).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn x9nm_fence_wait(dev: *const X9nmDevice, fence: X9nmFenceToken, timeout_ms: u64) -> i32 {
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
pub unsafe extern "C" fn x9nm_device_held_count(dev: *const X9nmDevice) -> u32 {
    if dev.is_null() {
        return 0;
    }
    catch_unwind(AssertUnwindSafe(|| unsafe { (*dev).0.held_count() } as u32)).unwrap_or(0)
}

#[cfg(test)]
mod tests;

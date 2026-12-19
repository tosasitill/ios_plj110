// SPDX-License-Identifier: MIT
//! NativeMetal V2 Phase 5: scan-out buffers and present (docs/present.md).
//!
//! The kernel side is PLJ110Render v2 ALLOC_SCANOUT / PRESENT_SCANOUT / RELEASE_SCANOUT and the
//! display timeline (FENCE_TIMELINE id 1); the display owner flips a scan-out once the bound
//! submission completed and never flips a failed one.
//!
//! This module keeps the per-device present state (scan-outs, deferred presents, counters) in a
//! registry keyed by the device, so it needs no field in `Device`: it reaches the device only
//! through the narrow accessors at the end of device.rs (`present_call`,
//! `present_kernel_submission`, `present_va_alloc` / `present_va_free`).
//!
//! Paths of one PRESENT_DRAWABLE (`PLJ110NmPresentPayload`):
//! - ZERO_COPY: the drawable texture is the scan-out itself (linear BGRA8 of the scan-out size).
//! - RESOLVE: any other source; the frontend records a BLIT_COPY_TEXTURE (meta COPY_IMAGE) into
//!   the scan-out before commit; counted. The emitter resolves the destination view of a scan-out
//!   id through [`scanout_target`].
//! - CPU_COPY: boot token `plj110_present_cpu_copy=1` (or no kernel scan-out): the frontend keeps the
//!   CoreAnimation / framebuffer CPU-copy path; counted.
//! - REFUSE: a source the resolve cannot express (scaling, multisample without resolve,
//!   compressed): the frame is dropped and counted, never shown stale.
//!
//! A present is queued to the kernel right after the frame's final submission is queued (display
//! fence published then, not after GPU completion). A commit still held behind an event wait is
//! deferred and queued by `plj110nm_present_pump`; a failed commit is dropped and counted.

use crate::device::*;
use crate::v1;
use crate::PLJ110NmDevice;
use std::sync::{Arc, Mutex, Weak};
use plj110nm_plan::desc::{mtl, TextureViewDesc};
use plj110nm_plan::emit::ImageView;
use plj110nm_plan::resource::TextureDesc;
use plj110nm_schema::*;

/// Leaf registry of live scan-outs for the emitter: (device address, scan-out id, target). The resolver
/// reads it while a commit holds the device, so it is never held across a call into the device (a present
/// holds the state lock and calls into the device; the two must not nest in opposite orders).
static VIEWS: Mutex<Vec<(usize, u64, ScanoutTarget)>> = Mutex::new(Vec::new());

fn sync_views(key: usize, s: &PresentState) {
    let mut v = VIEWS.lock().unwrap();
    v.retain(|e| e.0 != key);
    v.extend(s.scanouts.iter().filter(|x| !x.destroying && x.info.gpu_va != 0).map(|x| {
        (key, x.info.id, ScanoutTarget { gpu_va: x.info.gpu_va, bytes: x.info.bytes, stride: x.info.stride, width: x.info.width, height: x.info.height, pixel_format: x.info.pixel_format, kernel_handle: x.info.kernel_handle })
    }));
}

/// Re-publishes this device's live scan-outs to the emitter registry (after every change, outside the state lock).
fn sync_views_of(dev: &Arc<Device>) {
    let st = state(dev);
    let s = st.lock().unwrap();
    sync_views(Arc::as_ptr(dev) as usize, &s);
}

/// Emitter view of a scan-out id as a destination image (linear BGRA8 of the scan-out's size and stride).
/// None: not a live scan-out of this device.
pub(crate) fn scanout_image(dev: &Device, id: u64) -> Option<ImageView> {
    let key = dev as *const Device as usize;
    let t = VIEWS.lock().unwrap().iter().find(|e| e.0 == key && e.1 == id).map(|e| e.2)?;
    let texture = TextureDesc { format: t.pixel_format, width: t.width, height: t.height, depth: 1, layers: 1, levels: 1, samples: 1, layout: plj110nm_image_layout::LINEAR as u16, row_stride: t.stride as u64 };
    let desc = TextureViewDesc { texture, byte_offset: 0, pixel_format: t.pixel_format, texture_type: mtl::TEXTURE_TYPE_2D, base_level: 0, level_count: 1, base_layer: 0, layer_count: 1, swizzle: [2, 3, 4, 5], usage: mtl::USAGE_SHADER_WRITE };
    Some(ImageView { desc, resource_va: t.gpu_va })
}

pub const PATH_REFUSE: u32 = 0;
pub const PATH_ZERO_COPY: u32 = 1;
pub const PATH_RESOLVE: u32 = 2;
pub const PATH_CPU_COPY: u32 = 3;

pub const STATUS_QUEUED: u32 = 1;
pub const STATUS_DEFERRED: u32 = 2;
pub const STATUS_DROPPED: u32 = 3;
pub const STATUS_CPU_COPY: u32 = 4;

/// Source flag: the source texture is the scan-out's own storage.
pub const SOURCE_IS_SCANOUT: u32 = 1;
/// Scan-out ids live in their own namespace (never a resource-layer id).
pub const SCANOUT_ID_BIT: u64 = 1 << 62;
/// MTLPixelFormatBGRA8Unorm / _sRGB.
pub const MTL_BGRA8_UNORM: u32 = 80;
pub const MTL_BGRA8_SRGB: u32 = 81;

const OP_ALLOC_SCANOUT: u32 = plj110_render_operation_v2::ALLOC_SCANOUT;
const OP_PRESENT_SCANOUT: u32 = plj110_render_operation_v2::PRESENT_SCANOUT;
const OP_RELEASE_SCANOUT: u32 = plj110_render_operation_v2::RELEASE_SCANOUT;
const OP_FENCE_TIMELINE: u32 = plj110_render_operation_v2::FENCE_TIMELINE;
const OP_QUERY_CAPS2: u32 = plj110_render_operation_v2::QUERY_CAPS2;
const MAX_DEFERRED: usize = 8;
const SCANOUT_VA_ALIGN: u64 = 2 << 20;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmScanoutInfo {
    pub id: u64,
    pub gpu_va: u64,
    pub bytes: u64,
    pub kernel_handle: u32,
    pub slot: u32,
    pub width: u32,
    pub height: u32,
    pub stride: u32,
    pub pixel_format: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmScanoutInfo>() == 48);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmPresentCaps {
    pub scanout_count: u32,
    pub width: u32,
    pub height: u32,
    pub stride: u32,
    pub pixel_format: u32,
    pub display_hz: u32,
    pub cpu_copy: u32,
    pub afbc_scanout: u32,
    pub scanout_bytes: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmPresentCaps>() == 40);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmPresentSource {
    pub pixel_format: u32,
    pub width: u32,
    pub height: u32,
    pub layout: u32, // PLJ110NmImageLayout: 0 linear
    pub sample_count: u32,
    pub flags: u32, // SOURCE_IS_SCANOUT
    pub resource: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmPresentSource>() == 32);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmPresentResult {
    pub display_fence: u64,
    pub bound_submission: u64,
    pub path: u32,
    pub status: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmPresentResult>() == 24);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmPresentStats {
    pub zero_copy: u64,
    pub resolved: u64,
    pub cpu_copied: u64,
    pub dropped_failed: u64,
    pub dropped_refused: u64,
    pub deferred: u64,
    pub queued: u64,
    pub kernel_flipped: u64,
    pub kernel_dropped: u64,
    pub kernel_superseded: u64,
    pub display_fence: u64,
    pub display_gpu_timestamp: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmPresentStats>() == 96);

/// What the emitter needs to address a scan-out as a COPY_IMAGE / render target destination.
#[allow(dead_code)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ScanoutTarget {
    pub gpu_va: u64,
    pub bytes: u64,
    pub stride: u32,
    pub width: u32,
    pub height: u32,
    pub pixel_format: u32,
    pub kernel_handle: u32,
}

#[derive(Clone, Copy, Debug)]
struct Scanout {
    info: PLJ110NmScanoutInfo,
    destroying: bool,
}

#[derive(Clone, Copy, Debug)]
struct Deferred {
    payload: PLJ110NmPresentPayload,
    fence: PLJ110NmFenceToken,
    path: u32,
}

#[derive(Default)]
struct PresentState {
    cpu_copy: bool,
    scanouts: Vec<Scanout>,
    next_index: u64,
    deferred: Vec<Deferred>,
    stats: PLJ110NmPresentStats,
}

struct Entry {
    dev: Weak<Device>,
    st: Arc<Mutex<PresentState>>,
}

static REGISTRY: Mutex<Vec<Entry>> = Mutex::new(Vec::new());

fn state(dev: &Arc<Device>) -> Arc<Mutex<PresentState>> {
    let mut reg = REGISTRY.lock().unwrap();
    reg.retain(|e| e.dev.strong_count() > 0);
    if let Some(e) = reg.iter().find(|e| e.dev.upgrade().is_some_and(|d| Arc::ptr_eq(&d, dev))) {
        return e.st.clone();
    }
    let st = Arc::new(Mutex::new(PresentState::default()));
    reg.push(Entry { dev: Arc::downgrade(dev), st: st.clone() });
    st
}

fn kernel_err(what: &str, kr: i32) -> Error {
    let code = match kr {
        v1::KIO_RETURN_UNSUPPORTED => ERR_UNSUPPORTED,
        v1::KIO_RETURN_NO_MEMORY | v1::KIO_RETURN_NO_RESOURCES => ERR_NO_MEMORY,
        v1::KIO_RETURN_BAD_ARGUMENT => ERR_INVALID_ARG,
        _ => ERR_BACKEND,
    };
    Error::new(code, format!("{what}: IOKit=0x{:08x}", kr as u32))
}

/// Kernel scan-out capabilities (QUERY_CAPS2 with the PLJ110RenderCaps2Ext reply).
pub(crate) fn caps(dev: &Arc<Device>) -> PLJ110NmPresentCaps {
    let cpu_copy = state(dev).lock().unwrap().cpu_copy;
    let mut ext = PLJ110RenderCaps2Ext::default();
    let mut out = PLJ110NmPresentCaps { cpu_copy: cpu_copy as u32, ..Default::default() };
    if dev.present_call::<(), _>(OP_QUERY_CAPS2, None, Some(&mut ext)) == 0 && ext.base.abi == 2 && ext.base.bytes as usize == core::mem::size_of::<PLJ110RenderCaps2Ext>() {
        out.scanout_count = ext.scanout_count;
        out.width = ext.scanout_width;
        out.height = ext.scanout_height;
        out.stride = ext.scanout_stride;
        out.pixel_format = ext.scanout_format;
        out.display_hz = ext.display_hz;
        out.scanout_bytes = ext.scanout_bytes;
        out.afbc_scanout = ext.base.afbc_scanout; // 0 until hardware proves it
    }
    out
}

pub(crate) fn set_cpu_copy(dev: &Arc<Device>, on: bool) {
    state(dev).lock().unwrap().cpu_copy = on;
}

pub(crate) fn scanout_create(dev: &Arc<Device>, pixel_format: u32, width: u32, height: u32) -> Result<PLJ110NmScanoutInfo> {
    if pixel_format != MTL_BGRA8_UNORM && pixel_format != MTL_BGRA8_SRGB {
        return Err(Error::new(ERR_UNSUPPORTED, "scan-out is linear BGRA8 only (afbc_scanout 0)"));
    }
    // The kernel only allocates panel-sized scan-outs (ALLOC_SCANOUT refuses
    // any other extent), while the desktop drawable is narrower than the
    // panel (1242/1254 vs 1256). Asking for the drawable size therefore
    // always failed and every present fell back to the CPU full-screen
    // copy. Allocate the panel geometry instead and let classify_source
    // GPU-resolve the smaller drawable into it 1:1 (never stretched).
    // A request larger than the panel is refused, not cropped.
    let c = caps(dev);
    let (width, height) = if c.scanout_count != 0 && c.width != 0 && c.height != 0 {
        if width == 0 || height == 0 || width > c.width || height > c.height {
            return Err(Error::new(ERR_UNSUPPORTED, "scan-out request larger than the panel"));
        }
        (c.width, c.height)
    } else {
        (width, height)
    };
    let st = state(dev);
    let mut s = st.lock().unwrap();
    if s.cpu_copy {
        return Err(Error::new(ERR_UNSUPPORTED, "plj110_present_cpu_copy=1: CPU-copy present path"));
    }
    // The bits are the same for _sRGB; the kernel only knows BGRA8.
    let req = PLJ110RenderScanoutRequest { abi: 2, pixel_format: MTL_BGRA8_UNORM, width, height, layout: plj110nm_image_layout::LINEAR as u32, flags: 0 };
    let mut out = PLJ110RenderScanout::default();
    let kr = dev.present_call(OP_ALLOC_SCANOUT, Some(&req), Some(&mut out));
    if kr != 0 {
        return Err(kernel_err("allocate scan-out", kr));
    }
    if out.abi != 2 || out.handle == 0 || out.bytes == 0 || out.bytes % v1::HOST_PAGE != 0 || (out.stride_bytes as u64) < width as u64 * 4 {
        release_kernel(dev, out.handle);
        return Err(Error::new(ERR_BACKEND, "scan-out reply malformed"));
    }
    let va = match dev.present_va_alloc(out.bytes, SCANOUT_VA_ALIGN) {
        Ok(v) => v,
        Err(e) => {
            release_kernel(dev, out.handle);
            return Err(e);
        }
    };
    let map = v1::Mapping { abi: v1::ABI, handle: out.handle, flags: v1::GPU_READ | v1::GPU_WRITE, reserved: 0, buffer_offset: 0, gpu_address: va, bytes: out.bytes };
    let kr = dev.present_call::<_, ()>(v1::OP_MAP, Some(&map), None);
    if kr != 0 {
        dev.present_va_free(va, out.bytes);
        release_kernel(dev, out.handle);
        return Err(kernel_err("map scan-out", kr));
    }
    s.next_index += 1;
    let info = PLJ110NmScanoutInfo {
        id: SCANOUT_ID_BIT | s.next_index,
        gpu_va: va,
        bytes: out.bytes,
        kernel_handle: out.handle,
        slot: out.slot,
        width,
        height,
        stride: out.stride_bytes,
        pixel_format,
    };
    s.scanouts.push(Scanout { info, destroying: false });
    sync_views(Arc::as_ptr(dev) as usize, &s);
    Ok(info)
}

fn release_kernel(dev: &Device, handle: u32) -> i32 {
    if handle == 0 {
        return 0;
    }
    let r = PLJ110RenderScanoutRelease { abi: 2, handle };
    dev.present_call::<_, ()>(OP_RELEASE_SCANOUT, Some(&r), None)
}

/// Unmap + release. A scan-out still on the panel (while others exist) or still queued stays
/// alive and is retried by `pump`; returns true when it is gone.
fn try_destroy(dev: &Device, sc: &Scanout) -> bool {
    let map = v1::Mapping { abi: v1::ABI, handle: sc.info.kernel_handle, flags: v1::GPU_READ | v1::GPU_WRITE, reserved: 0, buffer_offset: 0, gpu_address: sc.info.gpu_va, bytes: sc.info.bytes };
    if sc.info.gpu_va != 0 {
        let kr = dev.present_call::<_, ()>(v1::OP_UNMAP, Some(&map), None);
        if kr == 0 {
            dev.present_va_free(sc.info.gpu_va, sc.info.bytes);
        } else {
            return false;
        }
    }
    release_kernel(dev, sc.info.kernel_handle) == 0
}

pub(crate) fn scanout_destroy(dev: &Arc<Device>, id: u64) -> Result<bool> {
    let r = scanout_destroy_locked(dev, id);
    sync_views_of(dev);
    r
}

fn scanout_destroy_locked(dev: &Arc<Device>, id: u64) -> Result<bool> {
    let st = state(dev);
    let mut s = st.lock().unwrap();
    let Some(i) = s.scanouts.iter().position(|x| x.info.id == id) else { return Err(Error::new(ERR_INVALID_ARG, "scan-out id")) };
    if s.deferred.iter().any(|d| d.payload.scanout == id) {
        s.scanouts[i].destroying = true;
        return Ok(false);
    }
    let sc = s.scanouts[i];
    if try_destroy(dev, &sc) {
        s.scanouts.remove(i);
        Ok(true)
    } else {
        // Unmapped but on the panel: the kernel keeps it until another frame replaces it.
        s.scanouts[i].info.gpu_va = 0;
        s.scanouts[i].destroying = true;
        Ok(false)
    }
}

/// Emitter hook (owner R calls it; docs/present.md): destination of a COPY_IMAGE / render pass
/// naming a scan-out id. Not called inside this crate yet.
#[allow(dead_code)]
pub(crate) fn scanout_target(dev: &Arc<Device>, id: u64) -> Option<ScanoutTarget> {
    if id & SCANOUT_ID_BIT == 0 {
        return None;
    }
    let st = state(dev);
    let s = st.lock().unwrap();
    s.scanouts.iter().find(|x| x.info.id == id && !x.destroying).map(|x| ScanoutTarget {
        gpu_va: x.info.gpu_va,
        bytes: x.info.bytes,
        stride: x.info.stride,
        width: x.info.width,
        height: x.info.height,
        pixel_format: x.info.pixel_format,
        kernel_handle: x.info.kernel_handle,
    })
}

/// Pure classification (host-tested): which path a source takes into a scan-out.
pub fn classify_source(cpu_copy: bool, target: Option<&PLJ110NmScanoutInfo>, src: &PLJ110NmPresentSource) -> u32 {
    if cpu_copy {
        return PATH_CPU_COPY;
    }
    let Some(t) = target else { return PATH_CPU_COPY };
    let bgra = src.pixel_format == MTL_BGRA8_UNORM || src.pixel_format == MTL_BGRA8_SRGB;
    let single = src.sample_count <= 1;
    if src.flags & SOURCE_IS_SCANOUT != 0 {
        return if bgra && single && src.width == t.width && src.height == t.height && src.layout == plj110nm_image_layout::LINEAR as u32 { PATH_ZERO_COPY } else { PATH_REFUSE };
    }
    // COPY_IMAGE copies texels 1:1 at the origin: a source no larger than
    // the scan-out resolves without scaling (the desktop drawable is
    // narrower than the panel; the uncovered strip keeps the slot's prior
    // contents, it is never stretched over). Larger than the scan-out
    // would crop, MSAA must resolve in the pass first, and the format must
    // be one the meta shader converts to BGRA8.
    if !single || src.width == 0 || src.height == 0 || src.width > t.width || src.height > t.height || !resolvable_format(src.pixel_format) {
        return PATH_REFUSE;
    }
    PATH_RESOLVE
}

/// Colour formats COPY_IMAGE can write as BGRA8 (uncompressed 8-bit-per-channel and the
/// common float/10-bit render formats). Anything else is refused, not shown wrong.
fn resolvable_format(f: u32) -> bool {
    matches!(f, 70 | 71 | 80 | 81 | 90 | 94 | 115 | 125 | 552 | 553 | 554 | 555)
}

pub(crate) fn classify(dev: &Arc<Device>, scanout: u64, src: &PLJ110NmPresentSource) -> u32 {
    let st = state(dev);
    let s = st.lock().unwrap();
    let t = s.scanouts.iter().find(|x| x.info.id == scanout && !x.destroying).map(|x| x.info);
    classify_source(s.cpu_copy, t.as_ref(), src)
}

fn count_path(s: &mut PresentState, path: u32) {
    match path {
        PATH_ZERO_COPY => s.stats.zero_copy += 1,
        PATH_RESOLVE => s.stats.resolved += 1,
        _ => {}
    }
}

/// Try to hand one present to the kernel. Ok(Some(result)) = settled (queued or dropped);
/// Ok(None) = commit still held: keep it deferred.
fn try_queue(dev: &Device, s: &mut PresentState, d: &Deferred) -> Option<PLJ110NmPresentResult> {
    let mut res = PLJ110NmPresentResult { path: d.path, ..Default::default() };
    let Some(sc) = s.scanouts.iter().find(|x| x.info.id == d.payload.scanout).map(|x| x.info) else {
        s.stats.dropped_refused += 1;
        res.status = STATUS_DROPPED;
        return Some(res);
    };
    match dev.present_kernel_submission(&d.fence) {
        None => None,
        Some(Err(())) => {
            s.stats.dropped_failed += 1;
            res.status = STATUS_DROPPED;
            Some(res)
        }
        Some(Ok(sub)) => {
            let req = PLJ110RenderPresentRequest {
                abi: 2,
                scanout: sc.kernel_handle,
                submission_id: sub, // 0: already complete -> bind to the latest queued (never early)
                present_id: d.payload.present_id,
                target_time_ns: d.payload.target_time_ns,
                min_duration_ns: d.payload.min_duration_ns,
                flags: 0,
                reserved: 0,
            };
            let mut rep = PLJ110RenderPresentReply::default();
            let kr = dev.present_call(OP_PRESENT_SCANOUT, Some(&req), Some(&mut rep));
            if rep.abi == 2 {
                s.stats.kernel_flipped = rep.flipped;
                s.stats.kernel_dropped = rep.dropped;
                s.stats.kernel_superseded = rep.superseded;
            }
            match kr {
                0 => {
                    s.stats.queued += 1;
                    count_path(s, d.path);
                    res.status = STATUS_QUEUED;
                    res.display_fence = rep.display_fence;
                    res.bound_submission = rep.bound_submission;
                    Some(res)
                }
                v1::KIO_RETURN_NO_RESOURCES => None, // display queue full: retry on the next pump
                v1::KIO_RETURN_NOT_READY => {
                    s.stats.dropped_failed += 1; // failed / uncertain context: never flips
                    res.status = STATUS_DROPPED;
                    Some(res)
                }
                _ => {
                    // NotPermitted (lease lost), BadArgument (scan-out gone): refused, counted.
                    s.stats.dropped_refused += 1;
                    res.status = STATUS_DROPPED;
                    Some(res)
                }
            }
        }
    }
}

/// PRESENT_DRAWABLE after commit. `fence` is the commit's token (its final submission).
pub(crate) fn queue(dev: &Arc<Device>, payload: &PLJ110NmPresentPayload, fence: PLJ110NmFenceToken, path: u32) -> PLJ110NmPresentResult {
    let st = state(dev);
    let mut s = st.lock().unwrap();
    let mut res = PLJ110NmPresentResult { path, ..Default::default() };
    match path {
        PATH_CPU_COPY => {
            s.stats.cpu_copied += 1;
            res.status = STATUS_CPU_COPY;
            return res;
        }
        PATH_ZERO_COPY | PATH_RESOLVE => {}
        _ => {
            s.stats.dropped_refused += 1;
            res.status = STATUS_DROPPED;
            return res;
        }
    }
    let d = Deferred { payload: *payload, fence, path };
    match try_queue(dev, &mut s, &d) {
        Some(r) => r,
        None => {
            if s.deferred.len() == MAX_DEFERRED {
                s.deferred.remove(0);
                s.stats.dropped_refused += 1;
            }
            s.deferred.push(d);
            s.stats.deferred += 1;
            res.status = STATUS_DEFERRED;
            res
        }
    }
}

/// Retry deferred presents (held commits released, display queue drained) and destroys that
/// waited for them. Returns the number still deferred.
pub(crate) fn pump(dev: &Arc<Device>) -> u32 {
    let n = pump_locked(dev);
    sync_views_of(dev);
    n
}

fn pump_locked(dev: &Arc<Device>) -> u32 {
    let st = state(dev);
    let mut s = st.lock().unwrap();
    let pending = core::mem::take(&mut s.deferred);
    for d in pending {
        if try_queue(dev, &mut s, &d).is_none() {
            s.deferred.push(d);
        }
    }
    let doomed: Vec<Scanout> = s.scanouts.iter().filter(|x| x.destroying).copied().collect();
    for sc in doomed {
        if s.deferred.iter().any(|d| d.payload.scanout == sc.info.id) {
            continue;
        }
        if try_destroy(dev, &sc) {
            s.scanouts.retain(|x| x.info.id != sc.info.id);
        } else if let Some(x) = s.scanouts.iter_mut().find(|x| x.info.id == sc.info.id) {
            x.info.gpu_va = 0;
        }
    }
    s.deferred.len() as u32
}

pub(crate) fn stats(dev: &Arc<Device>) -> PLJ110NmPresentStats {
    let st = state(dev);
    let mut out = st.lock().unwrap().stats;
    let q = PLJ110RenderTimelineRequest { abi: 2, op: plj110_render_timeline_op::QUERY, timeline_id: PLJ110_RENDER_DISPLAY_TIMELINE, value: 0, timeout_ns: 0 };
    let mut r = PLJ110RenderTimelineReply::default();
    if dev.present_call(OP_FENCE_TIMELINE, Some(&q), Some(&mut r)) == 0 && r.timeline_id == PLJ110_RENDER_DISPLAY_TIMELINE {
        out.display_fence = r.completed_value;
        out.display_gpu_timestamp = r.gpu_timestamp;
    }
    out
}

/// Frontend teardown before plj110nm_device_close: every scan-out goes back (the kernel also cleans
/// up on client close), the registry entry is dropped.
pub(crate) fn detach(dev: &Arc<Device>) {
    let st = state(dev);
    {
        let mut s = st.lock().unwrap();
        s.deferred.clear();
        let all = core::mem::take(&mut s.scanouts);
        for sc in all {
            // A refusal (on the panel) is left to the kernel's client-close cleanup.
            let _ = try_destroy(dev, &sc);
        }
        sync_views(Arc::as_ptr(dev) as usize, &s);
    }
    REGISTRY.lock().unwrap().retain(|e| e.dev.upgrade().is_some_and(|d| !Arc::ptr_eq(&d, dev)));
}

/// Device of an exported handle (null = None).
pub(crate) fn device(dev: *const PLJ110NmDevice) -> Option<Arc<Device>> {
    // SAFETY: the frontend passes a live device handle; its lifetime ends at plj110nm_device_close.
    unsafe { dev.as_ref() }.map(|d| d.0.clone())
}

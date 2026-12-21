// SPDX-License-Identifier: MIT
//! Compute and blit commits: the upload window, the TLS/WLS scratch pool, and the resolver the
//! planner's emitter calls back into. Sync-only commits never reach this file, so they keep the
//! Phase 1 stream and kernel calls exactly.
//!
//! Lifetimes: an upload chunk and the scratch blocks of a batch are owned by a placeholder id while
//! the batch is held; the submission id replaces it (bind) when the batch is submitted. A batch
//! whose emit or event check fails releases both at once (discard); a failed kernel submit
//! quarantines the chunk (abandon), since the GPU may still read it.

use super::*;
use plj110nm_plan::desc::{self, DepthStencilDesc, SamplerDesc, DESC_BYTES};
use plj110nm_plan::dispatch::ComputeProps;
use plj110nm_plan::emit::{self, ComputeShader, GfxShader, GpuRange, ImageView, RenderPipeline, Resolver};
use plj110nm_plan::ring::UploadRing;
use plj110nm_plan::upload::{ScratchPool, Upload};
use plj110nm_plan::PlanError;

/// Upload ring window (CPU-written, GPU-read).
pub(super) const UPLOAD_BYTES: u64 = 16 << 20;
/// What one batch may reserve from the window.
pub(super) const UPLOAD_BATCH_BYTES: u64 = 1 << 20;
/// TLS / WLS pool (GPU-only).
/// Per-batch draw heaps (4 MiB of chunks + 512 KiB geometry) are deferred-freed: room for several in flight.
pub(super) const SCRATCH_BYTES: u64 = 48 << 20;
/// Placeholder owners of held batches live above every submission id.
pub(super) const PENDING: u64 = 1 << 62;
/// Bounded retries when the upload window is full (each retry waits for the oldest submission).
const RESERVE_ROUNDS: usize = 64;

struct Window {
    handle: u32,
    memory_type: u32,
    cpu: *mut u8,
    va: u64,
    bytes: u64,
}

pub(super) struct UploadWindow {
    win: Window,
    ring: UploadRing,
}

pub(super) struct ScratchWindow {
    win: Window,
    pool: ScratchPool,
}

#[derive(Default)]
pub(super) struct ComputeState {
    upload: Option<UploadWindow>,
    scratch: Option<ScratchWindow>,
    large_scratch: Option<Window>,
    render_heap: Option<Window>,
    /// First submitted id that emitted the persistent `render_heap` init branch.
    /// Once `timeline.completed() >= id`, subsequent batches omit the init branch.
    render_heap_init_sub: Option<u64>,
}

impl ComputeState {
    pub(super) fn upload_slice(&self, off: usize, len: usize) -> &[u8] {
        let Some(u) = self.upload.as_ref() else {
            return &[];
        };
        let end = off.saturating_add(len);
        if end > u.win.bytes as usize || len == 0 {
            return &[];
        }
        unsafe { core::slice::from_raw_parts(u.win.cpu.add(off), len) }
    }
}

/// What a batch holds in the windows until its submission exists.
pub(super) struct Staged {
    owner: u64,
    pub(super) stream_va: Option<u64>,
    /// GPU address of the fragment subqueue stream (render passes), in the batch's upload window.
    pub(super) frag_va: Option<u64>,
    /// GPU address of the compute subqueue stream of a mixed batch, in the batch's upload window.
    pub(super) compute_va: Option<u64>,
    scratch: Vec<(u64, u64)>,
    used_render_heap: bool,
}

fn plan_err(e: &Error) -> PlanError {
    match e.code {
        ERR_UNSUPPORTED => PlanError::Unsupported("compute resource not available"),
        ERR_NO_MEMORY => PlanError::Exhausted("compute resource"),
        _ => PlanError::Malformed("compute resource"),
    }
}

/// Resolves the emitter's queries against the device state, under the device lock.
pub(super) struct DeviceResolver<'a> {
    pub(super) dev: &'a Device,
    pub(super) g: &'a mut Inner,
    pub(super) seq: u64,
    pub(super) scratch: &'a mut Vec<(u64, u64)>,
    pub(super) last_err: Option<Error>,
    pub(super) used_render_heap: bool,
}

impl DeviceResolver<'_> {
    fn map_err(&mut self, e: Error) -> PlanError {
        let pe = plan_err(&e);
        self.last_err = Some(e);
        pe
    }
}

fn nearest_clamp() -> SamplerDesc {
    SamplerDesc {
        min_filter: desc::mtl::FILTER_NEAREST,
        mag_filter: desc::mtl::FILTER_NEAREST,
        mip_filter: desc::mtl::FILTER_NEAREST,
        address_s: desc::mtl::ADDRESS_CLAMP_TO_EDGE,
        address_t: desc::mtl::ADDRESS_CLAMP_TO_EDGE,
        address_r: desc::mtl::ADDRESS_CLAMP_TO_EDGE,
        border_color: desc::mtl::BORDER_TRANSPARENT_BLACK,
        compare: desc::mtl::COMPARE_NEVER,
        max_anisotropy: 1,
        normalized: true,
        lod_average: false,
        lod_min: 0.0,
        lod_max: 1000.0,
    }
}

fn linear_clamp() -> SamplerDesc {
    SamplerDesc { min_filter: desc::mtl::FILTER_LINEAR, mag_filter: desc::mtl::FILTER_LINEAR, mip_filter: desc::mtl::MIP_NOT_MIPMAPPED, ..nearest_clamp() }
}

impl Resolver for DeviceResolver<'_> {
    fn compute_pipeline(&mut self, pipeline: u64) -> std::result::Result<ComputeShader, PlanError> {
        let shader = Device::compute_pipeline_shader(self.g, pipeline).map_err(|_| PlanError::Malformed("unknown compute pipeline"))?;
        Device::compute_shader_of(self.g, shader).map_err(|e| self.map_err(e))
    }

    fn render_pipeline(&mut self, pipeline: u64) -> std::result::Result<RenderPipeline, PlanError> {
        Device::render_view(self.g, pipeline).map_err(|_| PlanError::Malformed("unknown render pipeline"))
    }

    fn draw_probes_enabled(&self) -> bool {
        super::DRAW_PROBES.load(std::sync::atomic::Ordering::Relaxed)
    }
    fn draw_probe_binary(&self, spd: u64) -> Option<GpuRange> {
        Device::draw_probe_binary(self.g, spd)
    }

    fn depth_stencil(&mut self, state: u64) -> std::result::Result<DepthStencilDesc, PlanError> {
        Device::depth_stencil_desc(self.g, state).map_err(|_| PlanError::Malformed("unknown depth/stencil state"))
    }

    fn buffer(&mut self, t: PLJ110NmResourceToken) -> std::result::Result<GpuRange, PlanError> {
        let (va, bytes) = Device::live_gpu_range(self.g, t.id).map_err(|_| PlanError::Malformed(Device::dead_reason(self.g, t.id)))?;
        Device::mark_used(self.g, t.id, self.seq);
        Ok(GpuRange { va, bytes })
    }

    fn read_buffer(&mut self, t: PLJ110NmResourceToken, offset: u64, len: u64) -> std::result::Result<Vec<u8>, PlanError> {
        let (cpu, bytes) = Device::live_cpu_range(self.g, t.id).map_err(|_| PlanError::Malformed(Device::dead_reason(self.g, t.id)))?;
        if offset.checked_add(len).map_or(true, |end| end > bytes) {
            return Err(PlanError::Malformed("read outside the resource"));
        }
        Device::mark_used(self.g, t.id, self.seq);
        // SAFETY: the range lies inside the live CPU mapping of the resource, and the resolver holds the device lock.
        Ok(unsafe { core::slice::from_raw_parts(cpu.add(offset as usize), len as usize) }.to_vec())
    }

    fn image(&mut self, view: u64) -> std::result::Result<ImageView, PlanError> {
        if view & crate::present::SCANOUT_ID_BIT != 0 {
            return crate::present::scanout_image(self.dev, view).ok_or(PlanError::Malformed("unknown scan-out"));
        }
        let (desc, resource) = Device::view_snapshot(self.g, view).map_err(|_| PlanError::Malformed("unknown texture view"))?;
        let (va, _) = Device::live_gpu_range(self.g, resource).map_err(|_| PlanError::Malformed("texture view resource released"))?;
        Device::mark_used(self.g, resource, self.seq);
        Ok(ImageView { desc, resource_va: va })
    }

    fn sampler(&mut self, sampler: u64) -> std::result::Result<[u8; DESC_BYTES], PlanError> {
        Device::sampler_snapshot(self.g, sampler).map_err(|_| PlanError::Malformed("unknown sampler"))
    }

    fn dummy_sampler(&mut self) -> std::result::Result<[u8; DESC_BYTES], PlanError> {
        desc::sampler(&nearest_clamp())
    }

    fn linear_sampler(&mut self) -> std::result::Result<[u8; DESC_BYTES], PlanError> {
        desc::sampler(&linear_clamp())
    }

    fn meta_shader(&mut self, kind: u32, pixel_format: u32, dim: u32, flags: u32) -> std::result::Result<ComputeShader, PlanError> {
        let shader = self.dev.meta_shader_locked(self.g, kind, pixel_format, dim, flags).map_err(|e| self.map_err(e))?;
        Device::compute_shader_of(self.g, shader).map_err(|e| self.map_err(e))
    }

    fn preload_shader(&mut self, kind: u32, pixel_format: u32, flags: u32) -> std::result::Result<GfxShader, PlanError> {
        let shader = self.dev.meta_shader_locked(self.g, kind, pixel_format, 1, flags).map_err(|e| self.map_err(e))?;
        Device::fragment_meta_view(self.g, shader).map_err(|e| self.map_err(e))
    }

    fn preload_color_mrt(&mut self, key: &emit::PreloadColorKey) -> std::result::Result<GfxShader, PlanError> {
        let shader = self.dev.preload_shader_mrt_locked(self.g, key).map_err(|e| self.map_err(e))?;
        Device::fragment_meta_view(self.g, shader).map_err(|e| self.map_err(e))
    }

    fn props(&self) -> ComputeProps {
        self.dev.compute_props(self.g)
    }

    fn scratch(&mut self, bytes: u64, align: u64) -> std::result::Result<u64, PlanError> {
        if bytes > SCRATCH_BYTES {
            let need = bytes.next_multiple_of(v1::HOST_PAGE);
            if need > (384 << 20) {
                return Err(self.map_err(Error::new(ERR_NO_MEMORY, format!("scratch request {bytes} exceeds 384 MiB"))));
            }
            let reuse = self.g.compute.large_scratch.as_ref().is_some_and(|w| w.bytes >= need);
            if !reuse {
                if let Some(old) = self.g.compute.large_scratch.take() {
                    self.dev.window_release(self.g, old);
                }
                let win = self.dev.window_alloc(self.g, need, v1::GPU_READ | v1::GPU_WRITE, false).map_err(|e| self.map_err(e))?;
                self.g.compute.large_scratch = Some(win);
            }
            return Ok(self.g.compute.large_scratch.as_ref().unwrap().va);
        }
        let (off, va) = self.dev.scratch_alloc(self.g, bytes, align).map_err(|e| self.map_err(e))?;
        self.scratch.push((off, bytes));
        Ok(va)
    }

    fn render_heap(&mut self, bytes: u64) -> std::result::Result<Option<u64>, PlanError> {
        if self.g.compute.render_heap.is_none() {
            let bytes = bytes.next_multiple_of(v1::HOST_PAGE);
            let win = self.dev.window_alloc(self.g, bytes, v1::GPU_READ | v1::GPU_WRITE, false).map_err(|e| self.map_err(e))?;
            self.g.compute.render_heap = Some(win);
            self.g.compute.render_heap_init_sub = None;
        }
        self.used_render_heap = true;
        Ok(self.g.compute.render_heap.as_ref().map(|win| win.va))
    }

    fn render_heap_ready(&self) -> bool {
        self.g
            .compute
            .render_heap_init_sub
            .is_some_and(|id| self.g.timeline.completed() >= id)
    }

    fn argbuf_heaps(&mut self) -> std::result::Result<Option<(GpuRange, GpuRange)>, PlanError> {
        let h = self.dev.argbuf_heaps_locked(self.g).map_err(|e| self.map_err(e))?;
        Ok(Some((GpuRange { va: h[0], bytes: h[1] }, GpuRange { va: h[2], bytes: h[3] })))
    }
}

/// Keeps the placeholder-owned chunk and scratch blocks of a batch that is now submitted (id).
pub(super) fn bind(g: &mut Inner, staged: Option<Staged>, id: u64) {
    if let Some(s) = staged {
        if s.used_render_heap && g.compute.render_heap_init_sub.is_none() {
            g.compute.render_heap_init_sub = Some(id);
        }
        if let Some(u) = g.compute.upload.as_mut() {
            u.ring.rebind(s.owner, id);
        }
        if let Some(sc) = g.compute.scratch.as_mut() {
            for (off, bytes) in s.scratch {
                sc.pool.defer_free(id, off, bytes);
            }
        }
    }
}

/// Releases a batch that never reached the kernel (emit or validation failed): freed at the next reap.
pub(super) fn discard(g: &mut Inner, staged: Option<Staged>) {
    if let Some(s) = staged {
        if let Some(u) = g.compute.upload.as_mut() {
            u.ring.rebind(s.owner, 0);
        }
        if let Some(sc) = g.compute.scratch.as_mut() {
            for (off, bytes) in s.scratch {
                sc.pool.defer_free(0, off, bytes);
            }
        }
    }
}

/// Retires a batch whose kernel submit failed: its chunk stays owned forever.
pub(super) fn abandon(g: &mut Inner, staged: Option<Staged>) {
    if let Some(s) = staged {
        if let Some(u) = g.compute.upload.as_mut() {
            u.ring.quarantine(s.owner);
        }
    }
}

impl Device {
    /// A kernel-mapped window: GPU-visible, optionally CPU-mapped too.
    fn window_alloc(&self, g: &mut Inner, bytes: u64, flags: u32, cpu: bool) -> Result<Window> {
        let mut buf = v1::Buffer::default();
        let req = v1::Allocation { abi: v1::ABI, flags, bytes, host_address: 0 };
        let kr = self.ops.call(v1::OP_ALLOCATE, Some(&req), Some(&mut buf));
        if kr != 0 {
            return Err(Error::kernel("allocate compute window", kr));
        }
        let mut win = Window { handle: buf.handle, memory_type: buf.memory_type, cpu: core::ptr::null_mut(), va: 0, bytes };
        if cpu {
            let mut mapped = 0u64;
            // SAFETY: ops contract; a mapping of at least `bytes` or null.
            let p = unsafe { (self.ops.map_cpu.unwrap())(self.ops.ctx, buf.memory_type, &mut mapped) };
            if p.is_null() || mapped < bytes {
                self.window_release(g, win);
                return Err(Error::new(ERR_BACKEND, "map compute window"));
            }
            win.cpu = p.cast();
        }
        let va = match g.va.alloc(bytes, 65536).map_err(Error::from) {
            Ok(v) => v,
            Err(e) => {
                self.window_release(g, win);
                return Err(e);
            }
        };
        let map = v1::Mapping { abi: v1::ABI, handle: buf.handle, flags, reserved: 0, buffer_offset: 0, gpu_address: va, bytes };
        let kr = self.ops.call::<_, ()>(v1::OP_MAP, Some(&map), None);
        if kr != 0 {
            g.va.free(va, bytes).ok();
            self.window_release(g, win);
            return Err(Error::kernel("map compute window", kr));
        }
        win.va = va;
        Ok(win)
    }

    fn window_release(&self, g: &mut Inner, w: Window) {
        if w.va != 0 {
            let map = v1::Mapping { abi: v1::ABI, handle: w.handle, flags: 0, reserved: 0, buffer_offset: 0, gpu_address: w.va, bytes: w.bytes };
            if self.ops.call::<_, ()>(v1::OP_UNMAP, Some(&map), None) == 0 {
                g.va.free(w.va, w.bytes).ok();
            }
        }
        if !w.cpu.is_null() {
            // SAFETY: the pointer came from map_cpu for this memory type.
            unsafe { (self.ops.unmap_cpu.unwrap())(self.ops.ctx, w.memory_type, w.cpu.cast()) };
        }
        let h = v1::Handle { abi: v1::ABI, handle: w.handle };
        self.ops.call::<_, ()>(v1::OP_RELEASE, Some(&h), None);
    }

    /// Creates the upload window and the scratch pool on the first compute or blit commit.
    fn compute_ensure(&self, g: &mut Inner) -> Result<()> {
        if g.compute.upload.is_none() {
            // The GPU writes tiler descriptors and sync counters into this window too.
            let win = self.window_alloc(g, UPLOAD_BYTES, v1::GPU_READ | v1::GPU_WRITE, true)?;
            g.compute.upload = Some(UploadWindow { win, ring: UploadRing::new(UPLOAD_BYTES) });
        }
        if g.compute.scratch.is_none() {
            let win = self.window_alloc(g, SCRATCH_BYTES, v1::GPU_READ | v1::GPU_WRITE, false)?;
            let pool = ScratchPool::new(SCRATCH_BYTES).map_err(Error::from)?;
            g.compute.scratch = Some(ScratchWindow { win, pool });
        }
        Ok(())
    }

    pub(super) fn compute_teardown(&self, g: &mut Inner) {
        if let Some(u) = g.compute.upload.take() {
            self.window_release(g, u.win);
        }
        if let Some(s) = g.compute.scratch.take() {
            self.window_release(g, s.win);
        }
        if let Some(ls) = g.compute.large_scratch.take() {
            self.window_release(g, ls);
        }
        if let Some(heap) = g.compute.render_heap.take() {
            self.window_release(g, heap);
        }
        g.compute.render_heap_init_sub = None;
    }

    /// Reserves `bytes` of the upload window for one batch, waiting for the oldest submission if needed.
    fn upload_reserve<'a>(&'a self, mut g: std::sync::MutexGuard<'a, Inner>, bytes: u64) -> (std::sync::MutexGuard<'a, Inner>, Result<u64>) {
        for _ in 0..RESERVE_ROUNDS {
            if g.closed || g.failed {
                return (g, Err(Error::new(ERR_LOST, "device lost")));
            }
            let done = g.timeline.completed();
            let (res, oldest) = {
                let ring = match g.compute.upload.as_mut() {
                    Some(u) => &mut u.ring,
                    None => return (g, Err(Error::new(ERR_BACKEND, "upload window not created"))),
                };
                ring.retire(done);
                (ring.reserve(bytes), ring.oldest_owner())
            };
            match res {
                Ok(off) => return (g, Ok(off)),
                Err(PlanError::Exhausted(what)) => match oldest {
                    // Held batches (placeholder owners) cannot be waited for; only submissions can.
                    Some(id) if id < PENDING => {
                        let (ng, r) = self.kernel_wait(g, id, Duration::from_millis(self.wait_timeout_ms));
                        g = ng;
                        if let Err(err) = r {
                            return (g, Err(err));
                        }
                    }
                    _ => return (g, Err(Error::new(ERR_NO_MEMORY, what))),
                },
                Err(e) => return (g, Err(e.into())),
            }
        }
        (g, Err(Error::new(ERR_NO_MEMORY, "upload window stayed full")))
    }

    fn scratch_alloc(&self, g: &mut Inner, bytes: u64, align: u64) -> Result<(u64, u64)> {
        let s = g.compute.scratch.as_mut().ok_or_else(|| Error::new(ERR_BACKEND, "scratch pool not created"))?;
        let off = s.pool.alloc(bytes, align).map_err(Error::from)?;
        Ok((off, s.win.va + off))
    }

    pub(super) fn compute_props(&self, g: &Inner) -> ComputeProps {
        ComputeProps::from_caps(
            g.caps.shader_present,
            g.caps.max_threads,
            g.caps.max_workgroup_threads,
            g.caps.thread_features,
            g.caps.tls_alloc,
        )
    }

    /// Emits a batch that has compute or blit work: reserves the upload window, lowers, copies the
    /// upload image (and, for streams larger than a ring slot, the stream) into the window.
    /// Emits a batch with GPU work in a 1 MiB upload window; a batch that does not fit (CoreAnimation
    /// frames with many filter passes: 525/526/528 "batch upload exceeds its reservation" dropped the
    /// frame) is emitted again in a window of the whole ring, after the in-flight uploads drained.
    pub(super) fn emit_gpu<'a>(&'a self, g: std::sync::MutexGuard<'a, Inner>, view: &BatchView<'_>, seq: u64) -> (std::sync::MutexGuard<'a, Inner>, Result<(Emitted, Option<Staged>)>) {
        let (g, first) = self.emit_gpu_window(g, view, seq, UPLOAD_BATCH_BYTES);
        match first {
            Err(e) if e.code == ERR_NO_MEMORY && e.message.contains("exceed") && UPLOAD_BYTES > UPLOAD_BATCH_BYTES => {
                self.emit_gpu_window(g, view, seq, UPLOAD_BYTES)
            }
            r => (g, r),
        }
    }

    fn emit_gpu_window<'a>(&'a self, mut g: std::sync::MutexGuard<'a, Inner>, view: &BatchView<'_>, seq: u64, win: u64) -> (std::sync::MutexGuard<'a, Inner>, Result<(Emitted, Option<Staged>)>) {
        if let Err(e) = self.compute_ensure(&mut g) {
            return (g, Err(e));
        }
        let done = g.timeline.completed();
        if let Some(s) = g.compute.scratch.as_mut() {
            if let Err(e) = s.pool.reap(done).map_err(Error::from) {
                return (g, Err(e));
            }
        }
        let (ng, off_res) = self.upload_reserve(g, win);
        g = ng;
        let off = match off_res {
            Ok(o) => o,
            Err(e) => return (g, Err(e)),
        };
        let (base, cpu, win_handle) = {
            let u = g.compute.upload.as_ref().expect("ensured");
            (u.win.va + off, u.win.cpu, u.win.handle)
        };
        let mut scratch = Vec::new();
        let mut emit_scratch = g.emit_scratch.take().unwrap_or_else(|| Box::new(emit::EmitScratch::new()));
        // SAFETY: [off, off + win) lies inside the upload window reserved above; no GPU job owns it.
        let (res, upload_bytes, last_err, used_render_heap) = {
            let mut up = unsafe { Upload::from_raw_parts(base, cpu.add(off as usize), win) };
            let mut r = DeviceResolver { dev: self, g: &mut *g, seq, scratch: &mut scratch, last_err: None, used_render_heap: false };
            let res = emit::emit_with_scratch(view, &mut r, &mut up, &mut emit_scratch);
            let used = up.used();
            (res, used, r.last_err, r.used_render_heap)
        };
        g.emit_scratch = Some(emit_scratch);
        let fail = |g: &mut Inner, scratch: Vec<(u64, u64)>, e: PlanError| -> Error {
            if let Some(u) = g.compute.upload.as_mut() {
                u.ring.cancel();
            }
            discard(g, Some(Staged { owner: 0, stream_va: None, frag_va: None, compute_va: None, scratch, used_render_heap: false }));
            Error::from(e)
        };
        let mut emitted = match res {
            Ok(e) => e,
            Err(e) => {
                let err = fail(&mut g, scratch, e);
                return (g, Err(last_err.unwrap_or(err)));
            }
        };
        let stream_bytes = emitted.stream.len_bytes() as u64;
        let mut total = upload_bytes;
        let mut stream_off = None;
        let frag_bytes = emitted.fragment.as_ref().map_or(0, |f| f.len_bytes() as u64);
        let compute_bytes = emitted.compute.as_ref().map_or(0, |c| c.len_bytes() as u64);
        if stream_bytes > RING_SLOT {
            let at = total.div_ceil(256) * 256;
            if at + stream_bytes > win {
                let err = fail(&mut g, scratch, PlanError::Exhausted("stream and upload exceed one batch window"));
                return (g, Err(err));
            }
            stream_off = Some(at);
            total = at + stream_bytes;
        }
        // The fragment stream (render passes) follows, 256-byte aligned.
        let mut frag_off = None;
        if frag_bytes > 0 {
            let at = total.div_ceil(256) * 256;
            if at + frag_bytes > win {
                let err = fail(&mut g, scratch, PlanError::Exhausted("fragment stream and upload exceed one batch window"));
                return (g, Err(err));
            }
            frag_off = Some(at);
            total = at + frag_bytes;
        }
        // The compute stream of a mixed batch follows the fragment stream, 256-byte aligned.
        let mut compute_off = None;
        if compute_bytes > 0 {
            let at = total.div_ceil(256) * 256;
            if at + compute_bytes > win {
                let err = fail(&mut g, scratch, PlanError::Exhausted("compute stream and upload exceed one batch window"));
                return (g, Err(err));
            }
            compute_off = Some(at);
            total = at + compute_bytes;
        }
        if total > win {
            let err = fail(&mut g, scratch, PlanError::Exhausted("batch upload exceeds one window"));
            return (g, Err(err));
        }
        // SAFETY: [off, off + total) lies inside the window reserved above; no GPU job owns it.
        unsafe {
            if let Some(at) = stream_off {
                let dst = core::slice::from_raw_parts_mut(cpu.add((off + at) as usize), stream_bytes as usize);
                emitted.stream.write_le(dst);
            }
            if let (Some(at), Some(f)) = (frag_off, emitted.fragment.as_ref()) {
                let dst = core::slice::from_raw_parts_mut(cpu.add((off + at) as usize), frag_bytes as usize);
                f.write_le(dst);
            }
            if let (Some(at), Some(c)) = (compute_off, emitted.compute.as_ref()) {
                let dst = core::slice::from_raw_parts_mut(cpu.add((off + at) as usize), compute_bytes as usize);
                c.write_le(dst);
            }
        }
        let owner = PENDING | seq;
        let uw = g.compute.upload.as_mut().expect("ensured");
        if let Err(e) = uw.ring.commit(total, owner).map_err(Error::from) {
            return (g, Err(e));
        }
        // Fault triage reads directly from the upload ring slice when needed (DUMP_KEEP * 1 MiB < 4 MiB ring).
        g.last_upload_ring = Some((off as usize, upload_bytes as usize));
        emitted.ranges.push(PLJ110NmPhysRange { bo_handle: win_handle, op: plj110nm_range_op::CLEAN, offset: off, bytes: total });
        let staged = Staged {
            owner,
            stream_va: stream_off.map(|at| base + at),
            frag_va: frag_off.map(|at| base + at),
            compute_va: compute_off.map(|at| base + at),
            scratch,
            used_render_heap,
        };
        (g, Ok((emitted, Some(staged))))
    }
}

impl Device {
    /// 530 diagnostics: reads `len` bytes at GPU address `va` of the upload window after invalidating the CPU
    /// cache over them (the GPU wrote them). None outside the window or without a CPU mapping.
    pub(super) fn upload_read(&self, g: &Inner, va: u64, len: u64) -> Option<Vec<u8>> {
        let u = g.compute.upload.as_ref()?;
        if u.win.cpu.is_null() || va < u.win.va || va + len > u.win.va + u.win.bytes {
            return None;
        }
        let off = va - u.win.va;
        let lo = off & !(v1::CACHE_ATOM - 1);
        let hi = (off + len + v1::CACHE_ATOM - 1) & !(v1::CACHE_ATOM - 1);
        let req = v1::CacheRequest { abi: v1::ABI, handle: u.win.handle, operation: v1::CACHE_INVALIDATE, reserved: 0, offset: lo, bytes: hi - lo };
        if self.ops.call::<_, ()>(v1::OP_CACHE, Some(&req), None) != 0 {
            return None;
        }
        // SAFETY: [off, off+len) lies inside the window's CPU mapping (checked above).
        Some(unsafe { core::slice::from_raw_parts(u.win.cpu.add(off as usize), len as usize) }.to_vec())
    }
}

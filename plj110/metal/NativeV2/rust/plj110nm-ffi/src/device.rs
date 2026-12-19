// SPDX-License-Identifier: MIT
//! Device state behind the plj110nm C ABI: one PLJ110Render connection (through the ops table), one
//! shared render group for every queue (queues are software FIFOs, not CSG slots), the CS stream
//! ring, the submission timeline and Metal event bookkeeping.

use crate::v1;

mod objects;
mod pipelines;
pub use pipelines::render_needs_blend_shader;
#[cfg(test)]
pub(crate) use objects::{SAMPLER_HEAP_CAP, TEXTURE_HEAP_CAP};
pub(crate) use pipelines::SHADER_MAX_BYTES;
mod compute;
mod resources;
pub use resources::{PLJ110NmMemoryStats, PLJ110NmResourceInfo};
use std::collections::{BTreeMap, VecDeque};
use std::sync::{Condvar, Mutex, MutexGuard};
use std::time::{Duration, Instant};
use plj110nm_plan::batch::BatchView;
use plj110nm_plan::emit::{self, Emitted};
use plj110nm_plan::fence::{EventTable, Timeline};
use plj110nm_plan::va::VaAllocator;
use plj110nm_plan::PlanError;
use plj110nm_schema::*;

pub const OK: i32 = 0;
pub const ERR_INVALID_ARG: i32 = -1;
pub const ERR_BACKEND: i32 = -2;
pub const ERR_PLAN: i32 = -3;
pub const ERR_UNSUPPORTED: i32 = -5;
pub const ERR_FAULT: i32 = -6;
pub const ERR_NO_MEMORY: i32 = -7;
pub const ERR_TIMEOUT: i32 = -10;
pub const ERR_LOST: i32 = -11;
pub const ERR_PANIC: i32 = -99;

/// Ops table the ObjC++ side fills (IOKit user client of PLJ110Render).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct PLJ110NmBackendOps {
    pub abi: u32,
    pub reserved: u32,
    pub ctx: *mut core::ffi::c_void,
    /// IOConnectCallStructMethod; returns the kern_return_t.
    pub call: Option<unsafe extern "C" fn(*mut core::ffi::c_void, u32, *const core::ffi::c_void, usize, *mut core::ffi::c_void, usize) -> i32>,
    /// IOConnectMapMemory64 of a buffer's memory_type; null on failure.
    pub map_cpu: Option<unsafe extern "C" fn(*mut core::ffi::c_void, u32, *mut u64) -> *mut core::ffi::c_void>,
    pub unmap_cpu: Option<unsafe extern "C" fn(*mut core::ffi::c_void, u32, *mut core::ffi::c_void) -> i32>,
    /// Called once from plj110nm_device_close after every kernel object is released.
    pub close: Option<unsafe extern "C" fn(*mut core::ffi::c_void)>,
}
pub const BACKEND_OPS_ABI: u32 = 1;
#[cfg(target_pointer_width = "64")]
const _: () = assert!(core::mem::size_of::<PLJ110NmBackendOps>() == 48);
const _: () = assert!(core::mem::size_of::<PLJ110NmDeviceInfo>() == 88);

// SAFETY: the ObjC++ side guarantees the IOKit connection may be used from any thread.
unsafe impl Send for PLJ110NmBackendOps {}
unsafe impl Sync for PLJ110NmBackendOps {}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmDeviceInfo {
    pub abi_version: u32,
    pub kernel_abi: u32,
    pub capabilities: u32,
    pub shader_cores: u32,
    pub gpu_id: u64,
    pub shader_present: u64,
    pub timestamp_frequency: u64,
    pub va_start: u64,
    pub va_end: u64,
    pub max_buffer_bytes: u64,
    pub max_client_bytes: u64,
    pub address_space_generation: u64,
    pub fence_wait_timeout_ms: u64,
}

impl PLJ110NmBackendOps {
    fn call<I, O>(&self, op: u32, input: Option<&I>, output: Option<&mut O>) -> i32 {
        let Some(f) = self.call else { return v1::KIO_RETURN_UNSUPPORTED };
        let (ip, il) = input.map_or((core::ptr::null(), 0), |i| ((i as *const I).cast(), core::mem::size_of::<I>()));
        let (op_, ol) = output.map_or((core::ptr::null_mut(), 0), |o| ((o as *mut O).cast(), core::mem::size_of::<O>()));
        // SAFETY: pointers/lengths describe live #[repr(C)] records for the duration of the call.
        unsafe { f(self.ctx, op, ip, il, op_, ol) }
    }
}

pub struct Error {
    pub code: i32,
    pub message: String,
}

impl Error {
    pub fn new(code: i32, message: impl Into<String>) -> Self {
        Self { code, message: message.into() }
    }
    fn kernel(what: &str, kr: i32) -> Self {
        let code = match kr {
            v1::KIO_RETURN_NO_MEMORY | v1::KIO_RETURN_NO_RESOURCES => ERR_NO_MEMORY,
            v1::KIO_RETURN_UNSUPPORTED => ERR_UNSUPPORTED,
            v1::KIO_RETURN_TIMEOUT => ERR_TIMEOUT,
            _ => ERR_BACKEND,
        };
        Self::new(code, format!("{what}: IOKit=0x{:08x}", kr as u32))
    }
}

impl From<PlanError> for Error {
    fn from(e: PlanError) -> Self {
        let code = match e {
            PlanError::Unsupported(_) => ERR_UNSUPPORTED,
            PlanError::Exhausted(_) => ERR_NO_MEMORY,
            PlanError::InvalidArgument(_) => ERR_INVALID_ARG,
            PlanError::Malformed(_) => ERR_PLAN,
        };
        Self::new(code, e.to_string())
    }
}

pub type Result<T> = core::result::Result<T, Error>;

const RING_BYTES: u64 = 64 * 1024;
const RING_SLOT: u64 = 1024;
const RING_SLOTS: usize = (RING_BYTES / RING_SLOT) as usize;
const TILER_HEAP_BYTES: u64 = 4 << 20;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum CommitState {
    Held,
    Submitted(u64),
    Failed,
}

struct Held {
    seq: u64,
    queue: u32,
    emitted: Emitted,
    staged: Option<compute::Staged>,
}

struct Inner {
    caps: v1::Caps,
    kernel_abi: u32,
    va: VaAllocator,
    group: u32,
    ring_handle: u32,
    ring_memory_type: u32,
    ring_cpu: *mut u8,
    ring_va: u64,
    ring_owner: [u64; RING_SLOTS], // submission id that last used the slot (0 = free)
    ring_next: usize,
    timeline: Timeline,
    last_submit_streams: u32,
    events: EventTable,
    queues: Vec<bool>,
    commits: BTreeMap<u64, CommitState>,
    next_seq: u64,
    held: VecDeque<Held>,
    res: resources::ResState,
    objects: objects::ObjectState,
    pipes: pipelines::PipelineState,
    compute: compute::ComputeState,
    failed: bool,
    closed: bool,
    active_waits: u32,
    /// The last submissions' streams and upload images, dumped once on the first GPU failure (fault triage).
    recent: VecDeque<SubDump>,
    dumped: bool,
    /// Recently freed BO ranges (va, bytes, next_seq at free), for fault-address triage.
    freed: VecDeque<(u64, u64, u64)>,
    /// Ring offset and byte length of the upload image written directly by emit_gpu.
    last_upload_ring: Option<(usize, usize)>,
    /// Reusable lowering scratch (bindings, caches, stream Vecs) kept across batches.
    emit_scratch: Option<Box<plj110nm_plan::emit::EmitScratch>>,
    /// Reusable SUBMIT_PLAN cache range table (avoids per-commit heap allocations).
    plan_ranges: Vec<PLJ110NmPhysRange>,
}

enum DumpUpload {
    Owned(Vec<u8>),
    Ring { off: usize, len: usize },
}

impl DumpUpload {
    fn as_slice<'a>(&'a self, compute: &'a compute::ComputeState) -> &'a [u8] {
        match self {
            DumpUpload::Owned(v) => v.as_slice(),
            DumpUpload::Ring { off, len } => compute.upload_slice(*off, *len),
        }
    }
}

/// What a submission handed the GPU: its streams (subqueue, GPU address, words) and the batch upload image.
struct SubDump {
    id: u64,
    streams: Vec<(u32, u64, Vec<u64>)>,
    upload_base: u64,
    upload: DumpUpload,
}

const DUMP_KEEP: usize = 2;
/// 519: the 48 KiB cap hid most blend descriptors of a 131-draw batch.
pub(super) const DUMP_UPLOAD_MAX: usize = 1024 * 1024;
/// Raw UP lines stop here (serial volume); DRAW lines decode the whole kept upload.
const DUMP_UPLOAD_PRINT: usize = 256 * 1024;

fn fnv32(b: &[u8]) -> u32 {
    b.iter().fold(0x811c_9dc5u32, |h, &x| (h ^ u32::from(x)).wrapping_mul(0x0100_0193))
}

// SAFETY: ring_cpu is a kernel mapping owned by Inner and only touched under the mutex.
unsafe impl Send for Inner {}

pub struct Device {
    ops: PLJ110NmBackendOps,
    inner: Mutex<Inner>,
    cv: Condvar,
    pub last_error: Mutex<String>,
    /// Fault triage lines (see dump_failure), taken one at a time by plj110nm_device_take_dump_line.
    pub dump: Mutex<VecDeque<String>>,
    pub wait_timeout_ms: u64,
    generation: u64,
}

fn popcount(v: u64) -> u32 {
    v.count_ones()
}

impl Device {
    pub fn open(ops: PLJ110NmBackendOps, wait_timeout_ms: u64) -> Result<Device> {
        if ops.abi != BACKEND_OPS_ABI || ops.call.is_none() || ops.map_cpu.is_none() || ops.unmap_cpu.is_none() {
            return Err(Error::new(ERR_INVALID_ARG, "backend ops table"));
        }
        let mut caps = v1::Caps::default();
        let kr = ops.call::<(), _>(v1::OP_GET_CAPS, None, Some(&mut caps));
        if kr != 0 {
            return Err(Error::kernel("GetCaps", kr));
        }
        if caps.abi != v1::ABI
            || caps.bytes as usize != core::mem::size_of::<v1::Caps>()
            || caps.gpu_id != v1::MT6993_GPU_ID
            || u64::from(caps.host_page_bytes) != v1::HOST_PAGE
            || caps.max_streams < 3
            || caps.capabilities & v1::REQUIRED_CAPS != v1::REQUIRED_CAPS
            || caps.va_start >= caps.va_end
            || caps.shader_present == 0
        {
            return Err(Error::new(ERR_BACKEND, "PLJ110Render caps mismatch: complete CSF tiler/fragment backend on the MT6993 required"));
        }
        // ABI v2 probe: a v1 kernel answers kIOReturnUnsupported for the unknown selector.
        let mut caps2 = PLJ110RenderCaps2::default();
        let kernel_abi = if ops.call::<(), _>(rpc_protocol::plj110_render_operation_v2::QUERY_CAPS2, None, Some(&mut caps2)) == 0 && caps2.abi == 2 { 2 } else { 1 };
        let va = VaAllocator::new(caps.va_start, caps.va_end)?;
        let generation = 1;
        let dev = Device {
            ops,
            inner: Mutex::new(Inner {
                caps,
                kernel_abi,
                va,
                group: 0,
                ring_handle: 0,
                ring_memory_type: 0,
                ring_cpu: core::ptr::null_mut(),
                ring_va: 0,
                ring_owner: [0; RING_SLOTS],
                ring_next: 0,
                timeline: Timeline::new(plj110nm_backend_kind::KERNEL_V1, generation),
                last_submit_streams: 0,
                events: EventTable::default(),
                queues: Vec::new(),
                commits: BTreeMap::new(),
                next_seq: 0,
                held: VecDeque::new(),
                res: resources::ResState::default(),
                objects: objects::ObjectState::default(),
                pipes: pipelines::PipelineState::default(),
                compute: compute::ComputeState::default(),
                failed: false,
                closed: false,
                active_waits: 0,
                recent: VecDeque::new(),
                dumped: false,
                freed: VecDeque::new(),
                last_upload_ring: None,
                emit_scratch: Some(Box::new(plj110nm_plan::emit::EmitScratch::new())),
                plan_ranges: Vec::new(),
            }),
            cv: Condvar::new(),
            last_error: Mutex::new(String::new()),
            dump: Mutex::new(VecDeque::new()),
            wait_timeout_ms,
            generation,
        };
        {
            let mut g = dev.inner.lock().unwrap();
            if let Err(e) = dev.setup(&mut g) {
                dev.teardown(&mut g);
                return Err(e);
            }
        }
        Ok(dev)
    }

    fn setup(&self, g: &mut Inner) -> Result<()> {
        // CS stream ring: GPU-readable, CPU-mapped.
        let mut buf = v1::Buffer::default();
        let req = v1::Allocation { abi: v1::ABI, flags: v1::GPU_READ, bytes: RING_BYTES, host_address: 0 };
        let kr = self.ops.call(v1::OP_ALLOCATE, Some(&req), Some(&mut buf));
        if kr != 0 {
            return Err(Error::kernel("allocate CS ring", kr));
        }
        g.ring_handle = buf.handle;
        g.ring_memory_type = buf.memory_type;
        let mut bytes = 0u64;
        // SAFETY: ops contract; returns a mapping of at least RING_BYTES or null.
        let cpu = unsafe { (self.ops.map_cpu.unwrap())(self.ops.ctx, buf.memory_type, &mut bytes) };
        if cpu.is_null() || bytes < RING_BYTES {
            return Err(Error::new(ERR_BACKEND, "map CS ring"));
        }
        g.ring_cpu = cpu.cast();
        let va = g.va.alloc(RING_BYTES, 65536)?;
        let map = v1::Mapping { abi: v1::ABI, handle: buf.handle, flags: v1::GPU_READ, reserved: 0, buffer_offset: 0, gpu_address: va, bytes: RING_BYTES };
        let kr = self.ops.call::<_, ()>(v1::OP_MAP, Some(&map), None);
        if kr != 0 {
            g.va.free(va, RING_BYTES).ok();
            return Err(Error::kernel("map CS ring", kr));
        }
        g.ring_va = va;
        // One render group shared by every queue of this device.
        let cores = popcount(g.caps.shader_present);
        let mut out = v1::Group::default();
        let req = v1::Group {
            abi: v1::ABI,
            handle: 0,
            stream_count: 3,
            priority: 0,
            compute_mask: g.caps.shader_present,
            fragment_mask: g.caps.shader_present,
            tiler_mask: 1,
            max_compute: cores,
            max_fragment: cores,
            max_tiler: 1,
            reserved: 0,
            tiler_heap_bytes: TILER_HEAP_BYTES,
        };
        let kr = self.ops.call(v1::OP_CREATE_GROUP, Some(&req), Some(&mut out));
        if kr != 0 || out.handle == 0 {
            return Err(Error::kernel("create render group", kr));
        }
        g.group = out.handle;
        Ok(())
    }

    fn teardown(&self, g: &mut Inner) {
        self.compute_teardown(g);
        self.pipelines_teardown(g);
        self.objects_teardown(g);
        self.teardown_resources(g);
        if g.group != 0 {
            let h = v1::Handle { abi: v1::ABI, handle: g.group };
            self.ops.call::<_, ()>(v1::OP_DESTROY_GROUP, Some(&h), None);
            g.group = 0;
        }
        if g.ring_va != 0 {
            let map = v1::Mapping { abi: v1::ABI, handle: g.ring_handle, flags: v1::GPU_READ, reserved: 0, buffer_offset: 0, gpu_address: g.ring_va, bytes: RING_BYTES };
            if self.ops.call::<_, ()>(v1::OP_UNMAP, Some(&map), None) == 0 {
                g.va.free(g.ring_va, RING_BYTES).ok();
            }
            g.ring_va = 0;
        }
        if !g.ring_cpu.is_null() {
            // SAFETY: mapping returned by map_cpu for this memory type.
            unsafe { (self.ops.unmap_cpu.unwrap())(self.ops.ctx, g.ring_memory_type, g.ring_cpu.cast()) };
            g.ring_cpu = core::ptr::null_mut();
        }
        if g.ring_handle != 0 {
            let h = v1::Handle { abi: v1::ABI, handle: g.ring_handle };
            self.ops.call::<_, ()>(v1::OP_RELEASE, Some(&h), None);
            g.ring_handle = 0;
        }
    }

    pub fn close(&self) {
        let mut g = self.inner.lock().unwrap();
        if g.closed {
            return;
        }
        g.closed = true;
        self.cv.notify_all();
        while g.active_waits > 0 {
            g = self.cv.wait(g).unwrap();
        }
        self.teardown(&mut g);
        drop(g);
        if let Some(c) = self.ops.close {
            // SAFETY: ops contract; called exactly once.
            unsafe { c(self.ops.ctx) };
        }
    }

    pub fn info(&self) -> PLJ110NmDeviceInfo {
        let g = self.inner.lock().unwrap();
        PLJ110NmDeviceInfo {
            abi_version: crate::PLJ110NM_ABI_VERSION,
            kernel_abi: g.kernel_abi,
            capabilities: g.caps.capabilities,
            shader_cores: popcount(g.caps.shader_present),
            gpu_id: g.caps.gpu_id,
            shader_present: g.caps.shader_present,
            timestamp_frequency: g.caps.timestamp_frequency,
            va_start: g.caps.va_start,
            va_end: g.caps.va_end,
            max_buffer_bytes: g.caps.max_buffer_bytes,
            max_client_bytes: g.caps.max_client_bytes,
            address_space_generation: self.generation,
            fence_wait_timeout_ms: self.wait_timeout_ms,
        }
    }

    pub fn generation(&self) -> u64 {
        self.generation
    }

    pub fn queue_create(&self) -> Result<u32> {
        let mut g = self.inner.lock().unwrap();
        if let Some(i) = g.queues.iter().position(|q| !q) {
            g.queues[i] = true;
            return Ok(i as u32 + 1);
        }
        if g.queues.len() >= 4096 {
            return Err(Error::new(ERR_NO_MEMORY, "queue ids"));
        }
        g.queues.push(true);
        Ok(g.queues.len() as u32)
    }

    pub fn queue_destroy(&self, q: u32) {
        let mut g = self.inner.lock().unwrap();
        if let Some(slot) = g.queues.get_mut((q as usize).wrapping_sub(1)) {
            *slot = false;
        }
    }

    fn queue_live(g: &Inner, q: u32) -> bool {
        g.queues.get((q as usize).wrapping_sub(1)).copied().unwrap_or(false)
    }

    pub fn event_create(&self, shared: bool) -> u32 {
        self.inner.lock().unwrap().events.create(shared)
    }
    pub fn event_destroy(&self, id: u32) {
        self.inner.lock().unwrap().events.destroy(id);
    }
    pub fn event_value(&self, id: u32) -> Option<u64> {
        self.inner.lock().unwrap().events.completed_value(id)
    }
    /// CPU signal; may release held batches.
    pub fn event_signal(&self, id: u32, value: u64) -> Result<()> {
        let mut g = self.inner.lock().unwrap();
        if !g.events.cpu_signal(id, value) {
            return Err(Error::new(ERR_INVALID_ARG, "event id"));
        }
        let (ng, r) = self.release_held(g);
        drop(ng);
        self.cv.notify_all();
        r
    }

    /// Validates, emits and submits a serialized batch (or holds it behind an unscheduled event wait).
    /// Returns the fence token of the commit.
    pub fn commit(&self, queue: u32, bytes: &[u8]) -> Result<PLJ110NmFenceToken> {
        let view = BatchView::parse(bytes)?;
        self.commit_view(queue, &view)
    }

    pub fn commit_view(&self, queue: u32, view: &BatchView<'_>) -> Result<PLJ110NmFenceToken> {
        if view.header.address_space_generation != self.generation {
            return Err(Error::new(ERR_LOST, "batch recorded for another address-space generation"));
        }
        // Sync-only batches keep the Phase 1 lowering: same stream, no upload window.
        let sync_only = if emit::needs_gpu_work(view) { None } else { Some(emit::emit(view)?) };
        let mut g = self.inner.lock().unwrap();
        if g.closed || g.failed {
            return Err(Error::new(ERR_LOST, "device lost"));
        }
        if !Self::queue_live(&g, queue) {
            return Err(Error::new(ERR_INVALID_ARG, "queue id"));
        }
        let (emitted, staged) = match sync_only {
            Some(e) => (e, None),
            None => {
                let seq_next = g.next_seq + 1;
                let (ng, res) = self.emit_gpu(g, view, seq_next);
                g = ng;
                res?
            }
        };
        let (ng, res) = self.commit_prepared(g, queue, emitted, staged);
        drop(ng);
        res
    }

    /// Event check, commit bookkeeping, then hold or submit. A refused batch releases its window.
    fn commit_prepared<'a>(&'a self, mut g: MutexGuard<'a, Inner>, queue: u32, mut emitted: Emitted, staged: Option<compute::Staged>) -> (MutexGuard<'a, Inner>, Result<PLJ110NmFenceToken>) {
        for d in emitted.event_waits.iter().chain(emitted.event_signals.iter()) {
            if g.events.is_shared(d.token.queue_id).is_none() {
                compute::discard(&mut g, staged);
                return (g, Err(Error::new(ERR_INVALID_ARG, "event id in batch")));
            }
        }
        let seq_next = g.next_seq + 1;
        // Held submissions need only their streams and waits, not the resource list.
        let uses = core::mem::take(&mut emitted.resource_uses);
        let cleans = match Self::note_commit(&mut g, uses, queue, seq_next) {
            Ok(c) => c,
            Err(e) => {
                compute::discard(&mut g, staged);
                return (g, Err(e));
            }
        };
        emitted.ranges.extend(cleans);
        if let Err(e) = emit::merge_ranges(&mut emitted.ranges, v1::CACHE_ATOM) {
            compute::discard(&mut g, staged);
            return (g, Err(e.into()));
        }
        g.next_seq += 1;
        let seq = g.next_seq;
        let token = PLJ110NmFenceToken { backend_kind: plj110nm_backend_kind::KERNEL_V1, queue_id: queue, generation: self.generation, value: seq };
        // Metal: command buffers of one queue execute in commit order, so anything behind a held one holds too.
        let blocked = g.held.iter().any(|h| h.queue == queue) || !Self::waits_scheduled(&g, &emitted);
        if blocked {
            g.commits.insert(seq, CommitState::Held);
            g.held.push_back(Held { seq, queue, emitted, staged });
            return (g, Ok(token));
        }
        let (ng, sub_res) = self.submit(g, emitted, staged);
        g = ng;
        match sub_res {
            Ok(sub) => {
                g.commits.insert(seq, CommitState::Submitted(sub));
                self.settle(&mut g);
                let (ng, r) = self.release_held(g);
                g = ng;
                self.cv.notify_all();
                (g, r.map(|_| token))
            }
            Err(e) => {
                g.commits.insert(seq, CommitState::Failed);
                (g, Err(e))
            }
        }
    }

    fn waits_scheduled(g: &Inner, e: &Emitted) -> bool {
        e.event_waits.iter().all(|d| g.events.scheduled_at_least(d.token.queue_id, d.token.value).unwrap_or(false))
    }

    fn release_held<'a>(&'a self, mut g: MutexGuard<'a, Inner>) -> (MutexGuard<'a, Inner>, Result<()>) {
        loop {
            let mut progressed = false;
            let mut i = 0;
            while i < g.held.len() {
                let q = g.held[i].queue;
                let first_of_queue = g.held.iter().position(|h| h.queue == q) == Some(i);
                if first_of_queue && Self::waits_scheduled(&g, &g.held[i].emitted) {
                    let h = g.held.remove(i).unwrap();
                    let (ng, sub_res) = self.submit(g, h.emitted, h.staged);
                    g = ng;
                    match sub_res {
                        Ok(sub) => {
                            g.commits.insert(h.seq, CommitState::Submitted(sub));
                            self.settle(&mut g);
                        }
                        Err(e) => {
                            g.commits.insert(h.seq, CommitState::Failed);
                            return (g, Err(e));
                        }
                    }
                    progressed = true;
                } else {
                    i += 1;
                }
            }
            if !progressed {
                return (g, Ok(()));
            }
        }
    }

    fn acquire_slot<'a>(&'a self, mut g: MutexGuard<'a, Inner>) -> (MutexGuard<'a, Inner>, Result<usize>) {
        loop {
            if g.closed || g.failed {
                return (g, Err(Error::new(ERR_LOST, "device lost")));
            }
            for _ in 0..RING_SLOTS {
                let s = g.ring_next;
                g.ring_next = (g.ring_next + 1) % RING_SLOTS;
                if g.ring_owner[s] == 0 || g.ring_owner[s] <= g.timeline.completed() {
                    return (g, Ok(s));
                }
            }
            // Every slot is in flight: wait for the oldest owner (bounded by the policy).
            let oldest = *g.ring_owner.iter().filter(|&&o| o != 0).min().unwrap_or(&0);
            let (ng, res) = self.kernel_wait(g, oldest, Duration::from_millis(self.wait_timeout_ms));
            g = ng;
            if let Err(err) = res {
                return (g, Err(err));
            }
        }
    }

    fn submit<'a>(&'a self, mut g: MutexGuard<'a, Inner>, e: Emitted, staged: Option<compute::Staged>) -> (MutexGuard<'a, Inner>, Result<u64>) {
        use plj110nm_plan::csf::{SUBQUEUE_COMPUTE, SUBQUEUE_FRAGMENT};
        let mut streams = 1u32 << e.subqueue;
        if e.fragment.is_some() {
            streams |= 1 << SUBQUEUE_FRAGMENT;
        }
        if e.compute.is_some() {
            streams |= 1 << SUBQUEUE_COMPUTE;
        }
        // Allow up to 2 submissions in flight (matching kernel plj110if depth-2 with
        // hardware cross-subqueue SYNC_WAIT64 barriers between paired jobs).
        while g.timeline.submitted().saturating_sub(g.timeline.completed()) >= 2 {
            let wait_target = g.timeline.submitted().saturating_sub(1);
            if wait_target <= g.timeline.completed() {
                break;
            }
            let (ng, res) = self.kernel_wait(g, wait_target, Duration::from_millis(self.wait_timeout_ms));
            g = ng;
            if let Err(err) = res {
                compute::discard(&mut g, staged);
                return (g, Err(err));
            }
            if g.closed || g.failed {
                compute::discard(&mut g, staged);
                return (g, Err(Error::new(ERR_LOST, "device lost")));
            }
        }
        let (ng, res) = self.submit_inner(g, e, staged.as_ref());
        g = ng;
        match res {
            Ok(id) => {
                g.last_submit_streams = streams;
                compute::bind(&mut g, staged, id);
                (g, Ok(id))
            }
            Err(err) => {
                compute::abandon(&mut g, staged);
                (g, Err(err))
            }
        }
    }

    fn submit_inner<'a>(&'a self, mut g: MutexGuard<'a, Inner>, e: Emitted, staged: Option<&compute::Staged>) -> (MutexGuard<'a, Inner>, Result<u64>) {
        let bytes = e.stream.len_bytes() as u64;
        if bytes == 0 {
            return (g, Err(Error::new(ERR_UNSUPPORTED, "empty stream")));
        }
        let use_submit_plan = g.kernel_abi >= 2 && (g.caps.capabilities & v1::CAP_DEFERRED_CACHE != 0);
        let mut plan_ranges = core::mem::take(&mut g.plan_ranges);
        plan_ranges.clear();
        // Streams that fit a ring slot go through the CS ring; larger ones live in the batch's upload window.
        let (stream_gpu, slot) = if bytes <= RING_SLOT {
            let (ng, slot_res) = self.acquire_slot(g);
            g = ng;
            let slot = match slot_res {
                Ok(s) => s,
                Err(err) => return (g, Err(err)),
            };
            let off = slot as u64 * RING_SLOT;
            // SAFETY: slot lies inside the RING_BYTES mapping; no GPU job owns it (checked above).
            let dst = unsafe { core::slice::from_raw_parts_mut(g.ring_cpu.add(off as usize), RING_SLOT as usize) };
            e.stream.write_le(dst);
            let clean_bytes = ((bytes + v1::CACHE_ATOM - 1) & !(v1::CACHE_ATOM - 1)).min(RING_SLOT);
            if use_submit_plan {
                plan_ranges.push(PLJ110NmPhysRange {
                    bo_handle: g.ring_handle,
                    op: plj110nm_range_op::CLEAN,
                    offset: off,
                    bytes: clean_bytes,
                });
            } else {
                let clean = v1::CacheRequest { abi: v1::ABI, handle: g.ring_handle, operation: v1::CACHE_CLEAN, reserved: 0, offset: off, bytes: clean_bytes };
                let kr = self.ops.call::<_, ()>(v1::OP_CACHE, Some(&clean), None);
                if kr != 0 {
                    return (g, Err(Error::kernel("clean CS slot", kr)));
                }
            }
            (g.ring_va + off, Some(slot))
        } else {
            match staged.and_then(|s| s.stream_va) {
                Some(va) => (va, None),
                None => return (g, Err(Error::new(ERR_UNSUPPORTED, "stream larger than a ring slot without an upload window"))),
            }
        };
        for r in &e.ranges {
            let lo = r.offset & !(v1::CACHE_ATOM - 1);
            let hi = (r.offset + r.bytes + v1::CACHE_ATOM - 1) & !(v1::CACHE_ATOM - 1);
            if use_submit_plan && r.op == plj110nm_range_op::CLEAN && plan_ranges.len() < 4096 && hi > lo {
                plan_ranges.push(PLJ110NmPhysRange {
                    bo_handle: r.bo_handle,
                    op: plj110nm_range_op::CLEAN,
                    offset: lo,
                    bytes: hi - lo,
                });
                continue;
            }
            let op = match r.op {
                plj110nm_range_op::CLEAN => v1::CACHE_CLEAN,
                plj110nm_range_op::INVALIDATE => v1::CACHE_INVALIDATE,
                _ => v1::CACHE_CLEAN | v1::CACHE_INVALIDATE,
            };
            let req = v1::CacheRequest { abi: v1::ABI, handle: r.bo_handle, operation: op, reserved: 0, offset: lo, bytes: hi - lo };
            let kr = self.ops.call::<_, ()>(v1::OP_CACHE, Some(&req), None);
            if kr != 0 {
                return (g, Err(Error::kernel("range maintenance", kr)));
            }
        }
        let id = g.timeline.next_value();
        let mut s = v1::Submission { abi: v1::ABI, group: g.group, stream_count: 1, flags: 0, submission_id: id, streams: Default::default() };
        s.streams[0] = v1::Stream { index: e.subqueue, reserved: 0, gpu_address: stream_gpu, bytes };
        if let Some(f) = e.fragment.as_ref() {
            // Render passes: the fragment subqueue stream rides in the same submission.
            let fva = match staged.and_then(|st| st.frag_va) {
                Some(v) => v,
                None => return (g, Err(Error::new(ERR_UNSUPPORTED, "fragment stream without an upload window"))),
            };
            s.stream_count = 2;
            s.streams[1] = v1::Stream { index: plj110nm_plan::csf::SUBQUEUE_FRAGMENT, reserved: 0, gpu_address: fva, bytes: f.len_bytes() as u64 };
        }
        if let Some(c) = e.compute.as_ref() {
            // Mixed batches: the compute subqueue stream rides in the same submission, ordered by the counters.
            let cva = match staged.and_then(|st| st.compute_va) {
                Some(v) => v,
                None => return (g, Err(Error::new(ERR_UNSUPPORTED, "compute stream without an upload window"))),
            };
            s.streams[s.stream_count as usize] = v1::Stream { index: plj110nm_plan::csf::SUBQUEUE_COMPUTE, reserved: 0, gpu_address: cva, bytes: c.len_bytes() as u64 };
            s.stream_count += 1;
        }
        {
            // Ring/window copies are complete. Keep ownership of the CPU words
            // for postmortems instead of allocating another copy of each queue.
            // The oldest dump's streams Vec is recycled for this submission.
            let mut streams = if g.recent.len() >= DUMP_KEEP {
                let old = g.recent.pop_front().unwrap();
                let mut streams = old.streams;
                if let Some(es) = g.emit_scratch.as_mut() {
                    for (subq, _, words) in streams.drain(..) {
                        es.recycle_stream(subq, words);
                    }
                } else {
                    streams.clear();
                }
                streams
            } else {
                Vec::with_capacity(s.stream_count as usize)
            };
            streams.push((e.subqueue, stream_gpu, e.stream.into_words()));
            if let Some(f) = e.fragment {
                streams.push((plj110nm_plan::csf::SUBQUEUE_FRAGMENT, s.streams[1].gpu_address, f.into_words()));
            }
            if let Some(c) = e.compute {
                streams.push((plj110nm_plan::csf::SUBQUEUE_COMPUTE, s.streams[s.stream_count as usize - 1].gpu_address, c.into_words()));
            }
            let up = if e.upload.is_empty() {
                match g.last_upload_ring.take() {
                    Some((off, len)) => DumpUpload::Ring { off, len: len.min(DUMP_UPLOAD_MAX) },
                    None => DumpUpload::Owned(Vec::new()),
                }
            } else {
                DumpUpload::Owned(e.upload[..e.upload.len().min(DUMP_UPLOAD_MAX)].to_vec())
            };
            g.recent.push_back(SubDump { id, streams, upload_base: e.upload_base, upload: up });
            while g.recent.len() > DUMP_KEEP {
                if let Some(old) = g.recent.pop_front() {
                    if let Some(es) = g.emit_scratch.as_mut() {
                        for (subq, _, words) in old.streams {
                            es.recycle_stream(subq, words);
                        }
                    }
                }
            }
        }
        let mut c = v1::Completion::default();
        let async_ = g.caps.capabilities & v1::CAP_ASYNC_SUBMIT != 0;
        let kr = if use_submit_plan {
            let mut plan = rpc_protocol::PLJ110RenderSubmitPlan {
                abi: 2,
                group: g.group,
                flags: 0,
                stream_count: s.stream_count,
                submission_id: id,
                streams: Default::default(),
                range_table: if plan_ranges.is_empty() { 0 } else { plan_ranges.as_ptr() as u64 },
                range_count: plan_ranges.len() as u32,
                dependency_count: 0,
                dependency_table: 0,
                timeline_id: 0,
                timeline_value: id,
            };
            for i in 0..(s.stream_count as usize) {
                plan.streams[i] = rpc_protocol::PLJ110RenderStreamV2 {
                    index: s.streams[i].index,
                    reserved: 0,
                    gpu_address: s.streams[i].gpu_address,
                    bytes: s.streams[i].bytes,
                };
            }
            let kr = self.ops.call(rpc_protocol::plj110_render_operation_v2::SUBMIT_PLAN, Some(&plan), Some(&mut c));
            plan_ranges.clear();
            g.plan_ranges = plan_ranges;
            kr
        } else {
            g.plan_ranges = plan_ranges;
            self.ops.call(if async_ { v1::OP_SUBMIT_ASYNC } else { v1::OP_SUBMIT }, Some(&s), Some(&mut c))
        };
        if kr != 0 {
            // The kernel decides whether the failure was uncertain; either way this device stops here.
            g.failed = true;
            g.timeline.mark_failed(id);
            self.dump_failure(&mut g, id, c.fault_address);
            return (g, Err(Error::kernel("submit", kr)));
        }
        g.timeline.mark_submitted(id);
        if let Some(slot) = slot {
            g.ring_owner[slot] = id;
        }
        for d in &e.event_signals {
            g.events.schedule_signal(id, d.token.queue_id, d.token.value);
        }
        if !async_ {
            self.complete(&mut g, id, &c);
        }
        (g, Ok(id))
    }

    /// Fault triage (first failure only): every kept submission's stream instructions with their GPU addresses
    /// and its upload image, in short lines (serial splits long ones) each with an FNV-1a of its payload.
    fn dump_failure(&self, g: &mut Inner, failed_id: u64, fault_addr: u64) {
        if g.dumped {
            return;
        }
        g.dumped = true;
        let mut out = VecDeque::new();
        out.push_back(format!("DUMP failed_sub={failed_id} kept={} ring_va=0x{:x} fault_addr=0x{fault_addr:x}", g.recent.len(), g.ring_va));
        // 526: a read fault at 0x800a9fc0 (L1 translation, nothing mapped in that GiB) and the dump drained
        // only partly. Decoded lines go first, raw CS/UP words last. FADDR lines place the fault address: VA
        // window state, recently freed ranges holding it, and stream registers / upload words that point
        // within 16 MiB of it.
        if fault_addr != 0 {
            let (ws, we) = g.va.window();
            out.push_back(format!("FADDR 0x{fault_addr:x} window=0x{ws:x}-0x{we:x} va_free={} ring=0x{:x}+0x{:x}", g.va.is_free(fault_addr), g.ring_va, RING_BYTES));
            for &(va, bytes, seq) in g.freed.iter().filter(|&&(va, b, _)| fault_addr >= va && fault_addr < va + b) {
                out.push_back(format!("FADDR freed bo=0x{va:x}+0x{bytes:x} at_seq={seq} next_seq={}", g.next_seq));
            }
            let near = |v: u64| v.abs_diff(fault_addr) < (16 << 20);
            let mut hits = 0;
            for d in &g.recent {
                for (q, _, words) in &d.streams {
                    for (n, w) in words.iter().enumerate() {
                        let (op, reg) = (w >> 56, (w >> 48) & 0xff);
                        let v = match op {
                            1 => w & 0xffff_ffff_ffff,
                            2 => w & 0xffff_ffff,
                            _ => continue,
                        };
                        if near(v) && hits < 64 {
                            hits += 1;
                            out.push_back(format!("FADDR ref sub={} q={q} n={n} op={op} r{reg}=0x{v:x}", d.id));
                        }
                    }
                }
                let up = d.upload.as_slice(&g.compute);
                for off in (0..up.len().saturating_sub(7)).step_by(4) {
                    let v = u64::from_le_bytes(up[off..off + 8].try_into().unwrap());
                    if near(v) && hits < 128 {
                        hits += 1;
                        out.push_back(format!("FADDR up sub={} at=0x{:x} v=0x{v:x}", d.id, d.upload_base + off as u64));
                    }
                }
            }
            out.push_back(format!("FADDR refs={hits}"));
        }
        // Dangling pointers: stream MOVE48 values and 8-byte upload words inside the GPU VA window that name no
        // allocation (the fence-wait error path carries no fault address).
        {
            let (ws, we) = g.va.window();
            let dangling = |v: u64| v >= ws && v < we && g.va.is_free(v);
            let mut n_hits = 0;
            for d in &g.recent {
                for (q, _, words) in &d.streams {
                    for (n, w) in words.iter().enumerate() {
                        if w >> 56 == 1 {
                            let v = w & 0xffff_ffff_ffff;
                            if dangling(v) && n_hits < 64 {
                                n_hits += 1;
                                out.push_back(format!("DANGLE ref sub={} q={q} n={n} r{}=0x{v:x}", d.id, (w >> 48) & 0xff));
                            }
                        }
                    }
                }
                // 527: one non-pointer value (0xe4c00000, per draw) filled the list; group by value.
                let mut uniq: std::collections::BTreeMap<u64, (u32, u64)> = std::collections::BTreeMap::new();
                let up = d.upload.as_slice(&g.compute);
                for off in (0..up.len().saturating_sub(7)).step_by(8) {
                    let v = u64::from_le_bytes(up[off..off + 8].try_into().unwrap());
                    if dangling(v & 0x00ff_ffff_ffff_ffff) {
                        let e = uniq.entry(v).or_insert((0, d.upload_base + off as u64));
                        e.0 += 1;
                    }
                }
                for (v, (count, first)) in uniq.iter().take(48) {
                    n_hits += 1;
                    out.push_back(format!("DANGLE up sub={} v=0x{v:x} count={count} first_at=0x{first:x}", d.id));
                }
            }
            out.push_back(format!("DANGLE total={n_hits} freed_hist={}", g.freed.len()));
        }
        let mut raw = VecDeque::new();
        for d in &g.recent {
            for (q, va, words) in &d.streams {
                raw.push_back(format!("DUMP sub={} stream q={q} va=0x{va:x} words={}", d.id, words.len()));
                for (i, ch) in words.chunks(2).enumerate() {
                    let bytes: Vec<u8> = ch.iter().flat_map(|w| w.to_le_bytes()).collect();
                    let ws: Vec<String> = ch.iter().map(|w| format!("{w:016x}")).collect();
                    raw.push_back(format!("CS {:x} {} h={:08x}", va + 16 * i as u64, ws.join(" "), fnv32(&bytes)));
                }
            }
            let up = d.upload.as_slice(&g.compute);
            raw.push_back(format!("DUMP sub={} upload base=0x{:x} bytes={} h={:08x}", d.id, d.upload_base, up.len(), fnv32(up)));
            for (i, ch) in up[..up.len().min(DUMP_UPLOAD_PRINT)].chunks(32).enumerate() {
                if ch.iter().all(|&b| b == 0) {
                    continue;
                }
                let ws: Vec<String> = ch.chunks(4).map(|w| format!("{:08x}", u32::from_le_bytes([w[0], w[1], w.get(2).copied().unwrap_or(0), w.get(3).copied().unwrap_or(0)]))).collect();
                raw.push_back(format!("UP {:x} {} h={:08x}", d.upload_base + 32 * i as u64, ws.join(" "), fnv32(ch)));
            }
        }
        // 519: an execute fault at address 0 with every SPD register nonzero. List each shader program descriptor
        // the kept streams name (MOVE48 to IDVS VERTEX_SPD r16 / FRAGMENT_SPD r18, compute SPD r16) with its words.
        let mut spds = std::collections::BTreeSet::new();
        for d in &g.recent {
            for (_, _, words) in &d.streams {
                for w in words {
                    let (op, reg) = ((w >> 56) as u32, ((w >> 48) & 0xff) as u32);
                    if op == 1 && (reg == 16 || reg == 18 || reg == 20) {
                        spds.insert(w & 0xffff_ffff_ffff);
                    }
                }
            }
        }
        for &va in &spds {
            out.push_back(Self::pipes_dump_spd(g, va));
        }
        // 522: one line per draw of the kept submissions: fragment SPD, blend table (count, each slot's mode and
        // shader PC) and whether each blend shader PC lies in a live shader BO. Read from the kept upload copy.
        let mut pcs = std::collections::BTreeSet::new();
        for d in &g.recent {
            let mut seen_bases = std::collections::BTreeSet::new();
            let up = d.upload.as_slice(&g.compute);
            let rd = |va: u64| -> Option<u32> {
                let off = va.checked_sub(d.upload_base)? as usize;
                up.get(off..off + 4).map(|b| u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
            };
            for (q, _, words) in &d.streams {
                let mut regs = [0u64; 128];
                for (n, w) in words.iter().enumerate() {
                    let (op, reg) = ((w >> 56) as usize, ((w >> 48) & 0x7f) as usize);
                    match op {
                        1 => regs[reg] = w & 0xffff_ffff_ffff,
                        2 => regs[reg] = w & 0xffff_ffff,
                        12 => {
                            let bd = regs[54];
                            let (base, cnt) = (bd & !0xf, bd & 0xf);
                            let mut slots = Vec::new();
                            for i in 0..cnt {
                                match (rd(base + 16 * i + 8), rd(base + 16 * i + 12)) {
                                    (Some(a), Some(b)) => {
                                        if a & 3 == 0 {
                                            pcs.insert(u64::from(b & !0xf));
                                        }
                                        slots.push(format!("{}:{:x}", a & 3, b));
                                    }
                                    _ => slots.push("?".into()),
                                }
                            }
                            // The next submission may report failure without a fault VA.
                            if regs[48] != 0 && seen_bases.insert((regs[48], regs[50])) {
                                out.push_back(format!("BO sub={} n={n} r48={:x} r50={:x} {}", d.id,
                                    regs[48], regs[50], Self::dump_bo_owner(g, regs[48])));
                            }
                            // FRAGMENT_FAU is a MOVE32 pair for a nonzero FAU count.
                            // Read only the retained upload copy, never dereference a shader VA.
                            let fau = regs[10] | ((regs[11] & 0x00ff_ffff) << 32);
                            if regs[11] >> 24 >= 2 {
                                if let (Some(lo), Some(hi), Some(w2)) = (rd(fau), rd(fau + 4), rd(fau + 8)) {
                                    out.push_back(format!("FS sub={} n={n} dcd1={:08x} dcd2={:08x} u0={hi:08x}{lo:08x} u1.lo={w2:08x}", d.id, regs[58], regs[59]));
                                }
                            }
                            out.push_back(format!("DRAW sub={} q={q} n={n} fs={:x} vs={:x} bd={:x}/{} [{}]", d.id, regs[18], regs[16], base, cnt, slots.join(" ")));
                        }
                        14 if regs[46] != 0 => {
                            let dcd = regs[46];
                            let f = |k: u64| rd(dcd + 4 * k).map(|x| format!("{x:08x}")).unwrap_or_else(|| "?".into());
                            out.push_back(format!("FRAG sub={} n={n} dcd={dcd:x} flags0={} blend={}{} fs={}{} fau={}{}", d.id, f(0), f(13), f(12), f(27), f(26), f(31), f(30)));
                            if let (Some(lo), Some(hi)) = (rd(dcd + 104), rd(dcd + 108)) {
                                pcs.insert(u64::from(lo) | u64::from(hi) << 32);
                            }
                        }
                        _ => {}
                    }
                }
            }
        }
        // 528: the read fault at buf[1]+buf[3] came from a plain fragment shader. Every shader the kept streams
        // name (vertex, fragment, compute) and every blend shader joins the binary dump, one dump per shader BO.
        let mut bins: std::collections::BTreeSet<u64> = pcs.clone();
        bins.extend(spds.iter().copied());
        for va in pcs {
            out.push_back(Self::pipes_dump_spd(g, va));
        }
        let mut seen_bo = std::collections::BTreeSet::new();
        let mut bin_lines = 0usize;
        for va in bins {
            let lines = Self::pipes_dump_bin(g, va);
            let key = lines.first().cloned().unwrap_or_default();
            if !seen_bo.insert(key) {
                continue;
            }
            if bin_lines + lines.len() > 4096 {
                out.push_back(format!("BIN {va:x} skipped (line cap)"));
                continue;
            }
            bin_lines += lines.len();
            out.extend(lines);
        }
        out.extend(raw);
        out.push_back("DUMP end".to_string());
        // 527: backboardd aborted ~90 ms after the device loss (pipeline build failed), killing the completion
        // thread mid-drain. Write the dump now, under the device lock, so the failing pipeline build waits.
        if let Ok(mut con) = std::fs::OpenOptions::new().write(true).open("/dev/console") {
            use std::io::Write;
            let pid = std::process::id();
            for (n, l) in out.iter().enumerate() {
                let _ = writeln!(con, "PLJ110 NMV2: FT {l} pid={pid} sync=1");
                if n % 32 == 31 {
                    std::thread::sleep(std::time::Duration::from_millis(4));
                }
            }
            out.clear();
        }
        *self.dump.lock().unwrap() = out;
    }

    /// Drops commit records whose submission has completed and reaps what they held. Needed after
    /// recording a submission: a synchronous completion ran before its record existed.
    fn settle(&self, g: &mut Inner) {
        let done = g.timeline.completed();
        g.commits.retain(|_, st| !matches!(st, CommitState::Submitted(s) if *s <= done));
        self.reap_locked(g);
    }

    fn complete(&self, g: &mut Inner, id: u64, c: &v1::Completion) {
        if c.status != 0 || c.fault_status != 0 {
            g.failed = true;
            g.timeline.mark_failed(id);
            self.dump_failure(g, id, c.fault_address);
            *self.last_error.lock().unwrap() = format!(
                "submission {id} completed with status={} fault=0x{:x} exception=0x{:x} address=0x{:x}",
                c.status, c.fault_status, c.exception_type, c.fault_address
            );
            return;
        }
        self.diag_after_draw(g, id);
        g.timeline.mark_completed(id.max(c.completed_id.min(g.timeline.submitted())));
        g.events.complete_through(g.timeline.completed());
        let done = g.timeline.completed();
        g.commits.retain(|_, st| !matches!(st, CommitState::Submitted(s) if *s <= done));
        self.reap_locked(g);
    }

    /// 530 diagnostics (first 40 render submissions with a tiler): after completion, the GPU-written tiler
    /// context (completed top/bottom, private state) and the heap context named by HEAP_SET, read back from
    /// the upload window. Tells whether the tiler binned anything for draws that wrote no pixels. Lines go
    /// to the dump queue as "DG ..."; the ObjC completion path drains it.
    fn diag_after_draw(&self, g: &mut Inner, id: u64) {
        static N: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
        // After warmup avoid scanning every CS and invalidating the tiler cache
        // on the completion path. Explicit captures remain available.
        use std::sync::atomic::Ordering::Relaxed;
        let probe = DRAW_PROBES.load(Relaxed) && N.load(Relaxed) < 40;
        if !probe && DEBUG_DUMP_NEXT.load(Relaxed) == 0 {
            return;
        }
        let Some(d) = g.recent.iter().find(|d| d.id == id) else { return };
        let frag = plj110nm_plan::csf::SUBQUEUE_FRAGMENT;
        let mut tiler = 0u64;
        let mut heap_ctx = 0u64;
        for (q, _, words) in &d.streams {
            let mut r82 = 0u64;
            for w in words {
                let (op, reg) = (w >> 56, (w >> 48) & 0xff);
                if op == 1 && reg == 82 {
                    r82 = w & 0xffff_ffff_ffff;
                }
                if op == 0x30 && heap_ctx == 0 {
                    heap_ctx = r82;
                }
                if *q == frag && op == 1 && reg == 36 {
                    tiler = w & 0xffff_ffff_ffff;
                }
            }
        }
        if tiler == 0 {
            return;
        }
        // RUN_IDVS2 (opcode 12) on any stream: the submission drew.
        let drew = d.streams.iter().any(|(_, _, ws)| ws.iter().any(|w| w >> 56 == 12));
        let tw = if probe { self.upload_read(g, tiler, 128) } else { None };
        let binned = tw.as_ref().map_or(true, |b| b[4..8] != [0; 4] || b[96..100] != [0; 4]);
        if drew && !binned {
            // A clipped draw can legitimately produce no tiles. Keep this diagnostic
            // bounded and reserve synchronous submission dumps for faults or explicit requests.
            static MISS: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
            let m = MISS.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
            if m < 4 {
                self.dump.lock().unwrap().push_back(format!("DG sub={id} drew but tiler binned nothing (miss #{})", m + 1));
            }
        }
        // r65: a requested full dump (plj110nm_debug_dump_next), for the icon RGBA16F IOSurface submissions.
        if drew && DEBUG_DUMP_NEXT.load(Relaxed) > 0
            && DEBUG_DUMP_NEXT.fetch_update(Relaxed, Relaxed, |n| n.checked_sub(1)).is_ok() {
            let keep = std::mem::take(&mut *self.dump.lock().unwrap());
            let was = g.dumped;
            g.dumped = false;
            self.dump_failure(g, id, 0);
            g.dumped = was;
            let mut q = self.dump.lock().unwrap();
            let dumped = std::mem::take(&mut *q);
            q.extend(keep);
            q.push_back(format!("DG sub={id} requested dump follows (not a failure)"));
            q.extend(dumped);
        }
        if !probe || N.fetch_add(1, Relaxed) >= 40 {
            return;
        }
        let hex = |b: &[u8]| b.chunks(4).map(|w| format!("{:08x}", u32::from_le_bytes([w[0], w[1], w[2], w[3]]))).collect::<Vec<_>>().join(" ");
        let mut out = Vec::new();
        match tw {
            Some(b) => {
                for (i, ch) in b.chunks(32).enumerate() {
                    out.push(format!("DG sub={id} tiler=0x{tiler:x} w{} {}", i * 8, hex(ch)));
                }
                let heap_desc = u64::from_le_bytes(b[24..32].try_into().unwrap());
                if let Some(h) = self.upload_read(g, heap_desc, 32) {
                    out.push(format!("DG sub={id} heapdesc=0x{heap_desc:x} {}", hex(&h)));
                }
            }
            None => out.push(format!("DG sub={id} tiler=0x{tiler:x} not in the upload window")),
        }
        // 533: the GPU's view (CS loads before RUN_IDVS2, see emit_draw) against the CPU-written bytes.
        if let Some(d) = g.recent.iter().find(|d| d.id == id) {
            let mut dbg = 0u64;
            let mut fau = 0u64;
            let mut spd = 0u64;
            let mut fs_spd = 0u64;
            let mut dcd0 = 0u32;
            let mut tiler_flags = 0u32;
            let mut vary_size = 0u32;
            'streams: for (q, _, ws) in &d.streams {
                if *q != plj110nm_plan::csf::SUBQUEUE_VERTEX_TILER {
                    continue;
                }
                for w in ws {
                    let (op, reg, v) = (w >> 56, (w >> 48) & 0xff, w & 0xffff_ffff_ffff);
                    if op == 1 && reg == 86 {
                        dbg = v;
                        break 'streams;
                    }
                    // VERTEX_FAU carries the word count in bits 56..63, so it is written as two MOVE32s.
                    if op == 2 && reg == 8 && fau == 0 {
                        fau = v & 0xffff_ffff;
                    }
                    if op == 2 && reg == 9 && fau >> 32 == 0 && fau != 0 {
                        fau |= (v & 0xff_ffff) << 32;
                    }
                    match (op, reg) {
                        (1, 16) => spd = v,
                        (1, 18) => fs_spd = v,
                        (2, 51) => vary_size = v as u32,
                        (2, 56) => tiler_flags = v as u32,
                        (2, 57) => dcd0 = v as u32,
                        _ => {}
                    }
                }
            }
            if dbg != 0 {
                if let Some(gv) = self.upload_read(g, dbg, emit::DRAW_PROBE_PREFIX_BYTES) {
                    let cmp = |name: &str, gpu: &[u8], cpu: Option<Vec<u8>>| -> String {
                        match cpu {
                            Some(c) if c.as_slice() == gpu => format!("DG sub={id} gpu-view {name} SAME {}", hex(gpu)),
                            Some(c) => format!("DG sub={id} gpu-view {name} DIFF gpu={} cpu={}", hex(gpu), hex(&c)),
                            None => format!("DG sub={id} gpu-view {name} gpu={} cpu=?", hex(gpu)),
                        }
                    };
                    out.push(cmp("fau72", &gv[0..32], self.upload_read(g, fau + 0x240, 32)));
                    out.push(format!("DG sub={id} gpu-view tiler {}", hex(&gv[32..64])));
                    let heap = u64::from_le_bytes(gv[56..64].try_into().unwrap());
                    out.push(cmp("heapdesc(cpu=after run)", &gv[64..96], self.upload_read(g, heap, 32)));
                    out.push(cmp("spd", &gv[96..128], Self::pipes_read(g, spd, 32)));
                    let bin = u64::from_le_bytes(gv[104..112].try_into().unwrap());
                    out.push(cmp("binary", &gv[128..160], Self::pipes_read(g, bin, 32)));
                    out.push(cmp("fau0", &gv[160..192], self.upload_read(g, fau, 32)));
                    if let Some((vs, fs)) = Self::draw_probe_binary(g, spd).zip(Self::draw_probe_binary(g, fs_spd)) {
                        out.push(format!("DG sub={id} idvs dcd0={dcd0:x} tiler={tiler_flags:x} vary={vary_size:x} fs_spd={fs_spd:x}"));
                        let mut at = dbg + emit::DRAW_PROBE_PREFIX_BYTES;
                        if let Some(gpu) = self.upload_read(g, at, 32) {
                            out.push(cmp("fs-spd", &gpu, Self::pipes_read(g, fs_spd, 32)));
                        }
                        at += 32;
                        for (stage, bin) in [("vs", vs), ("fs", fs)] {
                            let verdict = match (self.upload_read(g, at, bin.bytes), Self::pipes_read(g, bin.va, bin.bytes)) {
                                (Some(gpu), Some(cpu)) => match gpu.iter().zip(&cpu).position(|(a, b)| a != b) {
                                    None => format!("SAME h={:08x}", fnv32(&gpu)),
                                    Some(i) => format!("DIFF off={i:x} gpu={:02x} cpu={:02x}", gpu[i], cpu[i]),
                                },
                                _ => "UNAVAILABLE".into(),
                            };
                            out.push(format!("DG sub={id} {stage}-code va={:x} bytes={} {verdict}", bin.va, bin.bytes));
                            at += bin.bytes;
                        }
                    }
                }
            }
        }
        if heap_ctx != 0 {
            match self.upload_read(g, heap_ctx, 64) {
                Some(h) => out.push(format!("DG sub={id} heapctx=0x{heap_ctx:x} {}", hex(&h))),
                None => out.push(format!("DG sub={id} heapctx=0x{heap_ctx:x} not in the upload window")),
            }
        }
        self.dump.lock().unwrap().extend(out);
    }

    /// Kernel wait in <=10 s slices without holding the device lock during the blocking syscall.
    fn kernel_wait<'a>(&'a self, mut g: MutexGuard<'a, Inner>, id: u64, budget: Duration) -> (MutexGuard<'a, Inner>, Result<()>) {
        if id <= g.timeline.completed() {
            return (g, Ok(()));
        }
        if g.closed {
            return (g, Err(Error::new(ERR_LOST, "device closed")));
        }
        let start = Instant::now();
        let group = g.group;
        let op = if g.caps.capabilities & v1::CAP_ASYNC_SUBMIT != 0 { v1::OP_FENCE_WAIT } else { v1::OP_WAIT };
        loop {
            if id <= g.timeline.completed() {
                let r = if g.failed { Err(Error::new(ERR_FAULT, "GPU fault")) } else { Ok(()) };
                return (g, r);
            }
            if g.closed {
                return (g, Err(Error::new(ERR_LOST, "device closed")));
            }
            let left = budget.saturating_sub(start.elapsed());
            if left.is_zero() {
                return (g, Err(Error::new(ERR_TIMEOUT, format!("fence wait for submission {id} exceeded {} ms", budget.as_millis()))));
            }
            let req = v1::WaitRequest { abi: v1::ABI, group, submission_id: id, timeout_ns: (left.as_nanos() as u64).min(v1::MAX_WAIT_NS) };
            let mut c = v1::Completion::default();
            g.active_waits += 1;
            drop(g);
            let kr = self.ops.call(op, Some(&req), Some(&mut c));
            g = self.inner.lock().unwrap();
            g.active_waits -= 1;
            if g.active_waits == 0 && g.closed {
                self.cv.notify_all();
            }
            match kr {
                0 => {
                    if id > g.timeline.completed() {
                        self.complete(&mut g, id, &c);
                    }
                    let r = if g.failed { Err(Error::new(ERR_FAULT, "GPU fault")) } else { Ok(()) };
                    return (g, r);
                }
                v1::KIO_RETURN_TIMEOUT => continue,
                _ => {
                    g.failed = true;
                    *self.last_error.lock().unwrap() = format!(
                        "submission {id} wait failed kr={kr:#x} fault={:#x} exception={:#x} address={:#x}",
                        c.fault_status, c.exception_type, c.fault_address
                    );
                    self.dump_failure(&mut g, id, c.fault_address);
                    return (g, Err(Error::kernel("fence wait", kr)));
                }
            }
        }
    }

    pub fn fence_status(&self, t: &PLJ110NmFenceToken) -> u32 {
        let g = self.inner.lock().unwrap();
        Self::status_locked(&g, t, self.generation)
    }

    fn status_locked(g: &Inner, t: &PLJ110NmFenceToken, generation: u64) -> u32 {
        if t.backend_kind != plj110nm_backend_kind::KERNEL_V1 || t.generation != generation {
            return plj110nm_fence_status::LOST;
        }
        if t.value == 0 || t.value > g.next_seq {
            return plj110nm_fence_status::ERROR;
        }
        match g.commits.get(&t.value) {
            None => plj110nm_fence_status::COMPLETE,
            Some(CommitState::Failed) => plj110nm_fence_status::ERROR,
            Some(CommitState::Held) => if g.failed { plj110nm_fence_status::ERROR } else { plj110nm_fence_status::PENDING },
            Some(CommitState::Submitted(s)) => g.timeline.status(&g.timeline.token(0, *s)),
        }
    }

    /// Bounded wait: timeout_ms 0 = the device policy (30 s default, env-clamped).
    pub fn fence_wait(&self, t: &PLJ110NmFenceToken, timeout_ms: u64) -> Result<()> {
        let budget = Duration::from_millis(if timeout_ms == 0 { self.wait_timeout_ms } else { timeout_ms });
        let start = Instant::now();
        let mut g = self.inner.lock().unwrap();
        loop {
            match Self::status_locked(&g, t, self.generation) {
                plj110nm_fence_status::COMPLETE => return Ok(()),
                plj110nm_fence_status::LOST => return Err(Error::new(ERR_LOST, "fence from another generation")),
                plj110nm_fence_status::ERROR => return Err(Error::new(ERR_FAULT, "fence failed")),
                _ => {}
            }
            let left = budget.saturating_sub(start.elapsed());
            if left.is_zero() {
                return Err(Error::new(ERR_TIMEOUT, format!("fence wait exceeded {} ms", budget.as_millis())));
            }
            match g.commits.get(&t.value).copied() {
                Some(CommitState::Submitted(s)) => {
                    let (ng, r) = self.kernel_wait(g, s, left);
                    g = ng;
                    self.cv.notify_all();
                    r?;
                }
                _ => {
                    // Held behind an event wait: released by another commit or a CPU signal.
                    g = self.cv.wait_timeout(g, left.min(Duration::from_millis(50))).unwrap().0;
                }
            }
        }
    }

    pub fn held_count(&self) -> usize {
        self.inner.lock().unwrap().held.len()
    }
}

// ---- KP (Phase 5 present): narrow accessors used only by present.rs. Owner R may move them,
// keep the semantics (docs/present.md "Device seam"). ----
impl Device {
    /// One kernel call through the backend ops (v2 present operations).
    pub(crate) fn present_call<I, O>(&self, op: u32, input: Option<&I>, output: Option<&mut O>) -> i32 {
        self.ops.call(op, input, output)
    }
    /// Kernel submission that carries a commit: None = held (not submitted yet); Some(Ok(id)) =
    /// submitted as kernel submission id (0 = already completed and retired); Some(Err) = failed
    /// or from another generation / device lost.
    pub(crate) fn present_kernel_submission(&self, t: &PLJ110NmFenceToken) -> Option<core::result::Result<u64, ()>> {
        let g = self.inner.lock().unwrap();
        if t.backend_kind != plj110nm_backend_kind::KERNEL_V1 || t.generation != self.generation || t.value == 0 || t.value > g.next_seq {
            return Some(Err(()));
        }
        match g.commits.get(&t.value) {
            None => Some(Ok(0)),
            Some(CommitState::Failed) => Some(Err(())),
            Some(CommitState::Held) => if g.failed { Some(Err(())) } else { None },
            Some(CommitState::Submitted(s)) => if g.failed { Some(Err(())) } else { Some(Ok(*s)) },
        }
    }
    /// GPU VA window for a scan-out mapping, from the device's own allocator.
    pub(crate) fn present_va_alloc(&self, bytes: u64, align: u64) -> Result<u64> {
        Ok(self.inner.lock().unwrap().va.alloc(bytes, align)?)
    }
    pub(crate) fn present_va_free(&self, va: u64, bytes: u64) {
        self.inner.lock().unwrap().va.free(va, bytes).ok();
    }
}

pub static DRAW_PROBES: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

/// Remaining full submission dumps asked for by plj110nm_debug_dump_next.
pub static DEBUG_DUMP_NEXT: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);

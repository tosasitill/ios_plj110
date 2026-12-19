// SPDX-License-Identifier: MIT
//! Phase 2 resource layer of the device: kernel BOs (allocate / import host / map), a capped
//! fence-gated BO pool, small-buffer slabs (one kernel mapping for many cache-atom isolated
//! buffers, the kernel table holds 8192 mappings per client), MTLHeap suballocation with
//! makeAliasable, purgeable discard with re-backing at the same GPU VA, residency sets, CPU dirty
//! ranges and IOSurface root/shadow import with seed tracking.
//!
//! Lifetime rule: a resource is freed only after every commit that referenced it completed. A
//! commit that failed (uncertain GPU state) quarantines its resources forever: no reuse, no
//! release (kernel iron rule: never free memory a possibly-running job can still reach).

use super::*;
use plj110nm_plan::resource::*;

pub const SLAB_BYTES: u64 = 256 * 1024;
/// Zeroed guard page at the tail of every slab BO so Valhall FAU/constant/buffer
/// prefetches near the last suballocation never cross into an unmapped page
/// (r2173 backboardd AS1 FAULT at 0x52c00000 right past u1.lo=0x52bff840).
pub const SLAB_TAIL_GUARD: u64 = 16 * 1024;
pub const SLAB_MAX_ALLOC: u64 = 8 * 1024;
const BIG_VA_ALIGN: u64 = 65536;

/// Resource description shared with the frontend (objc/plj110nm.h PLJ110NmResourceInfo).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmResourceInfo {
    pub id: u64,
    pub gpu_va: u64,
    pub cpu: *mut core::ffi::c_void,
    pub bytes: u64,
    pub offset: u64, // inside its kernel BO
    pub bo_handle: u32,
    pub kind: u16,
    pub purgeable: u16,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmResourceInfo>() == 48);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PLJ110NmMemoryStats {
    pub allocated_bytes: u64, // currentAllocatedSize: kernel BO bytes incl. pool and slabs
    pub live_resources: u64,
    pub kernel_bos: u64,
    pub pool_parked_bytes: u64,
    pub pool_hits: u64,
    pub pool_misses: u64,
    pub retired_pending: u64,
    pub quarantined: u64,
    pub discarded_bytes: u64,
    pub slabs: u64,
}

const _: () = assert!(core::mem::size_of::<PLJ110NmMemoryStats>() == 80);

#[derive(Clone, Copy, Debug)]
pub(super) struct Bo {
    pub handle: u32,
    pub memory_type: u32,
    pub bytes: u64,
    pub va: u64,
    pub cpu: *mut u8,
    pub imported: bool,
    /// GPU mapping flags (v1::GPU_*), reused to unmap.
    pub flags: u32,
}

enum Backing {
    Own(Bo),
    HostView { bo: Bo, offset: u64 },
    Discarded { va: u64, bytes: u64 }, // purgeable Empty: VA kept for re-backing
    Slab { slab: usize, offset: u64 },
    Heap { heap: u64, alloc: u64, offset: u64 },
}

struct Resource {
    kind: u16,
    bytes: u64,
    backing: Backing,
    last_use: u64,
    purge: Purgeable,
    heap: Option<HeapState>,
    surface: Option<SurfaceState>,
    released: bool,
}

struct HeapState {
    plan: HeapPlan,
}

struct HeapPressure {
    free: u64,
    largest: u64,
    retired: u64,
    submitted: u64,
    oldest: u64,
    newest: u64,
}

struct SurfaceState {
    base: *mut u8,
    planes: Vec<(SurfacePlane, PlanePlacement)>,
    shadow: Option<u64>,
    seed: SeedTracker,
}

struct Slab {
    bo: Bo,
    ranges: RangeAllocator,
}

/// Open-addressing map from a sequentially-issued id/handle to its entry. Ids are issued sequentially and
/// looked up on every bind, resolve and commit (note_commit touches every resource a
/// batch names); a BTreeMap made that a pointer-chasing tree walk per lookup. This is
/// one or two cache lines per lookup, with tombstone cleanup on rehash. Iteration
/// order is slot order, not id order: callers only count, collect-then-sort, or
/// discard volatile resources, none of which depend on order.
pub(super) struct IdMap<V> {
    slots: Vec<Option<(u64, Option<Box<V>>)>>,
    len: usize,
    tombs: usize,
}

impl<V> IdMap<V> {
    fn new() -> Self {
        Self { slots: Vec::new(), len: 0, tombs: 0 }
    }
    fn hash(id: u64) -> u64 {
        // splitmix64 finalizer: sequential ids spread across the table.
        let mut z = id.wrapping_add(0x9e37_79b9_7f4a_7c15);
        z = (z ^ (z >> 30)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94d0_49bb_1331_11eb);
        z ^ (z >> 31)
    }
    fn probe(&self, id: u64) -> Option<usize> {
        if self.slots.is_empty() {
            return None;
        }
        let mask = self.slots.len() - 1;
        let mut i = (Self::hash(id) as usize) & mask;
        loop {
            match &self.slots[i] {
                None => return None,
                Some((k, _)) if *k == id => return Some(i),
                Some((k, _)) if *k == u64::MAX => {} // tombstone: keep probing
                Some(_) => {}
            }
            i = (i + 1) & mask;
        }
    }
    pub(super) fn get(&self, id: &u64) -> Option<&V> {
        self.probe(*id).map(|i| &**self.slots[i].as_ref().unwrap().1.as_ref().unwrap())
    }
    pub(super) fn get_mut(&mut self, id: &u64) -> Option<&mut V> {
        let i = self.probe(*id)?;
        Some(&mut **self.slots[i].as_mut().unwrap().1.as_mut().unwrap())
    }
    pub(super) fn contains_key(&self, id: &u64) -> bool {
        self.probe(*id).is_some()
    }
    pub(super) fn insert(&mut self, id: u64, r: V) {
        debug_assert!(id != u64::MAX, "tombstone sentinel");
        if self.slots.is_empty() || (self.len + self.tombs + 1) * 10 > self.slots.len() * 7 {
            self.rehash();
        }
        let mask = self.slots.len() - 1;
        let mut i = (Self::hash(id) as usize) & mask;
        let mut tomb = None;
        loop {
            match &self.slots[i] {
                None => {
                    let at = tomb.unwrap_or(i);
                    if tomb.is_some() {
                        self.tombs -= 1;
                    }
                    self.slots[at] = Some((id, Some(Box::new(r))));
                    self.len += 1;
                    return;
                }
                Some((k, _)) if *k == id => {
                    self.slots[i] = Some((id, Some(Box::new(r))));
                    return;
                }
                Some((k, _)) if *k == u64::MAX => {
                    tomb.get_or_insert(i);
                }
                Some(_) => {}
            }
            i = (i + 1) & mask;
        }
    }
    pub(super) fn remove(&mut self, id: &u64) -> Option<V> {
        let i = self.probe(*id)?;
        let (_, r) = self.slots[i].replace((u64::MAX, None))?;
        let r = r?;
        self.len -= 1;
        self.tombs += 1;
        Some(*r)
    }
    fn rehash(&mut self) {
        let cap = if self.slots.is_empty() {
            64
        } else if (self.len + 1) * 10 > self.slots.len() * 7 {
            self.slots.len() * 2
        } else {
            self.slots.len()
        };
        let mut fresh: Vec<Option<(u64, Option<Box<V>>)>> = Vec::new();
        fresh.resize_with(cap, || None);
        let mask = cap - 1;
        for slot in self.slots.drain(..) {
            if let Some((k, v)) = slot {
                if k == u64::MAX {
                    continue;
                }
                let mut i = (Self::hash(k) as usize) & mask;
                while fresh[i].is_some() {
                    i = (i + 1) & mask;
                }
                fresh[i] = Some((k, v));
            }
        }
        self.slots = fresh;
        self.tombs = 0;
    }
    pub(super) fn iter(&self) -> impl Iterator<Item = (&u64, &V)> {
        self.slots.iter().flatten().filter(|(k, _)| *k != u64::MAX).map(|(k, v)| (k, &**v.as_ref().unwrap()))
    }
    pub(super) fn values(&self) -> impl Iterator<Item = &V> {
        self.iter().map(|(_, v)| v)
    }
    pub(super) fn keys(&self) -> impl Iterator<Item = &u64> {
        self.iter().map(|(k, _)| k)
    }
}

impl<'a, V> IntoIterator for &'a IdMap<V> {
    type Item = (&'a u64, &'a V);
    type IntoIter = Box<dyn Iterator<Item = Self::Item> + 'a>;
    fn into_iter(self) -> Self::IntoIter {
        Box::new(self.iter())
    }
}

impl<V: 'static> IntoIterator for IdMap<V> {
    type Item = (u64, V);
    type IntoIter = Box<dyn Iterator<Item = Self::Item>>;
    fn into_iter(self) -> Self::IntoIter {
        Box::new(
            self.slots
                .into_iter()
                .flatten()
                .filter(|(k, _)| *k != u64::MAX)
                .map(|(k, v)| (k, *v.unwrap())),
        )
    }
}

impl<V> core::ops::Index<&u64> for IdMap<V> {
    type Output = V;
    fn index(&self, id: &u64) -> &V {
        self.get(id).expect("IdMap index of unknown id")
    }
}

impl<V> Default for IdMap<V> {
    fn default() -> Self {
        Self::new()
    }
}

impl<V> IdMap<V> {
    pub(super) fn clear(&mut self) {
        self.slots.clear();
        self.len = 0;
        self.tombs = 0;
    }
}

pub(super) struct ResState {
    resources: IdMap<Resource>,
    next_id: u64,
    pool: BoPool<Bo>,
    slabs: Vec<Option<Slab>>,
    retired: Vec<(u64, u64)>, // (last commit seq, resource id) waiting for completion
    pub(super) dirty: DirtyRanges,
    sets: BTreeMap<u32, ResidencySet>,
    next_set: u32,
    queue_sets: BTreeMap<u32, Vec<u32>>,
    quarantined: u64,
    discarded_bytes: u64,
    kernel_bytes: u64,
    kernel_bos: u64,
    epoch: Instant,
}

// SAFETY: raw CPU pointers inside are kernel mappings owned by the device, used under its mutex.
unsafe impl Send for ResState {}

impl Default for ResState {
    fn default() -> Self {
        Self {
            resources: IdMap::new(),
            next_id: 1,
            pool: BoPool::new(PoolCaps::DEFAULT),
            slabs: Vec::new(),
            retired: Vec::new(),
            dirty: DirtyRanges::default(),
            sets: BTreeMap::new(),
            next_set: 1,
            queue_sets: BTreeMap::new(),
            quarantined: 0,
            discarded_bytes: 0,
            kernel_bytes: 0,
            kernel_bos: 0,
            epoch: Instant::now(),
        }
    }
}

fn round(v: u64, a: u64) -> u64 {
    (v + a - 1) & !(a - 1)
}

impl Device {
    // Failure-time snapshot only. A retained stream may outlive its resources.
    pub(super) fn dump_bo_owner(g: &Inner, base: u64) -> String {
        for slab in g.res.slabs.iter().flatten() {
            if slab.bo.va == base {
                return format!("slab h={} bytes={:x} guard={:x}", slab.bo.handle, slab.bo.bytes, SLAB_TAIL_GUARD);
            }
        }
        for (id, r) in g.res.resources.iter() {
            if let Backing::Own(b) = &r.backing {
                if b.va == base {
                    let owner = if r.heap.is_some() { "heap" } else { "own" };
                    return format!("{owner} h={} id={id} kind={} len={:x} bytes={:x}", b.handle, r.kind, r.bytes, b.bytes);
                }
            }
        }
        "unknown".into()
    }

    fn ticks(g: &Inner) -> u64 {
        g.res.epoch.elapsed().as_millis() as u64
    }

    /// Commit seq completed (no entry left) and did not fail.
    pub(super) fn seq_done(g: &Inner, seq: u64) -> bool {
        seq == 0 || !g.commits.contains_key(&seq)
    }
    fn seq_failed(g: &Inner, seq: u64) -> bool {
        matches!(g.commits.get(&seq), Some(CommitState::Failed))
    }

    // ------------------------------------------------------------ kernel BO primitives

    fn bo_map_va(&self, g: &mut Inner, handle: u32, bytes: u64, va_fixed: Option<u64>, flags: u32) -> Result<u64> {
        let va = match va_fixed {
            Some(v) => v,
            None => g.va.alloc(bytes, if bytes >= BIG_VA_ALIGN { BIG_VA_ALIGN } else { v1::HOST_PAGE })?,
        };
        let map = v1::Mapping { abi: v1::ABI, handle, flags, reserved: 0, buffer_offset: 0, gpu_address: va, bytes };
        let kr = self.ops.call::<_, ()>(v1::OP_MAP, Some(&map), None);
        if kr != 0 {
            if va_fixed.is_none() {
                g.va.free(va, bytes).ok();
            }
            return Err(Error::kernel("map BO", kr));
        }
        Ok(va)
    }

    fn release_handle(&self, handle: u32) {
        let h = v1::Handle { abi: v1::ABI, handle };
        self.ops.call::<_, ()>(v1::OP_RELEASE, Some(&h), None);
    }

    /// New kernel BO of exactly bytes (host-page multiple), CPU-mapped and GPU-mapped.
    pub(super) fn bo_new(&self, g: &mut Inner, bytes: u64, va_fixed: Option<u64>) -> Result<Bo> {
        self.bo_new_flags(g, bytes, va_fixed, v1::GPU_READ | v1::GPU_WRITE)
    }

    /// New kernel BO with the given GPU flags (v1::GPU_READ | GPU_WRITE | GPU_EXECUTE for shader code).
    pub(super) fn bo_new_flags(&self, g: &mut Inner, bytes: u64, va_fixed: Option<u64>, flags: u32) -> Result<Bo> {
        if bytes == 0 || bytes > g.caps.max_buffer_bytes.max(v1::BUFFER_LIMIT) {
            return Err(Error::new(ERR_INVALID_ARG, "buffer size"));
        }
        let mut buf = v1::Buffer::default();
        let req = v1::Allocation { abi: v1::ABI, flags, bytes, host_address: 0 };
        let kr = self.ops.call(v1::OP_ALLOCATE, Some(&req), Some(&mut buf));
        if kr != 0 {
            return Err(Error::new(if kr == v1::KIO_RETURN_NO_MEMORY || kr == v1::KIO_RETURN_NO_RESOURCES { ERR_NO_MEMORY } else { ERR_BACKEND }, format!("allocate BO: kern_return 0x{:08x}", kr as u32)));
        }
        let mut mapped = 0u64;
        // SAFETY: ops contract.
        let cpu = unsafe { (self.ops.map_cpu.unwrap())(self.ops.ctx, buf.memory_type, &mut mapped) };
        if cpu.is_null() || mapped < bytes {
            self.release_handle(buf.handle);
            return Err(Error::new(ERR_BACKEND, "map BO on the CPU"));
        }
        let va = match self.bo_map_va(g, buf.handle, bytes, va_fixed, flags) {
            Ok(v) => v,
            Err(e) => {
                unsafe { (self.ops.unmap_cpu.unwrap())(self.ops.ctx, buf.memory_type, cpu) };
                self.release_handle(buf.handle);
                return Err(e);
            }
        };
        g.res.kernel_bytes += bytes;
        g.res.kernel_bos += 1;
        Ok(Bo { handle: buf.handle, memory_type: buf.memory_type, bytes, va, cpu: cpu.cast(), imported: false, flags })
    }

    fn bo_import(&self, g: &mut Inner, host: u64, bytes: u64) -> Result<Bo> {
        if host == 0 || host % v1::HOST_PAGE != 0 || bytes == 0 || bytes % v1::HOST_PAGE != 0 {
            return Err(Error::new(ERR_INVALID_ARG, "host import must be whole 16 KiB pages"));
        }
        if g.caps.capabilities & v1::CAP_HOST_IMPORT == 0 {
            return Err(Error::new(ERR_UNSUPPORTED, "kernel has no host import"));
        }
        let mut buf = v1::Buffer::default();
        let mut flags = v1::GPU_READ | v1::GPU_WRITE;
        let req = v1::Allocation { abi: v1::ABI, flags, bytes, host_address: host };
        let mut kr = self.ops.call(v1::OP_IMPORT_HOST, Some(&req), Some(&mut buf));
        if kr == v1::KIO_RETURN_NOT_PERMITTED {
            // 528: backboardd's newBufferWithBytesNoCopy over read-only memory (mapped image data) was refused:
            // the kernel cannot wire it writable (KERN_PROTECTION_FAILURE). Import it GPU read-only, which the
            // kernel wires with kIODirectionOut; the GPU mapping is read-only too.
            flags = v1::GPU_READ;
            buf = v1::Buffer::default();
            let ro = v1::Allocation { abi: v1::ABI, flags, bytes, host_address: host };
            kr = self.ops.call(v1::OP_IMPORT_HOST, Some(&ro), Some(&mut buf));
        }
        if kr != 0 {
            return Err(Error::kernel("import host memory", kr));
        }
        let va = match self.bo_map_va(g, buf.handle, bytes, None, flags) {
            Ok(v) => v,
            Err(e) => {
                self.release_handle(buf.handle);
                return Err(e);
            }
        };
        g.res.kernel_bytes += bytes;
        g.res.kernel_bos += 1;
        Ok(Bo { handle: buf.handle, memory_type: buf.memory_type, bytes, va, cpu: host as *mut u8, imported: true, flags })
    }

    /// Unmap + release. keep_va: the range stays reserved (purgeable re-backing).
    pub(super) fn bo_free(&self, g: &mut Inner, bo: Bo, keep_va: bool) {
        let map = v1::Mapping { abi: v1::ABI, handle: bo.handle, flags: bo.flags, reserved: 0, buffer_offset: 0, gpu_address: bo.va, bytes: bo.bytes };
        let unmapped = self.ops.call::<_, ()>(v1::OP_UNMAP, Some(&map), None) == 0;
        if !bo.imported && !bo.cpu.is_null() {
            unsafe { (self.ops.unmap_cpu.unwrap())(self.ops.ctx, bo.memory_type, bo.cpu.cast()) };
        }
        if unmapped {
            if !keep_va {
                g.va.free(bo.va, bo.bytes).ok();
            }
            // Fault triage: the last freed ranges and the submission count when they went.
            g.freed.push_back((bo.va, bo.bytes, g.next_seq));
            while g.freed.len() > 512 {
                g.freed.pop_front();
            }
            self.release_handle(bo.handle);
            g.res.kernel_bytes -= bo.bytes;
            g.res.kernel_bos -= 1;
        } else {
            // Translation state uncertain: keep VA and backing (quarantine), never reuse.
            g.res.quarantined += 1;
        }
        g.res.dirty.forget(bo.handle);
    }

    fn bo_alloc_pooled(&self, g: &mut Inner, bytes: u64) -> Result<Bo> {
        // r2175: index BO ended exactly at the fault VA. Keep the
        // Metal length and IDVS bounds unchanged, including on pool hits.
        let physical = if bytes == 256 << 10 { PADDED_256K } else { bytes };
        let class = g.res.pool.class_of(physical);
        if let Some(c) = class {
            let done = g.timeline.completed();
            if let Some(bo) = g.res.pool.take(c, done) {
                // Metal: new buffers start zeroed; a recycled BO is cleared on the CPU (cleaned at commit).
                unsafe { core::ptr::write_bytes(bo.cpu, 0, bo.bytes as usize) };
                g.res.dirty.mark(bo.handle, bo.bytes, 0, bo.bytes).ok();
                return Ok(bo);
            }
        }
        let size = class.unwrap_or(round(physical, v1::HOST_PAGE));
        match self.bo_new(g, size, None) {
            Err(e) if e.code == ERR_NO_MEMORY => {
                // Pressure: give parked memory back and retry once.
                self.trim_locked(g, true);
                self.bo_new(g, size, None)
            }
            r => r,
        }
    }

    fn bo_recycle(&self, g: &mut Inner, bo: Bo) {
        if bo.imported || g.failed {
            if !g.failed {
                self.bo_free(g, bo, false);
            }
            return;
        }
        let tick = Self::ticks(g);
        if let Err(bo) = g.res.pool.give(bo.bytes, bo, 0, tick) {
            self.bo_free(g, bo, false);
        }
    }

    fn slab_alloc(&self, g: &mut Inner, bytes: u64) -> Result<(usize, u64)> {
        for (i, s) in g.res.slabs.iter_mut().enumerate() {
            if let Some(s) = s {
                if let Ok(off) = s.ranges.alloc(bytes, CACHE_ATOM) {
                    return Ok((i, off));
                }
            }
        }
        let bo = self.bo_new(g, SLAB_BYTES, None)?;
        let mut ranges = RangeAllocator::new(SLAB_BYTES - SLAB_TAIL_GUARD, CACHE_ATOM)?;
        let off = ranges.alloc(bytes, CACHE_ATOM)?;
        let slab = Slab { bo, ranges };
        let i = match g.res.slabs.iter().position(|s| s.is_none()) {
            Some(i) => {
                g.res.slabs[i] = Some(slab);
                i
            }
            None => {
                g.res.slabs.push(Some(slab));
                g.res.slabs.len() - 1
            }
        };
        Ok((i, off))
    }

    fn insert(&self, g: &mut Inner, kind: u16, bytes: u64, backing: Backing) -> u64 {
        let id = g.res.next_id;
        g.res.next_id += 1;
        g.res.resources.insert(id, Resource { kind, bytes, backing, last_use: 0, purge: Purgeable::default(), heap: None, surface: None, released: false });
        id
    }

    fn info_locked(g: &Inner, id: u64) -> Option<PLJ110NmResourceInfo> {
        Self::info_of(g, id, g.res.resources.get(&id)?).map(|(info, _)| info)
    }

    /// [info_locked] for an already-looked-up resource, plus the byte size of the BO
    /// behind it (what didModifyRange: needs for cache maintenance). One map lookup
    /// total instead of a lookup per question plus a scan of every resource for the BO.
    fn info_of(g: &Inner, id: u64, r: &Resource) -> Option<(PLJ110NmResourceInfo, u64)> {
        let (va, cpu, offset, handle, bo_bytes): (u64, *mut u8, u64, u32, u64) = match &r.backing {
            Backing::Own(b) => (b.va, b.cpu, 0, b.handle, b.bytes),
            Backing::HostView { bo, offset } => (bo.va + offset, bo.cpu.wrapping_add(*offset as usize), *offset, bo.handle, bo.bytes),
            Backing::Discarded { va, .. } => (*va, core::ptr::null_mut(), 0, 0, 0),
            Backing::Slab { slab, offset } => {
                let s = g.res.slabs[*slab].as_ref()?;
                (s.bo.va + offset, unsafe { s.bo.cpu.add(*offset as usize) }, *offset, s.bo.handle, s.bo.bytes)
            }
            Backing::Heap { heap, offset, .. } => {
                let h = g.res.resources.get(heap)?;
                match &h.backing {
                    Backing::Own(b) => (b.va + offset, unsafe { b.cpu.add(*offset as usize) }, *offset, b.handle, b.bytes),
                    _ => return None,
                }
            }
        };
        let info = PLJ110NmResourceInfo { id, gpu_va: va, cpu: cpu.cast(), bytes: r.bytes, offset, bo_handle: handle, kind: r.kind, purgeable: r.purge.state() as u16 };
        Some((info, bo_bytes))
    }

    fn live_mut(g: &mut Inner, id: u64) -> Result<&mut Resource> {
        match g.res.resources.get_mut(&id) {
            Some(r) if !r.released => Ok(r),
            _ => Err(Error::new(ERR_INVALID_ARG, "resource id")),
        }
    }

    pub(super) fn check_live(g: &Inner) -> Result<()> {
        if g.closed || g.failed {
            return Err(Error::new(ERR_LOST, "device lost"));
        }
        Ok(())
    }

    /// GPU address and size of a live resource (descriptor objects that read it).
    /// Extends a resource's lifetime to commit sequence `seq` (the emitter resolved it for that batch).
    pub(super) fn mark_used(g: &mut Inner, id: u64, seq: u64) {
        if let Some(r) = g.res.resources.get_mut(&id) {
            r.last_use = r.last_use.max(seq);
        }
    }

    /// CPU address and size of a live resource (the line-fill expansion reads index contents at lowering).
    pub(super) fn live_cpu_range(g: &Inner, id: u64) -> Result<(*const u8, u64)> {
        let r = match g.res.resources.get(&id) {
            Some(r) if !r.released => r,
            _ => return Err(Error::new(ERR_INVALID_ARG, "resource id")),
        };
        let (info, _) = Self::info_of(g, id, r).ok_or_else(|| Error::new(ERR_INVALID_ARG, "discarded resource"))?;
        if info.cpu.is_null() {
            return Err(Error::new(ERR_INVALID_ARG, "resource has no CPU mapping"));
        }
        Ok((info.cpu.cast::<u8>(), info.bytes))
    }

    /// Why [live_gpu_range] refused `id`, for the commit error text (546: 79 MobileSlideShow batches).
    pub(super) fn dead_reason(g: &Inner, id: u64) -> &'static str {
        match g.res.resources.get(&id) {
            None if id == 0 => "null resource token",
            None => "unknown resource id (never created on this device)",
            Some(r) if r.released => "resource released before commit",
            Some(_) => "resource backing discarded or heap gone",
        }
    }

    pub(super) fn live_gpu_range(g: &Inner, id: u64) -> Result<(u64, u64)> {
        let r = match g.res.resources.get(&id) {
            Some(r) if !r.released => r,
            _ => return Err(Error::new(ERR_INVALID_ARG, "resource id")),
        };
        let (info, _) = Self::info_of(g, id, r).ok_or_else(|| Error::new(ERR_INVALID_ARG, "discarded resource"))?;
        Ok((info.gpu_va, info.bytes))
    }

    // ------------------------------------------------------------ public resource API

    pub fn buffer_create(&self, bytes: u64) -> Result<PLJ110NmResourceInfo> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        if bytes == 0 {
            return Err(Error::new(ERR_INVALID_ARG, "zero-length buffer"));
        }
        let backing = if bytes <= SLAB_MAX_ALLOC {
            let (slab, offset) = self.slab_alloc(&mut g, bytes)?;
            let s = g.res.slabs[slab].as_ref().unwrap();
            let rounded = s.ranges.rounded(bytes);
            let (cpu, h, sb) = (s.bo.cpu, s.bo.handle, s.bo.bytes);
            unsafe { core::ptr::write_bytes(cpu.add(offset as usize), 0, rounded as usize) };
            g.res.dirty.mark(h, sb, offset, rounded).ok();
            Backing::Slab { slab, offset }
        } else {
            Backing::Own(self.bo_alloc_pooled(&mut g, bytes)?)
        };
        let id = self.insert(&mut g, plj110nm_resource_kind::BUFFER, bytes, backing);
        Ok(Self::info_locked(&g, id).unwrap())
    }

    /// Pin whole host pages, but expose only the requested no-copy slice.
    pub fn buffer_import(&self, host: u64, bytes: u64) -> Result<PLJ110NmResourceInfo> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        let mask = v1::HOST_PAGE - 1;
        let offset = host & mask;
        let base = host - offset;
        let end = host.checked_add(bytes).and_then(|v| v.checked_add(mask))
            .ok_or(Error::new(ERR_INVALID_ARG, "host range overflow"))? & !mask;
        if base == 0 || bytes == 0 {
            return Err(Error::new(ERR_INVALID_ARG, "empty or null host range"));
        }
        // The BO retains the aligned VA for unmap. Cache operations use the
        // same byte offset as the CPU and GPU views (NativeMetal nm03).
        let bo = self.bo_import(&mut g, base, end - base)?;
        let id = self.insert(&mut g, plj110nm_resource_kind::BUFFER, bytes, Backing::HostView { bo, offset });
        Ok(Self::info_locked(&g, id).unwrap())
    }

    pub fn heap_create(&self, bytes: u64, placement: bool) -> Result<PLJ110NmResourceInfo> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        let size = round(bytes.max(1), v1::HOST_PAGE);
        let plan = HeapPlan::new(size, placement)?;
        let bo = self.bo_new(&mut g, size, None)?;
        let id = self.insert(&mut g, plj110nm_resource_kind::HEAP, size, Backing::Own(bo));
        g.res.resources.get_mut(&id).unwrap().heap = Some(HeapState { plan });
        Ok(Self::info_locked(&g, id).unwrap())
    }

    /// offset = u64::MAX: automatic placement.
    pub fn heap_alloc(&self, heap: u64, bytes: u64, align: u64, offset: u64, kind: u16) -> Result<PLJ110NmResourceInfo> {
        let mut g = self.inner.lock().unwrap();
        let align = align.max(CACHE_ATOM);
        let err = match self.heap_alloc_locked(&mut g, heap, bytes, align, offset, kind) {
            Err(e) if e.code == ERR_NO_MEMORY && offset == u64::MAX && kind == plj110nm_resource_kind::TEXTURE => e,
            res => return res,
        };
        let pressure = Self::heap_pressure(&g, heap, align)?;
        if g.caps.capabilities & v1::CAP_ASYNC_SUBMIT != 0 && pressure.submitted != 0
            && bytes <= pressure.free.saturating_add(pressure.submitted) {
            // The kernel GPU fence may already be complete even if the
            // asynchronous frontend completion waiter has not run. Only
            // poll already-submitted work that owns released heap ranges.
            // Try the newest first (one answer can retire multiple ranges);
            // if it is pending, the oldest may still free enough to fit.
            for id in [pressure.newest, if pressure.oldest != pressure.newest { pressure.oldest } else { 0 }] {
                if id == 0 { break; }
                let (ng, completed) = self.heap_poll_fence(g, id);
                g = ng;
                Self::check_live(&g)?;
                if completed {
                    match self.heap_alloc_locked(&mut g, heap, bytes, align, offset, kind) {
                        Err(e) if e.code == ERR_NO_MEMORY => {}
                        res => return res,
                    }
                    // Polling the newest successfully also covered the oldest.
                    if id == pressure.newest { break; }
                }
            }
        }
        let p = Self::heap_pressure(&g, heap, align)?;
        Err(Error::new(err.code, format!("{} free={} largest={} retired={} submitted_retired={}",
                                         err.message, p.free, p.largest, p.retired, p.submitted)))
    }

    fn heap_alloc_locked(&self, g: &mut Inner, heap: u64, bytes: u64, align: u64, offset: u64, kind: u16) -> Result<PLJ110NmResourceInfo> {
        Self::check_live(g)?;
        let h = Self::live_mut(g, heap)?;
        let hs = h.heap.as_mut().ok_or(Error::new(ERR_INVALID_ARG, "not a heap"))?;
        let (alloc, a) = if offset == u64::MAX { hs.plan.alloc(bytes, align)? } else { hs.plan.place(offset, bytes, align)? };
        let id = self.insert(g, kind, bytes, Backing::Heap { heap, alloc, offset: a.offset });
        Ok(Self::info_locked(g, id).unwrap())
    }

    fn heap_pressure(g: &Inner, heap: u64, align: u64) -> Result<HeapPressure> {
        let h = g.res.resources.get(&heap).and_then(|r| r.heap.as_ref()).ok_or(Error::new(ERR_INVALID_ARG, "not a heap"))?;
        let mut p = HeapPressure {
            free: h.plan.size() - h.plan.used(), largest: h.plan.max_available(align),
            retired: 0, submitted: 0, oldest: 0, newest: 0,
        };
        for &(seq, id) in &g.res.retired {
            let Some(r) = g.res.resources.get(&id) else { continue };
            let Backing::Heap { heap: owner, alloc, .. } = r.backing else { continue };
            if owner != heap || h.plan.is_aliasable(alloc) != Some(false) { continue; }
            let size = round(r.bytes, CACHE_ATOM);
            p.retired += size;
            if let Some(CommitState::Submitted(s)) = g.commits.get(&seq).copied() {
                p.submitted += size;
                p.oldest = if p.oldest == 0 { s } else { p.oldest.min(s) };
                p.newest = p.newest.max(s);
            }
        }
        Ok(p)
    }

    // Zero timeout takes the kernel poll path. The transport may still
    // contend on its context lock, so don't block other frontend work on our
    // mutex, and let device teardown wait for the query just like a waiter.
    // A timeout or error never changes resource ownership on this path.
    fn heap_poll_fence<'a>(&'a self, mut g: MutexGuard<'a, Inner>, id: u64) -> (MutexGuard<'a, Inner>, bool) {
        if g.closed || g.failed { return (g, false); }
        if id <= g.timeline.completed() { return (g, true); }
        let req = v1::WaitRequest { abi: v1::ABI, group: g.group, submission_id: id, timeout_ns: 0 };
        let mut c = v1::Completion::default();
        g.active_waits += 1;
        drop(g);
        let kr = self.ops.call(v1::OP_FENCE_WAIT, Some(&req), Some(&mut c));
        g = self.inner.lock().unwrap();
        g.active_waits -= 1;
        if g.closed || g.failed {
            self.cv.notify_all();
            return (g, false);
        }
        if id > g.timeline.completed() && kr == 0 && c.abi == v1::ABI && c.group == req.group
            && c.submission_id == id && c.completed_id >= id && c.status == 0 && c.fault_status == 0 {
            self.complete(&mut g, id, &c);
            self.cv.notify_all();
        }
        let completed = id <= g.timeline.completed();
        (g, completed)
    }

    pub fn heap_usage(&self, heap: u64, align: u64) -> Result<(u64, u64, u64)> {
        let mut g = self.inner.lock().unwrap();
        let h = Self::live_mut(&mut g, heap)?;
        let hs = h.heap.as_ref().ok_or(Error::new(ERR_INVALID_ARG, "not a heap"))?;
        Ok((hs.plan.used(), hs.plan.size(), hs.plan.max_available(align.max(1))))
    }

    pub fn make_aliasable(&self, id: u64) -> Result<()> {
        let mut g = self.inner.lock().unwrap();
        let (heap, alloc) = match Self::live_mut(&mut g, id)?.backing {
            Backing::Heap { heap, alloc, .. } => (heap, alloc),
            _ => return Ok(()), // non-heap resources: Metal makes this a no-op
        };
        let h = g.res.resources.get_mut(&heap).and_then(|h| h.heap.as_mut()).ok_or(Error::new(ERR_INVALID_ARG, "heap gone"))?;
        h.plan.make_aliasable(alloc)?;
        Ok(())
    }

    pub fn is_aliasable(&self, id: u64) -> Result<bool> {
        let mut g = self.inner.lock().unwrap();
        let (heap, alloc) = match Self::live_mut(&mut g, id)?.backing {
            Backing::Heap { heap, alloc, .. } => (heap, alloc),
            _ => return Ok(false),
        };
        Ok(g.res.resources.get(&heap).and_then(|h| h.heap.as_ref()).and_then(|h| h.plan.is_aliasable(alloc)).unwrap_or(false))
    }

    pub fn resource_info(&self, id: u64) -> Result<PLJ110NmResourceInfo> {
        let g = self.inner.lock().unwrap();
        match g.res.resources.get(&id) {
            Some(r) if !r.released => Self::info_of(&g, id, r).map(|(info, _)| info).ok_or(Error::new(ERR_INVALID_ARG, "resource backing")),
            _ => Err(Error::new(ERR_INVALID_ARG, "resource id")),
        }
    }

    /// didModifyRange: / CPU writes the frontend declares; cleaned before the next submission.
    pub fn did_modify(&self, id: u64, offset: u64, bytes: u64) -> Result<()> {
        let mut g = self.inner.lock().unwrap();
        let r = match g.res.resources.get(&id) {
            Some(r) if !r.released => r,
            _ => return Err(Error::new(ERR_INVALID_ARG, "resource id")),
        };
        if offset.checked_add(bytes).is_none_or(|e| e > r.bytes) {
            return Err(Error::new(ERR_INVALID_ARG, "range beyond resource"));
        }
        let (info, bo_bytes) = Self::info_of(&g, id, r).ok_or(Error::new(ERR_INVALID_ARG, "discarded resource"))?;
        g.res.dirty.mark(info.bo_handle, bo_bytes, info.offset + offset, bytes)?;
        Ok(())
    }

    /// setPurgeableState: returns the previous state. Empty releases backing now (when idle);
    /// leaving Empty re-backs with fresh zeroed memory at the same GPU VA.
    pub fn set_purgeable(&self, id: u64, state: u32) -> Result<u32> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        let r = Self::live_mut(&mut g, id)?;
        let own = matches!(r.backing, Backing::Own(b) if !b.imported) || matches!(r.backing, Backing::Discarded { .. });
        if !own {
            // Suballocated or imported memory cannot be discarded alone; report the state honestly.
            return Ok(r.purge.set(state)?.0);
        }
        let (old, action) = r.purge.set(state)?;
        if action == PurgeAction::Rebacking {
            if let Backing::Discarded { va, bytes } = r.backing {
                let bo = self.bo_new(&mut g, bytes, Some(va))?;
                Self::live_mut(&mut g, id)?.backing = Backing::Own(bo);
            }
        }
        if state == purgeable_state::EMPTY {
            self.discard_locked(&mut g, id);
        }
        Ok(old)
    }

    fn discard_locked(&self, g: &mut Inner, id: u64) -> bool {
        let Some(r) = g.res.resources.get(&id) else { return false };
        let Backing::Own(bo) = r.backing else { return false };
        if bo.imported || !Self::seq_done(g, r.last_use) {
            return false;
        }
        self.bo_free(g, bo, true);
        let r = g.res.resources.get_mut(&id).unwrap();
        r.backing = Backing::Discarded { va: bo.va, bytes: bo.bytes };
        r.purge.discard();
        g.res.discarded_bytes += bo.bytes;
        true
    }

    /// Memory pressure (or explicit trim): empties the pool and discards idle Volatile resources.
    pub fn memory_pressure(&self, everything: bool) -> u64 {
        let mut g = self.inner.lock().unwrap();
        self.trim_locked(&mut g, everything)
    }

    fn trim_locked(&self, g: &mut Inner, everything: bool) -> u64 {
        self.reap_locked(g);
        let before = g.res.kernel_bytes;
        let now = Self::ticks(g);
        let done = g.timeline.completed();
        for bo in g.res.pool.trim(now, done, everything) {
            self.bo_free(g, bo, false);
        }
        if everything {
            let ids: Vec<u64> = g.res.resources.iter().filter(|(_, r)| !r.released && r.purge.state() == purgeable_state::VOLATILE).map(|(&i, _)| i).collect();
            for id in ids {
                self.discard_locked(g, id);
            }
            for i in 0..g.res.slabs.len() {
                let empty = g.res.slabs[i].as_ref().is_some_and(|s| s.ranges.used_bytes() == 0);
                if empty {
                    let s = g.res.slabs[i].take().unwrap();
                    self.bo_free(g, s.bo, false);
                }
            }
        }
        before.saturating_sub(g.res.kernel_bytes)
    }

    /// Drops the frontend's reference; memory goes back once every referencing commit completed.
    pub fn resource_release(&self, id: u64) -> Result<()> {
        let mut g = self.inner.lock().unwrap();
        let r = Self::live_mut(&mut g, id)?;
        r.released = true;
        let last = r.last_use;
        for s in g.res.sets.values_mut() {
            s.forget(id);
        }
        g.res.retired.push((last, id));
        self.reap_locked(&mut g);
        Ok(())
    }

    /// True once a released resource's memory went back (or it never existed).
    pub fn resource_retired(&self, id: u64) -> bool {
        let mut g = self.inner.lock().unwrap();
        self.reap_locked(&mut g);
        !g.res.resources.contains_key(&id)
    }

    /// Frees retired resources whose last commit completed. Called on completion and releases.
    pub(super) fn reap_locked(&self, g: &mut Inner) {
        if g.res.retired.is_empty() {
            return;
        }
        let mut keep = Vec::new();
        let list = std::mem::take(&mut g.res.retired);
        for (seq, id) in list {
            if Self::seq_failed(g, seq) || g.failed {
                g.res.quarantined += 1; // never reused or released
                continue;
            }
            if !Self::seq_done(g, seq) {
                keep.push((seq, id));
                continue;
            }
            // A heap is freed only after all its suballocations are gone.
            if let Some(h) = g.res.resources.get(&id).and_then(|r| r.heap.as_ref()) {
                if h.plan.live_count() != 0 {
                    keep.push((seq, id));
                    continue;
                }
            }
            let Some(r) = g.res.resources.remove(&id) else { continue };
            match r.backing {
                Backing::HostView { bo, .. } => self.bo_free(g, bo, false),
                Backing::Own(bo) => {
                    if r.heap.is_some() || r.surface.is_some() || bo.imported {
                        self.bo_free(g, bo, false);
                    } else {
                        self.bo_recycle(g, bo);
                    }
                }
                Backing::Discarded { va, bytes } => {
                    g.va.free(va, bytes).ok();
                }
                Backing::Slab { slab, offset } => {
                    if let Some(s) = g.res.slabs[slab].as_mut() {
                        s.ranges.free(offset, r.bytes).ok();
                    }
                }
                Backing::Heap { heap, alloc, .. } => {
                    if let Some(h) = g.res.resources.get_mut(&heap).and_then(|h| h.heap.as_mut()) {
                        h.plan.free(alloc).ok();
                    }
                }
            }
            if let Some(s) = r.surface {
                if let Some(sh) = s.shadow {
                    // The shadow carries the surface's last use.
                    if let Some(x) = g.res.resources.get_mut(&sh) {
                        x.released = true;
                        x.last_use = x.last_use.max(seq);
                    }
                    keep.push((seq, sh));
                }
            }
        }
        g.res.retired.extend(keep);
    }

    // ------------------------------------------------------------ commit integration

    /// Records last use (and GPU writes to IOSurface shadows) of the resources a batch names, plus
    /// every member of the residency sets attached to its queue. Returns the CLEAN ranges of all
    /// pending CPU writes.
    pub(super) fn note_commit(g: &mut Inner, ids: Vec<(u64, bool)>, queue: u32, seq: u64) -> Result<Vec<PLJ110NmPhysRange>> {
        // One map lookup per named resource (validate and record last use together).
        // If a later ID is refused, earlier last-use bumps stand: they only delay
        // reclamation until this seq, which the next successful commit reuses, so a
        // refused batch can never free memory early. IOSurface shadow seeds are the
        // one state that must not move for a refused batch, so those are deferred
        // until every ID validated.
        let mut shadow_writes: Vec<u64> = Vec::new();
        for &(id, write) in &ids {
            let heap = match g.res.resources.get_mut(&id) {
                Some(r) if !r.released => {
                    r.last_use = r.last_use.max(seq);
                    if write && r.kind == plj110nm_resource_kind::IOSURFACE_SHADOW {
                        shadow_writes.push(id);
                    }
                    match r.backing {
                        Backing::Heap { heap, .. } => Some(heap),
                        _ => None,
                    }
                }
                _ => return Err(Error::new(ERR_INVALID_ARG, "batch names a released or unknown resource")),
            };
            if let Some(h) = heap.and_then(|h| g.res.resources.get_mut(&h)) {
                h.last_use = h.last_use.max(seq); // a heap outlives every job using its memory
            }
        }
        for id in shadow_writes {
            if let Some(s) = g.res.resources.get_mut(&id).and_then(|r| r.surface.as_mut()) {
                s.seed.gpu_wrote();
            }
        }
        if let Some(qsets) = g.res.queue_sets.get(&queue) {
            // Residency members only extend lifetime; unknown/released ones are skipped.
            let mut set_members: Vec<u64> = Vec::new();
            for sid in qsets {
                if let Some(s) = g.res.sets.get(sid) {
                    set_members.extend(s.members());
                }
            }
            for id in set_members {
                let heap = if let Some(r) = g.res.resources.get_mut(&id) {
                    r.last_use = r.last_use.max(seq);
                    match r.backing {
                        Backing::Heap { heap, .. } => Some(heap),
                        _ => None,
                    }
                } else {
                    None
                };
                if let Some(h) = heap.and_then(|h| g.res.resources.get_mut(&h)) {
                    h.last_use = h.last_use.max(seq);
                }
            }
        }
        Ok(g.res.dirty.take_cleans())
    }

    // ------------------------------------------------------------ residency sets

    pub fn residency_set_create(&self) -> u32 {
        let mut g = self.inner.lock().unwrap();
        let id = g.res.next_set;
        g.res.next_set += 1;
        g.res.sets.insert(id, ResidencySet::default());
        id
    }
    pub fn residency_set_destroy(&self, set: u32) {
        let mut g = self.inner.lock().unwrap();
        g.res.sets.remove(&set);
        for v in g.res.queue_sets.values_mut() {
            v.retain(|&s| s != set);
        }
    }
    /// op: 1 add, 2 remove, 3 remove all, 4 commit, 5 request residency, 6 end residency.
    pub fn residency_set_op(&self, set: u32, op: u32, id: u64) -> Result<u64> {
        let mut g = self.inner.lock().unwrap();
        let bytes = if op == 1 { Self::live_mut(&mut g, id)?.bytes } else { 0 };
        let kernel_abi = g.kernel_abi;
        let s = g.res.sets.get_mut(&set).ok_or(Error::new(ERR_INVALID_ARG, "residency set id"))?;
        match op {
            1 => s.add(id, bytes),
            2 => s.remove(id),
            3 => s.remove_all(),
            4 => {
                let d = s.commit();
                // ABI v1 keeps every mapped BO resident. ABI v2 validates the delta's handles in the
                // kernel (RESIDENCY_COMMIT); nothing pages on this kernel either way.
                if kernel_abi >= 2 && (!d.added.is_empty() || !d.removed.is_empty()) {
                    let handles = |ids: &[u64]| -> Vec<u32> { ids.iter().filter_map(|&i| Self::info_locked(&g, i)).map(|i| i.bo_handle).filter(|&h| h != 0).collect() };
                    let (add, rem) = (handles(&d.added), handles(&d.removed));
                    let req = PLJ110RenderResidencyCommit { abi: 2, set_id: set, add_count: add.len() as u32, remove_count: rem.len() as u32, add_handles: add.as_ptr() as u64, remove_handles: rem.as_ptr() as u64, generation: d.generation };
                    let kr = self.ops.call::<_, ()>(rpc_protocol::plj110_render_operation_v2::RESIDENCY_COMMIT, Some(&req), None);
                    if kr != 0 {
                        return Err(Error::kernel("residency commit", kr));
                    }
                }
                return Ok(d.generation);
            }
            5 => s.set_resident(true),
            6 => s.set_resident(false),
            _ => return Err(Error::new(ERR_INVALID_ARG, "residency op")),
        }
        Ok(s.generation())
    }
    pub fn residency_set_size(&self, set: u32) -> Result<(u64, u64)> {
        let g = self.inner.lock().unwrap();
        let s = g.res.sets.get(&set).ok_or(Error::new(ERR_INVALID_ARG, "residency set id"))?;
        Ok((s.allocation_count() as u64, s.allocated_size()))
    }
    pub fn queue_residency(&self, queue: u32, set: u32, add: bool) -> Result<()> {
        let mut g = self.inner.lock().unwrap();
        if !Self::queue_live(&g, queue) || !g.res.sets.contains_key(&set) {
            return Err(Error::new(ERR_INVALID_ARG, "queue or residency set"));
        }
        let v = g.res.queue_sets.entry(queue).or_default();
        v.retain(|&s| s != set);
        if add {
            v.push(set);
        }
        Ok(())
    }

    // ------------------------------------------------------------ IOSurface

    /// Imports the whole IOSurface mapping as one root BO, plus one shadow BO for the planes the
    /// GPU cannot address in place. Returns (root, shadow or default, per-plane (va, stride, shadow?)).
    /// ABI v2 IMPORT_IOSURFACE_ROOT: the kernel imports the caller's own whole mapping of the
    /// surface and reports its seed. None when the kernel does not offer it for this surface.
    fn bo_import_surface_root(&self, g: &mut Inner, surface_id: u32, base: u64, bytes: u64) -> Result<Option<Bo>> {
        if g.kernel_abi < 2 || surface_id == 0 {
            return Ok(None);
        }
        let req = PLJ110RenderIOSurfaceRootRequest { abi: 2, surface_id, plane: 0, flags: 0 };
        let mut out = PLJ110RenderIOSurfaceRoot::default();
        let kr = self.ops.call(rpc_protocol::plj110_render_operation_v2::IMPORT_IOSURFACE_ROOT, Some(&req), Some(&mut out));
        if kr == v1::KIO_RETURN_UNSUPPORTED {
            return Ok(None);
        }
        if kr != 0 {
            return Err(Error::kernel("import IOSurface root", kr));
        }
        if out.bytes != bytes {
            // The kernel imported a different extent than this process sees: refuse to use it.
            self.release_handle(out.handle);
            return Err(Error::new(ERR_BACKEND, "IOSurface root extent mismatch"));
        }
        let va = match self.bo_map_va(g, out.handle, bytes, None, v1::GPU_READ | v1::GPU_WRITE) {
            Ok(v) => v,
            Err(e) => {
                self.release_handle(out.handle);
                return Err(e);
            }
        };
        g.res.kernel_bytes += bytes;
        g.res.kernel_bos += 1;
        Ok(Some(Bo { handle: out.handle, memory_type: out.handle, bytes, va, cpu: base as *mut u8, imported: true, flags: v1::GPU_READ | v1::GPU_WRITE }))
    }

    pub fn iosurface_import(&self, base: u64, alloc_size: u64, planes: &[SurfacePlane], surface_id: u32) -> Result<(PLJ110NmResourceInfo, PLJ110NmResourceInfo, Vec<(u64, u64, bool)>)> {
        let plan = iosurface_plan(base, alloc_size, planes)?;
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        let root_bo = match self.bo_import_surface_root(&mut g, surface_id, base, plan.root_bytes)? {
            Some(b) => b,
            None => self.bo_import(&mut g, base, plan.root_bytes)?,
        };
        let shadow_bo = if plan.shadow_bytes != 0 {
            match self.bo_new(&mut g, plan.shadow_bytes, None) {
                Ok(b) => Some(b),
                Err(e) => {
                    self.bo_free(&mut g, root_bo, false);
                    return Err(e);
                }
            }
        } else {
            None
        };
        let shadow_id = shadow_bo.map(|b| self.insert(&mut g, plj110nm_resource_kind::IOSURFACE_SHADOW, b.bytes, Backing::Own(b)));
        let root = self.insert(&mut g, plj110nm_resource_kind::IOSURFACE_ROOT, alloc_size, Backing::Own(root_bo));
        let pairs: Vec<(SurfacePlane, PlanePlacement)> = planes.iter().copied().zip(plan.planes.iter().copied()).collect();
        let out_planes = pairs
            .iter()
            .map(|(_, p)| match *p {
                PlanePlacement::Root { offset, row_stride } => (root_bo.va + offset, row_stride, false),
                PlanePlacement::Shadow { offset, row_stride } => (shadow_bo.unwrap().va + offset, row_stride, true),
            })
            .collect();
        let st = SurfaceState { base: base as *mut u8, planes: pairs, shadow: shadow_id, seed: SeedTracker::default() };
        if let Some(sid) = shadow_id {
            g.res.resources.get_mut(&sid).unwrap().surface = Some(SurfaceState { base: base as *mut u8, planes: Vec::new(), shadow: None, seed: SeedTracker::default() });
        }
        g.res.resources.get_mut(&root).unwrap().surface = Some(st);
        let ri = Self::info_locked(&g, root).unwrap();
        let si = shadow_id.and_then(|s| Self::info_locked(&g, s)).unwrap_or_default();
        Ok((ri, si, out_planes))
    }

    /// Before a GPU use: refreshes shadow planes when IOSurfaceGetSeed moved. Returns true when it
    /// copied. Whole-root imports need nothing here: the kernel's plj110lc seed link cleans them.
    pub fn iosurface_sync(&self, root: u64, seed: u32) -> Result<bool> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        let r = Self::live_mut(&mut g, root)?;
        let s = r.surface.as_mut().ok_or(Error::new(ERR_INVALID_ARG, "not an IOSurface root"))?;
        if !s.seed.needs_upload(seed) {
            return Ok(false);
        }
        s.seed.uploaded(seed);
        let Some(sh) = s.shadow else { return Ok(false) };
        let (base, planes) = (s.base, s.planes.clone());
        let info = Self::info_locked(&g, sh).ok_or(Error::new(ERR_INVALID_ARG, "shadow"))?;
        let dst = info.cpu.cast::<u8>();
        for (p, place) in planes {
            if let PlanePlacement::Shadow { offset, row_stride } = place {
                let row = p.width as u64 * p.bytes_per_element as u64;
                for y in 0..p.height as u64 {
                    unsafe { core::ptr::copy_nonoverlapping(base.add((p.offset + y * p.row_bytes) as usize), dst.add((offset + y * row_stride) as usize), row as usize) };
                }
                g.res.dirty.mark(info.bo_handle, info.bytes, offset, row_stride * p.height as u64)?;
            }
        }
        Ok(true)
    }

    /// After the GPU wrote a shadow and its commit completed: copies shadow planes back into the
    /// IOSurface pixels. ERR_TIMEOUT-class "busy" when the last commit has not completed yet.
    pub fn iosurface_writeback(&self, root: u64) -> Result<bool> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        let r = Self::live_mut(&mut g, root)?;
        let Some(s) = r.surface.as_ref() else { return Err(Error::new(ERR_INVALID_ARG, "not an IOSurface root")) };
        let Some(sh) = s.shadow else { return Ok(false) };
        let (base, planes) = (s.base, s.planes.clone());
        let (last, written) = {
            let x = Self::live_mut(&mut g, sh)?;
            (x.last_use, x.surface.as_ref().is_some_and(|s| s.seed.needs_writeback()))
        };
        if !written {
            return Ok(false);
        }
        if !Self::seq_done(&g, last) {
            return Err(Error::new(ERR_TIMEOUT, "shadow still in use by the GPU"));
        }
        let info = Self::info_locked(&g, sh).ok_or(Error::new(ERR_INVALID_ARG, "shadow"))?;
        let inv = v1::CacheRequest { abi: v1::ABI, handle: info.bo_handle, operation: v1::CACHE_INVALIDATE, reserved: 0, offset: 0, bytes: info.bytes };
        let kr = self.ops.call::<_, ()>(v1::OP_CACHE, Some(&inv), None);
        if kr != 0 {
            return Err(Error::kernel("invalidate shadow", kr));
        }
        let src = info.cpu.cast::<u8>();
        for (p, place) in planes {
            if let PlanePlacement::Shadow { offset, row_stride } = place {
                let row = p.width as u64 * p.bytes_per_element as u64;
                for y in 0..p.height as u64 {
                    unsafe { core::ptr::copy_nonoverlapping(src.add((offset + y * row_stride) as usize), base.add((p.offset + y * p.row_bytes) as usize), row as usize) };
                }
            }
        }
        if let Some(s) = Self::live_mut(&mut g, sh)?.surface.as_mut() {
            s.seed.take_writeback();
        }
        Ok(true)
    }

    pub fn memory_stats(&self) -> PLJ110NmMemoryStats {
        let g = self.inner.lock().unwrap();
        PLJ110NmMemoryStats {
            allocated_bytes: g.res.kernel_bytes,
            live_resources: g.res.resources.values().filter(|r| !r.released).count() as u64,
            kernel_bos: g.res.kernel_bos,
            pool_parked_bytes: g.res.pool.parked_bytes(),
            pool_hits: g.res.pool.stats.hits,
            pool_misses: g.res.pool.stats.misses,
            retired_pending: g.res.retired.len() as u64,
            quarantined: g.res.quarantined,
            discarded_bytes: g.res.discarded_bytes,
            slabs: g.res.slabs.iter().flatten().count() as u64,
        }
    }

    /// Device close: frees everything that is provably idle; the rest stays quarantined.
    pub(super) fn teardown_resources(&self, g: &mut Inner) {
        let ids: Vec<u64> = g.res.resources.keys().copied().collect();
        for id in ids {
            if let Some(r) = g.res.resources.get_mut(&id) {
                if !r.released {
                    r.released = true;
                    let last = r.last_use;
                    g.res.retired.push((last, id));
                }
            }
        }
        // Heaps last: their suballocations retire first.
        g.res.retired.sort_by_key(|&(_, id)| g.res.resources.get(&id).is_some_and(|r| r.heap.is_some()));
        self.reap_locked(g);
        self.reap_locked(g);
        let done = g.timeline.completed();
        for bo in g.res.pool.trim(u64::MAX, done, true) {
            self.bo_free(g, bo, false);
        }
        for i in 0..g.res.slabs.len() {
            if let Some(s) = g.res.slabs[i].take() {
                if g.failed {
                    g.res.quarantined += 1;
                } else {
                    self.bo_free(g, s.bo, false);
                }
            }
        }
    }
}

#[cfg(test)]
mod id_map_tests {
    use super::*;

    fn res(bytes: u64) -> Resource {
        Resource {
            kind: 0,
            bytes,
            backing: Backing::Discarded { va: 0, bytes },
            last_use: 0,
            purge: Purgeable::default(),
            heap: None,
            surface: None,
            released: false,
        }
    }

    #[test]
    fn id_map_insert_remove_churn() {
        let mut m = IdMap::new();
        assert!(m.get(&1).is_none() && !m.contains_key(&1) && m.remove(&1).is_none());
        for id in 1..=5000u64 {
            m.insert(id, res(id * 10));
        }
        for id in 1..=5000u64 {
            assert_eq!(m.get(&id).unwrap().bytes, id * 10);
        }
        // Remove every other id, then reinsert fresh ids over the tombstones.
        for id in (2..=5000u64).step_by(2) {
            assert_eq!(m.remove(&id).unwrap().bytes, id * 10);
            assert!(m.get(&id).is_none() && m.remove(&id).is_none());
        }
        for id in 5001..=9000u64 {
            m.insert(id, res(id));
        }
        assert_eq!(m.iter().count(), 2500 + 4000);
        assert_eq!(m.keys().count(), 6500);
        assert_eq!(m.values().filter(|r| r.bytes > 5000).count(), 4000 + 2250);
        for id in (1..=5000u64).step_by(2) {
            assert_eq!(m.get_mut(&id).unwrap().bytes, id * 10);
        }
        // Replace in place keeps one entry.
        m.insert(1, res(42));
        assert_eq!(m.get(&1).unwrap().bytes, 42);
        assert_eq!(m.iter().count(), 6500);
    }
}

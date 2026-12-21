// SPDX-License-Identifier: MIT
//! Phase 4 descriptor objects (contract section 3) on the device: the device-global TEXTURE and
//! SAMPLER heaps (index = low 32 bits of the MTLResourceID), the plane arrays TEXTURE descriptors
//! point at, and the per-device handle table for samplers, depth/stencil states and texture views.
//! The descriptor bytes come from plj110nm_plan::desc; this file owns the GPU memory and the handles.
//!
//! Destroy: a heap slot or plane run returns to its free list only once every commit submitted
//! before the destroy has completed (the commit-sequence gate the resources use, seq_done). A
//! commit that names a descriptor by handle is not tracked, so this gate is the only protection.

use super::resources::{Bo, IdMap};
use super::*;
use plj110nm_plan::desc::{self, DepthStencilDesc, SamplerDesc, TextureViewDesc, DESC_BYTES};
use plj110nm_plan::resource::RangeAllocator;

/// Device-global heap capacities (contract section 3: TEXTURE 4096, SAMPLER 2048).
pub const TEXTURE_HEAP_CAP: u32 = 4096;
pub const SAMPLER_HEAP_CAP: u32 = 2048;
/// Slot marker of an attachment-only view (depth/stencil): it has no TEXTURE descriptor.
const NO_SLOT: u32 = u32::MAX;
/// Plane arrays of all live texture views share one pool, allocated in 32-byte units.
const PLANE_POOL_BYTES: u64 = 1 << 20;
const DESC: u64 = DESC_BYTES as u64;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Table {
    Texture,
    Sampler,
}

#[derive(Default)]
struct Slots {
    cap: u32,
    next: u32,
    free: Vec<u32>,
}

impl Slots {
    fn with_cap(cap: u32) -> Self {
        // Reserve slot 0 as the invalid/null MTLResourceID sentinel so
        // ArgumentEncoder and shaders can test `id != 0`.
        Self { cap, next: 1.min(cap), free: Vec::new() }
    }
    fn take(&mut self) -> Option<u32> {
        if let Some(s) = self.free.pop() {
            return Some(s);
        }
        if self.next < self.cap {
            self.next += 1;
            return Some(self.next - 1);
        }
        None
    }
    fn give(&mut self, slot: u32) {
        self.free.push(slot);
    }
}

enum Entry {
    Sampler { slot: u32, bytes: [u8; DESC_BYTES] },
    /// The state as created (the emitter reads it for SET_DEPTH_STENCIL_STATE) and its packed bytes.
    DepthStencil {
        desc: DepthStencilDesc,
        #[cfg_attr(not(test), allow(dead_code))]
        bytes: [u8; DESC_BYTES],
    },
    View { slot: u32, planes: u64, plane_bytes: u64, desc: TextureViewDesc, resource: u64 },
}

/// Memory released by a destroy, waiting for the commit gate.
enum Pending {
    Slot(Table, u32),
    Planes(u64, u64),
}

#[derive(Default)]
pub(super) struct ObjectState {
    texture_heap: Option<Bo>,
    sampler_heap: Option<Bo>,
    plane_pool: Option<Bo>,
    planes: Option<RangeAllocator>,
    texture_slots: Slots,
    sampler_slots: Slots,
    next_handle: u64,
    entries: IdMap<Entry>,
    deferred: Vec<(u64, Pending)>,
}

impl Device {
    /// Creates the device-global heaps on first use (a device that never makes descriptor objects
    /// keeps no heap BOs). Idempotent: a heap that already exists is kept.
    pub(super) fn objects_ensure(&self, g: &mut Inner) -> Result<()> {
        if g.objects.texture_heap.is_none() {
            let bo = self.objects_new_heap(g, u64::from(TEXTURE_HEAP_CAP) * DESC)?;
            g.objects.texture_heap = Some(bo);
            g.objects.texture_slots = Slots::with_cap(TEXTURE_HEAP_CAP);
        }
        if g.objects.sampler_heap.is_none() {
            let bo = self.objects_new_heap(g, u64::from(SAMPLER_HEAP_CAP) * DESC)?;
            g.objects.sampler_heap = Some(bo);
            g.objects.sampler_slots = Slots::with_cap(SAMPLER_HEAP_CAP);
        }
        if g.objects.plane_pool.is_none() {
            let bo = self.objects_new_heap(g, PLANE_POOL_BYTES)?;
            g.objects.plane_pool = Some(bo);
            g.objects.planes = Some(RangeAllocator::new(PLANE_POOL_BYTES, DESC)?);
        }
        Ok(())
    }

    /// New zeroed, GPU-visible heap BO; its whole range is marked dirty so the next commit cleans it.
    fn objects_new_heap(&self, g: &mut Inner, bytes: u64) -> Result<Bo> {
        let bo = self.bo_new(g, bytes, None)?;
        // SAFETY: bo_new maps bo.bytes bytes of this BO on the CPU.
        unsafe { core::ptr::write_bytes(bo.cpu, 0, bo.bytes as usize) };
        if let Err(e) = g.res.dirty.mark(bo.handle, bo.bytes, 0, bo.bytes) {
            self.bo_free(g, bo, false);
            return Err(e.into());
        }
        Ok(bo)
    }

    pub(super) fn objects_teardown(&self, g: &mut Inner) {
        g.objects.entries.clear();
        g.objects.deferred.clear();
        g.objects.planes = None;
        for bo in [g.objects.texture_heap.take(), g.objects.sampler_heap.take(), g.objects.plane_pool.take()].into_iter().flatten() {
            self.bo_free(g, bo, false);
        }
    }

    /// Returns deferred slots and plane runs whose gating commit has completed.
    fn objects_reap(g: &mut Inner) {
        for (seq, what) in std::mem::take(&mut g.objects.deferred) {
            if !(Device::seq_done(&*g, seq) || g.failed) {
                g.objects.deferred.push((seq, what));
                continue;
            }
            match what {
                Pending::Slot(Table::Texture, s) => g.objects.texture_slots.give(s),
                Pending::Slot(Table::Sampler, s) => g.objects.sampler_slots.give(s),
                Pending::Planes(off, bytes) => {
                    if let Some(p) = g.objects.planes.as_mut() {
                        p.free(off, bytes).ok();
                    }
                }
            }
        }
    }

    /// Gates a release on every commit submitted so far.
    fn objects_defer(g: &mut Inner, what: Pending) {
        let seq = g.next_seq;
        g.objects.deferred.push((seq, what));
    }

    fn objects_free_planes(g: &mut Inner, off: u64, bytes: u64) {
        if let Some(p) = g.objects.planes.as_mut() {
            p.free(off, bytes).ok();
        }
    }

    fn objects_new_handle(g: &mut Inner) -> u64 {
        g.objects.next_handle += 1;
        g.objects.next_handle
    }

    /// Writes bytes into a heap; the range is marked dirty so the next commit cleans it.
    fn objects_put(g: &mut Inner, bo: Bo, offset: u64, bytes: &[u8]) -> Result<()> {
        g.res.dirty.mark(bo.handle, bo.bytes, offset, bytes.len() as u64)?;
        // SAFETY: the dirty mark checked offset + len against the BO; bo.cpu maps bo.bytes bytes.
        unsafe { core::ptr::copy_nonoverlapping(bytes.as_ptr(), bo.cpu.add(offset as usize), bytes.len()) };
        Ok(())
    }

    pub fn sampler_create(&self, d: &SamplerDesc) -> Result<(u64, [u8; DESC_BYTES])> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        let bytes = desc::sampler(d)?;
        Self::objects_reap(&mut g);
        self.objects_ensure(&mut g)?;
        let heap = g.objects.sampler_heap.ok_or(Error::new(ERR_BACKEND, "sampler heap not created"))?;
        let slot = g.objects.sampler_slots.take().ok_or(Error::new(ERR_NO_MEMORY, "sampler descriptor heap is full"))?;
        if let Err(e) = Self::objects_put(&mut g, heap, u64::from(slot) * DESC, &bytes) {
            g.objects.sampler_slots.give(slot);
            return Err(e);
        }
        let h = Self::objects_new_handle(&mut g);
        g.objects.entries.insert(h, Entry::Sampler { slot, bytes });
        Ok((h, bytes))
    }

    pub fn sampler_destroy(&self, h: u64) {
        let mut g = self.inner.lock().unwrap();
        Self::objects_reap(&mut g);
        let found = match g.objects.entries.get(&h) {
            Some(Entry::Sampler { slot, .. }) => Some(*slot),
            _ => None,
        };
        if let Some(slot) = found {
            g.objects.entries.remove(&h);
            Self::objects_defer(&mut g, Pending::Slot(Table::Sampler, slot));
        }
    }

    pub fn sampler_resource_id(&self, h: u64) -> Result<u64> {
        let g = self.inner.lock().unwrap();
        match g.objects.entries.get(&h) {
            Some(Entry::Sampler { slot, .. }) => Ok(u64::from(*slot)),
            _ => Err(Error::new(ERR_INVALID_ARG, "sampler handle")),
        }
    }

    pub fn depth_stencil_create(&self, d: &DepthStencilDesc) -> Result<u64> {
        let bytes = desc::depth_stencil(d)?;
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        let h = Self::objects_new_handle(&mut g);
        g.objects.entries.insert(h, Entry::DepthStencil { desc: *d, bytes });
        Ok(h)
    }

    pub fn depth_stencil_destroy(&self, h: u64) {
        let mut g = self.inner.lock().unwrap();
        if matches!(g.objects.entries.get(&h), Some(Entry::DepthStencil { .. })) {
            g.objects.entries.remove(&h);
        }
    }

    /// Creates a texture view over a live resource; the view takes a TEXTURE heap slot and its
    /// plane array is written to the plane pool.
    pub fn texture_view_create(&self, resource: u64, view: &TextureViewDesc) -> Result<(u64, [u8; DESC_BYTES])> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        Self::objects_reap(&mut g);
        if desc::attachment_only_format(view.pixel_format)
            && view.usage & (desc::mtl::USAGE_SHADER_READ | desc::mtl::USAGE_SHADER_WRITE) == 0
        {
            // Depth/stencil with no shader usage: a render attachment only, no descriptor slot.
            // With shader read/write usage it falls through and encodes a sampled TEXTURE
            // descriptor like any other view (shadow-map sampling, stencil reads).
            if view.usage & !(desc::mtl::USAGE_RENDER_TARGET | desc::mtl::USAGE_PIXEL_FORMAT_VIEW) != 0 {
                return Err(Error::new(ERR_INVALID_ARG, "depth/stencil view usage"));
            }
            let (res_va, res_bytes) = Self::live_gpu_range(&g, resource)?;
            let _ = res_va;
            if desc::texture_footprint(view)? > res_bytes {
                return Err(Error::new(ERR_INVALID_ARG, "texture view does not fit its resource"));
            }
            let h = Self::objects_new_handle(&mut g);
            g.objects.entries.insert(h, Entry::View { slot: NO_SLOT, planes: 0, plane_bytes: 0, desc: view.clone(), resource });
            return Ok((h, [0u8; DESC_BYTES]));
        }
        self.objects_ensure(&mut g)?;
        let (res_va, res_bytes) = Self::live_gpu_range(&g, resource)?;
        if desc::texture_footprint(view)? > res_bytes {
            return Err(Error::new(ERR_INVALID_ARG, "texture view does not fit its resource"));
        }
        let payload = desc::texture_payload_bytes(view)?;
        let pool = g.objects.plane_pool.ok_or(Error::new(ERR_BACKEND, "plane pool not created"))?;
        let tex_heap = g.objects.texture_heap.ok_or(Error::new(ERR_BACKEND, "texture heap not created"))?;
        let off = g.objects.planes.as_mut().ok_or(Error::new(ERR_BACKEND, "plane pool not created"))?.alloc(payload, DESC)?;
        let enc = match desc::texture(view, res_va + view.byte_offset, pool.va + off) {
            Ok(e) => e,
            Err(e) => {
                Self::objects_free_planes(&mut g, off, payload);
                return Err(e.into());
            }
        };
        let Some(slot) = g.objects.texture_slots.take() else {
            Self::objects_free_planes(&mut g, off, payload);
            return Err(Error::new(ERR_NO_MEMORY, "texture descriptor heap is full"));
        };
        let written = match Self::objects_put(&mut g, pool, off, &enc.planes) {
            Ok(()) => Self::objects_put(&mut g, tex_heap, u64::from(slot) * DESC, &enc.descriptor),
            Err(e) => Err(e),
        };
        if let Err(e) = written {
            g.objects.texture_slots.give(slot);
            Self::objects_free_planes(&mut g, off, payload);
            return Err(e);
        }
        let h = Self::objects_new_handle(&mut g);
        g.objects.entries.insert(h, Entry::View { slot, planes: off, plane_bytes: payload, desc: view.clone(), resource });
        Ok((h, enc.descriptor))
    }

    pub fn texture_view_destroy(&self, h: u64) {
        let mut g = self.inner.lock().unwrap();
        Self::objects_reap(&mut g);
        let found = match g.objects.entries.get(&h) {
            Some(Entry::View { slot, planes, plane_bytes, .. }) => Some((*slot, *planes, *plane_bytes)),
            _ => None,
        };
        if let Some((slot, off, bytes)) = found {
            g.objects.entries.remove(&h);
            if slot != NO_SLOT {
                Self::objects_defer(&mut g, Pending::Slot(Table::Texture, slot));
                Self::objects_defer(&mut g, Pending::Planes(off, bytes));
            }
        }
    }

    pub fn texture_view_resource_id(&self, h: u64) -> Result<u64> {
        let g = self.inner.lock().unwrap();
        match g.objects.entries.get(&h) {
            Some(Entry::View { slot, .. }) if *slot != NO_SLOT => Ok(u64::from(*slot)),
            _ => Err(Error::new(ERR_INVALID_ARG, "texture view handle")),
        }
    }

    /// {texture_table_va, sampler_table_va, texture_cap, sampler_cap}.
    pub fn descriptor_heap_info(&self) -> Result<[u64; 4]> {
        let mut g = self.inner.lock().unwrap();
        self.objects_ensure(&mut g)?;
        match (g.objects.texture_heap, g.objects.sampler_heap) {
            (Some(t), Some(s)) => Ok([t.va, s.va, u64::from(TEXTURE_HEAP_CAP), u64::from(SAMPLER_HEAP_CAP)]),
            _ => Err(Error::new(ERR_BACKEND, "descriptor heap not created")),
        }
    }

    /// Heap ranges {texture_va, texture_bytes, sampler_va, sampler_bytes} for the emitter's SRT
    /// (Tier-2 argument buffers index the heaps by MTLResourceID), device lock already held.
    /// The heaps are device-lifetime BOs; descriptor writes are dirty-marked by objects_put and
    /// cleaned at commit, so binding the ranges needs no per-batch lifetime tracking.
    pub(super) fn argbuf_heaps_locked(&self, g: &mut Inner) -> Result<[u64; 4]> {
        self.objects_ensure(g)?;
        match (g.objects.texture_heap, g.objects.sampler_heap) {
            (Some(t), Some(s)) => Ok([t.va, t.bytes, s.va, s.bytes]),
            _ => Err(Error::new(ERR_BACKEND, "descriptor heap not created")),
        }
    }

    /// Packed DEPTH_STENCIL bytes of a state handle (the emitter lowers SET_DEPTH_STENCIL_STATE from them).
    #[cfg(test)]
    pub(crate) fn depth_stencil_descriptor(&self, h: u64) -> Result<[u8; DESC_BYTES]> {
        let g = self.inner.lock().unwrap();
        match g.objects.entries.get(&h) {
            Some(Entry::DepthStencil { bytes, .. }) => Ok(*bytes),
            _ => Err(Error::new(ERR_INVALID_ARG, "depth/stencil handle")),
        }
    }

    /// The depth/stencil state a handle was created from (InvalidArg for any other handle).
    pub(super) fn depth_stencil_desc(g: &Inner, h: u64) -> Result<DepthStencilDesc> {
        match g.objects.entries.get(&h) {
            Some(Entry::DepthStencil { desc, .. }) => Ok(*desc),
            _ => Err(Error::new(ERR_INVALID_ARG, "depth/stencil handle")),
        }
    }

    /// Snapshot of a texture view for the emitter: its descriptor and the resource it lives in.
    pub(super) fn view_snapshot(g: &Inner, h: u64) -> Result<(TextureViewDesc, u64)> {
        match g.objects.entries.get(&h) {
            Some(Entry::View { desc, resource, .. }) => Ok((desc.clone(), *resource)),
            _ => Err(Error::new(ERR_INVALID_ARG, "texture view handle")),
        }
    }

    /// Packed descriptor of a sampler handle for the emitter.
    pub(super) fn sampler_snapshot(g: &Inner, h: u64) -> Result<[u8; DESC_BYTES]> {
        match g.objects.entries.get(&h) {
            Some(Entry::Sampler { bytes, .. }) => Ok(*bytes),
            _ => Err(Error::new(ERR_INVALID_ARG, "sampler handle")),
        }
    }

    /// Test probe: GPU address of a heap (0 texture, 1 sampler, 2 plane pool) and len bytes at offset.
    #[cfg(test)]
    pub(crate) fn heap_probe(&self, which: u8, offset: u64, len: usize) -> (u64, Vec<u8>) {
        let g = self.inner.lock().unwrap();
        let bo = match which {
            0 => g.objects.texture_heap,
            1 => g.objects.sampler_heap,
            _ => g.objects.plane_pool,
        }
        .expect("heap exists after open");
        // SAFETY: the probe reads inside the heap BO (test callers keep offset + len in range).
        let bytes = unsafe { std::slice::from_raw_parts(bo.cpu.add(offset as usize), len) }.to_vec();
        (bo.va, bytes)
    }
}

// SPDX-License-Identifier: MIT
//! Phase 2 resource planning (host-testable, no OS dependency).
//!
//! - [RangeAllocator]: best-fit automatic heaps, first-fit slabs, cache-atom (256 B) granular so
//!   independently owned resources never share a CPU cache line (the kernel's maintenance contract).
//! - [BoPool]: capped, fence-gated reuse of whole kernel BOs (count and byte caps, age trim).
//! - [Purgeable]: MTLPurgeableState machine; Volatile memory may be discarded under pressure.
//! - [ResidencySet]: member set with pending add/remove and committed generations.
//! - [DirtyRanges]: CPU-written byte ranges per BO, merged and rounded to cache atoms.
//! - [texture_layout]: Mali v14 linear / u-interleaved 16x16 layout of every level and layer
//!   (row alignment 64 B, slice alignment 64 B, as Mesa pan_layout.h for arch >= 7).
//! - [iosurface_plan] / [SeedTracker]: one root BO for the whole IOSurface mapping; a shadow only
//!   for planes the GPU cannot address in place; seed-gated refresh.
//! - [ycbcr_planes]: native two-plane YCbCr resources from the IOSurface pixel format.

use crate::PlanError;
use std::collections::{BTreeMap, BTreeSet};
use plj110nm_schema::*;

pub const CACHE_ATOM: u64 = 256;
pub const GPU_PAGE: u64 = 4096;
pub const HOST_PAGE: u64 = 16384;
pub const PADDED_256K: u64 = (256 << 10) + HOST_PAGE;
pub const LINEAR_ROW_ALIGN: u64 = 64;
pub const SLICE_ALIGN: u64 = 64;

const fn align_up(v: u64, a: u64) -> u64 {
    (v + a - 1) & !(a - 1)
}

// ---------------------------------------------------------------- RangeAllocator

pub struct RangeAllocator {
    free: Vec<(u64, u64)>, // sorted, coalesced (offset, len)
    size: u64,
    gran: u64,
}

impl RangeAllocator {
    pub fn new(size: u64, granularity: u64) -> Result<Self, PlanError> {
        if size == 0 || !granularity.is_power_of_two() || size % granularity != 0 {
            return Err(PlanError::InvalidArgument("range allocator size"));
        }
        Ok(Self { free: vec![(0, size)], size, gran: granularity })
    }
    pub fn size(&self) -> u64 {
        self.size
    }
    pub fn rounded(&self, bytes: u64) -> u64 {
        align_up(bytes.max(1), self.gran)
    }
    pub fn alloc(&mut self, bytes: u64, align: u64) -> Result<u64, PlanError> {
        self.alloc_range(bytes, align, false)
    }
    fn alloc_range(&mut self, bytes: u64, align: u64, best_fit: bool) -> Result<u64, PlanError> {
        if bytes == 0 || !align.is_power_of_two() || bytes > self.size {
            return Err(PlanError::InvalidArgument("range size/align"));
        }
        let align = align.max(self.gran);
        let bytes = self.rounded(bytes);
        // Only automatic heaps choose the smallest fitting hole. Avoid
        // splitting a full-screen span for a small transient render target
        // if a smaller aligned hole already exists. Never move live ranges.
        let mut chosen = None;
        for (i, &(s, len)) in self.free.iter().enumerate() {
            let pad = s.wrapping_neg() & (align - 1);
            if bytes > len || pad > len - bytes {
                continue;
            }
            let key = (len, pad, i);
            if chosen.is_none_or(|old| key < old) {
                chosen = Some(key);
            }
            if !best_fit || len == bytes {
                break;
            }
        }
        let (len, pad, i) = chosen.ok_or(PlanError::Exhausted("range allocator"))?;
        let start = self.free[i].0;
        // If the last hole can't fit a pair of these allocations, packing a large
        // target immediately after a smaller transient prefix can strand the target
        // in the middle after the prefix retires. Pack it flush against the high end
        // instead, only when that end is aligned and leaves one unsplit span. This
        // changes neither the best-fit hole nor any live allocation (or slab).
        let pad = if best_fit && start != 0 && start < bytes && len == self.size - start
            && len - pad - bytes < bytes && (self.size - bytes) % align == 0
        {
            len - bytes
        } else {
            pad
        };
        let a = start + pad;
        let tail = len - pad - bytes;
        match (pad, tail) {
            (0, 0) => { self.free.remove(i); }
            (0, _) => self.free[i] = (a + bytes, tail),
            (_, 0) => self.free[i] = (start, pad),
            _ => {
                self.free[i] = (start, pad);
                self.free.insert(i + 1, (a + bytes, tail));
            }
        }
        Ok(a)
    }
    pub fn free(&mut self, off: u64, bytes: u64) -> Result<(), PlanError> {
        let bytes = self.rounded(bytes);
        if off % self.gran != 0 || off.checked_add(bytes).is_none_or(|e| e > self.size) {
            return Err(PlanError::InvalidArgument("range free"));
        }
        let i = self.free.partition_point(|&(s, _)| s < off);
        if (i > 0 && self.free[i - 1].0 + self.free[i - 1].1 > off) || (i < self.free.len() && off + bytes > self.free[i].0) {
            return Err(PlanError::InvalidArgument("range double free"));
        }
        self.free.insert(i, (off, bytes));
        if i + 1 < self.free.len() && off + bytes == self.free[i + 1].0 {
            self.free[i].1 += self.free[i + 1].1;
            self.free.remove(i + 1);
        }
        if i > 0 && self.free[i - 1].0 + self.free[i - 1].1 == off {
            self.free[i - 1].1 += self.free[i].1;
            self.free.remove(i);
        }
        Ok(())
    }
    pub fn free_bytes(&self) -> u64 {
        self.free.iter().map(|f| f.1).sum()
    }
    pub fn used_bytes(&self) -> u64 {
        self.size - self.free_bytes()
    }
    /// Largest allocation of the given alignment that would currently succeed.
    pub fn max_available(&self, align: u64) -> u64 {
        let align = align.max(self.gran);
        self.free.iter().map(|&(s, l)| l.saturating_sub(align_up(s, align) - s)).max().unwrap_or(0) & !(self.gran - 1)
    }
}

// ---------------------------------------------------------------- Heap (placement + aliasing)

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HeapAllocation {
    pub offset: u64,
    pub bytes: u64,
    pub aliasable: bool,
}

/// MTLHeap suballocation: automatic placement (best fit), explicit placement (offset given by the
/// app) and makeAliasable (the range returns to the free pool while the object stays alive; its
/// contents become undefined once another resource is placed over it).
pub struct HeapPlan {
    ranges: RangeAllocator,
    live: BTreeMap<u64, HeapAllocation>, // id -> allocation
    placement: bool,
    next_id: u64,
}

impl HeapPlan {
    pub fn new(size: u64, placement: bool) -> Result<Self, PlanError> {
        Ok(Self { ranges: RangeAllocator::new(align_up(size, CACHE_ATOM), CACHE_ATOM)?, live: BTreeMap::new(), placement, next_id: 1 })
    }
    pub fn size(&self) -> u64 {
        self.ranges.size()
    }
    pub fn used(&self) -> u64 {
        self.ranges.used_bytes()
    }
    pub fn max_available(&self, align: u64) -> u64 {
        if self.placement { self.size() } else { self.ranges.max_available(align) }
    }
    pub fn alloc(&mut self, bytes: u64, align: u64) -> Result<(u64, HeapAllocation), PlanError> {
        if self.placement {
            return Err(PlanError::InvalidArgument("placement heap needs an explicit offset"));
        }
        let offset = self.ranges.alloc_range(bytes, align, true)?;
        let a = HeapAllocation { offset, bytes: self.ranges.rounded(bytes), aliasable: false };
        let id = self.next_id;
        self.next_id += 1;
        self.live.insert(id, a);
        Ok((id, a))
    }
    /// Placement heap: the app owns layout; overlap is legal (aliasing by construction).
    pub fn place(&mut self, offset: u64, bytes: u64, align: u64) -> Result<(u64, HeapAllocation), PlanError> {
        if !self.placement {
            return Err(PlanError::InvalidArgument("automatic heap takes no offset"));
        }
        if !align.is_power_of_two() || offset % align.max(1) != 0 || offset.checked_add(bytes).is_none_or(|e| e > self.size()) || bytes == 0 {
            return Err(PlanError::InvalidArgument("placement range"));
        }
        let a = HeapAllocation { offset, bytes, aliasable: false };
        let id = self.next_id;
        self.next_id += 1;
        self.live.insert(id, a);
        Ok((id, a))
    }
    pub fn make_aliasable(&mut self, id: u64) -> Result<(), PlanError> {
        let a = self.live.get_mut(&id).ok_or(PlanError::InvalidArgument("heap allocation id"))?;
        if a.aliasable {
            return Ok(());
        }
        a.aliasable = true;
        if !self.placement {
            let (o, b) = (a.offset, a.bytes);
            self.ranges.free(o, b)?;
        }
        Ok(())
    }
    pub fn is_aliasable(&self, id: u64) -> Option<bool> {
        self.live.get(&id).map(|a| a.aliasable)
    }
    pub fn free(&mut self, id: u64) -> Result<(), PlanError> {
        let a = self.live.remove(&id).ok_or(PlanError::InvalidArgument("heap allocation id"))?;
        if !self.placement && !a.aliasable {
            self.ranges.free(a.offset, a.bytes)?;
        }
        Ok(())
    }
    pub fn live_count(&self) -> usize {
        self.live.len()
    }
}

// ---------------------------------------------------------------- BoPool

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PoolCaps {
    pub min_class: u64,
    pub max_class: u64,
    pub per_class: usize,
    pub total_bytes: u64,
    pub max_age_ticks: u64,
}

impl PoolCaps {
    /// Defaults: 16 KiB .. 8 MiB classes, 8 per class, 32 MiB parked total, ~2 s of ticks.
    pub const DEFAULT: PoolCaps = PoolCaps { min_class: HOST_PAGE, max_class: 8 << 20, per_class: 8, total_bytes: 32 << 20, max_age_ticks: 2000 };
}

struct Parked<T> {
    retire: u64,
    tick: u64,
    item: T,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PoolStats {
    pub hits: u64,
    pub misses: u64,
    pub parked: u64,
    pub parked_bytes: u64,
    pub rejected: u64,
    pub trimmed: u64,
}

/// Fence-gated reuse of whole BOs in size classes. An item parked with retire value
/// R may be handed out only after the timeline completed R. Everything is capped; what does not
/// fit is handed back to the caller for release.
pub struct BoPool<T> {
    caps: PoolCaps,
    classes: BTreeMap<u64, Vec<Parked<T>>>,
    bytes: u64,
    pub stats: PoolStats,
}

impl<T> BoPool<T> {
    pub fn new(caps: PoolCaps) -> Self {
        Self { caps, classes: BTreeMap::new(), bytes: 0, stats: PoolStats::default() }
    }
    /// Size class for a request, or None when it is not pooled.
    pub fn class_of(&self, bytes: u64) -> Option<u64> {
        if bytes == 0 || bytes > self.caps.max_class {
            return None;
        }
        // Keep small classes compact. Multiple live 5–6 MiB render targets
        // otherwise each consume 8 MiB before any can be recycled.
        let class = if bytes == PADDED_256K {
            PADDED_256K
        } else if bytes > 1 << 20 {
            bytes.checked_next_multiple_of(256 << 10)?
        } else {
            bytes.next_power_of_two()
        }.max(self.caps.min_class);
        (class <= self.caps.max_class).then_some(class)
    }
    pub fn take(&mut self, bytes: u64, completed: u64) -> Option<T> {
        let class = self.class_of(bytes)?;
        let list = self.classes.get_mut(&class);
        let found = list.and_then(|l| l.iter().position(|p| p.retire <= completed).map(|i| l.swap_remove(i)));
        match found {
            Some(p) => {
                self.bytes -= class;
                self.stats.hits += 1;
                self.refresh();
                Some(p.item)
            }
            None => {
                self.stats.misses += 1;
                None
            }
        }
    }
    /// Parks an item of exactly class bytes. Err(item) when over a cap: the caller releases it.
    pub fn give(&mut self, class: u64, item: T, retire: u64, tick: u64) -> Result<(), T> {
        if self.class_of(class) != Some(class) || self.bytes + class > self.caps.total_bytes {
            self.stats.rejected += 1;
            return Err(item);
        }
        let list = self.classes.entry(class).or_default();
        if list.len() >= self.caps.per_class {
            self.stats.rejected += 1;
            return Err(item);
        }
        list.push(Parked { retire, tick, item });
        self.bytes += class;
        self.refresh();
        Ok(())
    }
    /// Evicts parked items older than max_age (or all when everything: true). Only items whose
    /// retire value completed can leave; the rest stay owned by the pool until it did.
    pub fn trim(&mut self, now: u64, completed: u64, everything: bool) -> Vec<T> {
        let mut out = Vec::new();
        let max_age = self.caps.max_age_ticks;
        for (&class, list) in self.classes.iter_mut() {
            let mut i = 0;
            while i < list.len() {
                let p = &list[i];
                if p.retire <= completed && (everything || now.saturating_sub(p.tick) >= max_age) {
                    out.push(list.swap_remove(i).item);
                    self.bytes -= class;
                } else {
                    i += 1;
                }
            }
        }
        self.stats.trimmed += out.len() as u64;
        self.refresh();
        out
    }
    pub fn parked_bytes(&self) -> u64 {
        self.bytes
    }
    fn refresh(&mut self) {
        self.stats.parked = self.classes.values().map(|l| l.len() as u64).sum();
        self.stats.parked_bytes = self.bytes;
    }
}

// ---------------------------------------------------------------- Purgeable

pub mod purgeable_state {
    pub const KEEP_CURRENT: u32 = 1;
    pub const NON_VOLATILE: u32 = 2;
    pub const VOLATILE: u32 = 3;
    pub const EMPTY: u32 = 4;
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Purgeable {
    state: u32,
}

impl Default for Purgeable {
    fn default() -> Self {
        Self { state: purgeable_state::NON_VOLATILE }
    }
}

/// What the owner must do after a transition.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PurgeAction {
    None,
    /// Contents were discarded earlier; fresh zeroed backing is needed before use.
    Rebacking,
}

impl Purgeable {
    pub fn state(&self) -> u32 {
        self.state
    }
    /// MTLResource setPurgeableState: returns the previous state and the owner's action.
    pub fn set(&mut self, new: u32) -> Result<(u32, PurgeAction), PlanError> {
        use purgeable_state::*;
        let old = self.state;
        match new {
            KEEP_CURRENT => return Ok((old, PurgeAction::None)),
            NON_VOLATILE | VOLATILE => {}
            EMPTY => {}
            _ => return Err(PlanError::InvalidArgument("purgeable state")),
        }
        self.state = new;
        let action = if old == EMPTY && new != EMPTY { PurgeAction::Rebacking } else { PurgeAction::None };
        Ok((old, action))
    }
    /// Memory pressure: a Volatile resource loses its contents.
    pub fn reclaimable(&self) -> bool {
        self.state == purgeable_state::VOLATILE || self.state == purgeable_state::EMPTY
    }
    pub fn discard(&mut self) -> bool {
        if self.state == purgeable_state::VOLATILE {
            self.state = purgeable_state::EMPTY;
            return true;
        }
        false
    }
}

// ---------------------------------------------------------------- ResidencySet

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ResidencyDiff {
    pub generation: u64,
    pub added: Vec<u64>,
    pub removed: Vec<u64>,
}

/// MTLResidencySet: addAllocation/removeAllocation stage changes; commit publishes them.
/// requestResidency/endResidency toggle whether committed members are pinned.
#[derive(Default)]
pub struct ResidencySet {
    committed: BTreeMap<u64, u64>, // id -> bytes
    pending_add: BTreeMap<u64, u64>,
    pending_remove: BTreeSet<u64>,
    generation: u64,
    resident: bool,
}

impl ResidencySet {
    pub fn add(&mut self, id: u64, bytes: u64) {
        self.pending_remove.remove(&id);
        if !self.committed.contains_key(&id) {
            self.pending_add.insert(id, bytes);
        }
    }
    pub fn remove(&mut self, id: u64) {
        if self.pending_add.remove(&id).is_none() && self.committed.contains_key(&id) {
            self.pending_remove.insert(id);
        }
    }
    pub fn remove_all(&mut self) {
        self.pending_add.clear();
        self.pending_remove = self.committed.keys().copied().collect();
    }
    pub fn contains(&self, id: u64) -> bool {
        (self.committed.contains_key(&id) && !self.pending_remove.contains(&id)) || self.pending_add.contains_key(&id)
    }
    pub fn commit(&mut self) -> ResidencyDiff {
        let added: Vec<u64> = self.pending_add.keys().copied().collect();
        let removed: Vec<u64> = self.pending_remove.iter().copied().collect();
        for (id, b) in std::mem::take(&mut self.pending_add) {
            self.committed.insert(id, b);
        }
        for id in std::mem::take(&mut self.pending_remove) {
            self.committed.remove(&id);
        }
        if !added.is_empty() || !removed.is_empty() {
            self.generation += 1;
        }
        ResidencyDiff { generation: self.generation, added, removed }
    }
    /// A resource was destroyed: drop it everywhere without a generation bump of its own.
    pub fn forget(&mut self, id: u64) {
        self.pending_add.remove(&id);
        self.pending_remove.remove(&id);
        self.committed.remove(&id);
    }
    pub fn members(&self) -> impl Iterator<Item = u64> + '_ {
        self.committed.keys().copied()
    }
    pub fn allocation_count(&self) -> usize {
        self.committed.len()
    }
    pub fn allocated_size(&self) -> u64 {
        self.committed.values().sum()
    }
    pub fn set_resident(&mut self, on: bool) {
        self.resident = on;
    }
    pub fn resident(&self) -> bool {
        self.resident
    }
    pub fn generation(&self) -> u64 {
        self.generation
    }
}

// ---------------------------------------------------------------- DirtyRanges

/// CPU-written ranges (didModifyRange:, contents stores declared by the frontend), per BO handle.
#[derive(Default)]
pub struct DirtyRanges {
    by_bo: BTreeMap<u32, (u64, Vec<(u64, u64)>)>, // handle -> (bo bytes, sorted merged [lo,hi))
}

impl DirtyRanges {
    pub fn mark(&mut self, bo: u32, bo_bytes: u64, offset: u64, bytes: u64) -> Result<(), PlanError> {
        if bytes == 0 {
            return Ok(());
        }
        let end = offset.checked_add(bytes).ok_or(PlanError::InvalidArgument("dirty range"))?;
        if end > bo_bytes {
            return Err(PlanError::InvalidArgument("dirty range beyond BO"));
        }
        let lo = offset & !(CACHE_ATOM - 1);
        let hi = align_up(end, CACHE_ATOM).min(align_up(bo_bytes, CACHE_ATOM));
        let e = self.by_bo.entry(bo).or_insert((bo_bytes, Vec::new()));
        let v = &mut e.1;
        let i = v.partition_point(|r| r.1 < lo);
        let mut j = i;
        let (mut nlo, mut nhi) = (lo, hi);
        while j < v.len() && v[j].0 <= nhi {
            nlo = nlo.min(v[j].0);
            nhi = nhi.max(v[j].1);
            j += 1;
        }
        v.splice(i..j, [(nlo, nhi)]);
        Ok(())
    }
    pub fn forget(&mut self, bo: u32) {
        self.by_bo.remove(&bo);
    }
    pub fn is_empty(&self) -> bool {
        self.by_bo.is_empty()
    }
    /// Drains every range as CLEAN records (CPU -> GPU visibility before the next submission).
    pub fn take_cleans(&mut self) -> Vec<PLJ110NmPhysRange> {
        let mut out = Vec::new();
        for (bo, (_, v)) in std::mem::take(&mut self.by_bo) {
            for (lo, hi) in v {
                out.push(PLJ110NmPhysRange { bo_handle: bo, op: plj110nm_range_op::CLEAN, offset: lo, bytes: hi - lo });
            }
        }
        out
    }
}

// ---------------------------------------------------------------- formats + texture layout

/// Bytes per block and block extent of an MTLPixelFormat, or None when this device does not
/// support it (the device answers NO / nil for those).
pub fn format_block(fmt: u32) -> Option<(u32, u32, u32)> {
    Some(match fmt {
        1 | 10..=14 | 253 => (1, 1, 1),                    // A8, R8*, Stencil8
        20 | 22 | 23 | 24 | 25 | 30..=34 | 40..=44 | 250 => (2, 1, 1), // R16*, RG8*, B5G6R5.., Depth16
        53..=55 | 60 | 62..=65 | 70..=75 | 80 | 81 | 90..=94 | 252 | 255 | 262 | 554 | 555 => (4, 1, 1),
        103..=105 | 110 | 112..=115 | 260 | 261 | 552 | 553 => (8, 1, 1), // + X32Stencil8 / X24Stencil8 views
        123..=125 => (16, 1, 1),
        130 | 131 | 140 | 141 => (8, 4, 4),               // BC1, BC4
        132..=135 | 142 | 143 | 150..=153 => (16, 4, 4),  // BC2/3/5/6H/7
        170 | 172 | 180..=183 => (8, 4, 4),                // EAC R11, ETC2 RGB8 / RGB8A1
        174 | 176 | 178 | 179 => (16, 4, 4),               // EAC RG11, EAC RGBA8
        240 | 241 => (4, 2, 1),                            // GBGR422 / BGRG422
        186 | 204 => (16, 4, 4),
        187 | 205 => (16, 5, 4),
        188 | 206 => (16, 5, 5),
        189 | 207 => (16, 6, 5),
        190 | 208 => (16, 6, 6),
        192 | 210 => (16, 8, 5),
        193 | 211 => (16, 8, 6),
        194 | 212 => (16, 8, 8),
        195 | 213 => (16, 10, 5),
        196 | 214 => (16, 10, 6),
        197 | 215 => (16, 10, 8),
        198 | 216 => (16, 10, 10),
        199 | 217 => (16, 12, 10),
        200 | 218 => (16, 12, 12),
        _ => return None,
    })
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct LevelLayout {
    pub offset: u64,
    pub row_stride: u64,
    pub surface_stride: u64, // one depth slice / sample plane of this level
    pub width: u32,
    pub height: u32,
    pub depth: u32,
}

/// The level layouts of one texture. One or two levels (the common view) are stored
/// inline so resolving a view does not heap-allocate; deeper mip chains fall back to
/// a Vec. Derefs to the level slice (`levels[i]`, `levels.len()`, `levels.get(i)`).
/// Kept small on purpose: [TextureLayout] is returned by value on the draw path.
#[derive(Clone, Default)]
pub struct LevelLayouts {
    buf: [LevelLayout; 2],
    len: u8,
    heap: Option<Vec<LevelLayout>>,
}

impl LevelLayouts {
    fn push(&mut self, l: LevelLayout) {
        match &mut self.heap {
            Some(v) => v.push(l),
            None if (self.len as usize) < self.buf.len() => {
                self.buf[self.len as usize] = l;
                self.len += 1;
            }
            None => {
                let mut v = Vec::with_capacity(16);
                v.extend_from_slice(&self.buf[..self.len as usize]);
                v.push(l);
                self.heap = Some(v);
            }
        }
    }
}

impl core::ops::Deref for LevelLayouts {
    type Target = [LevelLayout];
    fn deref(&self) -> &[LevelLayout] {
        match &self.heap {
            Some(v) => v,
            None => &self.buf[..self.len as usize],
        }
    }
}

impl core::fmt::Debug for LevelLayouts {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        core::fmt::Debug::fmt(&**self, f)
    }
}

impl PartialEq for LevelLayouts {
    fn eq(&self, other: &Self) -> bool {
        &**self == &**other
    }
}

impl Eq for LevelLayouts {}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct TextureLayout {
    pub levels: LevelLayouts,
    pub array_stride: u64, // one array layer (all levels)
    pub size: u64,
    pub align: u64,
    pub block: (u32, u32, u32),
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TextureDesc {
    pub format: u32,
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub layers: u32, // array length x 6 for cubes
    pub levels: u32,
    pub samples: u32,
    pub layout: u16, // plj110nm_image_layout
    pub row_stride: u64, // 0 = derive; linear textures over a buffer pass the app's bytesPerRow
}

/// Layout of a texture. A combined Depth32Float_Stencil8 texture (260) is two planes, as PanVK stores it
/// (panvk_image.c `select_plane_pfmt`: a Z32_FLOAT plane and an S8_UINT plane, each its own pan_image_plane):
/// the Z32 plane comes first and the S8 plane starts at the Z32 plane's size, which is page aligned. The
/// levels and array stride returned are the Z32 plane's; `size` covers both. [zs_plane] gives one plane.
pub fn texture_layout(d: &TextureDesc) -> Result<TextureLayout, PlanError> {
    if d.format != crate::formats::mtl::DEPTH32_FLOAT_STENCIL8 {
        return layout_of(d, d.format);
    }
    let z = zs_layout_checked(d, ZS_Z32)?;
    let s = zs_layout_checked(d, ZS_S8)?;
    Ok(TextureLayout { levels: z.levels, array_stride: z.array_stride, size: z.size + s.size, align: GPU_PAGE, block: format_block(d.format).unwrap_or((8, 1, 1)) })
}

const ZS_Z32: u32 = crate::formats::mtl::DEPTH32_FLOAT;
const ZS_S8: u32 = crate::formats::mtl::STENCIL8;

/// The plane layout of a combined texture; a bytesPerRow over the combined texture has no meaning per plane.
fn zs_layout_checked(d: &TextureDesc, plane: u32) -> Result<TextureLayout, PlanError> {
    if d.row_stride != 0 {
        return Err(PlanError::Unsupported("explicit bytesPerRow for a combined Depth32Float_Stencil8 texture"));
    }
    layout_of(d, plane)
}

/// Where one plane of a texture lives: its byte offset from texel 0 of the texture and its layout.
/// For a combined Depth32Float_Stencil8 texture the view's pixel format picks the plane: Depth32Float (Z32) at
/// 0, Stencil8 (S8) after the Z32 plane. Any other combined view is refused (the frontend passes the two plane
/// views). A non-combined texture is its own single plane.
pub fn zs_plane(d: &TextureDesc, pixel_format: u32) -> Result<(u64, TextureLayout), PlanError> {
    if d.format != crate::formats::mtl::DEPTH32_FLOAT_STENCIL8 {
        return Ok((0, texture_layout(d)?));
    }
    match pixel_format {
        ZS_Z32 => Ok((0, zs_layout_checked(d, ZS_Z32)?)),
        ZS_S8 => {
            let z = zs_layout_checked(d, ZS_Z32)?;
            Ok((z.size, zs_layout_checked(d, ZS_S8)?))
        }
        _ => Err(PlanError::Unsupported("view of a combined Depth32Float_Stencil8 texture: only its Depth32Float and Stencil8 plane views")),
    }
}

fn layout_of(d: &TextureDesc, format: u32) -> Result<TextureLayout, PlanError> {
    let block = format_block(format).ok_or(PlanError::Unsupported("pixel format"))?;
    if d.width == 0 || d.height == 0 || d.depth == 0 || d.layers == 0 || d.levels == 0 || d.width > 16384 || d.height > 16384 || d.depth > 2048 || d.layers > 2048 {
        return Err(PlanError::InvalidArgument("texture extent"));
    }
    let max_dim = d.width.max(d.height).max(d.depth);
    if d.levels > 32 - max_dim.leading_zeros() {
        return Err(PlanError::InvalidArgument("mip count"));
    }
    let samples = match d.samples {
        1 | 2 | 4 => d.samples as u64,
        _ => return Err(PlanError::Unsupported("sample count")),
    };
    if samples > 1 && (d.levels != 1 || d.depth != 1) {
        return Err(PlanError::InvalidArgument("multisample texture with mips/depth"));
    }
    if d.levels > 16 {
        return Err(PlanError::InvalidArgument("mip count"));
    }
    let (bpb, bw, bh) = (block.0 as u64, block.1, block.2);
    let mut levels = LevelLayouts::default();
    let mut off = 0u64;
    for l in 0..d.levels {
        let w = (d.width >> l).max(1);
        let h = (d.height >> l).max(1);
        let z = (d.depth >> l).max(1);
        let wb = w.div_ceil(bw) as u64;
        let hb = h.div_ceil(bh) as u64;
        let (row_stride, rows) = match d.layout {
            plj110nm_image_layout::LINEAR => {
                if d.row_stride != 0 {
                    if d.levels != 1 || d.row_stride < wb * bpb || d.row_stride % LINEAR_ROW_ALIGN != 0 {
                        return Err(PlanError::InvalidArgument("linear bytesPerRow"));
                    }
                    (d.row_stride, hb)
                } else {
                    (align_up(wb * bpb, LINEAR_ROW_ALIGN), hb)
                }
            }
            plj110nm_image_layout::U_INTERLEAVED_16X16 => {
                // Tile = 16x16 elements for uncompressed, 4x4 blocks for compressed (pan_layout.h);
                // row_stride is the byte size of one row of tiles.
                let t = if bw > 1 || bh > 1 { 4u64 } else { 16 };
                (align_up(wb, t) * t * bpb, align_up(hb, t) / t)
            }
            _ => return Err(PlanError::Unsupported("AFBC textures are scan-out only (Phase 5)")),
        };
        // surface_stride is one sample's plane: a multisample level holds `samples` of them back to back, the sample
        // index playing the z of a 3D image (Mesa pan_layout.c: "MSAA is implemented as a 3D texture with z ... sample #").
        let surface = align_up(row_stride * rows, SLICE_ALIGN);
        off = align_up(off, SLICE_ALIGN);
        levels.push(LevelLayout { offset: off, row_stride, surface_stride: surface, width: w, height: h, depth: z });
        off += surface * samples * z as u64;
    }
    let array_stride = align_up(off, SLICE_ALIGN);
    let size = align_up(array_stride * d.layers as u64, GPU_PAGE);
    Ok(TextureLayout { levels, array_stride, size, align: GPU_PAGE, block })
}

// ---------------------------------------------------------------- IOSurface root / shadow

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SurfacePlane {
    pub offset: u64,
    pub row_bytes: u64,
    pub width: u32,
    pub height: u32,
    pub bytes_per_element: u32,
    pub row_align: u64, // LINEAR_ROW_ALIGN, or 16 for planar YUV chroma/luma per pan_layout.h
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PlanePlacement {
    /// Addressed in place inside the root BO.
    Root { offset: u64, row_stride: u64 },
    /// Copied to/from the shadow BO (offset/stride inside the shadow).
    Shadow { offset: u64, row_stride: u64 },
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SurfacePlan {
    pub root_bytes: u64,
    pub planes: Vec<PlanePlacement>,
    pub shadow_bytes: u64,
}

/// One root BO imports the WHOLE IOSurface mapping (so the kernel's plj110lc seed link applies). A
/// plane the GPU cannot address in place (offset or stride misaligned) gets a slot in a single
/// shadow BO; everything else is zero-copy.
pub fn iosurface_plan(base_address: u64, alloc_size: u64, planes: &[SurfacePlane]) -> Result<SurfacePlan, PlanError> {
    if base_address % HOST_PAGE != 0 || alloc_size == 0 || planes.is_empty() || planes.len() > 4 {
        return Err(PlanError::InvalidArgument("iosurface mapping"));
    }
    let root_bytes = align_up(alloc_size, HOST_PAGE);
    let mut out = Vec::with_capacity(planes.len());
    let mut shadow = 0u64;
    for p in planes {
        let min_row = p.width as u64 * p.bytes_per_element as u64;
        if p.width == 0 || p.height == 0 || p.row_bytes < min_row || !p.row_align.is_power_of_two() {
            return Err(PlanError::InvalidArgument("iosurface plane"));
        }
        let end = p.offset.checked_add(p.row_bytes * (p.height as u64 - 1) + min_row).ok_or(PlanError::InvalidArgument("plane"))?;
        if end > alloc_size {
            return Err(PlanError::InvalidArgument("plane beyond surface"));
        }
        if p.offset % SLICE_ALIGN == 0 && p.row_bytes % p.row_align == 0 {
            out.push(PlanePlacement::Root { offset: p.offset, row_stride: p.row_bytes });
        } else {
            let stride = align_up(min_row, p.row_align.max(LINEAR_ROW_ALIGN));
            shadow = align_up(shadow, CACHE_ATOM);
            out.push(PlanePlacement::Shadow { offset: shadow, row_stride: stride });
            shadow += stride * p.height as u64;
        }
    }
    Ok(SurfacePlan { root_bytes, planes: out, shadow_bytes: if shadow == 0 { 0 } else { align_up(shadow, HOST_PAGE) } })
}

/// IOSurfaceGetSeed tracking: the shadow (and any GPU-cached derived state) is refreshed only
/// when the seed moved since the GPU last consumed the surface.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SeedTracker {
    synced: Option<u32>,
    gpu_written: bool,
}

impl SeedTracker {
    pub fn needs_upload(&self, seed: u32) -> bool {
        self.synced != Some(seed)
    }
    pub fn uploaded(&mut self, seed: u32) {
        self.synced = Some(seed);
    }
    /// The GPU wrote the shadow: copy back before the next CPU acquire.
    pub fn gpu_wrote(&mut self) {
        self.gpu_written = true;
    }
    pub fn needs_writeback(&self) -> bool {
        self.gpu_written
    }
    pub fn take_writeback(&mut self) -> bool {
        std::mem::take(&mut self.gpu_written)
    }
}

// ---------------------------------------------------------------- YCbCr

pub const FOURCC_420V: u32 = 0x3432_3076; // '420v' video range NV12
pub const FOURCC_420F: u32 = 0x3432_3066; // '420f' full range NV12
pub const FOURCC_X420: u32 = 0x7834_3230; // 'x420' 10-bit P010 video range
pub const FOURCC_XF20: u32 = 0x7866_3230; // 'xf20' 10-bit P010 full range
pub const FOURCC_422V: u32 = 0x3432_3276; // '422v'
pub const FOURCC_422F: u32 = 0x3432_3266; // '422f'
pub const FOURCC_BGRA: u32 = 0x4247_5241; // 'BGRA'

pub const MTL_R8: u32 = 10;
pub const MTL_RG8: u32 = 30;
pub const MTL_R16: u32 = 20;
pub const MTL_RG16: u32 = 60;
pub const MTL_BGRA8: u32 = 80;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PlaneFormat {
    pub pixel_format: u32,
    pub width: u32,
    pub height: u32,
    pub bytes_per_element: u32,
    pub row_align: u64,
}

/// Native per-plane formats for an IOSurface FourCC; None = not a format this line imports.
pub fn ycbcr_planes(fourcc: u32, width: u32, height: u32) -> Option<Vec<PlaneFormat>> {
    let half = |v: u32| v.div_ceil(2);
    // The planes are sampled through plain R8/RG8/R16/RG16 linear views, not a native YUV format, so they need the
    // generic 64-byte linear row alignment (Mesa pan_linear_or_tiled_row_align_req relaxes to 16 only for YUV
    // formats). With 16 here a 16-but-not-64-aligned CVPixelBuffer plane stayed in place and texture_layout then
    // refused every view of it (544: MobileSlideShow photo thumbnails black, R8 plane 0 / RG8 plane 1 refused).
    let pf = |f, w, h, b| PlaneFormat { pixel_format: f, width: w, height: h, bytes_per_element: b, row_align: LINEAR_ROW_ALIGN };
    Some(match fourcc {
        FOURCC_420V | FOURCC_420F => vec![pf(MTL_R8, width, height, 1), pf(MTL_RG8, half(width), half(height), 2)],
        FOURCC_X420 | FOURCC_XF20 => vec![pf(MTL_R16, width, height, 2), pf(MTL_RG16, half(width), half(height), 4)],
        FOURCC_422V | FOURCC_422F => vec![pf(MTL_R8, width, height, 1), pf(MTL_RG8, half(width), height, 2)],
        FOURCC_BGRA => vec![PlaneFormat { pixel_format: MTL_BGRA8, width, height, bytes_per_element: 4, row_align: LINEAR_ROW_ALIGN }],
        _ => return None,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn range_allocator_is_atom_granular() {
        let mut r = RangeAllocator::new(65536, CACHE_ATOM).unwrap();
        let a = r.alloc(1, 1).unwrap();
        let b = r.alloc(300, 1).unwrap();
        assert_eq!((a, b), (0, 256), "neighbours never share a cache atom");
        assert_eq!(r.used_bytes(), 256 + 512);
        r.free(a, 1).unwrap();
        assert!(r.free(a, 1).is_err());
        r.free(b, 300).unwrap();
        assert_eq!(r.free_bytes(), 65536);
        assert_eq!(r.max_available(4096), 65536);
    }

    #[test]
    fn automatic_heap_preserves_fullscreen_span_for_reuse() {
        // Synthetic layout, not a claim about the actual layer owner or release order.
        let capacity = 26_214_400;
        let icon = 524_288;
        let desc = TextureDesc { format: MTL_BGRA8, width: 1206, height: 2622,
            depth: 1, layers: 1, levels: 1, samples: 1, layout: plj110nm_image_layout::U_INTERLEAVED_16X16, row_stride: 0 };
        let frame = texture_layout(&desc).unwrap().size;
        assert_eq!(frame, 12_763_136);
        let mut h = HeapPlan::new(capacity, false).unwrap();
        let (old, _) = h.alloc(frame, GPU_PAGE).unwrap();
        let (guard, _) = h.alloc(GPU_PAGE, GPU_PAGE).unwrap();
        let (tile, _) = h.alloc(icon, GPU_PAGE).unwrap();
        let (tail, _) = h.alloc(capacity - frame - GPU_PAGE - icon, GPU_PAGE).unwrap();
        assert_eq!(h.used(), capacity);

        // A full-sized free region and an exactly matching small hole. A
        // first-fit small allocation would split the only wide region.
        h.free(old).unwrap();
        h.free(tile).unwrap();
        let (small, small_range) = h.alloc(icon, GPU_PAGE).unwrap();
        assert_eq!(h.max_available(GPU_PAGE), frame);
        let (large, full_range) = h.alloc(frame, GPU_PAGE).unwrap();
        assert_eq!((small_range.offset, full_range.offset), (frame + GPU_PAGE, 0));
        assert_eq!(h.used(), capacity);
        assert!(h.alloc(GPU_PAGE, GPU_PAGE).is_err());
        for id in [guard, tail, small, large] { h.free(id).unwrap(); }
        assert_eq!((h.used(), h.max_available(GPU_PAGE), h.live_count()), (0, capacity, 0));

        // Free totals from two observed failing heaps. No call can create
        // capacity, mutate the previous allocation or silently switch heaps.
        for used in [17_285_120u64, 19_156_992] {
            let (busy, _) = h.alloc(used, GPU_PAGE).unwrap();
            assert!(h.alloc(frame, GPU_PAGE).is_err());
            assert_eq!((h.used(), h.live_count()), (used, 1));
            h.free(busy).unwrap();
        }

        // For the newer display geometry, even two packed targets exceed 25 MiB.
        let larger = texture_layout(&TextureDesc { width: 1254, height: 2760, ..desc }).unwrap().size;
        assert_eq!(larger, 13_996_032);
        let (only, _) = h.alloc(larger, GPU_PAGE).unwrap();
        assert!(h.alloc(larger, GPU_PAGE).is_err());
        h.free(only).unwrap();
    }

    #[test]
    fn edge_packing_preserves_alignment_and_refuses_true_shortage() {
        // The far edge isn't page aligned: use the original aligned offset.
        let mut h = HeapPlan::new(16 * GPU_PAGE + CACHE_ATOM, false).unwrap();
        let (p, _) = h.alloc(4 * GPU_PAGE, GPU_PAGE).unwrap();
        let (t, range) = h.alloc(7 * GPU_PAGE, GPU_PAGE).unwrap();
        assert_eq!(range.offset, 4 * GPU_PAGE);
        h.free(p).unwrap();
        h.free(t).unwrap();
        assert_eq!(h.max_available(GPU_PAGE), h.size());

        // The r92 73,728 B icon pair and second full-screen snapshot don't fit
        // even in perfectly coalesced memory. Never spill into another heap.
        for (size, used, request) in [
            (131_072, 73_728, 73_728),
            (28_311_552, 19_775_488, 13_996_032),
        ] {
            let mut h = HeapPlan::new(size, false).unwrap();
            let (live, old) = h.alloc(used, GPU_PAGE).unwrap();
            assert!(matches!(h.alloc(request, GPU_PAGE), Err(PlanError::Exhausted(_))));
            assert_eq!((h.used(), h.max_available(GPU_PAGE)), (used, size - used));
            assert_eq!(h.live[&live], old);
        }
        let mut slab = RangeAllocator::new(16 * GPU_PAGE, CACHE_ATOM).unwrap();
        assert_eq!(slab.alloc(4 * GPU_PAGE, GPU_PAGE).unwrap(), 0);
        assert_eq!(slab.alloc(7 * GPU_PAGE, GPU_PAGE).unwrap(), 4 * GPU_PAGE);
    }

    #[test]
    fn automatic_heap_checks_padding_and_coalesces_splits() {
        // The first free page starts one atom past the required alignment.
        let mut h = HeapPlan::new(4 * GPU_PAGE, false).unwrap();
        let (first, _) = h.alloc(CACHE_ATOM, CACHE_ATOM).unwrap();
        let (hole, _) = h.alloc(GPU_PAGE, CACHE_ATOM).unwrap();
        let (guard, _) = h.alloc(CACHE_ATOM, CACHE_ATOM).unwrap();
        h.free(hole).unwrap();
        let (wide, range) = h.alloc(GPU_PAGE, GPU_PAGE).unwrap();
        assert_eq!(range.offset, 2 * GPU_PAGE);
        let (small, range) = h.alloc(GPU_PAGE, CACHE_ATOM).unwrap();
        assert_eq!(range.offset, CACHE_ATOM);
        for id in [wide, first, guard, small] { h.free(id).unwrap(); }
        assert_eq!(h.max_available(GPU_PAGE), h.size());

        // Slabs retain first fit even with a smaller, exactly matching hole.
        let mut slab = RangeAllocator::new(4 * GPU_PAGE, CACHE_ATOM).unwrap();
        let large = slab.alloc(2 * GPU_PAGE, GPU_PAGE).unwrap();
        let _guard = slab.alloc(GPU_PAGE, GPU_PAGE).unwrap();
        slab.free(large, 2 * GPU_PAGE).unwrap();
        assert_eq!(slab.alloc(GPU_PAGE, GPU_PAGE).unwrap(), 0);
    }

    #[test]
    fn heap_alias_and_placement() {
        let mut h = HeapPlan::new(1 << 20, false).unwrap();
        let (a, aa) = h.alloc(4096, 4096).unwrap();
        let (b, _) = h.alloc(4096, 4096).unwrap();
        assert_eq!(h.used(), 8192);
        h.make_aliasable(a).unwrap();
        assert_eq!(h.used(), 4096);
        let (_, c) = h.alloc(4096, 4096).unwrap();
        assert_eq!(c.offset, aa.offset, "aliasable range is reused while the old object lives");
        h.free(a).unwrap();
        h.free(b).unwrap();
        assert_eq!(h.used(), 4096);
        let mut p = HeapPlan::new(1 << 20, true).unwrap();
        assert!(p.alloc(16, 16).is_err());
        let (_, x) = p.place(0, 4096, 256).unwrap();
        let (_, y) = p.place(0, 4096, 256).unwrap();
        assert_eq!(x.offset, y.offset, "placement heaps allow overlap");
        assert!(p.place(1 << 20, 1, 1).is_err());
    }

    #[test]
    fn pool_render_targets_use_bounded_padding() {
        let mut p = BoPool::new(PoolCaps::DEFAULT);
        for bytes in [1_048_577, 5_029_888, 6_303_744, 8 << 20] {
            let class = p.class_of(bytes).unwrap();
            assert!(class >= bytes && class - bytes < 256 << 10);
            assert_eq!(class % HOST_PAGE, 0);
            p.give(class, bytes, 7, 0).unwrap();
            assert_eq!(p.parked_bytes(), class);
            assert_eq!(p.take(bytes, 6), None);
            assert_eq!(p.take(class + 1, 7), None);
            assert_eq!(p.take(bytes, 7), Some(bytes));
            assert_eq!(p.parked_bytes(), 0);
        }
        assert_eq!(p.class_of((8 << 20) + 1), None);
    }

    #[test]
    fn pool_is_fence_gated_and_capped() {
        let caps = PoolCaps { min_class: 16384, max_class: 65536, per_class: 2, total_bytes: 3 * 65536, max_age_ticks: 10 };
        let mut p: BoPool<u32> = BoPool::new(caps);
        assert_eq!(p.class_of(1), Some(16384));
        assert_eq!(p.class_of(65537), None);
        p.give(65536, 1, 5, 0).unwrap();
        assert_eq!(p.take(65536, 4), None, "not before the retire fence completed");
        assert_eq!(p.take(40000, 5), Some(1));
        p.give(65536, 2, 0, 0).unwrap();
        p.give(65536, 3, 0, 0).unwrap();
        assert_eq!(p.give(65536, 4, 0, 0), Err(4), "per-class cap");
        p.give(16384, 5, 0, 0).unwrap();
        assert_eq!(p.give(65536 / 2, 6, 0, 0).is_ok(), true);
        assert_eq!(p.give(32768, 7, 0, 0), Err(7), "byte cap");
        assert_eq!(p.trim(5, 100, false).len(), 0, "young items stay");
        let t = p.trim(20, 100, false);
        assert_eq!(t.len(), 4);
        assert_eq!(p.parked_bytes(), 0);
    }

    #[test]
    fn purgeable_states() {
        use purgeable_state::*;
        let mut s = Purgeable::default();
        assert_eq!(s.set(KEEP_CURRENT).unwrap(), (NON_VOLATILE, PurgeAction::None));
        assert_eq!(s.set(VOLATILE).unwrap().0, NON_VOLATILE);
        assert!(s.discard());
        assert_eq!(s.set(NON_VOLATILE).unwrap(), (EMPTY, PurgeAction::Rebacking));
        assert!(!s.discard());
        assert!(s.set(9).is_err());
    }

    #[test]
    fn residency_diff() {
        let mut r = ResidencySet::default();
        r.add(1, 100);
        r.add(2, 50);
        assert!(r.contains(1));
        let d = r.commit();
        assert_eq!((d.generation, d.added.clone()), (1, vec![1, 2]));
        assert_eq!(r.allocated_size(), 150);
        r.remove(1);
        r.add(3, 7);
        r.remove(3);
        let d = r.commit();
        assert_eq!((d.added.len(), d.removed.clone(), d.generation), (0, vec![1], 2));
        assert_eq!(r.commit().generation, 2, "no-op commit keeps the generation");
        r.remove_all();
        assert_eq!(r.commit().removed, vec![2]);
    }

    #[test]
    fn dirty_ranges_merge_to_atoms() {
        let mut d = DirtyRanges::default();
        d.mark(7, 4096, 10, 10).unwrap();
        d.mark(7, 4096, 250, 20).unwrap();
        d.mark(7, 4096, 1024, 1).unwrap();
        d.mark(8, 300, 299, 1).unwrap();
        assert!(d.mark(8, 300, 299, 2).is_err());
        let r = d.take_cleans();
        assert_eq!(r.iter().map(|x| (x.bo_handle, x.offset, x.bytes)).collect::<Vec<_>>(), vec![(7, 0, 512), (7, 1024, 256), (8, 256, 256)]);
        assert!(d.is_empty());
    }

    #[test]
    fn texture_layouts() {
        let t = texture_layout(&TextureDesc { format: 80, width: 100, height: 10, depth: 1, layers: 1, levels: 1, samples: 1, layout: plj110nm_image_layout::LINEAR, row_stride: 0 }).unwrap();
        assert_eq!(t.levels[0].row_stride, 448);
        assert_eq!(t.size, 8192, "448 B x 10 rows rounds to two GPU pages");
        let t = texture_layout(&TextureDesc { format: 80, width: 256, height: 256, depth: 1, layers: 6, levels: 9, samples: 1, layout: plj110nm_image_layout::U_INTERLEAVED_16X16, row_stride: 0 }).unwrap();
        assert_eq!(t.levels.len(), 9);
        assert_eq!(t.levels[0].row_stride, 256 * 16 * 4);
        assert_eq!(t.levels[8].width, 1);
        assert_eq!(t.levels[8].surface_stride, 16 * 16 * 4, "a 1x1 level still occupies one tile");
        assert!(t.array_stride >= 256 * 256 * 4 * 4 / 3);
        let a = texture_layout(&TextureDesc { format: 204, width: 33, height: 33, depth: 1, layers: 1, levels: 1, samples: 1, layout: plj110nm_image_layout::LINEAR, row_stride: 0 }).unwrap();
        assert_eq!(a.levels[0].row_stride, 9 * 16 + 48);
        assert!(texture_layout(&TextureDesc { format: 80, width: 8, height: 8, depth: 1, layers: 1, levels: 5, samples: 1, layout: 0, row_stride: 0 }).is_err());
        assert!(texture_layout(&TextureDesc { format: 80, width: 8, height: 8, depth: 1, layers: 1, levels: 1, samples: 8, layout: 0, row_stride: 0 }).is_err());
        assert!(texture_layout(&TextureDesc { format: 80, width: 8, height: 8, depth: 1, layers: 1, levels: 1, samples: 1, layout: 0, row_stride: 40 }).is_err());
        assert!(texture_layout(&TextureDesc { format: 9999, width: 8, height: 8, depth: 1, layers: 1, levels: 1, samples: 1, layout: 0, row_stride: 0 }).is_err());
    }

    #[test]
    fn iosurface_root_and_shadow() {
        let y = SurfacePlane { offset: 0, row_bytes: 1280, width: 1280, height: 720, bytes_per_element: 1, row_align: 16 };
        let uv = SurfacePlane { offset: 1280 * 720, row_bytes: 1280, width: 640, height: 360, bytes_per_element: 2, row_align: 16 };
        let p = iosurface_plan(0x1_0000_0000, 1280 * 1080, &[y, uv]).unwrap();
        assert_eq!(p.shadow_bytes, 0, "aligned NV12 is zero-copy");
        assert!(matches!(p.planes[1], PlanePlacement::Root { offset: 921600, .. }));
        let odd = SurfacePlane { offset: 8, row_bytes: 1000, width: 250, height: 4, bytes_per_element: 4, row_align: 64 };
        let p = iosurface_plan(0x4000, 16384, &[odd]).unwrap();
        assert_eq!(p.planes[0], PlanePlacement::Shadow { offset: 0, row_stride: 1024 });
        assert_eq!(p.shadow_bytes, 16384);
        assert!(iosurface_plan(0x4001, 16384, &[odd]).is_err());
        // PLJ110 SpringBoard on 24A446: 165px BGRA, 32-byte pitch alignment.
        let icon = SurfacePlane { offset: 0, row_bytes: 672, width: 165, height: 165, bytes_per_element: 4, row_align: 64 };
        let p = iosurface_plan(0x4000, 114688, &[icon]).unwrap();
        assert_eq!(p.planes[0], PlanePlacement::Shadow { offset: 0, row_stride: 704 });
        assert_eq!(p.shadow_bytes, 131072);
        // 544: a 360x240 420v CVPixelBuffer with 16-byte-aligned rows (368 B) must be shadowed, and the R8/RG8 views
        // of the resulting planes must pass texture_layout.
        let f = ycbcr_planes(FOURCC_420V, 360, 240).unwrap();
        let planes: Vec<SurfacePlane> = f.iter().enumerate().map(|(i, f)| SurfacePlane {
            offset: if i == 0 { 0 } else { 368 * 240 }, row_bytes: 368, width: f.width, height: f.height,
            bytes_per_element: f.bytes_per_element, row_align: f.row_align,
        }).collect();
        let p = iosurface_plan(0x4000, 368 * 360, &planes).unwrap();
        for (i, pl) in p.planes.iter().enumerate() {
            let PlanePlacement::Shadow { row_stride, .. } = *pl else { panic!("plane {i} must be shadowed") };
            let d = TextureDesc { format: f[i].pixel_format, width: f[i].width, height: f[i].height, depth: 1, layers: 1, levels: 1,
                                  samples: 1, layout: plj110nm_image_layout::LINEAR, row_stride };
            assert!(texture_layout(&d).is_ok(), "plane {i} view");
        }
        let mut s = SeedTracker::default();
        assert!(s.needs_upload(3));
        s.uploaded(3);
        assert!(!s.needs_upload(3));
        assert!(s.needs_upload(4));
        s.gpu_wrote();
        assert!(s.take_writeback() && !s.take_writeback());
    }

    #[test]
    fn ycbcr() {
        let p = ycbcr_planes(FOURCC_420V, 1279, 719).unwrap();
        assert_eq!((p[1].pixel_format, p[1].width, p[1].height), (MTL_RG8, 640, 360));
        assert_eq!(ycbcr_planes(FOURCC_X420, 64, 64).unwrap()[1].pixel_format, MTL_RG16);
        assert!(ycbcr_planes(0x1234, 1, 1).is_none());
    }
}


#[cfg(test)]
mod zs_split_tests {
    use super::*;

    fn desc(format: u32, layers: u32, levels: u32) -> TextureDesc {
        TextureDesc { format, width: 64, height: 48, depth: 1, layers, levels, samples: 1, layout: plj110nm_image_layout::LINEAR, row_stride: 0 }
    }

    /// Depth32Float_Stencil8 is two planes (PanVK panvk_image.c): Z32 first, then S8 at a page-aligned offset.
    #[test]
    fn combined_texture_is_a_z32_plane_then_an_s8_plane() {
        let t = desc(260, 2, 2);
        let z = texture_layout(&desc(252, 2, 2)).unwrap();
        let s = texture_layout(&desc(253, 2, 2)).unwrap();
        let c = texture_layout(&t).unwrap();
        assert_eq!(c.size, z.size + s.size, "both planes are in the allocation");
        assert_eq!((c.levels.clone(), c.array_stride), (z.levels.clone(), z.array_stride), "levels and stride are the Z32 plane's");
        assert_eq!(zs_plane(&t, 252).unwrap(), (0, z.clone()));
        let (so, sl) = zs_plane(&t, 253).unwrap();
        assert_eq!(so, z.size, "the S8 plane starts after the Z32 plane");
        assert_eq!(so % GPU_PAGE, 0);
        assert_eq!(sl, s);
    }

    #[test]
    fn combined_texture_refuses_other_views_and_bytes_per_row() {
        let t = desc(260, 1, 1);
        assert!(matches!(zs_plane(&t, 260), Err(PlanError::Unsupported(_))), "the combined format is not a plane");
        assert!(matches!(zs_plane(&t, 80), Err(PlanError::Unsupported(_))));
        let mut linear = desc(260, 1, 1);
        linear.row_stride = 256;
        assert!(matches!(texture_layout(&linear), Err(PlanError::Unsupported(_))));
        assert!(matches!(zs_plane(&linear, 252), Err(PlanError::Unsupported(_))));
        let plain = desc(80, 1, 1);
        assert_eq!(zs_plane(&plain, 80).unwrap(), (0, texture_layout(&plain).unwrap()), "non-combined textures are one plane");
    }
}

#[cfg(test)]
mod msaa_layout_tests {
    use super::*;

    fn tex(samples: u32) -> TextureDesc {
        TextureDesc { format: 80, width: 64, height: 48, depth: 1, layers: 2, levels: 1, samples, layout: plj110nm_image_layout::LINEAR, row_stride: 0 }
    }

    #[test]
    fn multisample_levels_hold_one_plane_per_sample() {
        let one = texture_layout(&tex(1)).unwrap();
        let four = texture_layout(&tex(4)).unwrap();
        // surface_stride is one sample's plane (Mesa: the sample index is the z of a 3D image); the array stride holds all four.
        assert_eq!(four.levels[0].surface_stride, one.levels[0].surface_stride);
        assert_eq!(four.array_stride, 4 * one.array_stride);
        assert_eq!(four.size, 2 * four.array_stride);
    }
}

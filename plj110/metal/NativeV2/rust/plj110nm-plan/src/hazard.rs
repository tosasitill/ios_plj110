// SPDX-License-Identifier: MIT
//! Hazard-range tracking algorithm ported from upstream NativeMetal
//! (5d76ba3 O(1) heap bbox + BTree hazards, be181ba domain_cache keyed by
//! registry_id + domain_epoch, d611425 pooled ranges) with O(1) per-domain
//! bounding-box fast-reject and a per-epoch read-only resource cache for
//! Mali CSF intra-batch barrier elision.

use std::collections::BTreeMap;

/// One written byte range in one hazard domain (e.g. one heap / registry).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HazardRange {
    pub start: u64,
    pub end: u64, // exclusive
}

/// Merged, sorted written ranges per domain. Insert merges overlaps/adjacency
/// in O(log n + merged); overlap query is O(log n).
#[derive(Default, Debug)]
pub struct HazardTracker {
    domains: BTreeMap<(u64, u64), BTreeMap<u64, u64>>, // (registry_id, domain_epoch) -> start -> end
    bboxes: BTreeMap<(u64, u64), HeapBBox>,
}

impl HazardTracker {
    pub fn new() -> Self {
        Self::default()
    }

    /// Record a write; returns true if it overlaps an earlier write in the
    /// same (registry_id, domain_epoch) domain (a hazard needing a barrier).
    /// A bumped domain_epoch is a fresh domain: stale ranges never hazard.
    pub fn record_write(&mut self, registry_id: u64, domain_epoch: u64, r: HazardRange) -> bool {
        if r.end <= r.start {
            return false;
        }
        self.bboxes.entry((registry_id, domain_epoch)).or_default().expand(r.start, r.end);
        let map = self.domains.entry((registry_id, domain_epoch)).or_default();
        let mut hazard = false;
        let mut start = r.start;
        let mut end = r.end;
        // Candidate predecessor: greatest start <= r.start.
        if let Some((&ps, &pe)) = map.range(..=r.start).next_back() {
            if pe > r.start {
                hazard = true;
            }
            if pe >= r.start {
                start = ps;
                end = end.max(pe);
                map.remove(&ps);
            }
        }
        // Successors starting inside [start, end] merge in.
        let succ: Vec<u64> = map.range(start..=end).map(|(&s, _)| s).collect();
        for s in succ {
            let e = map.remove(&s).unwrap();
            if s < r.end && e > r.start {
                hazard = true;
            }
            end = end.max(e);
        }
        map.insert(start, end);
        hazard
    }

    pub fn overlaps(&self, registry_id: u64, domain_epoch: u64, r: HazardRange) -> bool {
        if r.end <= r.start {
            return false;
        }
        if !self.bboxes.get(&(registry_id, domain_epoch)).is_some_and(|b| b.overlaps(r.start, r.end)) {
            return false;
        }
        let Some(map) = self.domains.get(&(registry_id, domain_epoch)) else {
            return false;
        };
        if let Some((_, &pe)) = map.range(..=r.start).next_back() {
            if pe > r.start {
                return true;
            }
        }
        map.range(r.start..r.end).next().is_some()
    }

    /// Drop a whole domain (resource retired / epoch rolled).
    pub fn retire_domain(&mut self, registry_id: u64, domain_epoch: u64) {
        self.domains.remove(&(registry_id, domain_epoch));
        self.bboxes.remove(&(registry_id, domain_epoch));
    }

    /// Drop all tracked writes after a full intra-GPU LSC+other barrier.
    pub fn clear(&mut self) {
        self.domains.clear();
        self.bboxes.clear();
    }

    pub fn has_any_writes(&self) -> bool {
        !self.domains.is_empty()
    }

    pub fn range_count(&self, registry_id: u64, domain_epoch: u64) -> usize {
        self.domains.get(&(registry_id, domain_epoch)).map_or(0, |m| m.len())
    }
}

/// O(1) heap bounding box: expand-only min/max over live allocation extents.
/// Shrink happens only on `reset` (epoch roll), matching upstream: a stale
/// (too large) box costs a wider flush, never a missed hazard.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct HeapBBox {
    pub min: u64,
    pub max: u64, // exclusive; empty iff max <= min
}

impl HeapBBox {
    pub fn expand(&mut self, start: u64, end: u64) {
        if end <= start {
            return;
        }
        if self.max <= self.min {
            self.min = start;
            self.max = end;
        } else {
            self.min = self.min.min(start);
            self.max = self.max.max(end);
        }
    }
    pub fn reset(&mut self) {
        *self = Self::default();
    }
    pub fn contains(&self, start: u64, end: u64) -> bool {
        self.max > self.min && start >= self.min && end <= self.max
    }
    pub fn overlaps(&self, start: u64, end: u64) -> bool {
        self.max > self.min && end > start && start < self.max && self.min < end
    }
}

/// Small zero-allocation per-epoch cache of resource IDs confirmed read-only since
/// the last intra-GPU barrier. Any write to a resource evicts it; an `invalidate_all`
/// barrier clears the epoch.
#[derive(Clone, Debug)]
pub struct RoResourceCache {
    slots: [u64; 32],
    valid: u32,
}

impl Default for RoResourceCache {
    fn default() -> Self {
        Self { slots: [0; 32], valid: 0 }
    }
}

impl RoResourceCache {
    #[inline]
    pub fn clear(&mut self) {
        self.valid = 0;
    }
    #[inline]
    fn idx(id: u64) -> usize {
        ((id ^ (id >> 5)) as usize) & 31
    }
    #[inline]
    pub fn contains(&self, id: u64) -> bool {
        let i = Self::idx(id);
        (self.valid & (1u32 << i)) != 0 && self.slots[i] == id
    }
    #[inline]
    pub fn mark_ro(&mut self, id: u64) {
        let i = Self::idx(id);
        self.slots[i] = id;
        self.valid |= 1u32 << i;
    }
    #[inline]
    pub fn evict(&mut self, id: u64) {
        let i = Self::idx(id);
        if (self.valid & (1u32 << i)) != 0 && self.slots[i] == id {
            self.valid &= !(1u32 << i);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    // Oracle: brute-force overlap over the raw write list.
    fn oracle(writes: &[(u64, u64, u64, u64)], reg: u64, epoch: u64, s: u64, e: u64) -> bool {
        writes.iter().any(|&(r, ep, ws, we)| r == reg && ep == epoch && ws < e && s < we)
    }

    #[test]
    fn hazard_matches_brute_force_oracle() {
        // Deterministic LCG stream of writes across 3 registries x 2 epochs.
        let mut state = 0x2545F4914F6CDD1Du64;
        let mut next = move || {
            state = state.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            (state >> 33) as u32
        };
        let mut tracker = HazardTracker::new();
        let mut writes = Vec::new();
        for _ in 0..4000 {
            let reg = (next() % 3) as u64;
            let epoch = (next() % 2) as u64;
            let s = (next() % 512) as u64;
            let e = s + 1 + (next() % 64) as u64;
            let expected = oracle(&writes, reg, epoch, s, e);
            assert_eq!(tracker.overlaps(reg, epoch, HazardRange { start: s, end: e }), expected);
            assert_eq!(tracker.record_write(reg, epoch, HazardRange { start: s, end: e }), expected);
            writes.push((reg, epoch, s, e));
        }
    }

    #[test]
    fn epoch_roll_and_retire_clear_hazards() {
        let mut t = HazardTracker::new();
        let r = HazardRange { start: 0, end: 128 };
        assert!(!t.record_write(7, 1, r));
        assert!(t.record_write(7, 1, r));
        assert!(!t.record_write(7, 2, r), "new epoch is a fresh domain");
        t.retire_domain(7, 1);
        assert!(!t.overlaps(7, 1, r));
        assert_eq!(t.range_count(7, 2), 1);
    }

    #[test]
    fn adjacent_ranges_merge_without_hazard() {
        let mut t = HazardTracker::new();
        assert!(!t.record_write(1, 0, HazardRange { start: 0, end: 64 }));
        assert!(!t.record_write(1, 0, HazardRange { start: 64, end: 128 }));
        assert_eq!(t.range_count(1, 0), 1);
        assert!(t.overlaps(1, 0, HazardRange { start: 63, end: 65 }));
    }

    #[test]
    fn heap_bbox_expand_only() {
        let mut b = HeapBBox::default();
        assert!(!b.contains(0, 1));
        b.expand(100, 200);
        b.expand(50, 80);
        b.expand(300, 300); // empty: ignored
        assert_eq!((b.min, b.max), (50, 200));
        assert!(b.contains(60, 190));
        assert!(!b.contains(40, 60));
        b.reset();
        assert!(!b.contains(60, 190));
    }
}

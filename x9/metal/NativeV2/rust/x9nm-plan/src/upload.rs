// SPDX-License-Identifier: MIT
//! Per-batch transient GPU memory.
//!
//! [`Upload`] is the image of one batch's GPU-visible uploads (FAU blocks, descriptor tables,
//! setBytes data, LOCAL_STORAGE descriptors). The device reserves a fixed window of its upload ring,
//! the emitter bump-allocates inside it at known GPU addresses, and the device copies the image in.
//! [`ScratchPool`] is the capped pool behind TLS / WLS: a range allocator whose blocks are freed
//! only once the submission that used them completed.

use crate::resource::RangeAllocator;
use crate::PlanError;

fn round_up(v: u64, a: u64) -> u64 {
    v.div_ceil(a) * a
}

/// Bump allocator over one reserved window of GPU memory (`base_va` .. `base_va + cap`).
pub struct Upload {
    base_va: u64,
    cap: u64,
    image: Vec<u8>,
}

impl Upload {
    pub fn new(base_va: u64, cap: u64) -> Self {
        Self { base_va, cap, image: Vec::new() }
    }
    pub fn base_va(&self) -> u64 {
        self.base_va
    }
    /// Bytes allocated so far (the image length).
    pub fn used(&self) -> u64 {
        self.image.len() as u64
    }
    /// Zero-filled allocation of `bytes` at a multiple of `align` (a power of two); returns its GPU address.
    pub fn alloc(&mut self, bytes: u64, align: u64) -> Result<u64, PlanError> {
        if !align.is_power_of_two() {
            return Err(PlanError::InvalidArgument("upload alignment"));
        }
        let off = round_up(self.used(), align);
        let end = off.checked_add(bytes).ok_or(PlanError::Exhausted("batch upload size"))?;
        if end > self.cap {
            return Err(PlanError::Exhausted("batch upload exceeds its reservation"));
        }
        self.image.resize(end as usize, 0);
        Ok(self.base_va + off)
    }
    /// Allocates and fills; returns the GPU address.
    pub fn put(&mut self, data: &[u8], align: u64) -> Result<u64, PlanError> {
        let va = self.alloc(data.len() as u64, align)?;
        self.write(va, data)?;
        Ok(va)
    }
    /// Writes inside an allocation made by this upload.
    pub fn write(&mut self, va: u64, data: &[u8]) -> Result<(), PlanError> {
        let off = va.checked_sub(self.base_va).ok_or(PlanError::Malformed("upload address below base"))?;
        let end = off + data.len() as u64;
        if end > self.used() {
            return Err(PlanError::InvalidArgument("upload write outside an allocation"));
        }
        self.image[off as usize..end as usize].copy_from_slice(data);
        Ok(())
    }
    /// Takes the image out (the device copies it into the reserved window).
    pub fn take_image(&mut self) -> Vec<u8> {
        std::mem::take(&mut self.image)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Scratch {
    owner: u64,
    off: u64,
    bytes: u64,
}

/// Capped scratch pool (TLS / WLS). Offsets are relative to the pool's BO.
pub struct ScratchPool {
    ranges: RangeAllocator,
    pending: Vec<Scratch>,
}

impl ScratchPool {
    pub const GRANULE: u64 = 4096;

    pub fn new(size: u64) -> Result<Self, PlanError> {
        Ok(Self { ranges: RangeAllocator::new(size, Self::GRANULE)?, pending: Vec::new() })
    }
    pub fn free_bytes(&self) -> u64 {
        self.ranges.free_bytes()
    }
    /// Allocates `bytes` aligned to `align` (at least the 4 KiB granule); Exhausted when the cap is reached.
    pub fn alloc(&mut self, bytes: u64, align: u64) -> Result<u64, PlanError> {
        self.ranges.alloc(bytes.max(1), align.max(Self::GRANULE))
    }
    /// Frees `off` once submission `owner` has completed.
    pub fn defer_free(&mut self, owner: u64, off: u64, bytes: u64) {
        self.pending.push(Scratch { owner, off, bytes: bytes.max(1) });
    }
    /// Returns every block whose owner completed (owner <= completed).
    pub fn reap(&mut self, completed: u64) -> Result<(), PlanError> {
        let mut keep = Vec::with_capacity(self.pending.len());
        for s in std::mem::take(&mut self.pending) {
            if s.owner <= completed {
                self.ranges.free(s.off, s.bytes)?;
            } else {
                keep.push(s);
            }
        }
        self.pending = keep;
        Ok(())
    }
    pub fn pending_count(&self) -> usize {
        self.pending.len()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn upload_bump_alignment_and_cap() {
        let mut u = Upload::new(0x1000, 256);
        assert_eq!(u.alloc(10, 16).unwrap(), 0x1000);
        assert_eq!(u.put(&[1, 2, 3], 64).unwrap(), 0x1040);
        assert_eq!(u.used(), 0x43);
        u.write(0x1040, &[9]).unwrap();
        assert!(u.write(0x1200, &[1]).is_err(), "outside the allocations");
        assert!(matches!(u.alloc(300, 1), Err(PlanError::Exhausted(_))));
        assert_eq!(u.take_image()[0x40], 9);
    }

    #[test]
    fn scratch_is_freed_only_after_completion() {
        let mut p = ScratchPool::new(16 * 4096).unwrap();
        let a = p.alloc(8192, 4096).unwrap();
        p.defer_free(5, a, 8192);
        p.reap(4).unwrap();
        assert_eq!(p.pending_count(), 1);
        assert_eq!(p.free_bytes(), 14 * 4096);
        p.reap(5).unwrap();
        assert_eq!(p.free_bytes(), 16 * 4096);
    }
}

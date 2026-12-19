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

/// Copy of `n` bytes between non-overlapping ranges. The per-draw uploads (FAU blocks,
/// descriptor tables, setBytes) are tens to hundreds of bytes; a libc memmove call per
/// draw costs more than the copy, so small copies go through unaligned word stores.
#[inline]
unsafe fn copy_bytes(dst: *mut u8, src: *const u8, n: usize) {
    if n > 256 {
        unsafe { core::ptr::copy_nonoverlapping(src, dst, n) };
        return;
    }
    let mut i = 0;
    while i + 8 <= n {
        unsafe { core::ptr::write_unaligned(dst.add(i).cast::<u64>(), core::ptr::read_unaligned(src.add(i).cast::<u64>())) };
        i += 8;
    }
    if i < n {
        // Tail: one overlapping word (src/dst do not overlap each other), or bytes.
        if n >= 8 {
            unsafe { core::ptr::write_unaligned(dst.add(n - 8).cast::<u64>(), core::ptr::read_unaligned(src.add(n - 8).cast::<u64>())) };
        } else {
            while i < n {
                unsafe { *dst.add(i) = *src.add(i) };
                i += 1;
            }
        }
    }
}

/// Zero `n` bytes; same small-size reasoning as [copy_bytes].
#[inline]
unsafe fn zero_bytes(dst: *mut u8, n: usize) {
    if n > 256 {
        unsafe { core::ptr::write_bytes(dst, 0, n) };
        return;
    }
    let mut i = 0;
    while i + 8 <= n {
        unsafe { core::ptr::write_unaligned(dst.add(i).cast::<u64>(), 0) };
        i += 8;
    }
    if i < n {
        if n >= 8 {
            unsafe { core::ptr::write_unaligned(dst.add(n - 8).cast::<u64>(), 0) };
        } else {
            while i < n {
                unsafe { *dst.add(i) = 0 };
                i += 1;
            }
        }
    }
}

enum Backing {
    Owned(Vec<u8>),
    Mapped { ptr: *mut u8, len: usize },
}

/// Bump allocator over one reserved window of GPU memory (`base_va` .. `base_va + cap`).
pub struct Upload {
    base_va: u64,
    cap: u64,
    backing: Backing,
}

impl Upload {
    pub fn new(base_va: u64, cap: u64) -> Self {
        Self { base_va, cap, backing: Backing::Owned(Vec::new()) }
    }
    pub fn with_buffer(base_va: u64, cap: u64, mut image: Vec<u8>) -> Self {
        image.clear();
        Self { base_va, cap, backing: Backing::Owned(image) }
    }
    /// Creates a bump allocator that writes directly into a caller-owned mapped buffer.
    ///
    /// # Safety
    /// `ptr` must be valid for reads and writes of `cap` bytes for the lifetime of this `Upload`
    /// and must not be aliased while this `Upload` is alive.
    pub unsafe fn from_raw_parts(base_va: u64, ptr: *mut u8, cap: u64) -> Self {
        Self { base_va, cap, backing: Backing::Mapped { ptr, len: 0 } }
    }
    pub fn base_va(&self) -> u64 {
        self.base_va
    }
    /// Bytes allocated so far (the image length).
    pub fn used(&self) -> u64 {
        match &self.backing {
            Backing::Owned(image) => image.len() as u64,
            Backing::Mapped { len, .. } => *len as u64,
        }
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
        match &mut self.backing {
            Backing::Owned(image) => image.resize(end as usize, 0),
            Backing::Mapped { ptr, len } => {
                let end_usize = end as usize;
                unsafe {
                    zero_bytes(ptr.add(*len), end_usize - *len);
                }
                *len = end_usize;
            }
        }
        Ok(self.base_va + off)
    }
    /// Zero-filled allocation of `bytes` at a multiple of `align`, returning its GPU address and mutable slice.
    pub fn alloc_zeroed_mut(&mut self, bytes: usize, align: u64) -> Result<(u64, &mut [u8]), PlanError> {
        if !align.is_power_of_two() {
            return Err(PlanError::InvalidArgument("upload alignment"));
        }
        let off = round_up(self.used(), align);
        let end = off.checked_add(bytes as u64).ok_or(PlanError::Exhausted("batch upload size"))?;
        if end > self.cap {
            return Err(PlanError::Exhausted("batch upload exceeds its reservation"));
        }
        match &mut self.backing {
            Backing::Owned(image) => {
                image.resize(end as usize, 0);
                Ok((self.base_va + off, &mut image[off as usize..end as usize]))
            }
            Backing::Mapped { ptr, len } => {
                let off_usize = off as usize;
                let end_usize = end as usize;
                unsafe {
                    zero_bytes(ptr.add(*len), end_usize - *len);
                    *len = end_usize;
                    Ok((self.base_va + off, core::slice::from_raw_parts_mut(ptr.add(off_usize), bytes)))
                }
            }
        }
    }
    /// Allocates and fills; returns the GPU address.
    pub fn put(&mut self, data: &[u8], align: u64) -> Result<u64, PlanError> {
        if !align.is_power_of_two() {
            return Err(PlanError::InvalidArgument("upload alignment"));
        }
        let off = round_up(self.used(), align);
        let end = off.checked_add(data.len() as u64).ok_or(PlanError::Exhausted("batch upload size"))?;
        if end > self.cap {
            return Err(PlanError::Exhausted("batch upload exceeds its reservation"));
        }
        match &mut self.backing {
            Backing::Owned(image) => {
                image.resize(off as usize, 0);
                image.extend_from_slice(data);
            }
            Backing::Mapped { ptr, len } => {
                let off_usize = off as usize;
                let end_usize = end as usize;
                unsafe {
                    if off_usize > *len {
                        zero_bytes(ptr.add(*len), off_usize - *len);
                    }
                    if !data.is_empty() {
                        copy_bytes(ptr.add(off_usize), data.as_ptr(), data.len());
                    }
                }
                *len = end_usize;
            }
        }
        Ok(self.base_va + off)
    }
    /// Allocates and copies `data` at a multiple of `align`, returning its GPU address and mutable slice.
    pub fn put_mut(&mut self, data: &[u8], align: u64) -> Result<(u64, &mut [u8]), PlanError> {
        if !align.is_power_of_two() {
            return Err(PlanError::InvalidArgument("upload alignment"));
        }
        let off = round_up(self.used(), align);
        let end = off.checked_add(data.len() as u64).ok_or(PlanError::Exhausted("batch upload size"))?;
        if end > self.cap {
            return Err(PlanError::Exhausted("batch upload exceeds its reservation"));
        }
        match &mut self.backing {
            Backing::Owned(image) => {
                image.resize(off as usize, 0);
                image.extend_from_slice(data);
                Ok((self.base_va + off, &mut image[off as usize..end as usize]))
            }
            Backing::Mapped { ptr, len } => {
                let off_usize = off as usize;
                let end_usize = end as usize;
                unsafe {
                    if off_usize > *len {
                        zero_bytes(ptr.add(*len), off_usize - *len);
                    }
                    if !data.is_empty() {
                        copy_bytes(ptr.add(off_usize), data.as_ptr(), data.len());
                    }
                    *len = end_usize;
                    Ok((self.base_va + off, core::slice::from_raw_parts_mut(ptr.add(off_usize), data.len())))
                }
            }
        }
    }
    /// Allocates `bytes` at `align`, initializing it by copying from an existing allocation
    /// `[src_va, src_va + bytes)` inside this same upload window; returns the new GPU address
    /// and mutable slice with zero heap allocation.
    pub fn copy_from_va_mut(&mut self, src_va: u64, bytes: usize, align: u64) -> Result<(u64, &mut [u8]), PlanError> {
        if !align.is_power_of_two() {
            return Err(PlanError::InvalidArgument("upload alignment"));
        }
        let src_off = src_va.checked_sub(self.base_va).ok_or(PlanError::Malformed("upload address below base"))? as usize;
        let src_end = src_off.checked_add(bytes).ok_or(PlanError::InvalidArgument("upload copy range"))?;
        if (src_end as u64) > self.used() {
            return Err(PlanError::InvalidArgument("upload copy outside an allocation"));
        }
        let off = round_up(self.used(), align);
        let end = off.checked_add(bytes as u64).ok_or(PlanError::Exhausted("batch upload size"))?;
        if end > self.cap {
            return Err(PlanError::Exhausted("batch upload exceeds its reservation"));
        }
        let off_usize = off as usize;
        let end_usize = end as usize;
        match &mut self.backing {
            Backing::Owned(image) => {
                image.resize(end_usize, 0);
                image.copy_within(src_off..src_end, off_usize);
                Ok((self.base_va + off, &mut image[off_usize..end_usize]))
            }
            Backing::Mapped { ptr, len } => unsafe {
                if off_usize > *len {
                    zero_bytes(ptr.add(*len), off_usize - *len);
                }
                if bytes > 0 {
                    copy_bytes(ptr.add(off_usize), ptr.add(src_off), bytes);
                }
                *len = end_usize;
                Ok((self.base_va + off, core::slice::from_raw_parts_mut(ptr.add(off_usize), bytes)))
            },
        }
    }
    /// Returns an immutable slice for an existing allocation inside this upload.
    pub fn slice_at(&self, va: u64, bytes: usize) -> Option<&[u8]> {
        let off = va.checked_sub(self.base_va)? as usize;
        let end = off.checked_add(bytes)?;
        match &self.backing {
            Backing::Owned(image) => image.get(off..end),
            Backing::Mapped { ptr, len } => {
                if end <= *len {
                    Some(unsafe { core::slice::from_raw_parts(ptr.add(off), bytes) })
                } else {
                    None
                }
            }
        }
    }
    /// Writes inside an allocation made by this upload.
    pub fn write(&mut self, va: u64, data: &[u8]) -> Result<(), PlanError> {
        let off = va.checked_sub(self.base_va).ok_or(PlanError::Malformed("upload address below base"))?;
        let end = off + data.len() as u64;
        if end > self.used() {
            return Err(PlanError::InvalidArgument("upload write outside an allocation"));
        }
        match &mut self.backing {
            Backing::Owned(image) => image[off as usize..end as usize].copy_from_slice(data),
            Backing::Mapped { ptr, .. } => {
                if !data.is_empty() {
                    unsafe {
                        copy_bytes(ptr.add(off as usize), data.as_ptr(), data.len());
                    }
                }
            }
        }
        Ok(())
    }
    /// Takes the image out (the device copies it into the reserved window).
    pub fn take_image(&mut self) -> Vec<u8> {
        match &mut self.backing {
            Backing::Owned(image) => std::mem::take(image),
            Backing::Mapped { .. } => Vec::new(),
        }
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
    fn upload_mapped_matches_owned_byte_for_byte() {
        let mut raw = vec![0xa5u8; 256];
        let mut owned = Upload::new(0x2000, 256);
        let mut mapped = unsafe { Upload::from_raw_parts(0x2000, raw.as_mut_ptr(), 256) };

        assert_eq!(owned.alloc(10, 16).unwrap(), mapped.alloc(10, 16).unwrap());
        let (va_o, sl_o) = owned.alloc_zeroed_mut(12, 32).unwrap();
        let (va_m, sl_m) = mapped.alloc_zeroed_mut(12, 32).unwrap();
        assert_eq!(va_o, va_m);
        assert!(sl_m.iter().all(|&b| b == 0));
        sl_o[0..4].copy_from_slice(&[1, 2, 3, 4]);
        sl_m[0..4].copy_from_slice(&[1, 2, 3, 4]);

        assert_eq!(owned.put(&[7, 8, 9], 64).unwrap(), mapped.put(&[7, 8, 9], 64).unwrap());
        let (pva_o, psl_o) = owned.put_mut(&[10, 11, 12, 13], 16).unwrap();
        let (pva_m, psl_m) = mapped.put_mut(&[10, 11, 12, 13], 16).unwrap();
        assert_eq!(pva_o, pva_m);
        psl_o[3] = 99;
        psl_m[3] = 99;

        owned.write(0x2040, &[42]).unwrap();
        mapped.write(0x2040, &[42]).unwrap();
        assert_eq!(owned.slice_at(0x2040, 3), mapped.slice_at(0x2040, 3));
        assert!(matches!(mapped.alloc(300, 1), Err(PlanError::Exhausted(_))));
        assert_eq!(owned.used(), mapped.used());
        let used = mapped.used() as usize;
        assert!(mapped.take_image().is_empty());
        assert_eq!(&raw[..used], owned.take_image().as_slice());
    }

    #[test]
    fn upload_copy_from_va_mut_owned_and_mapped() {
        let mut raw = vec![0xeeu8; 256];
        let mut owned = Upload::new(0x4000, 256);
        let mut mapped = unsafe { Upload::from_raw_parts(0x4000, raw.as_mut_ptr(), 256) };
        let src_o = owned.put(&[1, 2, 3, 4, 5, 6], 16).unwrap();
        let src_m = mapped.put(&[1, 2, 3, 4, 5, 6], 16).unwrap();
        assert_eq!(src_o, src_m);

        let (dst_o, sl_o) = owned.copy_from_va_mut(src_o, 6, 32).unwrap();
        let (dst_m, sl_m) = mapped.copy_from_va_mut(src_m, 6, 32).unwrap();
        assert_eq!(dst_o, 0x4020);
        assert_eq!(dst_o, dst_m);
        assert_eq!(sl_o, &[1, 2, 3, 4, 5, 6]);
        assert_eq!(sl_m, &[1, 2, 3, 4, 5, 6]);
        sl_o[0] = 99;
        sl_m[0] = 99;
        assert_eq!(owned.slice_at(src_o, 6), Some(&[1, 2, 3, 4, 5, 6][..]));
        assert_eq!(mapped.slice_at(src_m, 6), Some(&[1, 2, 3, 4, 5, 6][..]));
        assert!(mapped.copy_from_va_mut(0x4000, 128, 16).is_err(), "past used");
        assert!(matches!(mapped.copy_from_va_mut(src_m, 6, 256), Err(PlanError::Exhausted(_))));
        let used = mapped.used() as usize;
        assert_eq!(&raw[..used], owned.take_image().as_slice());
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

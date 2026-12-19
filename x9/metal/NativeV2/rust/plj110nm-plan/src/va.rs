// SPDX-License-Identifier: MIT
//! First-fit GPU VA allocator over the kernel's render window. Ranges are 4 KiB-granular (the
//! kernel's map alignment); callers ask for larger alignment (e.g. 64 KiB) where the hardware wants it.

use crate::PlanError;

pub const GPU_PAGE: u64 = 4096;

pub struct VaAllocator {
    free: Vec<(u64, u64)>, // sorted (start, len), coalesced
    start: u64,
    end: u64,
}

impl VaAllocator {
    pub fn new(start: u64, end: u64) -> Result<Self, PlanError> {
        if start >= end || start % GPU_PAGE != 0 || end % GPU_PAGE != 0 {
            return Err(PlanError::InvalidArgument("va window"));
        }
        Ok(Self { free: vec![(start, end - start)], start, end })
    }

    pub fn alloc(&mut self, bytes: u64, align: u64) -> Result<u64, PlanError> {
        if bytes == 0 || !align.is_power_of_two() || align < GPU_PAGE {
            return Err(PlanError::InvalidArgument("va size/align"));
        }
        let bytes = bytes.checked_add(GPU_PAGE - 1).ok_or(PlanError::InvalidArgument("va size"))? & !(GPU_PAGE - 1);
        for i in 0..self.free.len() {
            let (s, l) = self.free[i];
            let a = (s + align - 1) & !(align - 1);
            let pad = a - s;
            if pad.checked_add(bytes).is_some_and(|need| need <= l) {
                let tail = l - pad - bytes;
                let mut repl = Vec::with_capacity(2);
                if pad != 0 {
                    repl.push((s, pad));
                }
                if tail != 0 {
                    repl.push((a + bytes, tail));
                }
                self.free.splice(i..=i, repl);
                return Ok(a);
            }
        }
        Err(PlanError::Exhausted("gpu va"))
    }

    pub fn free(&mut self, va: u64, bytes: u64) -> Result<(), PlanError> {
        let bytes = (bytes + GPU_PAGE - 1) & !(GPU_PAGE - 1);
        if va < self.start || va.checked_add(bytes).is_none_or(|e| e > self.end) || va % GPU_PAGE != 0 {
            return Err(PlanError::InvalidArgument("va free range"));
        }
        let i = self.free.partition_point(|&(s, _)| s < va);
        if i > 0 && self.free[i - 1].0 + self.free[i - 1].1 > va || i < self.free.len() && va + bytes > self.free[i].0 {
            return Err(PlanError::InvalidArgument("va double free"));
        }
        self.free.insert(i, (va, bytes));
        if i + 1 < self.free.len() && va + bytes == self.free[i + 1].0 {
            self.free[i].1 += self.free[i + 1].1;
            self.free.remove(i + 1);
        }
        if i > 0 && self.free[i - 1].0 + self.free[i - 1].1 == va {
            self.free[i - 1].1 += self.free[i].1;
            self.free.remove(i);
        }
        Ok(())
    }

    /// Whether va lies in the window and in no allocation (fault triage).
    pub fn is_free(&self, va: u64) -> bool {
        va < self.start || va >= self.end || self.free.iter().any(|&(s, l)| va >= s && va < s + l)
    }

    /// The window [start, end).
    pub fn window(&self) -> (u64, u64) {
        (self.start, self.end)
    }

    pub fn free_bytes(&self) -> u64 {
        self.free.iter().map(|f| f.1).sum()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn alloc_free_coalesce() {
        let mut v = VaAllocator::new(0x4000_0000, 0x4010_0000).unwrap();
        let total = v.free_bytes();
        let a = v.alloc(5000, 65536).unwrap();
        assert_eq!(a % 65536, 0);
        let b = v.alloc(4096, 4096).unwrap();
        assert!(b >= a + 8192 || b + 4096 <= a);
        assert!(v.free(a, 5000).is_ok());
        assert!(v.free(a, 5000).is_err(), "double free refused");
        v.free(b, 4096).unwrap();
        assert_eq!(v.free_bytes(), total);
        assert_eq!(v.free.len(), 1, "fully coalesced");
        assert!(v.alloc(0x20_0000, 4096).is_err());
    }
}

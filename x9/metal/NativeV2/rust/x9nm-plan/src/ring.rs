// SPDX-License-Identifier: MIT
//! Capped, fence-recycled upload ring.
//!
//! One GPU-visible, CPU-mapped buffer holds everything a commit uploads (descriptors, FAU, tiler
//! contexts, sync counters and the CS streams themselves). A commit reserves the largest chunk it
//! may need, the emitter fills it front to back, then the reservation is trimmed to what was used
//! and tagged with the commit's kernel submission id. Space comes back only when that submission
//! completed (`retire`); a failed submission's chunk is never reused (quarantine). The ring never
//! grows past its capacity: a commit that does not fit is refused with Exhausted, never silently
//! split.

use crate::PlanError;
use std::collections::VecDeque;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Chunk {
    off: u64,
    len: u64,
    owner: u64, // submission id; u64::MAX = quarantined forever
}

#[derive(Debug)]
pub struct UploadRing {
    cap: u64,
    head: u64,
    live: VecDeque<Chunk>, // in allocation order
    reserved: Option<(u64, u64)>,
    quarantined: u64,
}

pub const ALIGN: u64 = 256; // cache atom: chunks never share a maintenance line

fn up(v: u64, a: u64) -> u64 {
    (v + a - 1) & !(a - 1)
}

impl UploadRing {
    pub fn new(cap: u64) -> Self {
        Self { cap, head: 0, live: VecDeque::new(), reserved: None, quarantined: 0 }
    }
    pub fn capacity(&self) -> u64 {
        self.cap
    }
    pub fn in_flight(&self) -> usize {
        self.live.len()
    }
    pub fn quarantined_bytes(&self) -> u64 {
        self.quarantined
    }

    fn tail(&self) -> Option<u64> {
        self.live.front().map(|c| c.off)
    }

    /// Reserves `bytes` contiguous bytes; Ok(offset) or Err(Exhausted) when every byte that could
    /// hold it is still owned by an in-flight submission (the caller may wait and retry).
    pub fn reserve(&mut self, bytes: u64) -> Result<u64, PlanError> {
        if self.reserved.is_some() {
            return Err(PlanError::InvalidArgument("upload ring: reservation already open"));
        }
        let bytes = up(bytes.max(ALIGN), ALIGN);
        if bytes > self.cap {
            return Err(PlanError::Exhausted("upload ring: commit larger than the ring"));
        }
        let off = match self.tail() {
            None => {
                self.head = 0;
                0
            }
            Some(t) if self.head > t => {
                // free space: [head, cap) then [0, t)
                if self.head + bytes <= self.cap {
                    self.head
                } else if bytes <= t {
                    0
                } else {
                    return Err(PlanError::Exhausted("upload ring full"));
                }
            }
            Some(t) => {
                // head wrapped behind the tail: free space is [head, t)
                if self.head + bytes <= t {
                    self.head
                } else {
                    return Err(PlanError::Exhausted("upload ring full"));
                }
            }
        };
        self.reserved = Some((off, bytes));
        Ok(off)
    }

    /// Closes the open reservation: keeps `used` bytes owned by `owner` (0 used = drop it).
    pub fn commit(&mut self, used: u64, owner: u64) -> Result<(), PlanError> {
        let (off, max) = self.reserved.take().ok_or(PlanError::InvalidArgument("upload ring: no reservation"))?;
        if used > max {
            return Err(PlanError::InvalidArgument("upload ring: used more than reserved"));
        }
        if used == 0 {
            return Ok(());
        }
        let len = up(used, ALIGN);
        self.live.push_back(Chunk { off, len, owner });
        self.head = off + len;
        Ok(())
    }

    /// Abandons the open reservation (emit failed before anything reached the GPU).
    pub fn cancel(&mut self) {
        self.reserved = None;
    }

    /// Frees every chunk, in order, whose owner completed (owner <= completed). Stops at the first
    /// chunk still in flight or quarantined, so the ring stays a FIFO.
    pub fn retire(&mut self, completed: u64) {
        while let Some(c) = self.live.front() {
            if c.owner != u64::MAX && c.owner <= completed {
                self.live.pop_front();
            } else {
                break;
            }
        }
        if self.live.is_empty() && self.reserved.is_none() {
            self.head = 0;
        }
    }

    /// The submission failed or its state is uncertain: its chunk stays owned forever.
    pub fn quarantine(&mut self, owner: u64) {
        for c in self.live.iter_mut().filter(|c| c.owner == owner) {
            c.owner = u64::MAX;
            self.quarantined += c.len;
        }
    }

    /// Re-tags the chunks owned by `from` (a placeholder while a held batch waits for its submission)
    /// with the real submission id `to`.
    pub fn rebind(&mut self, from: u64, to: u64) {
        for c in self.live.iter_mut().filter(|c| c.owner == from) {
            c.owner = to;
        }
    }

    /// Oldest in-flight owner (what to wait for when reserve fails).
    pub fn oldest_owner(&self) -> Option<u64> {
        self.live.iter().map(|c| c.owner).find(|&o| o != u64::MAX)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn fifo_recycling_wrap_and_cap() {
        let mut r = UploadRing::new(4096);
        let a = r.reserve(1000).unwrap();
        r.commit(1000, 1).unwrap();
        let b = r.reserve(1000).unwrap();
        r.commit(600, 2).unwrap();
        assert_eq!((a, b), (0, 1024));
        let c = r.reserve(2048).unwrap();
        assert_eq!(c, 1792);
        r.commit(2048, 3).unwrap();
        assert!(matches!(r.reserve(512), Err(PlanError::Exhausted(_))), "everything in flight");
        r.retire(1);
        let d = r.reserve(512).unwrap();
        assert_eq!(d, 0, "wrapped into space freed by submission 1");
        r.commit(512, 4).unwrap();
        assert!(r.reserve(1024).is_err(), "only [512,1024) free behind the tail");
        r.retire(4);
        assert_eq!(r.in_flight(), 0);
        assert!(matches!(r.reserve(8192), Err(PlanError::Exhausted(_))));
    }

    #[test]
    fn quarantine_pins_space() {
        let mut r = UploadRing::new(1024);
        r.reserve(512).unwrap();
        r.commit(512, 7).unwrap();
        r.quarantine(7);
        r.retire(100);
        assert_eq!(r.in_flight(), 1);
        assert_eq!(r.quarantined_bytes(), 512);
        assert_eq!(r.oldest_owner(), None);
        r.reserve(256).unwrap();
        r.cancel();
        assert!(r.reserve(768).is_err());
    }
}

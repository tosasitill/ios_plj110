// SPDX-License-Identifier: MIT
//! Recorded commit (contract section 1): a Rust double of objc/plj110nm_record.h fills the PLJ110NmRecorder
//! mirror the way the C inline functions do, then commits it through the mock kernel of tests.rs.

use super::*;
use crate::tests::{open, Mock};
use crate::v1;

/// Rust double of the C recorder: same arrays and the same 8-byte payload arena rules.
#[derive(Default)]
struct Rec {
    cmds: Vec<PLJ110NmCommand>,
    payload: Vec<u8>,
    resources: Vec<PLJ110NmResourceToken>,
    ranges: Vec<PLJ110NmPhysRange>,
    pass_id: u32,
}

impl Rec {
    fn push(&mut self, opcode: u16, payload: &[u8]) {
        self.push_inline(opcode, payload, &[]);
    }

    fn push_inline(&mut self, opcode: u16, payload: &[u8], tail: &[u8]) {
        let total = payload.len() + tail.len();
        let (payload_offset, payload_bytes) = if total == 0 {
            (0, 0)
        } else {
            let at = (self.payload.len() + 7) & !7;
            self.payload.resize(at, 0);
            self.payload.extend_from_slice(payload);
            self.payload.extend_from_slice(tail);
            (at as u32, total as u32)
        };
        self.cmds.push(PLJ110NmCommand { opcode, flags: 0, payload_offset, payload_bytes, pass_id: self.pass_id });
    }

    /// The mirror as the frontend hands it over (valid until the next push).
    fn view(&self) -> PLJ110NmRecorder {
        PLJ110NmRecorder {
            cmds: self.cmds.as_ptr(),
            cmd_count: self.cmds.len() as u32,
            cmd_cap: self.cmds.capacity() as u32,
            payload: self.payload.as_ptr(),
            payload_bytes: self.payload.len() as u32,
            payload_cap: self.payload.capacity() as u32,
            resources: self.resources.as_ptr(),
            resource_count: self.resources.len() as u32,
            resource_cap: self.resources.capacity() as u32,
            ranges: self.ranges.as_ptr(),
            range_count: self.ranges.len() as u32,
            range_cap: self.ranges.capacity() as u32,
            pass_id: self.pass_id,
            error: 0,
        }
    }
}

fn bytes_of<T: Copy>(v: &T) -> &[u8] {
    unsafe { core::slice::from_raw_parts((v as *const T).cast::<u8>(), core::mem::size_of::<T>()) }
}

fn barrier(before_stages: u32, after_stages: u32) -> PLJ110NmBarrierPayload {
    PLJ110NmBarrierPayload { before_stages, after_stages }
}

fn range() -> PLJ110NmPhysRange {
    // bo 1 is the ring of the first device allocation (see tests.rs).
    PLJ110NmPhysRange { bo_handle: 1, op: plj110nm_range_op::CLEAN, offset: 100, bytes: 10 }
}

fn queue(dev: *mut PLJ110NmDevice) -> u32 {
    let mut q = 0;
    assert_eq!(unsafe { plj110nm_queue_create(dev, &mut q) }, OK);
    q
}

fn try_commit(dev: *const PLJ110NmDevice, q: u32, r: *const PLJ110NmRecorder, flags: u32) -> i32 {
    let mut t = PLJ110NmFenceToken::default();
    unsafe { plj110nm_batch_commit_recorded(dev, q, r, core::ptr::null(), 0, flags, &mut t) }
}

#[test]
fn recorded_sync_batch_matches_the_per_call_batch() {
    // Per-call path (plj110nm_batch_*) on one device.
    let (ma, da) = open(Mock::default());
    let qa = queue(da);
    let mut b = core::ptr::null_mut();
    assert_eq!(unsafe { plj110nm_batch_create(da, qa, &mut b) }, OK);
    assert_eq!(plj110nm_batch_barrier(b, 8, 2), OK);
    assert_eq!(plj110nm_batch_barrier(b, 2, 8), OK);
    assert_eq!(plj110nm_batch_add_range(b, range()), OK);
    let mut ta = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit(b, &mut ta) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(da, ta, 0) }, OK);

    // Recorded path on a second device.
    let (mb, db) = open(Mock::default());
    let qb = queue(db);
    let mut rec = Rec::default();
    rec.push(plj110nm_opcode::BARRIER, bytes_of(&barrier(8, 2)));
    rec.push(plj110nm_opcode::BARRIER, bytes_of(&barrier(2, 8)));
    rec.ranges.push(range());
    let mut tb = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(db, qb, &rec.view(), core::ptr::null(), 0, 0, &mut tb) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(db, tb, 0) }, OK);
    assert_eq!(unsafe { plj110nm_fence_status(db, tb) }, plj110nm_fence_status::COMPLETE);

    let (sa, ca) = { let m = ma.lock().unwrap(); (m.streams.clone(), m.cache_ops.clone()) };
    let (sb, cb) = { let m = mb.lock().unwrap(); (m.streams.clone(), m.cache_ops.clone()) };
    assert_eq!(sa, sb, "same CSF words reach the GPU");
    assert_eq!(ca, cb, "same cache maintenance");
    assert!(cb.iter().any(|c| *c == (1, v1::CACHE_CLEAN, 0, 256)), "range rounded to cache atoms");
    unsafe { plj110nm_device_close(da) };
    unsafe { plj110nm_device_close(db) };
}

#[test]
fn malformed_recorders_are_refused_and_the_device_survives() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let submitted = || m.lock().unwrap().streams.len();
    let mut good = Rec::default();
    good.push(plj110nm_opcode::BARRIER, bytes_of(&barrier(8, 2)));
    good.push(plj110nm_opcode::BARRIER, bytes_of(&barrier(2, 8)));

    // Command payload past the end of the arena.
    let mut past_end = Rec::default();
    past_end.push(plj110nm_opcode::BARRIER, bytes_of(&barrier(8, 2)));
    past_end.cmds[0].payload_bytes = 64;
    assert_eq!(try_commit(dev, q, &past_end.view(), 0), ERR_PLAN);

    // Misaligned payload offset inside the arena.
    let mut misaligned = Rec::default();
    misaligned.push(plj110nm_opcode::BARRIER, &[0u8; 16]);
    misaligned.cmds[0].payload_offset = 4;
    misaligned.cmds[0].payload_bytes = 8;
    assert_eq!(try_commit(dev, q, &misaligned.view(), 0), ERR_PLAN);

    // Count larger than capacity, and a null table with a nonzero count.
    let mut over_cap = good.view();
    over_cap.cmd_cap = 1;
    assert_eq!(try_commit(dev, q, &over_cap, 0), ERR_INVALID_ARG);
    let mut no_table = good.view();
    no_table.cmds = core::ptr::null();
    assert_eq!(try_commit(dev, q, &no_table, 0), ERR_INVALID_ARG);

    // Sticky error from the recorder, unknown flags, missing dependency table, null arguments.
    let mut sticky = good.view();
    sticky.error = ERR_NO_MEMORY;
    assert_eq!(try_commit(dev, q, &sticky, 0), ERR_NO_MEMORY);
    assert_eq!(try_commit(dev, q, &good.view(), 0x100), ERR_INVALID_ARG);
    let mut t = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &good.view(), core::ptr::null(), 2, 0, &mut t) }, ERR_INVALID_ARG);
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, core::ptr::null(), core::ptr::null(), 0, 0, &mut t) }, ERR_INVALID_ARG);
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &good.view(), core::ptr::null(), 0, 0, core::ptr::null_mut()) }, ERR_INVALID_ARG);
    assert_eq!(submitted(), 0, "no refused recording reached the kernel");

    // The device still accepts a valid recording.
    assert_eq!(try_commit(dev, q, &good.view(), 0), OK);
    let mut t2 = PLJ110NmFenceToken::default();
    assert_eq!(unsafe { plj110nm_batch_commit_recorded(dev, q, &good.view(), core::ptr::null(), 0, 0, &mut t2) }, OK);
    assert_eq!(unsafe { plj110nm_fence_wait(dev, t2, 0) }, OK);
    assert_eq!(submitted(), 2, "valid recordings reach the GPU");
    unsafe { plj110nm_device_close(dev) };
}

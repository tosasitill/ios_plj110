// SPDX-License-Identifier: MIT
//! CSF instruction builder for Mali v14 user streams.
//!
//! Every instruction is packed by the generated `mali_v14` packers (genxml v14.xml), so field
//! positions are not hand-coded here. The register / scoreboard conventions follow PanVK's CSF
//! backend (`panvk_cs_*` / `cs_builder.h`):
//! - staging registers 0..65 belong to RUN_COMPUTE / RUN_IDVS2 / RUN_FRAGMENT2,
//! - scratch registers start at 66 (`PANVK_CS_REG_SCRATCH_START`),
//! - scoreboard slots: 0 = LS / immediate flush, 1 = deferred sync, 2 = deferred flush,
//!   3.. = iterator (endpoint) slots; this emitter uses only SB_ITER(0) as endpoint.
//!
//! The kernel wraps each user stream and owns registers `cs_registers - 4 .. cs_registers`; this
//! builder never touches registers above [`SCRATCH_END`].

use crate::mali_v14::enums::*;
use crate::mali_v14::*;
use crate::PlanError;

pub const SCRATCH: u32 = 66;
pub const SCRATCH_END: u32 = 88;

pub const SB_LS: u32 = 0;
pub const SB_IMM_FLUSH: u32 = 0;
pub const SB_DEFERRED_SYNC: u32 = 1;
pub const SB_DEFERRED_FLUSH: u32 = 2;
pub const SB_ITER_START: u32 = 3;
pub const SB_ITER_COUNT: u32 = 5;
pub const SB_ITER0: u32 = SB_ITER_START;
pub const SB_MASK_ITER0: u32 = 1 << SB_ITER0;
pub const SB_MASK_ALL_ITERS: u32 = ((1 << SB_ITER_COUNT) - 1) << SB_ITER_START;

fn w2(r: Result<[u32; 2], PackError>) -> Result<u64, PlanError> {
    let a = r.map_err(|e| PlanError::InvalidArgument(e.field))?;
    Ok(u64::from(a[0]) | (u64::from(a[1]) << 32))
}

/// Growable CSF stream for one subqueue.
#[derive(Clone, Debug)]
pub struct Cs {
    pub words: Vec<u64>,
    /// Conservative bitmask of scoreboard slots that may have pending work since the last WAIT.
    pending_sb: u32,
}

impl Default for Cs {
    fn default() -> Self {
        Self { words: Vec::new(), pending_sb: 0xff }
    }
}

impl Cs {
    pub fn new() -> Self {
        Self::default()
    }
    pub fn from_vec(mut words: Vec<u64>, min_cap: usize) -> Self {
        words.clear();
        if words.capacity() < min_cap {
            words.reserve(min_cap);
        }
        Self { words, pending_sb: 0xff }
    }
    pub fn with_capacity(words: usize) -> Self {
        Self { words: Vec::with_capacity(words), pending_sb: 0xff }
    }
    pub fn len_bytes(&self) -> usize {
        self.words.len() * 8
    }
    pub fn is_empty(&self) -> bool {
        self.words.is_empty()
    }
    pub fn into_words(self) -> Vec<u64> {
        self.words
    }
    fn push(&mut self, w: Result<u64, PlanError>) -> Result<(), PlanError> {
        self.words.push(w?);
        Ok(())
    }
    fn reg(r: u32) -> Result<u32, PlanError> {
        if r >= SCRATCH_END {
            return Err(PlanError::InvalidArgument("CS register outside the user range"));
        }
        Ok(r)
    }

    pub fn nop(&mut self) -> Result<(), PlanError> {
        self.push(w2(CSNOP::default().pack()))
    }
    /// Patch a reserved NOP to conditionally skip to the end of the current stream.
    pub fn skip_if_nonzero(&mut self, at: usize, reg: u32) -> Result<(), PlanError> {
        let offset = i32::try_from(self.words.len() - at - 1)
            .map_err(|_| PlanError::InvalidArgument("CS branch offset"))?;
        self.words[at] = w2(CSBRANCH {
            offset,
            condition: cs_condition::NEQUAL,
            value: Self::reg(reg)?,
            ..Default::default()
        }.pack())?;
        // Conservative at control-flow join: either branch could leave slots pending.
        self.pending_sb = 0xff;
        Ok(())
    }
    pub fn move48(&mut self, reg: u32, v: u64) -> Result<(), PlanError> {
        let r = Self::reg(reg)?;
        if v >> 48 != 0 {
            return Err(PlanError::InvalidArgument("immediate"));
        }
        self.words.push(crate::csf::move48(u64::from(r), v));
        Ok(())
    }
    #[inline]
    pub fn move32(&mut self, reg: u32, v: u32) -> Result<(), PlanError> {
        let r = Self::reg(reg)?;
        self.words.push(crate::csf::move32(u64::from(r), u64::from(v)));
        Ok(())
    }
    /// cs_move64_to: one MOVE48 when the value fits 48 bits, else two MOVE32.
    #[inline]
    pub fn move64(&mut self, reg: u32, v: u64) -> Result<(), PlanError> {
        if v >> 48 == 0 {
            self.move48(reg, v)
        } else {
            self.move32(reg, v as u32)?;
            self.move32(reg + 1, (v >> 32) as u32)
        }
    }
    pub fn wait(&mut self, mask: u32) -> Result<(), PlanError> {
        let needed = mask & self.pending_sb;
        if needed == 0 {
            return Ok(());
        }
        self.pending_sb &= !mask;
        self.push(w2(CSWAIT { wait_mask: needed, ..Default::default() }.pack()))
    }
    pub fn req_resource(&mut self, compute: bool, fragment: bool, tiler: bool, idvs: bool) -> Result<(), PlanError> {
        self.push(w2(CSREQRESOURCE { compute, fragment, tiler, idvs, ..Default::default() }.pack()))
    }
    /// REQ_RESOURCE with the RTU reserved (CS RT Resources bit): ray-query /
    /// intersection dispatches on Mali-G1 Ultra. See crate::ray / docs/ray-tracing-rtu.md.
    pub fn req_resource_rt(&mut self, compute: bool, fragment: bool) -> Result<(), PlanError> {
        self.push(w2(CSREQRESOURCE { compute, fragment, rt: true, ..Default::default() }.pack()))
    }
    pub fn set_state_imm32(&mut self, state: u32, value: u32) -> Result<(), PlanError> {
        self.push(w2(CSSETSTATEIMM32 { state, value, ..Default::default() }.pack()))
    }
    /// PanVK init_subqueue scoreboard setup: endpoint = SB_ITER(0), other = LS, deferred = 1.
    pub fn init_scoreboards(&mut self) -> Result<(), PlanError> {
        self.set_state_imm32(cs_set_state_type::SB_SEL_ENDPOINT, SB_ITER0)?;
        self.set_state_imm32(cs_set_state_type::SB_SEL_OTHER, SB_LS)?;
        self.set_state_imm32(cs_set_state_type::SB_SEL_DEFERRED, SB_DEFERRED_SYNC)?;
        self.set_state_imm32(cs_set_state_type::SB_MASK_WAIT, SB_MASK_ITER0)?;
        self.set_state_imm32(cs_set_state_type::SB_MASK_STREAM, SB_MASK_ALL_ITERS & !SB_MASK_ITER0)
    }
    pub fn heap_set(&mut self, addr_reg: u32) -> Result<(), PlanError> {
        self.push(w2(CSHEAPSET { address: Self::reg(addr_reg)?, ..Default::default() }.pack()))
    }
    pub fn heap_operation(&mut self, operation: u32, wait_mask: u32, signal_slot: u32) -> Result<(), PlanError> {
        self.pending_sb &= !wait_mask;
        if signal_slot < 8 {
            self.pending_sb |= 1 << signal_slot;
        }
        self.push(w2(CSHEAPOPERATION { operation, wait_mask, signal_slot, ..Default::default() }.pack()))
    }
    pub fn run_compute(&mut self, task_increment: u32, task_axis: u32) -> Result<(), PlanError> {
        self.pending_sb |= SB_MASK_ITER0;
        self.push(w2(CSRUNCOMPUTE { task_increment, task_axis, ..Default::default() }.pack()))
    }
    pub fn run_compute_indirect(&mut self, workgroups_per_task: u32) -> Result<(), PlanError> {
        self.pending_sb |= SB_MASK_ITER0;
        self.push(w2(CSRUNCOMPUTEINDIRECT { workgroups_per_task, ..Default::default() }.pack()))
    }
    pub fn run_idvs2(&mut self, flags_override: u32) -> Result<(), PlanError> {
        self.pending_sb |= SB_MASK_ITER0;
        self.push(w2(CSRUNIDVS2 {
            flags_override,
            malloc_enable: cs_memory_allocation_enable::MALLOC,
            vertex_shading_mode: idvs_shading_mode::EARLY,
            ..Default::default()
        }
        .pack()))
    }
    pub fn run_fragment2(&mut self, tile_order: u32) -> Result<(), PlanError> {
        self.pending_sb |= SB_MASK_ITER0;
        self.push(w2(CSRUNFRAGMENT2 { enable_tem: false, tile_order, ..Default::default() }.pack()))
    }
    pub fn finish_tiling(&mut self) -> Result<(), PlanError> {
        self.pending_sb |= SB_MASK_ITER0;
        self.push(w2(CSFINISHTILING::default().pack()))
    }
    pub fn finish_fragment(&mut self, last_heap_chunk: u32, first_heap_chunk: u32, wait_mask: u32, signal_slot: u32) -> Result<(), PlanError> {
        self.pending_sb &= !wait_mask;
        if signal_slot < 8 {
            self.pending_sb |= 1 << signal_slot;
        }
        self.push(w2(CSFINISHFRAGMENT {
            increment_fragment_completed: true,
            wait_mask,
            last_heap_chunk: Self::reg(last_heap_chunk)?,
            first_heap_chunk: Self::reg(first_heap_chunk)?,
            signal_slot,
            ..Default::default()
        }
        .pack()))
    }
    pub fn flush_cache2(&mut self, l2: u32, lsc: u32, other: u32, flush_id_reg: u32, wait_mask: u32, signal_slot: u32) -> Result<(), PlanError> {
        self.pending_sb &= !wait_mask;
        if signal_slot < 8 {
            self.pending_sb |= 1 << signal_slot;
        }
        self.push(w2(CSFLUSHCACHE2 {
            l2_flush_mode: l2,
            lsc_flush_mode: lsc,
            other_flush_mode: other,
            latest_flush_id: Self::reg(flush_id_reg)?,
            wait_mask,
            signal_slot,
            ..Default::default()
        }
        .pack()))
    }
    pub fn sync_add64(&mut self, addr_reg: u32, data_reg: u32, wait_mask: u32, signal_slot: u32) -> Result<(), PlanError> {
        self.pending_sb &= !wait_mask;
        if signal_slot < 8 {
            self.pending_sb |= 1 << signal_slot;
        }
        self.push(w2(CSSYNCADD64 {
            error_propagate: true,
            scope: cs_sync_scope::CSG,
            wait_mask,
            data: Self::reg(data_reg)?,
            address: Self::reg(addr_reg)?,
            signal_slot,
            ..Default::default()
        }
        .pack()))
    }
    pub fn sync_wait64(&mut self, condition: u32, addr_reg: u32, data_reg: u32) -> Result<(), PlanError> {
        self.push(w2(CSSYNCWAIT64 { error_reject: false, condition, data: Self::reg(data_reg)?, address: Self::reg(addr_reg)?, ..Default::default() }.pack()))
    }
    /// STORE_STATE TIMESTAMP: the Mali system timestamp (arch-timer ticks at the caps
    /// timestamp_frequency) written as one u64 to the address in `addr_reg`. `wait_mask` is the
    /// scoreboard mask the store waits for first (all iterators for a barrier sample, 0 for a
    /// pipelined one); completion signals SB_LS like LOAD/STORE_MULTIPLE, so a following
    /// WAIT(SB_LS) makes the value visible to later stream work. PanVK's cmd_write_timestamp
    /// emits the same instruction (cs_store_state MALI_CS_STATE_TIMESTAMP).
    pub fn store_state_timestamp(&mut self, addr_reg: u32, wait_mask: u32) -> Result<(), PlanError> {
        self.pending_sb &= !wait_mask;
        self.pending_sb |= 1 << SB_LS;
        self.push(w2(CSSTORESTATE {
            offset: 0,
            wait_mask,
            state: cs_state::TIMESTAMP,
            address: Self::reg(addr_reg)?,
            signal_slot: SB_LS,
            defer_mode: 0,
            ..Default::default()
        }
        .pack()))
    }
    /// One counter timestamp sample at `va`: STORE_STATE TIMESTAMP plus a wait on its SB_LS
    /// completion, so the stored value is visible to later work on this stream (and, after the
    /// caller's cache flush, to the CPU). A barrier sample first waits every iterator job of
    /// this stream; a non-barrier sample is taken when the command stream reaches it.
    pub fn timestamp_at(&mut self, va: u64, barrier: bool) -> Result<(), PlanError> {
        let addr = SCRATCH + 16;
        self.move48(addr, va)?;
        self.store_state_timestamp(addr, if barrier { SB_MASK_ALL_ITERS } else { 0 })?;
        self.wait(1 << SB_LS)
    }
    pub fn load_multiple(&mut self, base_reg: u32, mask: u32, addr_reg: u32, offset: i32) -> Result<(), PlanError> {
        self.pending_sb |= 1 << SB_LS;
        self.push(w2(CSLOADMULTIPLE { offset, mask, address: Self::reg(addr_reg)?, base_register: Self::reg(base_reg)?, ..Default::default() }.pack()))
    }
    pub fn store_multiple(&mut self, base_reg: u32, mask: u32, addr_reg: u32, offset: i32) -> Result<(), PlanError> {
        self.pending_sb |= 1 << SB_LS;
        self.push(w2(CSSTOREMULTIPLE { offset, mask, address: Self::reg(addr_reg)?, base_register: Self::reg(base_reg)?, ..Default::default() }.pack()))
    }

    // ---- composite sequences (PanVK equivalents)

    /// cs_flush_caches(L2 clean, LSC clean, other none) + wait, as PanVK does before a
    /// cross-subqueue signal so the other stream sees every write.
    pub fn flush_all(&mut self) -> Result<(), PlanError> {
        self.flush_all_wait(0)
    }
    /// Like [`Self::flush_all`], waiting on `wait_mask` in `FLUSH_CACHE2` directly to avoid a
    /// preceding standalone `WAIT`.
    pub fn flush_all_wait(&mut self, wait_mask: u32) -> Result<(), PlanError> {
        let flush_id = SCRATCH + 20;
        self.move32(flush_id, 0)?;
        self.flush_cache2(cs_flush_mode::CLEAN, cs_flush_mode::CLEAN, cs_other_flush_mode::NONE, flush_id, wait_mask, SB_IMM_FLUSH)?;
        self.wait(1 << SB_IMM_FLUSH)
    }
    /// Clean only LSC into the GPU-coherent L2 cache (L2 none, LSC clean, other none) + wait.
    /// Used for intra-submission producer->consumer handoffs (VT->FRAG, Compute->Render, intermediate
    /// render passes) where the consumer runs on the same GPU and reads through L2, avoiding full L2
    /// writebacks to DRAM until the final submission flush.
    pub fn flush_lsc(&mut self) -> Result<(), PlanError> {
        self.flush_lsc_wait(0)
    }
    /// Like [`Self::flush_lsc`], waiting on `wait_mask` in `FLUSH_CACHE2` directly.
    pub fn flush_lsc_wait(&mut self, wait_mask: u32) -> Result<(), PlanError> {
        let flush_id = SCRATCH + 20;
        self.move32(flush_id, 0)?;
        self.flush_cache2(cs_flush_mode::NONE, cs_flush_mode::CLEAN, cs_other_flush_mode::NONE, flush_id, wait_mask, SB_IMM_FLUSH)?;
        self.wait(1 << SB_IMM_FLUSH)
    }
    /// Clean and invalidate L2, LSC and the other caches: the FLUSH_CACHE2 panthor's queue_run_job puts in front
    /// of every job, which PanVK streams rely on. 515 (r2023): our vertex/tiler stream started without it.
    pub fn clean_invalidate_all(&mut self) -> Result<(), PlanError> {
        let flush_id = SCRATCH + 20;
        self.move32(flush_id, 0)?;
        self.flush_cache2(cs_flush_mode::CLEAN_AND_INVALIDATE, cs_flush_mode::CLEAN_AND_INVALIDATE, cs_other_flush_mode::INVALIDATE, flush_id, 0, SB_IMM_FLUSH)?;
        self.wait(1 << SB_IMM_FLUSH)
    }
    /// Invalidate the texture / other caches and the LSC after waiting on a producer stream.
    /// L2 mode is NONE: a clean neither drops stale L2 lines nor adds visibility
    /// (the producer's flush_all already cleaned its writes, and L2 is the
    /// coherent point the consumer reads through), so cleaning L2 again on
    /// every pass boundary only re-walks dirty lines the previous flush just
    /// wrote back. The read-side invalidation that matters is LSC + other.
    pub fn invalidate_all(&mut self) -> Result<(), PlanError> {
        let flush_id = SCRATCH + 20;
        self.move32(flush_id, 0)?;
        self.flush_cache2(cs_flush_mode::NONE, cs_flush_mode::CLEAN_AND_INVALIDATE, cs_other_flush_mode::INVALIDATE, flush_id, 0, SB_IMM_FLUSH)?;
        self.wait(1 << SB_IMM_FLUSH)
    }
    /// `*sync += 1` once every iterator job of this stream completed (cs_sync64_add with
    /// cs_defer(SB_WAIT_ITER(ALL), DEFERRED_SYNC)), then wait for the deferred slot.
    pub fn signal_counter(&mut self, sync_va: u64) -> Result<(), PlanError> {
        let (a, d) = (SCRATCH + 16, SCRATCH + 18);
        self.move48(a, sync_va)?;
        self.move48(d, 1)?;
        self.sync_add64(a, d, SB_MASK_ALL_ITERS, SB_DEFERRED_SYNC)?;
        self.wait(1 << SB_DEFERRED_SYNC)
    }
    /// Block until `*sync >= value` (cs_sync64_wait GREATER value-1).
    pub fn wait_counter(&mut self, sync_va: u64, value: u64) -> Result<(), PlanError> {
        if value == 0 {
            return Ok(());
        }
        let (a, d) = (SCRATCH + 16, SCRATCH + 18);
        self.move48(a, sync_va)?;
        self.move48(d, value - 1)?;
        self.sync_wait64(cs_condition::GREATER, a, d)
    }

    pub fn write_le(&self, out: &mut [u8]) -> usize {
        let n = (self.words.len() * 8).min(out.len() / 8 * 8);
        #[cfg(target_endian = "little")]
        // SAFETY: n <= words byte length and n <= out.len(); the ranges do not overlap
        // (out is the ring/window mapping, words are heap-owned).
        unsafe {
            core::ptr::copy_nonoverlapping(self.words.as_ptr().cast::<u8>(), out.as_mut_ptr(), n);
        }
        #[cfg(not(target_endian = "little"))]
        for (i, w) in self.words.iter().take(n / 8).enumerate() {
            out[i * 8..i * 8 + 8].copy_from_slice(&w.to_le_bytes());
        }
        n
    }
}

/// Decoded opcode (bits 56..63) of a CS word.
pub fn opcode(w: u64) -> u32 {
    (w >> 56) as u32
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn golden_words_match_kernel_encoder() {
        let mut c = Cs::new();
        c.move48(1, 0x1234_5678_9abc).unwrap();
        c.move32(2, 0xdead_beef).unwrap();
        c.wait(0xff).unwrap();
        c.nop().unwrap();
        assert_eq!(c.words[0], crate::csf::move48(1, 0x1234_5678_9abc));
        assert_eq!(c.words[1], crate::csf::move32(2, 0xdead_beef));
        assert_eq!(c.words[2], crate::csf::wait(0xff));
        assert_eq!(c.words[3], crate::csf::nop());
    }

    #[test]
    fn store_state_timestamp_word() {
        let mut c = Cs::new();
        c.store_state_timestamp(SCRATCH + 16, SB_MASK_ALL_ITERS).unwrap();
        let w = c.words[0];
        assert_eq!(opcode(w), cs_opcode::STORE_STATE);
        assert_eq!(w & 0xffff, 0, "offset");
        assert_eq!((w >> 16) & 0xffff, u64::from(SB_MASK_ALL_ITERS), "wait mask");
        assert_eq!((w >> 32) & 0xff, u64::from(cs_state::TIMESTAMP), "state");
        assert_eq!((w >> 40) & 0xff, u64::from(SCRATCH + 16), "address register");
        assert_eq!((w >> 48) & 0xf, u64::from(SB_LS), "signal slot");
        // The store is pending on SB_LS until waited.
        c.wait(1 << SB_LS).unwrap();
        assert_eq!(opcode(c.words[1]), cs_opcode::WAIT);
    }

    #[test]
    fn golden_words_hand_checked() {
        let mut c = Cs::new();
        c.run_compute(4, task_axis::Y).unwrap();
        c.req_resource(true, false, false, false).unwrap();
        c.set_state_imm32(cs_set_state_type::SB_SEL_ENDPOINT, 3).unwrap();
        c.finish_tiling().unwrap();
        c.run_fragment2(tile_render_order::Z_ORDER).unwrap();
        c.run_idvs2(0x30).unwrap();
        c.heap_set(SCRATCH).unwrap();
        for w in &c.words {
            assert_ne!(*w, 0);
        }
        assert_eq!(opcode(c.words[0]), cs_opcode::RUN_COMPUTE);
        assert_eq!(opcode(c.words[1]), cs_opcode::REQ_RESOURCE);
        assert_eq!(c.words[1] & 1, 1, "compute resource bit");
        assert_eq!(opcode(c.words[2]), cs_opcode::SET_STATE_IMM32);
        assert_eq!(c.words[2] & 0xffff_ffff, 3);
        assert_eq!(c.words[3], u64::from(cs_opcode::FINISH_TILING) << 56);
        assert_eq!(opcode(c.words[4]), cs_opcode::RUN_FRAGMENT2);
        assert_eq!(opcode(c.words[5]), cs_opcode::RUN_IDVS2);
        assert_eq!(c.words[5] & 0xffff_ffff, 0x30, "flags override in the low word");
        assert_eq!(opcode(c.words[6]), cs_opcode::HEAP_SET);
    }

    #[test]
    fn move64_splits_wide_values_and_registers_are_bounded() {
        let mut c = Cs::new();
        c.move64(SCRATCH, 0x0100_0000_0000_1000).unwrap();
        assert_eq!(c.words.len(), 2);
        assert_eq!(c.words[0], crate::csf::move32(SCRATCH as u64, 0x1000));
        assert_eq!(c.words[1], crate::csf::move32(SCRATCH as u64 + 1, 0x0100_0000));
        assert!(c.move48(SCRATCH_END, 0).is_err());
        assert!(c.move48(0, 1 << 48).is_err());
    }

    #[test]
    fn invalidate_all_skips_redundant_l2_clean() {
        let mut c = Cs::new();
        c.invalidate_all().unwrap();
        let flush = c.words.iter().copied().find(|&w| opcode(w) == cs_opcode::FLUSH_CACHE2).unwrap();
        // Low nibbles: L2 mode, LSC mode, other mode.
        assert_eq!(flush & 0xfff, 0x230, "L2 none, LSC clean+invalidate, other invalidate");
        let mut f = Cs::new();
        f.flush_all().unwrap();
        let flush = f.words.iter().copied().find(|&w| opcode(w) == cs_opcode::FLUSH_CACHE2).unwrap();
        assert_eq!(flush & 0xfff, 0x011, "producer flush still cleans L2 and LSC");
        let mut lsc = Cs::new();
        lsc.flush_lsc().unwrap();
        let flush = lsc.words.iter().copied().find(|&w| opcode(w) == cs_opcode::FLUSH_CACHE2).unwrap();
        assert_eq!(flush & 0xfff, 0x010, "intra-GPU flush cleans LSC to L2 without flushing L2 to DRAM");

        let mut w = Cs::new();
        w.wait(1 << SB_LS).unwrap();
        let n1 = w.words.len();
        w.wait(1 << SB_LS).unwrap();
        assert_eq!(w.words.len(), n1, "duplicate WAIT on clean scoreboard slot is elided");
        w.store_multiple(0, 1, 2, 0).unwrap();
        w.wait(1 << SB_LS).unwrap();
        assert_eq!(w.words.len(), n1 + 2, "WAIT emitted again after store_multiple dirties SB_LS");
    }

    #[test]
    fn counters() {
        let mut c = Cs::new();
        c.wait_counter(0x1000, 0).unwrap();
        assert!(c.is_empty());
        c.wait_counter(0x1000, 3).unwrap();
        assert_eq!(opcode(*c.words.last().unwrap()), cs_opcode::SYNC_WAIT64);
        assert_eq!(c.words[1], crate::csf::move48(u64::from(SCRATCH + 18), 2));
        c.signal_counter(0x1000).unwrap();
        assert!(c.words.iter().any(|w| opcode(*w) == cs_opcode::SYNC_ADD64));
    }
}

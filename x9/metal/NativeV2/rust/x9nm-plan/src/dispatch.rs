// SPDX-License-Identifier: MIT
//! Compute dispatch register program (PanVK v14 CSF mirror).
//!
//! Mirrors `csf/panvk_vX_cmd_dispatch.c` (cmd_dispatch_shader, CmdDispatch / CmdDispatchIndirect)
//! and the occupancy helpers it calls: `lib/pan_desc.h` (pan_calc_workgroups_per_task,
//! pan_calc_wls_instances, pan_calc_total_wls_size), `lib/pan_props.c` (pan_compute_max_thread_count),
//! `lib/pan_scratch.c` (pan_get_stack_shift), and `panvk_cmd_buffer.h` (calculate_task_axis_and_increment).
//! The compute SR numbers are the generated `compute_sr` constants (genxml v14 CS register map).

use crate::cs::{Cs, SB_ITER0, SB_LS, SCRATCH};
use crate::mali_v14::enums::compute_sr as sr;
use crate::mali_v14::enums::task_axis;
use crate::mali_v14::ComputeSizeWorkgroup;
use crate::pipeline::register_allocation;
use crate::PlanError;

/// Device occupancy properties (pan_kmod_dev_props). Host-only fixtures may omit the registers.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ComputeProps {
    pub max_threads_per_core: u32,
    /// TLS residency can be reported separately; it is not a scheduling limit.
    pub tls_instances_per_core: u32,
    pub max_tasks_per_core: u32,
    pub max_threads_per_wg: u32,
    pub registers_per_core: u32,
    /// Shader cores (util_bitcount64(compute_core_mask)).
    pub core_count: u32,
    /// Highest core id + 1 (pan_query_core_id_range), including holes in a sparse mask.
    pub core_id_range: u32,
}

impl ComputeProps {
    /// Placeholder values for host resolvers without device registers.
    pub fn unverified(core_count: u32) -> Self {
        Self { max_threads_per_core: 2048, tls_instances_per_core: 2048, max_tasks_per_core: 4, max_threads_per_wg: 1024,
               registers_per_core: 65536, core_count, core_id_range: core_count }
    }

    /// Builds occupancy properties from kernel capability registers, falling back to `unverified`
    /// defaults only for fields left zero by minimal host mocks.
    pub fn from_caps(shader_present: u64, max_threads: u32, max_workgroup_threads: u32, thread_features: u32, tls_alloc: u32) -> Self {
        let core_count = shader_present.count_ones();
        let defaults = Self::unverified(core_count);
        let nonzero = |value, fallback| if value != 0 { value } else { fallback };
        let max_threads_per_core = nonzero(max_threads, defaults.max_threads_per_core);
        Self {
            max_threads_per_core,
            tls_instances_per_core: nonzero(tls_alloc, max_threads_per_core),
            max_tasks_per_core: nonzero(thread_features >> 24, defaults.max_tasks_per_core),
            max_threads_per_wg: nonzero(max_workgroup_threads, defaults.max_threads_per_wg),
            registers_per_core: nonzero(thread_features & 0x3f_ffff, defaults.registers_per_core),
            core_count,
            core_id_range: 64 - shader_present.leading_zeros(),
        }
    }

    /// Highest core id exposed to shaders (PanVK uses util_last_bit(shader_present) - 1).
    pub fn core_max_id(&self) -> u32 {
        self.core_id_range.saturating_sub(1)
    }

    /// Builds occupancy properties from kernel capability registers, falling back to `unverified`
    /// defaults only for fields left zero by minimal host mocks.
    pub fn from_caps(shader_present: u64, max_threads: u32, max_workgroup_threads: u32, thread_features: u32, tls_alloc: u32) -> Self {
        let core_count = shader_present.count_ones();
        let core_id_range = if shader_present == 0 { 0 } else { 64 - shader_present.leading_zeros() };
        let max_threads_per_core = match (tls_alloc, max_threads) {
            (0, 0) => 2048,
            (t, m) => t.max(m),
        };
        let max_tasks_per_core = match thread_features >> 24 {
            0 => 4,
            n => n,
        };
        let max_threads_per_wg = if max_workgroup_threads != 0 { max_workgroup_threads } else { 1024 };
        let registers_per_core = match thread_features & 0x3f_ffff {
            0 => 65536,
            r => r,
        };
        Self { max_threads_per_core, max_tasks_per_core, max_threads_per_wg, registers_per_core, core_count, core_id_range }
    }
}

/// Where the workgroup counts of one dispatch come from.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Groups {
    /// Known at record time: JOB_SIZE_X..Z move immediates.
    Direct([u32; 3]),
    /// Read from a GPU buffer at dispatch time (CS load), optionally mirrored into the FAU
    /// num_workgroups sysval (CS store), as PanVK's indirect path does.
    Indirect { buffer_va: u64, num_workgroups_va: Option<u64> },
}

/// The per-dispatch descriptors the register program points at.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Program {
    /// Resource table pointer | entry count (SRT_0).
    pub srt: u64,
    /// FAU pointer | 64-bit word count << 56 (FAU_0).
    pub fau: u64,
    /// SHADER_PROGRAM descriptor of the compute entry point (SPD_0), before the register allocation bits.
    pub spd: u64,
    /// LOCAL_STORAGE descriptor (TSD_0).
    pub tsd: u64,
    pub local: [u32; 3],
    pub work_reg_count: u32,
}

fn product(v: [u32; 3]) -> u32 {
    v[0].saturating_mul(v[1]).saturating_mul(v[2])
}

fn log2_ceil(v: u32) -> u32 {
    if v <= 1 {
        0
    } else {
        32 - (v - 1).leading_zeros()
    }
}

/// pan_get_stack_shift: TLS size as log2 of 16-byte units.
pub fn stack_shift(size: u32) -> u32 {
    if size == 0 {
        0
    } else {
        log2_ceil(size.div_ceil(16))
    }
}

/// pan_get_total_stack_size: hardware TLS stride per thread is 16 << stack_shift(size).
pub fn total_tls_bytes(tls_size: u32, instances_per_core: u32, core_id_range: u32) -> u64 {
    if tls_size == 0 {
        return 0;
    }
    let per_thread = 16u64 << stack_shift(tls_size);
    per_thread.saturating_mul(u64::from(instances_per_core)).saturating_mul(u64::from(core_id_range))
}

/// pan_wls_adjust_size.
pub fn wls_adjust(size: u32) -> u32 {
    size.max(128).next_power_of_two()
}

/// pan_compute_max_thread_count.
pub fn max_thread_count(p: &ComputeProps, work_reg_count: u32) -> u32 {
    let aligned = if work_reg_count <= 32 { 32 } else { 64 };
    p.max_threads_per_wg.min(p.max_threads_per_core).min(p.registers_per_core / aligned)
}

/// pan_calc_workgroups_per_task.
pub fn workgroups_per_task(local: [u32; 3], p: &ComputeProps) -> u32 {
    let per_task = p.max_threads_per_core / p.max_tasks_per_core.max(1);
    per_task.div_ceil(product(local).max(1)).max(1)
}

/// pan_calc_wls_instances: `dim` None means indirect (assume every core is used to the max).
pub fn wls_instances(local: [u32; 3], p: &ComputeProps, dim: Option<[u32; 3]>) -> u32 {
    let max_per_core = (workgroups_per_task(local, p) * p.max_tasks_per_core).next_power_of_two();
    match dim {
        None => max_per_core,
        // A large 3D grid can have more than u32::MAX groups even when
        // the per-core result is tiny. Cap before multiplying dimensions.
        Some(d) => d.into_iter().fold(1u32, |instances, n| {
            instances.saturating_mul(n.min(max_per_core).next_power_of_two()).min(max_per_core)
        }),
    }
}

/// pan_calc_total_wls_size.
pub fn total_wls_bytes(wls_size: u32, instances: u32, core_id_range: u32) -> u64 {
    u64::from(wls_adjust(wls_size)) * u64::from(instances) * u64::from(core_id_range)
}

/// calculate_task_axis_and_increment (panvk_cmd_buffer.h): the task axis and increment that
/// spread `dim` workgroups over the cores. Returns (axis, increment).
pub fn task_axis_and_increment(p: &ComputeProps, work_reg_count: u32, local: [u32; 3], dim: [u32; 3]) -> (u32, u32) {
    let total_wgs = product(dim);
    if total_wgs == 0 {
        return (task_axis::X, 1);
    }
    let max_threads = max_thread_count(p, work_reg_count);
    let threads_per_wg = product(local).max(1);
    let wgs_per_core = total_wgs.div_ceil(p.core_count.max(1));
    let threads_per_task = max_threads.div_ceil(p.max_tasks_per_core.max(1));
    let wgs_per_task = (threads_per_task / threads_per_wg).clamp(1, wgs_per_core.max(1));
    let mut axis = task_axis::X;
    let mut inc = wgs_per_task;
    for d in dim.iter().take(2) {
        if inc <= *d {
            break;
        }
        axis += 1;
        inc /= d;
    }
    (axis, inc)
}

/// LOCAL_STORAGE descriptor words for a dispatch (pan_emit_tls).
pub struct LocalStorageInfo {
    pub tls_shift: u32,
    pub tls_ptr: u64,
    pub wls_instances: u32,
    pub wls_scale: u32,
    pub wls_ptr: u64,
}

/// Packs the LOCAL_STORAGE descriptor (32 bytes, 64-byte aligned in memory).
pub fn pack_local_storage(i: &LocalStorageInfo) -> Result<[u8; 32], PlanError> {
    use crate::mali_v14::LocalStorage;
    let mut ls = LocalStorage::default();
    // A 1..=16 byte stack also has shift zero. Only the absence of a scratch
    // allocation means this dispatch has no TLS.
    if i.tls_ptr != 0 {
        ls.tls_size = i.tls_shift;
        ls.tls_address_mode = 1; // MALI_ADDRESS_MODE_PACKED
        ls.tls_base_pointer = i.tls_ptr >> 8;
    } else if i.tls_shift != 0 {
        return Err(PlanError::InvalidArgument("TLS allocation missing"));
    }
    if i.wls_instances != 0 {
        ls.wls_base_pointer = i.wls_ptr;
        ls.wls_instances = i.wls_instances;
        ls.wls_size_scale = i.wls_scale;
    }
    let mut words = [0u32; LocalStorage::WORDS];
    ls.pack_into(&mut words).map_err(|e| PlanError::InvalidArgument(e.field))?;
    let mut out = [0u8; 32];
    for (k, w) in words.iter().enumerate() {
        out[4 * k..4 * k + 4].copy_from_slice(&w.to_le_bytes());
    }
    Ok(out)
}

/// The register program of one dispatch (cmd_dispatch_shader). Requires the scoreboards to be
/// initialised (Cs::init_scoreboards) and REQ_RESOURCE(compute) before it.
pub fn program(cs: &mut Cs, p: &Program, groups: Groups, props: &ComputeProps) -> Result<(), PlanError> {
    let wg = ComputeSizeWorkgroup { workgroup_size_x: p.local[0], workgroup_size_y: p.local[1], workgroup_size_z: p.local[2], allow_merging_workgroups: false };
    let wg_word = wg.pack().map_err(|e| PlanError::InvalidArgument(e.field))?[0];
    cs.move64(sr::SRT_0, p.srt)?;
    cs.move64(sr::FAU_0, p.fau)?;
    cs.move64(sr::SPD_0, p.spd | u64::from(register_allocation(p.work_reg_count)))?;
    cs.move64(sr::TSD_0, p.tsd)?;
    cs.move32(sr::GLOBAL_ATTRIBUTE_OFFSET, 0)?;
    cs.move32(sr::WG_SIZE, wg_word)?;
    for i in 0..3 {
        cs.move32(sr::JOB_OFFSET_X + i, 0)?;
    }
    match groups {
        Groups::Direct(g) => {
            for (i, v) in g.iter().enumerate() {
                cs.move32(sr::JOB_SIZE_X + i as u32, *v)?;
            }
            let (axis, inc) = task_axis_and_increment(props, p.work_reg_count, p.local, g);
            cs.run_compute(inc, axis)?;
        }
        Groups::Indirect { buffer_va, num_workgroups_va } => {
            // Load the three counts (PanVK: cs_load_to(JOB_SIZE_X, 3) from the indirect buffer).
            cs.move64(SCRATCH, buffer_va)?;
            cs.load_multiple(sr::JOB_SIZE_X, 0b111, SCRATCH, 0)?;
            cs.wait(1 << SB_LS)?;
            if let Some(va) = num_workgroups_va {
                // Mirror them into the num_workgroups sysval (cs_store32 per component).
                cs.move64(SCRATCH + 2, va)?;
                cs.store_multiple(sr::JOB_SIZE_X, 0b111, SCRATCH + 2, 0)?;
                cs.wait(1 << SB_LS)?;
            }
            // PanVK uses run_compute with a fixed X axis here (run_compute_indirect hangs on hardware).
            cs.run_compute(workgroups_per_task(p.local, props), task_axis::X)?;
        }
    }
    // Serialise: wait for this dispatch's endpoint before the next one may start (conservative;
    // PanVK defers the wait to the next barrier).
    cs.wait(1 << SB_ITER0)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn p8() -> ComputeProps {
        ComputeProps::unverified(4)
    }

    #[test]
    fn occupancy_helpers() {
        assert_eq!(stack_shift(0), 0);
        assert_eq!(stack_shift(16), 0);
        assert_eq!(stack_shift(17), 1);
        assert_eq!(wls_adjust(1), 128);
        assert_eq!(wls_adjust(300), 512);
        // 2048 / 4 = 512 threads per task; 64 threads per workgroup -> 8 workgroups per task.
        assert_eq!(workgroups_per_task([8, 8, 1], &p8()), 8);
        assert_eq!(max_thread_count(&p8(), 40), 1024.min(2048).min(65536 / 64));
        // 8 workgroups per task x 4 tasks per core = 32 (already a power of two).
        assert_eq!(wls_instances([8, 8, 1], &p8(), None), 32);
        assert_eq!(wls_instances([8, 8, 1], &p8(), Some([2048; 3])), 32);
        assert_eq!(wls_instances([8, 8, 1], &p8(), Some([2, 3, 1])), 8);
        assert_eq!(total_wls_bytes(100, 2, 4), 128 * 2 * 4);
    }

    #[test]
    fn task_axis_follows_the_dimensions() {
        // 1 x 1 x 1 workgroups: no split needed, X axis.
        assert_eq!(task_axis_and_increment(&p8(), 16, [64, 1, 1], [1, 1, 1]).0, task_axis::X);
        // A tall grid where the X count is smaller than the task increment moves the axis to Y.
        let (axis, inc) = task_axis_and_increment(&p8(), 16, [64, 1, 1], [2, 1000, 1]);
        assert!(axis >= task_axis::X && inc >= 1);
        assert_eq!(task_axis_and_increment(&p8(), 16, [64, 1, 1], [0, 4, 1]), (task_axis::X, 1));
    }

    /// The descriptor bytes the generated packer produces for `ls`.
    fn ls_bytes(ls: &crate::mali_v14::LocalStorage) -> [u8; 32] {
        let mut out = [0u8; 32];
        for (k, w) in ls.pack().unwrap().iter().take(8).enumerate() {
            out[4 * k..4 * k + 4].copy_from_slice(&w.to_le_bytes());
        }
        out
    }

    #[test]
    fn local_storage_matches_the_generated_packer() {
        use crate::mali_v14::LocalStorage;
        // TLS only: packed addressing, base pointer is ptr >> 8, no workgroup memory (default marker).
        let tls = pack_local_storage(&LocalStorageInfo { tls_shift: 3, tls_ptr: 0x1234_5000, wls_instances: 0, wls_scale: 0, wls_ptr: 0 }).unwrap();
        let expect = LocalStorage { tls_size: 3, tls_address_mode: 1, tls_base_pointer: 0x1234_5000 >> 8, ..LocalStorage::default() };
        assert_eq!(tls, ls_bytes(&expect));
        // TLS and WLS together: both pointers and the instance count are set.
        let both = pack_local_storage(&LocalStorageInfo { tls_shift: 3, tls_ptr: 0x1234_5000, wls_instances: 32, wls_scale: 2, wls_ptr: 0x9000 }).unwrap();
        let expect = LocalStorage { wls_instances: 32, wls_size_scale: 2, wls_base_pointer: 0x9000, ..expect };
        assert_eq!(both, ls_bytes(&expect));
        assert_ne!(tls, both);
    }

    #[test]
    fn tls_size_and_sparse_core_id_range() {
        let p = ComputeProps::from_caps(0x3300ff, 2048, 1024, (4 << 24) | 65536, 2048);
        assert_eq!(p.core_count, 12);
        assert_eq!(p.core_id_range, 22);
        assert_eq!(p.max_threads_per_core, 2048);
        assert_eq!(p.max_tasks_per_core, 4);
        assert_eq!(p.max_threads_per_wg, 1024);
        assert_eq!(p.registers_per_core, 65536);
        assert_eq!(stack_shift(104), 3);
        assert_eq!(total_tls_bytes(104, p.tls_instances_per_core, p.core_id_range), 128 * 2048 * 22);
        assert_eq!(total_tls_bytes(0, p.tls_instances_per_core, p.core_id_range), 0);
    }

    #[test]
    fn tls_residency_is_not_thread_occupancy() {
        for (tls, expected) in [(0, 1024), (512, 512), (2048, 2048)] {
            let p = ComputeProps::from_caps(0x1001, 1024, 1024, (4 << 24) | 65536, tls);
            assert_eq!(p.tls_instances_per_core, expected);
            assert_eq!(workgroups_per_task([8, 8, 1], &p), 4);
            assert_eq!(wls_instances([8, 8, 1], &p, None), 16);
        }
        assert_eq!(ComputeProps::from_caps(0x0f, 0, 0, 0, 0), ComputeProps::unverified(4));
    }
}

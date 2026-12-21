// SPDX-License-Identifier: MIT
//! Hardware ray tracing (RTU) planning for Mali-G1 Ultra (MT6993, gpu_id 0xe8800010).
//!
//! Evidence (see docs/ray-tracing-rtu.md): Mesa pan_model maps PAN_PROD_ID(14,8,0)
//! variant 4 to "Mali-G1-Ultra"; kbase defines GPU_FEATURES bit 2 as RAY_TRACING
//! (ray_intersection); CSF REQ_RESOURCE carries an `rt` bit (v14.xml "CS RT
//! Resources"); shader-core RT counters exist (RT_RAYS_STARTED / RT_RAY_BOX /
//! RT_RAY_TRI). The RTU lives inside the shader core: there is no separate MMIO
//! block in the MT6993 DT (only mali@48000000), so the driver path is
//! REQ_RESOURCE.rt + ray shader instructions + a BVH in GPU VA.
//!
//! What is NOT in any open source on this machine: the BVH node binary format
//! and the ray instruction encoding (proprietary Vulkan driver only; Mesa
//! panvk/kraid has neither). This module therefore does capability decode,
//! acceleration-structure sizing/validation and REQ_RESOURCE.rt emission, and
//! refuses to call the Metal API advertisable until the BVH format and AIR
//! intersection lowering are proven on device. No compute emulation, no
//! fabricated BVH layout: PLANNING_* constants are allocation upper bounds for
//! sizing only, explicitly not the hardware node format.

use crate::mali_v14::CSREQRESOURCE;
use crate::PlanError;

/// gpu_id read on device (USB logs: GPU_ID=e8800010, cores=12).
pub const GPU_ID_G1_ULTRA: u64 = 0xe880_0010;
/// GPU_FEATURES register bit 2: RAY_TRACING (kbase regmap CSF macros).
pub const GPU_FEATURES_RAY_TRACING: u64 = 1 << 2;
/// GPU_FEATURES bit 3: cross-stream sync (same kbase parse, for probe dumps).
pub const GPU_FEATURES_CROSS_STREAM_SYNC: u64 = 1 << 3;

/// Allocation-planning upper bounds (NOT the hardware BVH node format).
pub const PLANNING_NODE_BYTES: u64 = 64;
pub const PLANNING_PRIMITIVE_BYTES: u64 = 64;
pub const PLANNING_INSTANCE_BYTES: u64 = 128;
pub const PLANNING_SCRATCH_BYTES_PER_PRIMITIVE: u64 = 32;
/// Acceleration structures are bound by GPU VA; keep 256 B alignment so the
/// same allocation can serve as a Metal buffer / argument-buffer handle.
pub const AS_ALIGNMENT: u64 = 256;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RtHardware {
    /// gpu_features not yet plumbed from the kernel probe: unknown, not absent.
    UnknownFeatures,
    /// GPU_FEATURES.ray_intersection == 1: RTU present in every shader core.
    Present,
    /// Bit clear: no RTU on this SKU/fuse configuration.
    Absent,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RtCapability {
    pub gpu_id: u64,
    pub shader_cores: u32,
    pub gpu_features: Option<u64>,
}

impl RtCapability {
    pub fn hardware(&self) -> RtHardware {
        match self.gpu_features {
            None => RtHardware::UnknownFeatures,
            Some(f) if f & GPU_FEATURES_RAY_TRACING != 0 => RtHardware::Present,
            Some(_) => RtHardware::Absent,
        }
    }
    pub fn is_g1_ultra(&self) -> bool {
        self.gpu_id == GPU_ID_G1_ULTRA
    }
    /// Metal `supportsRaytracing` may only flip to YES when the hardware bit is
    /// proven on device AND a BVH built by us is traversed by the RTU AND AIR
    /// intersection functions lower to ray instructions. Until then the honest
    /// answer stays NO even though the silicon supports it: advertising YES
    /// would send apps down a path that then fails at AS build.
    pub fn api_advertisable(&self, bvh_format_proven: bool, shader_lowering_proven: bool) -> bool {
        self.hardware() == RtHardware::Present && bvh_format_proven && shader_lowering_proven
    }
    /// One-line probe the integrator/kernel line should emit at device publish:
    /// `PLJ110 GPU RT: gpu_id=e8800010 cores=12 gpu_features=<hex> ray_intersection=1`
    pub fn probe_line(&self) -> String {
        match self.gpu_features {
            Some(f) => format!(
                "PLJ110 GPU RT: gpu_id={:08x} cores={} gpu_features={:x} ray_intersection={}",
                self.gpu_id,
                self.shader_cores,
                f,
                u8::from(f & GPU_FEATURES_RAY_TRACING != 0)
            ),
            None => format!(
                "PLJ110 GPU RT: gpu_id={:08x} cores={} gpu_features=unknown ray_intersection=unknown",
                self.gpu_id, self.shader_cores
            ),
        }
    }
}

/// CSF REQ_RESOURCE word requesting the RTU (bit 4) alongside compute, which is
/// how a ray-query / intersection dispatch must reserve shader-core resources.
/// Opcode 34 at bits 56..64 (v14.xml CS REQ_RESOURCE).
pub fn req_resource_rt_word(compute: bool, fragment: bool) -> Result<u64, PlanError> {
    let w = CSREQRESOURCE { compute, fragment, rt: true, ..Default::default() }
        .pack()
        .map_err(|e| PlanError::Malformed(e.field))?;
    Ok(u64::from(w[0]) | (u64::from(w[1]) << 32))
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AsKind {
    Primitive,
    Instance,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AsDescriptor {
    pub kind: AsKind,
    /// Triangles (primitive AS) — Metal geometry descriptor primitive count.
    pub primitive_count: u64,
    /// Instances (instance AS); 0 for primitive AS.
    pub instance_count: u64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AsSizes {
    /// Binary-BVH node upper bound: 2*leaves-1.
    pub node_upper_bound: u64,
    pub acceleration_structure_bytes: u64,
    pub build_scratch_bytes: u64,
    pub update_scratch_bytes: u64,
}

fn align_up(v: u64, a: u64) -> Option<u64> {
    v.checked_add(a - 1).map(|x| x & !(a - 1))
}

impl AsDescriptor {
    pub fn sizes(&self) -> Result<AsSizes, PlanError> {
        let leaves = match self.kind {
            AsKind::Primitive => {
                if self.primitive_count == 0 {
                    return Err(PlanError::InvalidArgument("primitive AS with zero primitives"));
                }
                if self.instance_count != 0 {
                    return Err(PlanError::InvalidArgument("primitive AS with instances"));
                }
                self.primitive_count
            }
            AsKind::Instance => {
                if self.instance_count == 0 {
                    return Err(PlanError::InvalidArgument("instance AS with zero instances"));
                }
                self.instance_count
            }
        };
        let nodes = leaves
            .checked_mul(2)
            .and_then(|v| v.checked_sub(1))
            .ok_or(PlanError::Exhausted("BVH node count overflow"))?;
        let per_leaf = match self.kind {
            AsKind::Primitive => PLANNING_PRIMITIVE_BYTES,
            AsKind::Instance => PLANNING_INSTANCE_BYTES,
        };
        let bytes = nodes
            .checked_mul(PLANNING_NODE_BYTES)
            .and_then(|n| leaves.checked_mul(per_leaf).and_then(|l| n.checked_add(l)))
            .and_then(|v| align_up(v, AS_ALIGNMENT))
            .ok_or(PlanError::Exhausted("AS size overflow"))?;
        let scratch = leaves
            .checked_mul(PLANNING_SCRATCH_BYTES_PER_PRIMITIVE)
            .and_then(|v| align_up(v, AS_ALIGNMENT))
            .ok_or(PlanError::Exhausted("AS scratch overflow"))?;
        Ok(AsSizes {
            node_upper_bound: nodes,
            acceleration_structure_bytes: bytes,
            build_scratch_bytes: scratch,
            // Refit/update walks the same tree; same scratch bound, no realloc.
            update_scratch_bytes: scratch,
        })
    }

    /// Metal update (refit) is only legal with identical topology counts.
    pub fn validate_update(&self, next: &AsDescriptor) -> Result<(), PlanError> {
        if self.kind != next.kind
            || self.primitive_count != next.primitive_count
            || self.instance_count != next.instance_count
        {
            return Err(PlanError::InvalidArgument(
                "AS update must keep kind and primitive/instance counts; rebuild instead",
            ));
        }
        Ok(())
    }
}

/// Intersection function table: one 64-bit handle per entry (planning bound).
pub fn intersection_table_bytes(function_count: u64) -> Result<u64, PlanError> {
    function_count
        .checked_mul(8)
        .and_then(|v| align_up(v.max(AS_ALIGNMENT), AS_ALIGNMENT))
        .ok_or(PlanError::Exhausted("intersection table overflow"))
}

/// Quantified on-device acceptance gates (docs/ray-tracing-rtu.md §验收).
/// A gate is a measurement to collect, not a claim already met.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RtAcceptance {
    pub probe_ray_intersection: bool,
    pub req_resource_rt_emitted: bool,
    /// RT_RAYS_STARTED counter delta over the test dispatch.
    pub rays_started: u64,
    pub rays_expected: u64,
    /// Closest-hit primitive id read back vs CPU reference for the same scene.
    pub hit_primitive_matches: bool,
    pub gpu_faults: u64,
}

impl RtAcceptance {
    pub fn passed(&self) -> bool {
        self.probe_ray_intersection
            && self.req_resource_rt_emitted
            && self.rays_expected > 0
            && self.rays_started >= self.rays_expected
            && self.hit_primitive_matches
            && self.gpu_faults == 0
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn capability_decode() {
        let unknown = RtCapability { gpu_id: GPU_ID_G1_ULTRA, shader_cores: 12, gpu_features: None };
        assert_eq!(unknown.hardware(), RtHardware::UnknownFeatures);
        assert!(unknown.is_g1_ultra());
        assert!(!unknown.api_advertisable(true, true));
        let present = RtCapability {
            gpu_features: Some(GPU_FEATURES_RAY_TRACING | GPU_FEATURES_CROSS_STREAM_SYNC),
            ..unknown
        };
        assert_eq!(present.hardware(), RtHardware::Present);
        assert!(!present.api_advertisable(false, true), "BVH unproven: still NO");
        assert!(present.api_advertisable(true, true));
        assert!(present.probe_line().contains("ray_intersection=1"));
        let absent = RtCapability { gpu_features: Some(0), ..unknown };
        assert_eq!(absent.hardware(), RtHardware::Absent);
        assert!(!absent.api_advertisable(true, true));
    }

    #[test]
    fn req_resource_rt_word_bits() {
        let w = req_resource_rt_word(true, false).unwrap();
        assert_eq!(w & 1, 1, "compute bit0");
        assert_eq!((w >> 4) & 1, 1, "rt bit4");
        assert_eq!((w >> 56) & 0xff, 34, "REQ_RESOURCE opcode");
        let frag = req_resource_rt_word(false, true).unwrap();
        assert_eq!((frag >> 1) & 1, 1, "fragment bit1");
        assert_eq!((frag >> 4) & 1, 1);
    }

    #[test]
    fn as_sizes_quantified() {
        let one = AsDescriptor { kind: AsKind::Primitive, primitive_count: 1, instance_count: 0 }
            .sizes()
            .unwrap();
        assert_eq!(one.node_upper_bound, 1);
        assert_eq!(one.acceleration_structure_bytes % AS_ALIGNMENT, 0);
        let k = AsDescriptor { kind: AsKind::Primitive, primitive_count: 1024, instance_count: 0 }
            .sizes()
            .unwrap();
        assert_eq!(k.node_upper_bound, 2047);
        // 2047*64 + 1024*64 = 196,544 -> 256-aligned up to 196,608.
        assert_eq!(k.acceleration_structure_bytes, 196_608);
        assert_eq!(k.build_scratch_bytes, 32_768);
        let inst = AsDescriptor { kind: AsKind::Instance, primitive_count: 0, instance_count: 16 }
            .sizes()
            .unwrap();
        assert_eq!(inst.node_upper_bound, 31);
        assert!(AsDescriptor { kind: AsKind::Primitive, primitive_count: 0, instance_count: 0 }
            .sizes()
            .is_err());
        assert!(AsDescriptor { kind: AsKind::Primitive, primitive_count: u64::MAX, instance_count: 0 }
            .sizes()
            .is_err());
    }

    #[test]
    fn update_topology_and_table() {
        let a = AsDescriptor { kind: AsKind::Primitive, primitive_count: 8, instance_count: 0 };
        assert!(a.validate_update(&a).is_ok());
        let b = AsDescriptor { primitive_count: 9, ..a };
        assert!(a.validate_update(&b).is_err());
        assert_eq!(intersection_table_bytes(1).unwrap(), AS_ALIGNMENT);
        assert_eq!(intersection_table_bytes(64).unwrap(), 512);
    }

    #[test]
    fn acceptance_gate() {
        let ok = RtAcceptance {
            probe_ray_intersection: true,
            req_resource_rt_emitted: true,
            rays_started: 1_048_576,
            rays_expected: 1_048_576,
            hit_primitive_matches: true,
            gpu_faults: 0,
        };
        assert!(ok.passed());
        assert!(!RtAcceptance { rays_started: 0, ..ok }.passed());
        assert!(!RtAcceptance { gpu_faults: 1, ..ok }.passed());
    }
}

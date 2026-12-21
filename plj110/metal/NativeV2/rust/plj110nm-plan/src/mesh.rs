// SPDX-License-Identifier: MIT
//! Mesh shading for Mali-G1 Ultra (MT6993, gpu_id 0xe8800010): compute emulation planning.
//!
//! Hardware verdict first (see docs/mesh-shading.md for the evidence table):
//! unlike ray tracing, mesh shading has NO native path on this GPU.
//! - kbase GPU_FEATURES (r53p0 `mali_kbase_gpuprops.c`) defines only bit2
//!   ray_intersection, bit3 cross_stream_sync, bit4 neural_engine, bit5
//!   ray_traversal. There is no mesh/object bit to read.
//! - Mesa genxml v14.xml CS instructions are RUN_COMPUTE / RUN_IDVS2 /
//!   RUN_FRAGMENT2 / RUN_FULLSCREEN; REQ_RESOURCE has compute/fragment/tiler/
//!   idvs/rt resource bits and no mesh bit. IDVS pipeline stages are
//!   internal/compute/vertex/tess-control/tess-eval/geometry.
//! - The stock Android Vulkan driver on Find X9 (r54p1) exposes
//!   VK_KHR_ray_query + acceleration_structure + opacity_micromap (native RT)
//!   but not VK_EXT_mesh_shader; Arm's G1-Ultra spec lists RTUv2/VRS/MSAA and
//!   no mesh shading. PanVK states no Bifrost/Valhall GPU has mesh in hardware
//!   and emulates geometry/tessellation with compute jobs the same way.
//!
//! So the honest implementation is the one PanVK uses for GS/tessellation:
//! run the object and mesh functions as compute threadgroups that write
//! vertices/indices into an arena, then issue one indirect indexed IDVS draw
//! over that arena. This module is the host-testable planning + golden-model
//! layer for that lowering: descriptor validation against Metal's limits,
//! arena sizing, object-grid expansion, index compaction semantics, and a
//! bandwidth cost model. It does NOT make the Metal API advertisable:
//! `api_advertisable` stays false until the AIR object/mesh lowering, the
//! encoder wiring and a device run are all proven (same gate as ray.rs).

use crate::PlanError;

/// gpu_id read on device (USB logs: GPU_ID=e8800010, cores=12).
pub const GPU_ID_G1_ULTRA: u64 = 0xe880_0010;
/// GPU_FEATURES bits defined by kbase r53p0 gpuprops parse. Note the absence
/// of any mesh/object bit: that absence is the hardware verdict, not a gap
/// in this table.
pub const GPU_FEATURES_RAY_INTERSECTION: u64 = 1 << 2;
pub const GPU_FEATURES_CROSS_STREAM_SYNC: u64 = 1 << 3;
pub const GPU_FEATURES_NEURAL_ENGINE: u64 = 1 << 4;
pub const GPU_FEATURES_RAY_TRAVERSAL: u64 = 1 << 5;

/// Metal mesh limits (Apple feature-set tables / WWDC22 mesh shaders):
/// mesh shading is an Apple7 feature; payload and the whole `metal::mesh`
/// struct are each capped at 16 KiB, one object threadgroup launches at most
/// 1024 mesh threadgroups, a mesh threadgroup emits at most 256 vertices
/// and 512 primitives, and object/mesh threadgroups are at most 1024 threads.
pub const MAX_PAYLOAD_BYTES: u32 = 16 * 1024;
pub const MAX_MESH_STRUCT_BYTES: u32 = 16 * 1024;
pub const MAX_MESH_GROUPS_PER_OBJECT: u32 = 1024;
pub const MAX_VERTICES_PER_GROUP: u32 = 256;
pub const MAX_PRIMITIVES_PER_GROUP: u32 = 512;
pub const MAX_THREADS_PER_GROUP: u32 = 1024;
/// Arena allocations are bound by GPU VA and shared with the IDVS draw;
/// keep the same 256 B alignment the AS planner uses.
pub const ARENA_ALIGNMENT: u64 = 256;
/// MTLDrawIndexedPrimitivesIndirectArguments: indexCount, instanceCount,
/// indexStart, baseVertex, baseInstance (5 x u32).
pub const INDIRECT_ARGS_BYTES: u64 = 20;
/// Per mesh threadgroup bookkeeping written by the mesh compute pass and
/// read by the compaction pass: vertex_count, primitive_count (2 x u32).
pub const GROUP_COUNT_BYTES: u64 = 8;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum MeshTopology {
    Point,
    Line,
    Triangle,
}

impl MeshTopology {
    pub fn indices_per_primitive(self) -> u32 {
        match self {
            MeshTopology::Point => 1,
            MeshTopology::Line => 2,
            MeshTopology::Triangle => 3,
        }
    }
}

/// The compile-time shape of one mesh pipeline, as the compiler must report
/// it from the `metal::mesh<V, P, NV, NP, topology>` type plus the
/// descriptor's payload length. Strides are the fragment-input vertex record
/// and the per-primitive record (0 when the mesh type has no primitive data).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MeshPipelineShape {
    pub has_object_function: bool,
    pub payload_bytes: u32,
    pub max_vertices: u32,
    pub max_primitives: u32,
    pub vertex_stride: u32,
    pub primitive_stride: u32,
    pub topology: MeshTopology,
    pub max_threads_per_object_group: u32,
    pub max_threads_per_mesh_group: u32,
}

impl MeshPipelineShape {
    pub fn validate(&self) -> Result<(), PlanError> {
        if self.payload_bytes > MAX_PAYLOAD_BYTES {
            return Err(PlanError::Unsupported("mesh payload exceeds 16 KiB"));
        }
        if !self.has_object_function && self.payload_bytes != 0 {
            return Err(PlanError::InvalidArgument("payload without object function"));
        }
        if self.max_vertices == 0 || self.max_vertices > MAX_VERTICES_PER_GROUP {
            return Err(PlanError::Unsupported("mesh max vertices outside 1..=256"));
        }
        if self.max_primitives == 0 || self.max_primitives > MAX_PRIMITIVES_PER_GROUP {
            return Err(PlanError::Unsupported("mesh max primitives outside 1..=512"));
        }
        if self.vertex_stride == 0 || self.vertex_stride % 4 != 0 {
            return Err(PlanError::InvalidArgument("mesh vertex stride not a nonzero multiple of 4"));
        }
        if self.primitive_stride % 4 != 0 {
            return Err(PlanError::InvalidArgument("mesh primitive stride not a multiple of 4"));
        }
        // metal::mesh total size: vertices + primitives + u8 indices.
        let struct_bytes = u64::from(self.max_vertices) * u64::from(self.vertex_stride)
            + u64::from(self.max_primitives) * u64::from(self.primitive_stride)
            + u64::from(self.max_primitives) * u64::from(self.topology.indices_per_primitive());
        if struct_bytes > u64::from(MAX_MESH_STRUCT_BYTES) {
            return Err(PlanError::Unsupported("metal::mesh struct exceeds 16 KiB"));
        }
        for threads in [self.max_threads_per_object_group, self.max_threads_per_mesh_group] {
            if threads == 0 || threads > MAX_THREADS_PER_GROUP {
                return Err(PlanError::Unsupported("mesh threadgroup size outside 1..=1024"));
            }
        }
        Ok(())
    }

    /// Bytes one mesh threadgroup can write at full occupancy, indices
    /// widened to u32 (the arena is addressed globally, u8 local indices
    /// do not survive compaction).
    pub fn group_output_bytes(&self) -> u64 {
        u64::from(self.max_vertices) * u64::from(self.vertex_stride)
            + u64::from(self.max_primitives) * u64::from(self.primitive_stride)
            + u64::from(self.max_primitives)
                * u64::from(self.topology.indices_per_primitive())
                * 4
    }
}

/// One `drawMeshThreadgroups:threadsPerObjectThreadgroup:threadsPerMeshThreadgroup:`
/// (or the indirect variant, where the grid is read from a buffer and only
/// the descriptor cap bounds the arena).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MeshDraw {
    /// Object grid when the pipeline has an object function, else the mesh grid.
    pub grid: [u32; 3],
    pub threads_per_object_group: [u32; 3],
    pub threads_per_mesh_group: [u32; 3],
    /// Descriptor `maxTotalThreadgroupsPerMeshGrid` cap; bounds the arena
    /// when an object function (or an indirect grid) decides the real count.
    pub max_mesh_groups: u32,
}

fn grid_product(grid: [u32; 3]) -> Result<u64, PlanError> {
    let mut n = 1u64;
    for axis in grid {
        if axis == 0 {
            return Err(PlanError::InvalidArgument("mesh grid axis is zero"));
        }
        n = n.checked_mul(u64::from(axis)).ok_or(PlanError::Exhausted("mesh grid overflow"))?;
    }
    Ok(n)
}

fn threads_product(threads: [u32; 3]) -> Result<u32, PlanError> {
    let n = grid_product(threads)?;
    u32::try_from(n).map_err(|_| PlanError::Unsupported("mesh threadgroup too large"))
}

/// How the mesh compute output becomes one indexed draw.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Compaction {
    /// Every mesh threadgroup owns a fixed arena slot; unused primitives are
    /// written as degenerate indices. No prefix-sum pass, but IDVS walks the
    /// full worst-case index buffer and vertex-shades dead vertices that are
    /// still referenced by degenerate primitives only if the compiler emits
    /// them; position shading cost scales with slot size, not occupancy.
    FixedSlot,
    /// Mesh pass writes per-group counts, a prefix-sum compute pass compacts
    /// indices (and primitive data) and fills the indirect args. Extra pass
    /// and a stream barrier, but the draw is exactly the live geometry.
    Compact,
}

/// Worst-case arena layout for one mesh draw. All sizes are upper bounds
/// computed at record time; the live counts are only known after the object
/// and mesh compute passes run on the GPU.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MeshArena {
    pub object_groups: u64,
    pub max_mesh_groups: u64,
    pub payload_bytes: u64,
    pub vertex_bytes: u64,
    pub index_bytes: u64,
    pub primitive_bytes: u64,
    pub count_bytes: u64,
    pub indirect_args_bytes: u64,
    pub total_bytes: u64,
    pub max_vertices: u64,
    pub max_indices: u64,
}

fn align_up(n: u64, align: u64) -> u64 {
    n.div_ceil(align) * align
}

pub fn plan_arena(
    shape: &MeshPipelineShape,
    draw: &MeshDraw,
    compaction: Compaction,
) -> Result<MeshArena, PlanError> {
    shape.validate()?;
    if threads_product(draw.threads_per_mesh_group)? > shape.max_threads_per_mesh_group {
        return Err(PlanError::InvalidArgument("threadsPerMeshThreadgroup exceeds pipeline max"));
    }
    let (object_groups, max_mesh_groups) = if shape.has_object_function {
        if threads_product(draw.threads_per_object_group)? > shape.max_threads_per_object_group {
            return Err(PlanError::InvalidArgument("threadsPerObjectThreadgroup exceeds pipeline max"));
        }
        let object_groups = grid_product(draw.grid)?;
        // Each object group may launch up to 1024 mesh groups; the
        // descriptor cap is the tighter bound when the app sets one.
        let launch_bound = object_groups
            .checked_mul(u64::from(MAX_MESH_GROUPS_PER_OBJECT))
            .ok_or(PlanError::Exhausted("mesh grid overflow"))?;
        let cap = if draw.max_mesh_groups == 0 {
            launch_bound
        } else {
            launch_bound.min(u64::from(draw.max_mesh_groups))
        };
        (object_groups, cap)
    } else {
        (0, grid_product(draw.grid)?)
    };
    if max_mesh_groups == 0 {
        return Err(PlanError::InvalidArgument("mesh draw launches no mesh threadgroups"));
    }
    let mul = |a: u64, b: u32| {
        a.checked_mul(u64::from(b)).ok_or(PlanError::Exhausted("mesh arena overflow"))
    };
    let max_vertices = mul(max_mesh_groups, shape.max_vertices)?;
    let max_primitives = mul(max_mesh_groups, shape.max_primitives)?;
    let max_indices = mul(max_primitives, shape.topology.indices_per_primitive())?;
    let payload_bytes = align_up(mul(object_groups, shape.payload_bytes)?, ARENA_ALIGNMENT);
    let vertex_bytes = align_up(mul(max_vertices, shape.vertex_stride)?, ARENA_ALIGNMENT);
    let index_bytes = align_up(max_indices.checked_mul(4).ok_or(PlanError::Exhausted("mesh arena overflow"))?, ARENA_ALIGNMENT);
    let primitive_bytes = align_up(mul(max_primitives, shape.primitive_stride)?, ARENA_ALIGNMENT);
    let count_bytes = match compaction {
        Compaction::FixedSlot => 0,
        Compaction::Compact => align_up(
            max_mesh_groups.checked_mul(GROUP_COUNT_BYTES).ok_or(PlanError::Exhausted("mesh arena overflow"))?,
            ARENA_ALIGNMENT,
        ),
    };
    let indirect_args_bytes = align_up(INDIRECT_ARGS_BYTES, ARENA_ALIGNMENT);
    let total_bytes = payload_bytes + vertex_bytes + index_bytes + primitive_bytes + count_bytes + indirect_args_bytes;
    Ok(MeshArena {
        object_groups,
        max_mesh_groups,
        payload_bytes,
        vertex_bytes,
        index_bytes,
        primitive_bytes,
        count_bytes,
        indirect_args_bytes,
        total_bytes,
        max_vertices,
        max_indices,
    })
}

/// Bandwidth cost of the emulation at a given live occupancy, versus the
/// zero-arena-traffic native mesh path this GPU does not have. Counts the
/// mesh compute writes plus the IDVS/index reads of the same bytes; payload
/// traffic is written by object groups and read by their mesh groups.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct MeshCost {
    /// Bytes written by object+mesh compute and read back by the draw, per frame.
    pub arena_traffic_bytes_per_frame: u64,
    pub gib_per_second_at_60hz: f64,
    pub gib_per_second_at_120hz: f64,
}

pub fn cost(arena: &MeshArena, live_mesh_groups: u64, occupancy_permille: u32) -> MeshCost {
    let live = live_mesh_groups.min(arena.max_mesh_groups);
    let occ = u64::from(occupancy_permille.min(1000));
    // Live output bytes scale with occupancy; fixed-slot draws still read
    // the full index arena, compact draws read only the live part.
    let live_output = (arena.vertex_bytes + arena.primitive_bytes) * live / arena.max_mesh_groups.max(1) * occ / 1000;
    let live_index = arena.index_bytes * live / arena.max_mesh_groups.max(1) * occ / 1000;
    let traffic = arena.payload_bytes * 2 + live_output * 2 + live_index * 2 + arena.count_bytes * 2;
    let gib = |hz: f64| traffic as f64 * hz / (1024.0 * 1024.0 * 1024.0);
    MeshCost {
        arena_traffic_bytes_per_frame: traffic,
        gib_per_second_at_60hz: gib(60.0),
        gib_per_second_at_120hz: gib(120.0),
    }
}

/// Golden model of the object stage: each object threadgroup reports the
/// mesh grid it launches. Returns the flattened mesh threadgroup count and
/// validates Metal's per-object 1024 cap. The GPU version is the object
/// compute pass writing these dims; the mesh dispatch is indirect over the
/// summed count, with each mesh group recovering its object group + payload
/// slot from a prefix sum over this array.
pub fn expand_object_grids(mesh_grids_per_object: &[[u32; 3]]) -> Result<u64, PlanError> {
    let mut total = 0u64;
    for grid in mesh_grids_per_object {
        // A zero axis is a legal "launch nothing" in Metal mesh grid
        // properties; it is not an error here (unlike the CPU-side draw grid).
        if grid.contains(&0) {
            continue;
        }
        let n = grid_product(*grid)?;
        if n > u64::from(MAX_MESH_GROUPS_PER_OBJECT) {
            return Err(PlanError::Unsupported("object threadgroup launches over 1024 mesh threadgroups"));
        }
        total = total.checked_add(n).ok_or(PlanError::Exhausted("mesh grid overflow"))?;
    }
    Ok(total)
}

/// One mesh threadgroup's output as the mesh compute pass leaves it in its
/// fixed slot: live counts plus local (u8-range) indices.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct GroupOutput {
    pub vertex_count: u32,
    pub primitive_count: u32,
    pub local_indices: Vec<u32>,
}

/// Golden model of the compaction pass: prefix-sum the live counts and emit
/// the global u32 index buffer + indirect args the IDVS draw consumes.
/// Vertex records themselves stay in their fixed slots (baseVertex per group
/// is folded into the indices), so compaction moves indices and primitive
/// data only, never vertex records.
pub fn compact_indices(
    shape: &MeshPipelineShape,
    groups: &[GroupOutput],
) -> Result<(Vec<u32>, [u32; 5]), PlanError> {
    shape.validate()?;
    let per_prim = shape.topology.indices_per_primitive();
    let mut indices = Vec::new();
    let mut vertex_base = 0u32;
    for group in groups {
        if group.vertex_count > shape.max_vertices || group.primitive_count > shape.max_primitives {
            return Err(PlanError::Malformed("mesh group output exceeds pipeline max"));
        }
        let want = (group.primitive_count * per_prim) as usize;
        if group.local_indices.len() != want {
            return Err(PlanError::Malformed("mesh group index count mismatch"));
        }
        for &local in &group.local_indices {
            if local >= group.vertex_count {
                return Err(PlanError::Malformed("mesh local index out of range"));
            }
            indices.push(vertex_base + local);
        }
        vertex_base += shape.max_vertices;
    }
    let index_count = u32::try_from(indices.len()).map_err(|_| PlanError::Exhausted("mesh index overflow"))?;
    // indexCount, instanceCount, indexStart, baseVertex, baseInstance.
    Ok((indices, [index_count, 1, 0, 0, 0]))
}

/// What must be proven before `supportsMeshShaders` may report YES. The
/// hardware has no mesh path, so this is purely a software-completeness
/// gate: all three, or the capability stays NO and pipeline creation keeps
/// refusing with the honest error.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct MeshEmulationStatus {
    /// AIR object/mesh functions lower to compute kernels (payload, mesh
    /// grid properties, set_primitive_count, vertex/primitive outputs).
    pub compiler_lowering_proven: bool,
    /// MTLMeshRenderPipelineDescriptor + setObject*/setMesh* + drawMesh*
    /// record into the batch and emit compute + indirect IDVS.
    pub encoder_wiring_proven: bool,
    /// A mesh draw produced correct pixels on the PLJ110 device.
    pub device_verified: bool,
}

impl MeshEmulationStatus {
    pub fn api_advertisable(&self) -> bool {
        self.compiler_lowering_proven && self.encoder_wiring_proven && self.device_verified
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn shape() -> MeshPipelineShape {
        // Typical meshlet: 64 vertices x 32 B, 126 triangles, no prim data.
        MeshPipelineShape {
            has_object_function: true,
            payload_bytes: 256,
            max_vertices: 64,
            max_primitives: 126,
            vertex_stride: 32,
            primitive_stride: 0,
            topology: MeshTopology::Triangle,
            max_threads_per_object_group: 32,
            max_threads_per_mesh_group: 64,
        }
    }

    fn draw() -> MeshDraw {
        MeshDraw {
            grid: [32, 1, 1],
            threads_per_object_group: [32, 1, 1],
            threads_per_mesh_group: [64, 1, 1],
            max_mesh_groups: 1024,
        }
    }

    #[test]
    fn arena_sizes_worst_case() {
        let arena = plan_arena(&shape(), &draw(), Compaction::Compact).unwrap();
        assert_eq!(arena.object_groups, 32);
        assert_eq!(arena.max_mesh_groups, 1024);
        assert_eq!(arena.max_vertices, 65_536);
        assert_eq!(arena.max_indices, 1024 * 126 * 3);
        assert_eq!(arena.vertex_bytes, 65_536 * 32);
        assert_eq!(arena.index_bytes, 1024 * 126 * 3 * 4);
        assert_eq!(arena.payload_bytes, 32 * 256);
        assert!(arena.total_bytes > arena.vertex_bytes + arena.index_bytes);
    }

    #[test]
    fn no_object_grid_is_mesh_grid() {
        let mut s = shape();
        s.has_object_function = false;
        s.payload_bytes = 0;
        let mut d = draw();
        d.grid = [100, 2, 1];
        let arena = plan_arena(&s, &d, Compaction::FixedSlot).unwrap();
        assert_eq!(arena.object_groups, 0);
        assert_eq!(arena.max_mesh_groups, 200);
        assert_eq!(arena.count_bytes, 0);
    }

    #[test]
    fn limits_fail_closed() {
        let mut s = shape();
        s.payload_bytes = MAX_PAYLOAD_BYTES + 1;
        assert!(s.validate().is_err());
        let mut s = shape();
        s.max_vertices = MAX_VERTICES_PER_GROUP + 1;
        assert!(s.validate().is_err());
        let mut s = shape();
        s.vertex_stride = 128;
        s.max_vertices = 256;
        assert!(s.validate().is_err(), "256x128B vertices alone exceed 16 KiB mesh struct");
        let mut d = draw();
        d.threads_per_mesh_group = [128, 1, 1];
        assert!(plan_arena(&shape(), &d, Compaction::Compact).is_err());
    }

    #[test]
    fn object_expansion_caps_at_1024() {
        assert_eq!(expand_object_grids(&[[32, 32, 1], [0, 5, 1], [10, 1, 1]]).unwrap(), 1034);
        assert!(expand_object_grids(&[[33, 32, 1]]).is_err());
    }

    #[test]
    fn compaction_folds_vertex_base() {
        let groups = vec![
            GroupOutput { vertex_count: 3, primitive_count: 1, local_indices: vec![0, 1, 2] },
            GroupOutput { vertex_count: 0, primitive_count: 0, local_indices: vec![] },
            GroupOutput { vertex_count: 4, primitive_count: 2, local_indices: vec![0, 1, 2, 2, 1, 3] },
        ];
        let (indices, args) = compact_indices(&shape(), &groups).unwrap();
        assert_eq!(indices, vec![0, 1, 2, 128, 129, 130, 130, 129, 131]);
        assert_eq!(args, [9, 1, 0, 0, 0]);
        let bad = vec![GroupOutput { vertex_count: 2, primitive_count: 1, local_indices: vec![0, 1, 2] }];
        assert!(compact_indices(&shape(), &bad).is_err());
    }

    #[test]
    fn cost_is_quantified() {
        let arena = plan_arena(&shape(), &draw(), Compaction::Compact).unwrap();
        // 1024 meshlets at full occupancy: ~2 MiB vertices + ~1.5 MiB indices.
        let full = cost(&arena, 1024, 1000);
        assert_eq!(full.arena_traffic_bytes_per_frame, 7_323_648);
        assert!(full.gib_per_second_at_60hz > 0.40 && full.gib_per_second_at_60hz < 0.42);
        assert!((full.gib_per_second_at_120hz - 2.0 * full.gib_per_second_at_60hz).abs() < 1e-9);
        let culled = cost(&arena, 256, 1000);
        assert!(culled.arena_traffic_bytes_per_frame < full.arena_traffic_bytes_per_frame / 2);
    }

    #[test]
    fn capability_stays_no_until_proven() {
        assert!(!MeshEmulationStatus::default().api_advertisable());
        let partial = MeshEmulationStatus { compiler_lowering_proven: true, encoder_wiring_proven: true, device_verified: false };
        assert!(!partial.api_advertisable());
        let done = MeshEmulationStatus { compiler_lowering_proven: true, encoder_wiring_proven: true, device_verified: true };
        assert!(done.api_advertisable());
    }
}

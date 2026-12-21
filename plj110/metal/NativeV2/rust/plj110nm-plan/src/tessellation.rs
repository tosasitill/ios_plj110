// SPDX-License-Identifier: MIT
//! Metal tessellation planning for Mali-G1 Ultra (MT6993, gpu_id 0xe8800010): a compute
//! primitive generator in front of the existing IDVS vertex path.
//!
//! Hardware verdict (see docs/tessellation.md for the evidence chain): there is no
//! fixed-function tessellator we can emit to. The MT6993 DT declares only
//! `mali@48000000` (`arm,mali-valhall`); Mesa's v14 genxml has IDVS pipeline-stage
//! values for tess-control/tess-eval/geometry, but the v14 `Draw` descriptor carries
//! only vertex+fragment shader slots, `Primitive.draw_mode` has no patch mode, the
//! IDVS register file has no tessellation-factor/control-point slots, and PanVK
//! reports `tessellationShader = false` with every tessellation limit 0. The
//! proprietary Android Vulkan driver reporting `tessellationShader = true` is a
//! closed-source compute emulation, not a descriptor we can mirror. Guessing
//! tessellator state fields would be fabrication, so the tessellator is simulated
//! the same way the proprietary driver does it: a compute kernel generates domain
//! coordinates + indices, and the post-tessellation vertex function then runs on
//! the native IDVS path reading `position_in_patch` / patch control points from
//! buffers indexed by the generated vertex/patch ids.
//!
//! This module is the golden model of that compute kernel plus the planner around
//! it: factor decoding (half floats), partition-mode rounding and spacing, domain
//! triangulation (triangle + quad, crack-free edges), arena sizing, cost, and the
//! gate that keeps `supportsTessellation` at NO until compiler lowering, encoder
//! wiring and device verification all exist.
//!
//! Edge-order convention of this module (the wiring layer permutes if Apple's
//! factor order differs; that mapping must be pinned against Apple documentation
//! before the API is advertised, see docs/tessellation.md):
//! - Triangle: corners 0,1,2; edge 0 = corner0->corner1, edge 1 = corner1->corner2,
//!   edge 2 = corner2->corner0; domain coords are barycentric weights of corners
//!   0,1,2.
//! - Quad: corners (0,0),(1,0),(1,1),(0,1); edge 0 = bottom, 1 = right,
//!   2 = top (right-to-left), 3 = left (top-to-bottom); inside[0] subdivides u,
//!   inside[1] subdivides v; domain coords are (u, v, 0).

use crate::PlanError;

/// gpu_id read on device (USB logs: GPU_ID=e8800010, cores=12); Mesa pan_model maps
/// PAN_PROD_ID(14,8,0) variant 4 to "G1-Ultra".
pub const GPU_ID_G1_ULTRA: u64 = 0xe880_0010;
/// IDVS pipeline-stage values present in v14 genxml. Their existence does NOT make
/// native tessellation emittable: no tessellator state descriptor accompanies them.
pub const IDVS_STAGE_TESS_CONTROL: u32 = 3;
pub const IDVS_STAGE_TESS_EVAL: u32 = 4;
pub const IDVS_STAGE_GEOMETRY: u32 = 5;

/// Metal limits (MTLRenderPipelineDescriptor / device): maxTessellationFactor is at
/// most 64 on Apple GPUs; a patch has at most 32 control points.
pub const MAX_TESSELLATION_FACTOR: u32 = 64;
pub const MAX_CONTROL_POINTS: u32 = 32;
/// Bytes of one generated-vertex record: domain f32x3 + packed patch/instance u32.
pub const DOMAIN_RECORD_BYTES: u64 = 16;
/// MTLTriangleTessellationFactorsHalf: 3 edge + 1 inside half floats.
pub const TRIANGLE_FACTOR_BYTES: u64 = 8;
/// MTLQuadTessellationFactorsHalf: 4 edge + 2 inside half floats.
pub const QUAD_FACTOR_BYTES: u64 = 12;
/// MTLDrawIndexedPrimitivesIndirectArguments.
pub const INDIRECT_ARGS_BYTES: u64 = 20;
pub const ARENA_ALIGNMENT: u64 = 256;

/// MTLPatchType values.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PatchType {
    None = 0,
    Triangle = 1,
    Quad = 2,
}

/// MTLTessellationPartitionMode values.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PartitionMode {
    Pow2 = 0,
    Integer = 1,
    FractionalOdd = 2,
    FractionalEven = 3,
}

impl PartitionMode {
    pub fn from_metal(v: u32) -> Result<Self, PlanError> {
        match v {
            0 => Ok(Self::Pow2),
            1 => Ok(Self::Integer),
            2 => Ok(Self::FractionalOdd),
            3 => Ok(Self::FractionalEven),
            _ => Err(PlanError::Malformed("tessellation partition mode")),
        }
    }
}

/// MTLTessellationFactorStepFunction values.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FactorStep {
    Constant = 0,
    PerPatch = 1,
    PerInstance = 2,
    PerPatchAndPerInstance = 3,
}

impl FactorStep {
    pub fn from_metal(v: u32) -> Result<Self, PlanError> {
        match v {
            0 => Ok(Self::Constant),
            1 => Ok(Self::PerPatch),
            2 => Ok(Self::PerInstance),
            3 => Ok(Self::PerPatchAndPerInstance),
            _ => Err(PlanError::Malformed("tessellation factor step function")),
        }
    }
    /// Number of factor structs a draw of `patches` x `instances` reads.
    pub fn factor_count(self, patches: u64, instances: u64) -> u64 {
        match self {
            Self::Constant => 1,
            Self::PerPatch => patches,
            Self::PerInstance => instances,
            Self::PerPatchAndPerInstance => patches.saturating_mul(instances),
        }
    }
}

/// MTLTessellationControlPointIndexType values.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ControlPointIndex {
    None = 0,
    UInt16 = 1,
    UInt32 = 2,
}

impl ControlPointIndex {
    pub fn from_metal(v: u32) -> Result<Self, PlanError> {
        match v {
            0 => Ok(Self::None),
            1 => Ok(Self::UInt16),
            2 => Ok(Self::UInt32),
            _ => Err(PlanError::Malformed("tessellation control point index type")),
        }
    }
    pub fn bytes(self) -> u64 {
        match self {
            Self::None => 0,
            Self::UInt16 => 2,
            Self::UInt32 => 4,
        }
    }
}

/// The tessellation-relevant shape of a render pipeline state.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TessellationShape {
    pub patch_type: PatchType,
    pub control_points: u32,
    pub partition: PartitionMode,
    pub max_factor: u32,
    pub factor_step: FactorStep,
    pub control_point_index: ControlPointIndex,
    /// MTLWinding: 0 = clockwise, 1 = counter-clockwise (output winding order).
    pub output_winding_ccw: bool,
}

impl TessellationShape {
    pub fn validate(&self) -> Result<(), PlanError> {
        if self.patch_type == PatchType::None {
            return Err(PlanError::Unsupported("tessellation pipeline without a patch type"));
        }
        if self.control_points == 0 || self.control_points > MAX_CONTROL_POINTS {
            return Err(PlanError::InvalidArgument("patch control point count outside 1..=32"));
        }
        if self.max_factor == 0 || self.max_factor > MAX_TESSELLATION_FACTOR {
            return Err(PlanError::InvalidArgument("maxTessellationFactor outside 1..=64"));
        }
        Ok(())
    }
    pub fn factor_struct_bytes(&self) -> u64 {
        match self.patch_type {
            PatchType::Triangle => TRIANGLE_FACTOR_BYTES,
            _ => QUAD_FACTOR_BYTES,
        }
    }
}

/// IEEE 754 half -> f32 (factor buffers are half floats).
pub fn half_to_f32(h: u16) -> f32 {
    let sign = ((h >> 15) & 1) as u32;
    let exp = ((h >> 10) & 0x1f) as i32;
    let frac = (h & 0x3ff) as u32;
    let bits = if exp == 0 {
        if frac == 0 {
            sign << 31
        } else {
            // Subnormal half: normalize.
            let mut e = -14i32;
            let mut f = frac;
            while f & 0x400 == 0 {
                f <<= 1;
                e -= 1;
            }
            f &= 0x3ff;
            (sign << 31) | (((e + 127) as u32) << 23) | (f << 13)
        }
    } else if exp == 31 {
        (sign << 31) | (0xff << 23) | (frac << 13)
    } else {
        (sign << 31) | (((exp - 15 + 127) as u32) << 23) | (frac << 13)
    };
    f32::from_bits(bits)
}

/// One patch's factors after decoding, in this module's edge order.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Factors {
    Triangle { edge: [f32; 3], inside: f32 },
    Quad { edge: [f32; 4], inside: [f32; 2] },
}

impl Factors {
    pub fn decode(shape: &TessellationShape, bytes: &[u8]) -> Result<Self, PlanError> {
        let half = |i: usize| -> Result<f32, PlanError> {
            let b = bytes.get(i * 2..i * 2 + 2).ok_or(PlanError::Malformed("tessellation factor buffer too small"))?;
            Ok(half_to_f32(u16::from_le_bytes([b[0], b[1]])))
        };
        match shape.patch_type {
            PatchType::Triangle => Ok(Self::Triangle { edge: [half(0)?, half(1)?, half(2)?], inside: half(3)? }),
            PatchType::Quad => Ok(Self::Quad {
                edge: [half(0)?, half(1)?, half(2)?, half(3)?],
                inside: [half(4)?, half(5)?],
            }),
            PatchType::None => Err(PlanError::Unsupported("tessellation factors without a patch type")),
        }
    }
    fn all(&self) -> ([f32; 4], usize, [f32; 2], usize) {
        match *self {
            Self::Triangle { edge, inside } => ([edge[0], edge[1], edge[2], 0.0], 3, [inside, 0.0], 1),
            Self::Quad { edge, inside } => (edge, 4, inside, 2),
        }
    }
}

/// Segment count and boundary positions for one factor under a partition mode.
///
/// Returns `None` when the patch is culled (factor <= 0 or NaN). The factor is
/// clamped to `max_factor` first. Positions are the `segments + 1` coordinates in
/// [0, 1] along the edge, in order; fractional modes shorten the two end segments
/// so positions move continuously with the factor (at an exact odd/even factor the
/// spacing is equal).
pub fn segment_positions(mode: PartitionMode, factor: f32, max_factor: u32) -> Option<Vec<f32>> {
    if !(factor > 0.0) {
        return None; // <= 0 or NaN culls the patch
    }
    let f = factor.min(max_factor as f32).max(1.0);
    let segments: u32 = match mode {
        PartitionMode::Pow2 => {
            let mut n = 1u32;
            while (n as f32) < f {
                n *= 2;
            }
            n
        }
        PartitionMode::Integer => f.ceil() as u32,
        PartitionMode::FractionalOdd => {
            let mut n = f.ceil() as u32;
            if n % 2 == 0 {
                n += 1;
            }
            n.max(1)
        }
        PartitionMode::FractionalEven => {
            let mut n = f.ceil() as u32;
            if n % 2 == 1 {
                n += 1;
            }
            n.max(2)
        }
    };
    let n = segments as usize;
    let mut pos = Vec::with_capacity(n + 1);
    match mode {
        PartitionMode::FractionalOdd | PartitionMode::FractionalEven if n >= 2 => {
            // Interior segments have length 1/f; the two end segments share the
            // remainder. e in (0, 1]: e == 1 is equal spacing.
            let e = ((f - (n as f32 - 2.0)) / 2.0).clamp(0.0, 1.0);
            pos.push(0.0);
            for k in 1..n {
                pos.push((e + (k as f32 - 1.0)) / f);
            }
            pos.push(1.0);
        }
        _ => {
            for k in 0..=n {
                pos.push(k as f32 / n as f32);
            }
        }
    }
    Some(pos)
}

fn segments_of(pos: &[f32]) -> u32 {
    (pos.len() - 1) as u32
}

/// Generated domain for one patch: `domain` holds one [x, y, z] per vertex
/// (barycentric for triangle, (u, v, 0) for quad), `indices` a triangle list.
/// Triangles are counter-clockwise in domain space unless the shape asks for
/// clockwise output winding, in which case each triangle is reversed.
#[derive(Clone, Debug, PartialEq)]
pub struct PatchDomain {
    pub domain: Vec<[f32; 3]>,
    pub indices: Vec<u32>,
}

impl PatchDomain {
    pub fn vertices(&self) -> u64 {
        self.domain.len() as u64
    }
    pub fn triangles(&self) -> u64 {
        (self.indices.len() / 3) as u64
    }
}

/// Stitch two nested CCW loops into an annulus triangulation. Each loop entry is
/// (perimeter parameter s in [0, sides), vertex index); both loops start at s = 0
/// (a corner) and s increases counter-clockwise. Emits outer+inner triangles.
fn stitch_loops(outer: &[(f32, u32)], inner: &[(f32, u32)], sides: f32, out: &mut Vec<u32>) {
    let (no, ni) = (outer.len(), inner.len());
    let (mut i, mut j) = (0usize, 0usize);
    while i < no || j < ni {
        let so_next = if i < no {
            if i + 1 < no { outer[i + 1].0 } else { sides }
        } else {
            f32::INFINITY
        };
        let si_next = if j < ni {
            if j + 1 < ni { inner[j + 1].0 } else { sides }
        } else {
            f32::INFINITY
        };
        let o = outer[i % no].1;
        let n = inner[j % ni].1;
        if so_next <= si_next {
            out.extend_from_slice(&[o, outer[(i + 1) % no].1, n]);
            i += 1;
        } else {
            out.extend_from_slice(&[o, inner[(j + 1) % ni].1, n]);
            j += 1;
        }
    }
}

fn finish(shape: &TessellationShape, mut domain: Vec<[f32; 3]>, mut indices: Vec<u32>) -> PatchDomain {
    if !shape.output_winding_ccw {
        for t in indices.chunks_exact_mut(3) {
            t.swap(1, 2);
        }
    }
    domain.shrink_to_fit();
    indices.shrink_to_fit();
    PatchDomain { domain, indices }
}

/// Generate the domain triangulation for one patch. `Ok(None)` = patch culled by a
/// non-positive/NaN factor. Edge vertices sit exactly at the edge factor's spacing
/// positions, so two patches sharing an edge factor share edge vertices
/// (crack-free); the interior triangulation is ours (Metal does not specify it).
pub fn generate_patch(shape: &TessellationShape, factors: &Factors) -> Result<Option<PatchDomain>, PlanError> {
    shape.validate()?;
    let (edge_f, n_edge, inside_f, n_inside) = factors.all();
    let mut edge_pos: Vec<Vec<f32>> = Vec::new();
    for k in 0..n_edge {
        match segment_positions(shape.partition, edge_f[k], shape.max_factor) {
            Some(p) => edge_pos.push(p),
            None => return Ok(None),
        }
    }
    let mut inside_pos: Vec<Vec<f32>> = Vec::new();
    for k in 0..n_inside {
        match segment_positions(shape.partition, inside_f[k], shape.max_factor) {
            Some(p) => inside_pos.push(p),
            None => return Ok(None),
        }
    }
    match shape.patch_type {
        PatchType::Triangle => Ok(Some(generate_triangle(shape, &edge_pos, &inside_pos[0]))),
        PatchType::Quad => Ok(Some(generate_quad(shape, &edge_pos, &inside_pos[0], &inside_pos[1]))),
        PatchType::None => unreachable!("validated above"),
    }
}

fn generate_triangle(shape: &TessellationShape, edge: &[Vec<f32>], inside: &[f32]) -> PatchDomain {
    let n = segments_of(inside);
    let equal_spacing = |p: &[f32]| {
        let m = segments_of(p);
        p.iter().enumerate().all(|(k, &x)| (x - k as f32 / m as f32).abs() < 1e-6)
    };
    // Fast path: uniform subdivision, the textbook barycentric grid.
    if edge.iter().all(|p| segments_of(p) == n && equal_spacing(p)) && equal_spacing(inside) {
        let mut domain = Vec::new();
        let mut index_of = vec![vec![0u32; (n + 1) as usize]; (n + 1) as usize];
        // Rows of constant corner-2 weight: row r has n+1-r points.
        for r in 0..=n {
            for c in 0..=(n - r) {
                let w2 = r as f32 / n as f32;
                let w1 = c as f32 / n as f32;
                let w0 = 1.0 - w1 - w2;
                index_of[r as usize][c as usize] = domain.len() as u32;
                domain.push([w0, w1, w2]);
            }
        }
        let mut indices = Vec::new();
        for r in 0..n {
            for c in 0..(n - r) {
                let a = index_of[r as usize][c as usize];
                let b = index_of[r as usize][c as usize + 1];
                let d = index_of[r as usize + 1][c as usize];
                indices.extend_from_slice(&[a, b, d]);
                if c + 1 < n - r {
                    let e = index_of[r as usize + 1][c as usize + 1];
                    indices.extend_from_slice(&[b, e, d]);
                }
            }
        }
        return finish(shape, domain, indices);
    }
    // General path: outer boundary loop at edge spacing + inset inner triangle
    // subdivided uniformly, stitched by an annulus.
    let mut domain: Vec<[f32; 3]> = Vec::new();
    let mut outer: Vec<(f32, u32)> = Vec::new();
    // Edge 0: corner0->corner1 (w2=0), edge 1: corner1->corner2 (w0=0),
    // edge 2: corner2->corner0 (w1=0). Start point of each edge only; the next
    // edge supplies the corner.
    for (side, p) in edge.iter().enumerate() {
        let m = segments_of(p);
        for k in 0..m {
            let t = p[k as usize];
            let w = match side {
                0 => [1.0 - t, t, 0.0],
                1 => [0.0, 1.0 - t, t],
                _ => [t, 0.0, 1.0 - t],
            };
            outer.push((side as f32 + k as f32 / m as f32, domain.len() as u32));
            domain.push(w);
        }
    }
    // Inner triangle: corners pulled toward the centroid by `inset`.
    let inset = 0.5 / (n as f32 + 1.0);
    let corner = |c: usize| {
        let mut w = [inset / 3.0; 3];
        w[c] += 1.0 - inset;
        w
    };
    let (ca, cb, cc) = (corner(0), corner(1), corner(2));
    // Inner grid, same layout as the fast path but in inset barycentric space:
    // point (r, c) = ca + (c/n)(cb-ca) + (r/n)(cc-ca) mapped through corner().
    let mut index_of = vec![vec![0u32; (n + 1) as usize]; (n + 1) as usize];
    for r in 0..=n {
        for c in 0..=(n - r) {
            // Direct barycentric combination of the inset corners.
            let (w0, w1, w2) = ((n - r - c) as f32 / n as f32, c as f32 / n as f32, r as f32 / n as f32);
            let w = [
                ca[0] * w0 + cb[0] * w1 + cc[0] * w2,
                ca[1] * w0 + cb[1] * w1 + cc[1] * w2,
                ca[2] * w0 + cb[2] * w1 + cc[2] * w2,
            ];
            index_of[r as usize][c as usize] = domain.len() as u32;
            domain.push(w);
        }
    }
    let mut indices = Vec::new();
    for r in 0..n {
        for c in 0..(n - r) {
            let a = index_of[r as usize][c as usize];
            let b = index_of[r as usize][c as usize + 1];
            let d = index_of[r as usize + 1][c as usize];
            indices.extend_from_slice(&[a, b, d]);
            if c + 1 < n - r {
                let e = index_of[r as usize + 1][c as usize + 1];
                indices.extend_from_slice(&[b, e, d]);
            }
        }
    }
    // Inner boundary loop CCW: bottom row (r=0, c=0..n), hypotenuse
    // (c=n-r), left column (c=0, r descending).
    let mut inner: Vec<(f32, u32)> = Vec::new();
    for c in 0..n {
        inner.push((c as f32 / n as f32, index_of[0][c as usize]));
    }
    for r in 0..n {
        inner.push((1.0 + r as f32 / n as f32, index_of[r as usize][(n - r) as usize]));
    }
    for r in 0..n {
        inner.push((2.0 + r as f32 / n as f32, index_of[(n - r) as usize][0]));
    }
    stitch_loops(&outer, &inner, 3.0, &mut indices);
    finish(shape, domain, indices)
}

fn generate_quad(shape: &TessellationShape, edge: &[Vec<f32>], inside_u: &[f32], inside_v: &[f32]) -> PatchDomain {
    let (nu, nv) = (segments_of(inside_u), segments_of(inside_v));
    let same = |a: &[f32], b: &[f32]| a.len() == b.len() && a.iter().zip(b).all(|(x, y)| (x - y).abs() < 1e-6);
    // Fast path: edge spacing matches the inside grid on every side.
    // Bottom/top run along u (top is right-to-left), left/right along v.
    let top_rev: Vec<f32> = edge[2].iter().rev().map(|x| 1.0 - x).collect();
    let left_rev: Vec<f32> = edge[3].iter().rev().map(|x| 1.0 - x).collect();
    if same(&edge[0], inside_u) && same(&top_rev, inside_u) && same(&edge[1], inside_v) && same(&left_rev, inside_v) {
        let mut domain = Vec::new();
        for j in 0..=nv {
            for i in 0..=nu {
                domain.push([inside_u[i as usize], inside_v[j as usize], 0.0]);
            }
        }
        let mut indices = Vec::new();
        let stride = nu + 1;
        for j in 0..nv {
            for i in 0..nu {
                let a = j * stride + i;
                indices.extend_from_slice(&[a, a + 1, a + stride, a + 1, a + stride + 1, a + stride]);
            }
        }
        return finish(shape, domain, indices);
    }
    // General path: outer loop at edge spacing + inset inner grid + annulus.
    let mut domain: Vec<[f32; 3]> = Vec::new();
    let mut outer: Vec<(f32, u32)> = Vec::new();
    for (side, p) in edge.iter().enumerate() {
        let m = segments_of(p);
        for k in 0..m {
            let t = p[k as usize];
            let uv = match side {
                0 => [t, 0.0, 0.0],
                1 => [1.0, t, 0.0],
                2 => [1.0 - t, 1.0, 0.0],
                _ => [0.0, 1.0 - t, 0.0],
            };
            outer.push((side as f32 + k as f32 / m as f32, domain.len() as u32));
            domain.push(uv);
        }
    }
    let (a, b) = (0.5 / (nu as f32 + 1.0), 0.5 / (nv as f32 + 1.0));
    let inner_base = domain.len() as u32;
    for j in 0..=nv {
        for i in 0..=nu {
            domain.push([
                a + (1.0 - 2.0 * a) * i as f32 / nu as f32,
                b + (1.0 - 2.0 * b) * j as f32 / nv as f32,
                0.0,
            ]);
        }
    }
    let stride = nu + 1;
    let at = |i: u32, j: u32| inner_base + j * stride + i;
    let mut indices = Vec::new();
    for j in 0..nv {
        for i in 0..nu {
            let v = at(i, j);
            indices.extend_from_slice(&[v, v + 1, v + stride, v + 1, v + stride + 1, v + stride]);
        }
    }
    let mut inner: Vec<(f32, u32)> = Vec::new();
    for i in 0..nu {
        inner.push((i as f32 / nu as f32, at(i, 0)));
    }
    for j in 0..nv {
        inner.push((1.0 + j as f32 / nv as f32, at(nu, j)));
    }
    for i in 0..nu {
        inner.push((2.0 + i as f32 / nu as f32, at(nu - i, nv)));
    }
    for j in 0..nv {
        inner.push((3.0 + j as f32 / nv as f32, at(0, nv - j)));
    }
    stitch_loops(&outer, &inner, 4.0, &mut indices);
    finish(shape, domain, indices)
}

/// Worst-case generated counts for one patch at the shape's max factor (arena
/// sizing bound; actual counts come from the factors and are <= these).
pub fn worst_case_counts(shape: &TessellationShape) -> (u64, u64) {
    let f = shape.max_factor as u64;
    match shape.patch_type {
        // General path bound: outer loop 4f + inner grid (f+1)^2 vertices;
        // annulus (4f + 4f) + 2f^2 triangles.
        PatchType::Quad => (4 * f + (f + 1) * (f + 1), 2 * f * f + 8 * f),
        // Outer loop 3f + inner grid (f+1)(f+2)/2; annulus 6f + f^2 triangles.
        PatchType::Triangle => (3 * f + (f + 1) * (f + 2) / 2, f * f + 6 * f),
        PatchType::None => (0, 0),
    }
}

fn align_up(v: u64, a: u64) -> u64 {
    v.div_ceil(a) * a
}

/// Arena layout for one drawPatches: generated domain records + indices (worst
/// case at max factor, since factors are GPU-written), factor buffer, control
/// point index buffer, indirect draw arguments and per-patch counts.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TessellationArena {
    pub domain_bytes: u64,
    pub index_bytes: u64,
    pub factor_bytes: u64,
    pub control_point_index_bytes: u64,
    pub indirect_bytes: u64,
    pub counts_bytes: u64,
    pub total_bytes: u64,
    pub worst_vertices: u64,
    pub worst_triangles: u64,
}

pub fn plan_arena(shape: &TessellationShape, patches: u64, instances: u64) -> Result<TessellationArena, PlanError> {
    shape.validate()?;
    if patches == 0 || instances == 0 {
        return Err(PlanError::InvalidArgument("drawPatches with zero patches or instances"));
    }
    let draws = patches.checked_mul(instances).ok_or(PlanError::Exhausted("patch instance count overflow"))?;
    let (vpp, tpp) = worst_case_counts(shape);
    let worst_vertices = draws.checked_mul(vpp).ok_or(PlanError::Exhausted("tessellation vertex count overflow"))?;
    let worst_triangles = draws.checked_mul(tpp).ok_or(PlanError::Exhausted("tessellation triangle count overflow"))?;
    if worst_vertices > u32::MAX as u64 {
        return Err(PlanError::Exhausted("tessellation generated vertices exceed u32 index space"));
    }
    let domain_bytes = align_up(worst_vertices * DOMAIN_RECORD_BYTES, ARENA_ALIGNMENT);
    let index_bytes = align_up(worst_triangles * 3 * 4, ARENA_ALIGNMENT);
    let factor_bytes = align_up(shape.factor_step.factor_count(patches, instances) * shape.factor_struct_bytes(), ARENA_ALIGNMENT);
    let control_point_index_bytes =
        align_up(patches * shape.control_points as u64 * shape.control_point_index.bytes(), ARENA_ALIGNMENT);
    let indirect_bytes = align_up(INDIRECT_ARGS_BYTES, ARENA_ALIGNMENT);
    let counts_bytes = align_up(draws * 8, ARENA_ALIGNMENT); // vertex+triangle count per patch instance
    let total_bytes = domain_bytes + index_bytes + factor_bytes + control_point_index_bytes + indirect_bytes + counts_bytes;
    Ok(TessellationArena {
        domain_bytes,
        index_bytes,
        factor_bytes,
        control_point_index_bytes,
        indirect_bytes,
        counts_bytes,
        total_bytes,
        worst_vertices,
        worst_triangles,
    })
}

/// Traffic model for one draw at a uniform factor (all edge/inside factors equal):
/// the compute generator writes domain+index, IDVS reads them back. This is the
/// whole cost of simulation vs a (nonexistent) fixed-function tessellator, whose
/// domain generation is on-chip.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TessellationCost {
    pub vertices: u64,
    pub triangles: u64,
    pub arena_write_bytes: u64,
    pub arena_read_bytes: u64,
}

pub fn cost_uniform(shape: &TessellationShape, patches: u64, instances: u64, factor: f32) -> Result<TessellationCost, PlanError> {
    shape.validate()?;
    let factors = match shape.patch_type {
        PatchType::Triangle => Factors::Triangle { edge: [factor; 3], inside: factor },
        PatchType::Quad => Factors::Quad { edge: [factor; 4], inside: [factor; 2] },
        PatchType::None => unreachable!("validated above"),
    };
    let one = generate_patch(shape, &factors)?.ok_or(PlanError::InvalidArgument("uniform factor culls the patch"))?;
    let draws = patches.saturating_mul(instances);
    let vertices = one.vertices() * draws;
    let triangles = one.triangles() * draws;
    let bytes = vertices * DOMAIN_RECORD_BYTES + triangles * 3 * 4;
    Ok(TessellationCost { vertices, triangles, arena_write_bytes: bytes, arena_read_bytes: bytes })
}

/// What still has to exist before `supportsTessellation` may report YES.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct TessellationStatus {
    /// AIR [[patch]] / [[patch_control_point]] / [[position_in_patch]] lowering in
    /// the compiler (vertex function reads domain + control points from buffers).
    pub compiler_patch_lowering: bool,
    /// Encoder drawPatches + setTessellationFactorBuffer recording and the emit
    /// sequence compute-generate -> IDVS indirect indexed draw.
    pub encoder_wiring: bool,
    /// Apple factor edge-order mapping pinned and a device run matching this
    /// module's golden model (counts + pixels).
    pub device_verified: bool,
}

impl TessellationStatus {
    pub fn api_advertisable(&self) -> bool {
        self.compiler_patch_lowering && self.encoder_wiring && self.device_verified
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn quad_shape(partition: PartitionMode) -> TessellationShape {
        TessellationShape {
            patch_type: PatchType::Quad,
            control_points: 16,
            partition,
            max_factor: 64,
            factor_step: FactorStep::PerPatch,
            control_point_index: ControlPointIndex::UInt32,
            output_winding_ccw: true,
        }
    }
    fn tri_shape(partition: PartitionMode) -> TessellationShape {
        TessellationShape { patch_type: PatchType::Triangle, control_points: 10, ..quad_shape(partition) }
    }

    fn domain_area(d: &PatchDomain, triangle: bool) -> f64 {
        // Signed area in (u,v) for quad, in (w1,w2) for triangle (domain area 1/2).
        d.indices
            .chunks_exact(3)
            .map(|t| {
                let (a, b, c) = (d.domain[t[0] as usize], d.domain[t[1] as usize], d.domain[t[2] as usize]);
                let xy = |p: [f32; 3]| if triangle { (p[1], p[2]) } else { (p[0], p[1]) };
                let (ax, ay) = xy(a);
                let (bx, by) = xy(b);
                let (cx, cy) = xy(c);
                ((bx - ax) as f64 * (cy - ay) as f64 - (cx - ax) as f64 * (by - ay) as f64) / 2.0
            })
            .sum()
    }

    #[test]
    fn half_decode() {
        assert_eq!(half_to_f32(0x3c00), 1.0);
        assert_eq!(half_to_f32(0x4000), 2.0);
        assert_eq!(half_to_f32(0x0000), 0.0);
        assert_eq!(half_to_f32(0x8000), -0.0);
        assert!(half_to_f32(0x7e00).is_nan());
        assert_eq!(half_to_f32(0x3555), 0.333251953125);
    }

    #[test]
    fn partition_rounding_and_culling() {
        let seg = |m, f| segment_positions(m, f, 64).map(|p| p.len() - 1);
        assert_eq!(seg(PartitionMode::Pow2, 3.0), Some(4));
        assert_eq!(seg(PartitionMode::Pow2, 4.1), Some(8));
        assert_eq!(seg(PartitionMode::Integer, 3.1), Some(4));
        assert_eq!(seg(PartitionMode::FractionalOdd, 4.0), Some(5));
        assert_eq!(seg(PartitionMode::FractionalOdd, 5.0), Some(5));
        assert_eq!(seg(PartitionMode::FractionalEven, 3.0), Some(4));
        assert_eq!(seg(PartitionMode::FractionalEven, 1.0), Some(2));
        assert_eq!(seg(PartitionMode::Integer, 100.0), Some(64)); // clamped to max
        assert_eq!(seg(PartitionMode::Integer, 0.0), None);
        assert_eq!(seg(PartitionMode::Integer, -2.0), None);
        assert_eq!(seg(PartitionMode::Integer, f32::NAN), None);
        // Fractional spacing: equal at the exact factor, end segments shrink below it.
        let p = segment_positions(PartitionMode::FractionalOdd, 5.0, 64).unwrap();
        assert!(p.iter().enumerate().all(|(k, &x)| (x - k as f32 / 5.0).abs() < 1e-6));
        let p = segment_positions(PartitionMode::FractionalOdd, 4.0, 64).unwrap();
        assert_eq!(p.len(), 6);
        assert!(p[1] < 0.2 && (p[2] - p[1] - 0.25).abs() < 1e-6, "end segment shorter: {p:?}");
        assert!((p[5] - 1.0).abs() < 1e-6);
    }

    #[test]
    fn uniform_counts_and_area() {
        for f in [1.0f32, 2.0, 3.0, 4.0, 8.0, 16.0, 64.0] {
            let n = f as u64;
            let q = generate_patch(&quad_shape(PartitionMode::Integer), &Factors::Quad { edge: [f; 4], inside: [f; 2] })
                .unwrap()
                .unwrap();
            assert_eq!(q.vertices(), (n + 1) * (n + 1), "quad verts f={f}");
            assert_eq!(q.triangles(), 2 * n * n, "quad tris f={f}");
            assert!((domain_area(&q, false) - 1.0).abs() < 1e-5, "quad area f={f}: {}", domain_area(&q, false));
            let t = generate_patch(&tri_shape(PartitionMode::Integer), &Factors::Triangle { edge: [f; 3], inside: f })
                .unwrap()
                .unwrap();
            assert_eq!(t.vertices(), (n + 1) * (n + 2) / 2, "tri verts f={f}");
            assert_eq!(t.triangles(), n * n, "tri tris f={f}");
            assert!((domain_area(&t, true) - 0.5).abs() < 1e-5, "tri area f={f}: {}", domain_area(&t, true));
            for d in [&q, &t] {
                assert!(d.indices.iter().all(|&i| (i as u64) < d.vertices()));
            }
        }
    }

    #[test]
    fn mismatched_edge_inside_is_crack_free_and_covers() {
        // Terrain-style: inside 16, edges at neighbour-minimum factors.
        let q = generate_patch(
            &quad_shape(PartitionMode::Integer),
            &Factors::Quad { edge: [8.0, 4.0, 16.0, 2.0], inside: [16.0, 16.0] },
        )
        .unwrap()
        .unwrap();
        assert!((domain_area(&q, false) - 1.0).abs() < 1e-5, "quad annulus area {}", domain_area(&q, false));
        // Bottom edge vertices exactly at k/8.
        let mut bottom: Vec<f32> = q.domain.iter().filter(|d| d[1] == 0.0).map(|d| d[0]).collect();
        bottom.sort_by(|a, b| a.partial_cmp(b).unwrap());
        assert_eq!(bottom.len(), 9);
        assert!(bottom.iter().enumerate().all(|(k, &x)| (x - k as f32 / 8.0).abs() < 1e-6));
        let t = generate_patch(
            &tri_shape(PartitionMode::FractionalOdd),
            &Factors::Triangle { edge: [3.0, 7.0, 1.0], inside: 9.0 },
        )
        .unwrap()
        .unwrap();
        assert!((domain_area(&t, true) - 0.5).abs() < 1e-5, "tri annulus area {}", domain_area(&t, true));
        // Barycentric weights sum to 1 everywhere.
        assert!(t.domain.iter().all(|w| (w[0] + w[1] + w[2] - 1.0).abs() < 1e-5));
    }

    #[test]
    fn culling_and_winding() {
        let culled = generate_patch(&quad_shape(PartitionMode::Integer), &Factors::Quad { edge: [0.0, 4.0, 4.0, 4.0], inside: [4.0; 2] })
            .unwrap();
        assert!(culled.is_none());
        let mut cw = quad_shape(PartitionMode::Integer);
        cw.output_winding_ccw = false;
        let d = generate_patch(&cw, &Factors::Quad { edge: [2.0; 4], inside: [2.0; 2] }).unwrap().unwrap();
        assert!((domain_area(&d, false) + 1.0).abs() < 1e-5);
    }

    #[test]
    fn arena_and_cost_numbers() {
        // 1024 quad patches, factor 16 uniform: 289 verts + 512 tris per patch.
        let shape = quad_shape(PartitionMode::Integer);
        let cost = cost_uniform(&shape, 1024, 1, 16.0).unwrap();
        assert_eq!(cost.vertices, 289 * 1024);
        assert_eq!(cost.triangles, 512 * 1024);
        assert_eq!(cost.arena_write_bytes, 289 * 1024 * 16 + 512 * 1024 * 12);
        // Worst case at max factor 64 bounds the uniform-64 counts.
        let (v, t) = worst_case_counts(&shape);
        let c64 = cost_uniform(&shape, 1, 1, 64.0).unwrap();
        assert!(v >= c64.vertices && t >= c64.triangles);
        assert_eq!((c64.vertices, c64.triangles), (4225, 8192));
        let arena = plan_arena(&shape, 1024, 1).unwrap();
        assert_eq!(arena.factor_bytes, 12288); // 1024 patches * 12 B
        assert!(arena.total_bytes >= arena.domain_bytes + arena.index_bytes);
        // Factor step sizing.
        assert_eq!(FactorStep::Constant.factor_count(100, 4), 1);
        assert_eq!(FactorStep::PerPatchAndPerInstance.factor_count(100, 4), 400);
    }

    #[test]
    fn validation_and_gate() {
        let mut s = quad_shape(PartitionMode::Integer);
        s.control_points = 33;
        assert!(s.validate().is_err());
        s.control_points = 16;
        s.max_factor = 65;
        assert!(s.validate().is_err());
        assert!(!TessellationStatus::default().api_advertisable());
        assert!(TessellationStatus { compiler_patch_lowering: true, encoder_wiring: true, device_verified: true }.api_advertisable());
    }
}

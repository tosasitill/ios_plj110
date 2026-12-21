// SPDX-License-Identifier: MIT
//! Metal rasterization rate maps / variable rate shading for Mali-G1 Ultra
//! (MT6993, gpu_id 0xe8800010). Evidence chain: docs/rasterization-rate.md.
//!
//! Hardware verdict: native VRS state exists in the v14 descriptor set and is
//! emittable in principle -- `Primitive Flags 2` carries a per-draw VRS rate
//! (1x1..4x4) plus two combiners, the fragment register file has a
//! `VRS_IMAGE` slot (48) holding a granule size (8x8/16x16/32x32) and a plane
//! address, and DCD Flags 0 has `Disable VRS Clamp 2x2`. The MT6993 DT only
//! declares `mali@48000000` (`arm,mali-valhall`); capability comes from the
//! GPU arch (14), not DT properties. PanVK does not implement
//! VK_KHR_fragment_shading_rate, so Mesa gives the descriptor layout but no
//! worked example of the VRS image plane texel format/stride: that layout is
//! UNVERIFIED here and gated (see `VrsImagePlan::layout_verified`).
//!
//! Metal semantics are NOT Vulkan fragment-shading-rate semantics. A Metal
//! rate map compresses rendering into a smaller physical framebuffer
//! (`physicalSizeForLayer:` < screen size); the app then unwarps using
//! `mapScreenToPhysicalCoordinates:` / the parameter buffer. Mali VRS alone
//! shades coarsely into a full-size framebuffer, which would leave the
//! compressed layout the app expects unwritten. So the Metal-correct path is
//! a separable banded warp: each axis' piecewise-linear quality function is
//! quantized (rounding quality UP, as the Metal header permits) to per-band
//! scales in {1, 1/2, 1/4}; a draw is replayed once per band cell with an
//! affine viewport mapping that cell's screen rect onto its physical rect
//! and a scissor clipping to the physical rect. Fragment invocations then
//! equal physical pixels (a real saving, not a relabel), at the cost of
//! vertex replay per cell -- quantified by `LayerPlan::estimate`. A uniform
//! map degenerates to one cell and can additionally set the native per-draw
//! VRS rate. The native VRS image path is planned for full-size internal
//! passes only and must never be combined with the banded warp (that would
//! apply the rate twice and undershoot the requested quality).
//!
//! Nothing here advertises the API: `RateStatus::api_advertisable` stays
//! false until encoder/device wiring and on-device verification exist.

use crate::draw::pack_words;
use crate::mali_v14::enums::{fragment_sr, vrs_combiner, vrs_draw_rate, vrs_image_rate};
use crate::mali_v14::{PrimitiveFlags2, VRSImage};
use crate::PlanError;

/// gpu_id read on device; Mesa pan_model maps PAN_PROD_ID(14,8,0) variant 4
/// to "G1-Ultra" (arch 14).
pub const GPU_ID_G1_ULTRA: u64 = 0xe880_0010;
/// Fragment register-file slot of the VRS image descriptor (v14 genxml).
pub const FRAGMENT_SR_VRS_IMAGE: u32 = fragment_sr::VRS_IMAGE;
/// Physical granularity we report/quantize to. 16 matches the middle native
/// VRS granule and keeps band counts (hence vertex replay) bounded; 8 would
/// double replay cells for finer quality steps, 32 coarsens the warp.
pub const PHYSICAL_GRANULARITY: u32 = 16;
/// Lowest scale we ever emit (quality 0 maps here, rounded up). Matches the
/// coarsest native VRS rate, 4x4.
pub const MIN_SCALE: f32 = 0.25;
/// Layers we plan for (render_target_layer_index selects the layer).
pub const MAX_LAYERS: usize = 8;
/// Sample-count cap per axis (descriptor sanity bound, fail closed above).
pub const MAX_SAMPLES_PER_AXIS: usize = 4096;

fn invalid(s: &'static str) -> PlanError {
    PlanError::InvalidArgument(s)
}

/// Quantize a requested quality in [0,1] UP to an emittable scale. The
/// result is always >= the request (except the documented floor: quality
/// below MIN_SCALE still gets MIN_SCALE, which is also >= the request), so
/// rendered quality never undershoots what the app asked for.
pub fn quantize_scale(quality: f32) -> f32 {
    if quality > 0.5 {
        1.0
    } else if quality > 0.25 {
        0.5
    } else {
        MIN_SCALE
    }
}

/// One axis band: screen [screen_start, screen_end) maps affinely onto
/// physical [phys_start, phys_end) at `scale` (phys_len/screen_len, which
/// may exceed the nominal quantized scale on a partial tail band because
/// phys_len is ceiled -- never below it).
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Band {
    pub screen_start: u32,
    pub screen_end: u32,
    pub phys_start: u32,
    pub phys_end: u32,
    pub scale: f32,
}

impl Band {
    pub fn screen_len(&self) -> u32 {
        self.screen_end - self.screen_start
    }
    pub fn phys_len(&self) -> u32 {
        self.phys_end - self.phys_start
    }
    pub fn effective_scale(&self) -> f32 {
        self.phys_len() as f32 / self.screen_len() as f32
    }
}

/// A compiled axis: the app's quality samples plus the quantized bands.
#[derive(Clone, Debug, PartialEq)]
pub struct AxisMap {
    pub screen: u32,
    pub samples: Vec<f32>,
    pub bands: Vec<Band>,
    pub physical: u32,
}

impl AxisMap {
    /// Quality PLF value at screen coordinate `x` in [0, screen]: samples
    /// are equidistant, first at the near edge, last at the far edge.
    pub fn quality_at(&self, x: f32) -> f32 {
        let n = self.samples.len();
        if n == 1 {
            return self.samples[0];
        }
        let t = (x / self.screen as f32).clamp(0.0, 1.0) * (n - 1) as f32;
        let i = (t.floor() as usize).min(n - 2);
        let f = t - i as f32;
        self.samples[i] * (1.0 - f) + self.samples[i + 1] * f
    }

    fn band_at_screen(&self, x: f32) -> &Band {
        let xi = x.clamp(0.0, self.screen as f32);
        self.bands
            .iter()
            .find(|b| xi < b.screen_end as f32)
            .unwrap_or_else(|| self.bands.last().expect("bands non-empty"))
    }

    fn band_at_physical(&self, p: f32) -> &Band {
        let pi = p.clamp(0.0, self.physical as f32);
        self.bands
            .iter()
            .find(|b| pi < b.phys_end as f32)
            .unwrap_or_else(|| self.bands.last().expect("bands non-empty"))
    }

    /// mapScreenToPhysicalCoordinates for this axis (monotonic, <= input).
    pub fn screen_to_physical(&self, x: f32) -> f32 {
        let b = self.band_at_screen(x);
        let t = (x - b.screen_start as f32) / b.screen_len() as f32;
        b.phys_start as f32 + t.clamp(0.0, 1.0) * b.phys_len() as f32
    }

    /// mapPhysicalToScreenCoordinates for this axis (inverse of the above).
    pub fn physical_to_screen(&self, p: f32) -> f32 {
        let b = self.band_at_physical(p);
        let t = (p - b.phys_start as f32) / b.phys_len() as f32;
        b.screen_start as f32 + t.clamp(0.0, 1.0) * b.screen_len() as f32
    }

    pub fn is_full_rate(&self) -> bool {
        self.bands.iter().all(|b| b.scale == 1.0)
    }
}

fn compile_axis(screen: u32, samples: &[f32], granule: u32) -> Result<AxisMap, PlanError> {
    if screen == 0 {
        return Err(invalid("rate map screen size is zero"));
    }
    if samples.is_empty() || samples.len() > MAX_SAMPLES_PER_AXIS {
        return Err(invalid("rate map sample count out of range"));
    }
    if granule == 0 || !granule.is_power_of_two() {
        return Err(invalid("rate map granule is not a power of two"));
    }
    let mut clamped = Vec::with_capacity(samples.len());
    for &q in samples {
        if !q.is_finite() {
            return Err(invalid("rate map quality sample is not finite"));
        }
        clamped.push(q.clamp(0.0, 1.0));
    }
    let probe = AxisMap {
        screen,
        samples: clamped,
        bands: Vec::new(),
        physical: 0,
    };
    let mut bands: Vec<Band> = Vec::new();
    let mut phys = 0u32;
    let mut start = 0u32;
    while start < screen {
        let end = (start + granule).min(screen);
        // Round quality up over the whole granule: take the PLF maximum on
        // [start, end] (endpoints plus any sample knots inside).
        let mut qmax = probe
            .quality_at(start as f32)
            .max(probe.quality_at(end as f32));
        let n = probe.samples.len();
        if n > 1 {
            for i in 0..n {
                let x = i as f32 * screen as f32 / (n - 1) as f32;
                if x > start as f32 && x < end as f32 {
                    qmax = qmax.max(probe.samples[i]);
                }
            }
        }
        let scale = quantize_scale(qmax);
        let phys_len = ((end - start) as f32 * scale).ceil().max(1.0) as u32;
        match bands.last_mut() {
            Some(last) if last.scale == scale && last.screen_end == start => {
                last.screen_end = end;
                last.phys_end += phys_len;
            }
            _ => bands.push(Band {
                screen_start: start,
                screen_end: end,
                phys_start: phys,
                phys_end: phys + phys_len,
                scale,
            }),
        }
        phys += phys_len;
        start = end;
    }
    Ok(AxisMap {
        screen,
        samples: probe.samples,
        bands,
        physical: phys,
    })
}

/// How a layer is executed.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RateStrategy {
    /// All scales 1: physical == screen, no warp, no VRS state.
    FullRate,
    /// One band per axis: single affine viewport; the native per-draw VRS
    /// rate may also be set (see `native_draw_rate`).
    UniformWarp,
    /// Multiple bands: replay draws per cell with viewport+scissor per cell.
    BandedWarp,
}

/// Cost/quality accounting for one layer. Fragment invocations are physical
/// pixels (the warp really shades fewer fragments); vertex work is replayed
/// once per cell. `relative_cost` mixes the two by the caller's measured
/// vertex share of frame cost -- it is a model, not a measurement.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct CostEstimate {
    pub fragment_invocations: u64,
    pub full_rate_fragments: u64,
    pub fragment_ratio: f32,
    pub vertex_replays: u32,
    pub relative_cost: f32,
}

#[derive(Clone, Debug, PartialEq)]
pub struct LayerPlan {
    pub x: AxisMap,
    pub y: AxisMap,
    pub strategy: RateStrategy,
}

impl LayerPlan {
    pub fn physical_size(&self) -> (u32, u32) {
        (self.x.physical, self.y.physical)
    }
    pub fn screen_size(&self) -> (u32, u32) {
        (self.x.screen, self.y.screen)
    }
    /// Draw replay count (band cells). 1 for FullRate/UniformWarp.
    pub fn cells(&self) -> u32 {
        (self.x.bands.len() * self.y.bands.len()) as u32
    }
    pub fn estimate(&self, vertex_share: f32) -> CostEstimate {
        let frag = u64::from(self.x.physical) * u64::from(self.y.physical);
        let full = u64::from(self.x.screen) * u64::from(self.y.screen);
        let ratio = frag as f32 / full as f32;
        let vs = vertex_share.clamp(0.0, 1.0);
        CostEstimate {
            fragment_invocations: frag,
            full_rate_fragments: full,
            fragment_ratio: ratio,
            vertex_replays: self.cells(),
            relative_cost: vs * self.cells() as f32 + (1.0 - vs) * ratio,
        }
    }
    /// Execution recommendation at a measured vertex-cost share. Banded
    /// replay multiplies vertex work by the cell count, so for a foveated
    /// 1024x1024 map (25 cells, fragment ratio 0.47) it only wins when
    /// vertex work is under ~2% of frame cost; above that, rounding quality
    /// up to FullRate (physical == screen, always Metal-correct) is faster
    /// than the warp. The paths that avoid replay -- vertex-shader warp
    /// injection (compiler line) and native VRS image + resample to the
    /// physical layout (image layout unverified) -- are gated (RateStatus, docs) and are not selected here.
    pub fn recommended(&self, vertex_share: f32) -> RateStrategy {
        match self.strategy {
            RateStrategy::BandedWarp if self.estimate(vertex_share).relative_cost >= 1.0 => {
                RateStrategy::FullRate
            }
            s => s,
        }
    }
    /// Native per-draw VRS rate value for a uniform layer, if its scales are
    /// exactly a native rate. Fragment size = 1/scale per axis.
    pub fn native_draw_rate(&self) -> Option<u32> {
        if self.strategy == RateStrategy::BandedWarp {
            return None;
        }
        draw_rate_value(1.0 / self.x.bands[0].scale, 1.0 / self.y.bands[0].scale)
    }
}

/// v14 VRS draw-rate enum value for fragment size (w, h), each in {1,2,4}.
/// Encoding: low 2 bits log2(h), next 2 bits log2(w) (1x2=1, 2x1=4, 4x4=10).
pub fn draw_rate_value(frag_w: f32, frag_h: f32) -> Option<u32> {
    let log = |v: f32| -> Option<u32> {
        if v == 1.0 {
            Some(0)
        } else if v == 2.0 {
            Some(1)
        } else if v == 4.0 {
            Some(2)
        } else {
            None
        }
    };
    Some((log(frag_w)? << 2) | log(frag_h)?)
}

/// Pack Primitive Flags 2 (TILER_FLAGS2) with a VRS draw rate + combiners.
/// Combiner 0 combines draw rate with the VRS image rate, combiner 1 with
/// the primitive (per-vertex) rate, per Vulkan FSR ordering -- UNVERIFIED
/// which stage each combiner applies to on Mali; callers that only use the
/// draw rate should pass REPLACE/KEEP so the image/primitive rates cannot
/// silently coarsen further.
pub fn pack_primitive_flags2(
    draw_rate: u32,
    combiner0: u32,
    combiner1: u32,
    view_mask: u32,
) -> Result<u32, PlanError> {
    if draw_rate > vrs_draw_rate::_4X4
        || combiner0 > vrs_combiner::MUL
        || combiner1 > vrs_combiner::MUL
    {
        return Err(invalid("vrs rate/combiner out of range"));
    }
    let w = pack_words(|w| {
        PrimitiveFlags2 {
            vrs_draw_rate: draw_rate,
            vrs_combiner_0: combiner0,
            vrs_combiner_1: combiner1,
            view_mask,
        }
        .pack_into(w)
    })?;
    Ok(w[0])
}

/// Native VRS image plan for a FULL-SIZE pass (internal use; not the Metal
/// compressed layout). One byte per granule, Vulkan FSR texel encoding
/// `(log2(frag_w) << 2) | log2(frag_h)`, row-major, stride = texel width
/// rounded up to 64 bytes. `layout_verified` is false: Mesa/PanVK never
/// emits this plane, so texel format, stride alignment and origin are
/// unpinned until captured from the proprietary Android driver or probed on
/// device. Do not emit to hardware while unverified.
#[derive(Clone, Debug, PartialEq)]
pub struct VrsImagePlan {
    pub granule: u32,
    pub rate_enum: u32,
    pub texel_width: u32,
    pub texel_height: u32,
    pub stride_bytes: u32,
    pub bytes: Vec<u8>,
    pub layout_verified: bool,
}

pub fn plan_vrs_image(layer: &LayerPlan, granule: u32) -> Result<VrsImagePlan, PlanError> {
    let rate_enum = match granule {
        8 => vrs_image_rate::GRANULE_8X8,
        16 => vrs_image_rate::GRANULE_16X16,
        32 => vrs_image_rate::GRANULE_32X32,
        _ => return Err(invalid("vrs granule must be 8, 16 or 32")),
    };
    let (sw, sh) = layer.screen_size();
    let tw = sw.div_ceil(granule);
    let th = sh.div_ceil(granule);
    let stride = tw.div_ceil(64) * 64;
    let mut bytes = vec![0u8; (stride * th) as usize];
    let scale_at = |axis: &AxisMap, pos: u32| -> f32 {
        axis.bands
            .iter()
            .find(|b| pos < b.screen_end)
            .map(|b| b.scale)
            .unwrap_or(1.0)
    };
    for ty in 0..th {
        for tx in 0..tw {
            let sx = scale_at(&layer.x, (tx * granule).min(sw - 1));
            let sy = scale_at(&layer.y, (ty * granule).min(sh - 1));
            let v = draw_rate_value(1.0 / sx, 1.0 / sy).unwrap_or(vrs_draw_rate::_1X1);
            bytes[(ty * stride + tx) as usize] = v as u8;
        }
    }
    Ok(VrsImagePlan {
        granule,
        rate_enum,
        texel_width: tw,
        texel_height: th,
        stride_bytes: stride,
        bytes,
        layout_verified: false,
    })
}

/// Pack the 2-word VRS Image descriptor for fragment SR slot 48. The plane
/// address is stored shifted (field starts at bit 5); the generated packer
/// rejects addresses that do not fit 59 bits after the shift.
pub fn pack_vrs_image_descriptor(
    plan: &VrsImagePlan,
    plane_gpu_addr: u64,
) -> Result<[u32; 2], PlanError> {
    if plane_gpu_addr & 0x1f != 0 {
        return Err(invalid("vrs image plane address is not 32-byte aligned"));
    }
    VRSImage {
        vrs_image_rate: plan.rate_enum,
        vrs_image_plane: plane_gpu_addr >> 5,
    }
    .pack()
    .map_err(|_| invalid("vrs image descriptor does not pack"))
}

/// A compiled rate map (all layers share the screen size, per Metal).
#[derive(Clone, Debug, PartialEq)]
pub struct RateMapPlan {
    pub screen_width: u32,
    pub screen_height: u32,
    pub granule: u32,
    pub layers: Vec<LayerPlan>,
}

/// Compile a descriptor: per layer, (horizontal samples, vertical samples).
pub fn compile_rate_map(
    screen_width: u32,
    screen_height: u32,
    layers: &[(Vec<f32>, Vec<f32>)],
) -> Result<RateMapPlan, PlanError> {
    if layers.is_empty() || layers.len() > MAX_LAYERS {
        return Err(invalid("rate map layer count out of range"));
    }
    let mut out = Vec::with_capacity(layers.len());
    for (h, v) in layers {
        let x = compile_axis(screen_width, h, PHYSICAL_GRANULARITY)?;
        let y = compile_axis(screen_height, v, PHYSICAL_GRANULARITY)?;
        let strategy = if x.is_full_rate() && y.is_full_rate() {
            RateStrategy::FullRate
        } else if x.bands.len() == 1 && y.bands.len() == 1 {
            RateStrategy::UniformWarp
        } else {
            RateStrategy::BandedWarp
        };
        out.push(LayerPlan { x, y, strategy });
    }
    Ok(RateMapPlan {
        screen_width,
        screen_height,
        granule: PHYSICAL_GRANULARITY,
        layers: out,
    })
}

/// supportsRasterizationRateMapWithLayerCount: answer once wired. Planning
/// supports 1..=MAX_LAYERS; advertising is gated by `RateStatus`.
pub fn supports_layer_count(layer_count: usize) -> bool {
    (1..=MAX_LAYERS).contains(&layer_count)
}

/// Parameter-buffer payload for our own unwarp helper (NOT the opaque Apple
/// MSL `rasterization_rate_map` parameter format, which the compiler line
/// must define before `copyParameterDataToBuffer:` can serve app shaders
/// using that type). Layout, all little-endian u32/f32 words:
/// header [magic 'PLJR', version=1, screen_w, screen_h, layer_count,
/// granule], then per layer [x_band_count, y_band_count] and per band
/// [screen_start, screen_end, phys_start, phys_end] for x then y.
pub fn parameter_data(plan: &RateMapPlan) -> Vec<u8> {
    let mut words: Vec<u32> = vec![
        u32::from_le_bytes(*b"PLJR"),
        1,
        plan.screen_width,
        plan.screen_height,
        plan.layers.len() as u32,
        plan.granule,
    ];
    for layer in &plan.layers {
        words.push(layer.x.bands.len() as u32);
        words.push(layer.y.bands.len() as u32);
        for axis in [&layer.x, &layer.y] {
            for b in &axis.bands {
                words.extend([b.screen_start, b.screen_end, b.phys_start, b.phys_end]);
            }
        }
    }
    words.iter().flat_map(|w| w.to_le_bytes()).collect()
}

pub const PARAMETER_BUFFER_ALIGN: usize = 16;

/// Gate for advertising the API. All three must be true; today none are.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct RateStatus {
    /// Device object + supports/newRasterizationRateMap + render-pass
    /// descriptor acceptance wired through the encoders (banded replay).
    pub encoder_wired: bool,
    /// MSL rasterization_rate_map parameter type defined by the compiler.
    pub compiler_parameter_type: bool,
    /// Banded warp (and any native VRS state) verified on device.
    pub device_verified: bool,
}

impl RateStatus {
    pub fn api_advertisable(&self) -> bool {
        self.encoder_wired && self.compiler_parameter_type && self.device_verified
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn layer(h: Vec<f32>, v: Vec<f32>, w: u32, ht: u32) -> LayerPlan {
        compile_rate_map(w, ht, &[(h, v)])
            .unwrap()
            .layers
            .into_iter()
            .next()
            .unwrap()
    }

    #[test]
    fn full_quality_is_full_rate_identity() {
        let l = layer(vec![1.0, 1.0], vec![1.0, 1.0], 1254, 2760);
        assert_eq!(l.strategy, RateStrategy::FullRate);
        assert_eq!(l.physical_size(), (1254, 2760));
        assert_eq!(l.cells(), 1);
        assert_eq!(l.x.screen_to_physical(627.0), 627.0);
        assert_eq!(l.native_draw_rate(), Some(vrs_draw_rate::_1X1));
    }

    #[test]
    fn uniform_half_is_uniform_warp_with_native_rate() {
        let l = layer(vec![0.5, 0.5], vec![0.5, 0.5], 1024, 1024);
        assert_eq!(l.strategy, RateStrategy::UniformWarp);
        assert_eq!(l.physical_size(), (512, 512));
        assert_eq!(l.native_draw_rate(), Some(vrs_draw_rate::_2X2));
        let e = l.estimate(0.2);
        assert_eq!(e.fragment_ratio, 0.25);
        assert_eq!(e.vertex_replays, 1);
    }

    #[test]
    fn quality_zero_floors_at_quarter_scale() {
        let l = layer(vec![0.0, 0.0], vec![0.0, 0.0], 1024, 512);
        assert_eq!(l.physical_size(), (256, 128));
        assert_eq!(l.native_draw_rate(), Some(vrs_draw_rate::_4X4));
    }

    #[test]
    fn quantization_rounds_quality_up_never_down() {
        for q in [0.0, 0.1, 0.25, 0.26, 0.5, 0.51, 0.9, 1.0] {
            assert!(quantize_scale(q) >= q, "q={q}");
        }
        assert_eq!(quantize_scale(0.26), 0.5);
        assert_eq!(quantize_scale(0.51), 1.0);
    }

    #[test]
    fn foveated_map_bands_and_mapping_roundtrip() {
        // Center full quality, edges low: classic foveation PLF.
        let l = layer(vec![0.0, 1.0, 0.0], vec![0.0, 1.0, 0.0], 1024, 1024);
        assert_eq!(l.strategy, RateStrategy::BandedWarp);
        assert!(l.physical_size().0 < 1024 && l.physical_size().0 > 256);
        assert!(l.cells() > 1 && l.cells() <= 25, "cells={}", l.cells());
        for x in [0.0, 100.0, 256.0, 512.0, 768.0, 1023.0, 1024.0] {
            let p = l.x.screen_to_physical(x);
            assert!(p <= x + 0.001, "x={x} p={p}");
            let back = l.x.physical_to_screen(p);
            assert!((back - x).abs() < 0.01, "x={x} p={p} back={back}");
        }
        // Center band is full rate.
        assert!(l
            .x
            .bands
            .iter()
            .any(|b| b.scale == 1.0 && b.screen_start <= 512 && 512 < b.screen_end));
        let e = l.estimate(0.1);
        assert!(e.fragment_ratio < 1.0 && e.fragment_ratio > 0.0625);
    }

    #[test]
    fn tail_band_ceils_physical_length() {
        // 1254 = 78*16 + 6: tail of 6px at 1/4 scale ceils to 2 physical px.
        let l = layer(vec![0.0, 0.0], vec![1.0, 1.0], 1254, 64);
        let last = l.x.bands.last().unwrap();
        assert_eq!(last.screen_len(), 1254);
        assert_eq!(l.x.physical, 78 * 4 + 2);
        assert!(last.effective_scale() >= MIN_SCALE);
    }

    #[test]
    fn invalid_descriptors_fail_closed() {
        assert!(compile_rate_map(0, 64, &[(vec![1.0], vec![1.0])]).is_err());
        assert!(compile_rate_map(64, 64, &[]).is_err());
        assert!(compile_rate_map(64, 64, &[(vec![f32::NAN], vec![1.0])]).is_err());
        assert!(compile_rate_map(64, 64, &[(vec![], vec![1.0])]).is_err());
        let many: Vec<_> = (0..MAX_LAYERS + 1)
            .map(|_| (vec![1.0], vec![1.0]))
            .collect();
        assert!(compile_rate_map(64, 64, &many).is_err());
        assert!(supports_layer_count(1) && supports_layer_count(MAX_LAYERS));
        assert!(!supports_layer_count(0) && !supports_layer_count(MAX_LAYERS + 1));
    }

    #[test]
    fn primitive_flags2_packs_rate_and_combiners() {
        let w = pack_primitive_flags2(
            vrs_draw_rate::_2X2,
            vrs_combiner::REPLACE,
            vrs_combiner::KEEP,
            0,
        )
        .unwrap();
        assert_eq!(w & 0xf, vrs_draw_rate::_2X2);
        assert_eq!((w >> 4) & 0x7, vrs_combiner::REPLACE);
        assert_eq!((w >> 7) & 0x7, vrs_combiner::KEEP);
        assert!(pack_primitive_flags2(11, 0, 0, 0).is_err());
        assert_eq!(FRAGMENT_SR_VRS_IMAGE, 48);
    }

    #[test]
    fn vrs_image_plan_bytes_and_descriptor() {
        let l = layer(vec![0.5, 0.5], vec![0.25, 0.25], 1024, 512);
        let img = plan_vrs_image(&l, 16).unwrap();
        assert_eq!((img.texel_width, img.texel_height), (64, 32));
        assert_eq!(img.rate_enum, vrs_image_rate::GRANULE_16X16);
        assert!(!img.layout_verified);
        // frag 2 wide x 4 high => (1<<2)|2 = 6 = 2x4 draw-rate value.
        assert!(img.bytes[..64]
            .iter()
            .all(|&b| b == vrs_draw_rate::_2X4 as u8));
        let desc = pack_vrs_image_descriptor(&img, 0x1_0000_0000).unwrap();
        assert_eq!(desc[0] & 0x7, vrs_image_rate::GRANULE_16X16);
        assert!(pack_vrs_image_descriptor(&img, 0x1001).is_err());
        assert!(plan_vrs_image(&l, 24).is_err());
    }

    #[test]
    fn parameter_data_roundtrips_header_and_bands() {
        let plan = compile_rate_map(1024, 1024, &[(vec![0.0, 1.0, 0.0], vec![1.0, 1.0])]).unwrap();
        let data = parameter_data(&plan);
        assert_eq!(data.len() % 4, 0);
        let word = |i: usize| u32::from_le_bytes(data[i * 4..i * 4 + 4].try_into().unwrap());
        assert_eq!(&data[0..4], b"PLJR");
        assert_eq!(word(2), 1024);
        assert_eq!(word(4), 1);
        assert_eq!(word(6) as usize, plan.layers[0].x.bands.len());
    }

    #[test]
    fn api_not_advertisable_until_wired_and_verified() {
        assert!(!RateStatus::default().api_advertisable());
        let s = RateStatus {
            encoder_wired: true,
            compiler_parameter_type: true,
            device_verified: true,
        };
        assert!(s.api_advertisable());
    }

    #[test]
    fn cost_model_penalizes_vertex_replay() {
        let l = layer(vec![0.0, 1.0, 0.0], vec![0.0, 1.0, 0.0], 1024, 1024);
        // Fragment-bound: wins. Vertex-bound with many cells: can lose --
        // the model must say so instead of always claiming a speedup.
        assert!(l.estimate(0.01).relative_cost < 1.0);
        assert!(l.estimate(0.95).relative_cost > 1.0);
        assert_eq!(l.cells(), 25);
        assert_eq!(l.physical_size(), (704, 704));
        assert_eq!(l.recommended(0.01), RateStrategy::BandedWarp);
        assert_eq!(l.recommended(0.20), RateStrategy::FullRate);
    }
}

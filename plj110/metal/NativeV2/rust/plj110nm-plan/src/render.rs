// SPDX-License-Identifier: MIT
//! Render passes without draws, lowered the way PanVK v14 CSF does a pass with load/clear/store
//! and no draw calls (panvk_vX_cmd_draw.c: get_fb_descs, init_layer_fragment_state,
//! issue_fragment_jobs; lib/pan_desc.c and lib/pan_fb.c: RENDER_TARGET, ZS_CRC_EXTENSION, tile size).
//!
//! Everything here is pure: the emitter resolves the attachments to [`Plane`]s, [`encode_pass`]
//! produces the per-layer framebuffer descriptor bytes and the fragment staging registers, and
//! [`emit_fragment`] writes the RUN_FRAGMENT2 stream. A pass without draws has no tiler work, so the
//! framebuffer's tiler pointer is 0 (clear jobs in PanVK do the same). Clears are clean-tile writes:
//! the tile buffer is filled with the clear colour by the fragment job itself.
//!
//! LOAD (preserve) lowers to the preload fragment shaders of PanVK v14 (pre-frame DCDs, see [`preload_needs`]).
//! Multisampled passes (sample count 1, 2 or 4) follow PanVK v14 (see [`encode_pass_with`]): the tile holds every
//! sample, a multisample attachment writes back LAYERED, colour MultisampleResolve writes its single-sample resolve
//! view with AVERAGE at writeback, and depth/stencil MultisampleResolve writes sample 0 there (SINGLE; pan_fb.c:
//! Z/S only supports SAMPLE_0, and the Sample0 depth resolve filter is the only one that reaches the planner).
//! Refused (PlanError::Unsupported, the whole batch): sample counts above 4; LOAD of depth/stencil in a multisampled
//! pass (no per-sample ZS preload); colour StoreAndMultisampleResolve in this encoder (the emitter lowers it as a
//! store plus a RESOLVE_COLOR job) and depth/stencil StoreAndMultisampleResolve; layered targets; the combined
//! Depth32Float_Stencil8 format (see [`encode_pass`]); explicit tile sizes.
//! Depth and stencil attachments may be separate planes (Depth32Float / Depth16Unorm with Stencil8), and a
//! stencil-only pass has the S target alone (PanVK panvk_vX_cmd_draw.c: s_format without z_format).
//!
//! Hardware values not yet measured on PLJ110 are listed in NV/docs/emitter.md (TileBudget, the
//! sample-position pointer, the absent FINISH_FRAGMENT).

use crate::cs::{Cs, SB_MASK_ITER0};
use crate::mali_v14::enums::*;
use crate::mali_v14::*;
use crate::{MtlFormat, PlanError};

/// MTLLoadAction values.
pub mod load {
    pub const DONT_CARE: u32 = 0;
    pub const LOAD: u32 = 1;
    pub const CLEAR: u32 = 2;
}

/// MTLStoreAction values.
pub mod store {
    pub const DONT_CARE: u32 = 0;
    pub const STORE: u32 = 1;
    pub const MULTISAMPLE_RESOLVE: u32 = 2;
    pub const STORE_AND_MULTISAMPLE_RESOLVE: u32 = 3;
}

/// Metal pixel formats of the depth/stencil attachments this lowering accepts.
pub mod mtl_zs {
    pub const DEPTH16_UNORM: u32 = 250;
    pub const DEPTH32_FLOAT: u32 = 252;
    pub const STENCIL8: u32 = 253;
    pub const DEPTH32_FLOAT_STENCIL8: u32 = 260;
}

/// Tile-buffer budget of the device: the optimal sizes of PanVK (pan_query_optimal_tib_size and
/// pan_query_optimal_z_tib_size: the model's tile-buffer size halved for pipelining on arch > 6).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TileBudget {
    pub rt_bytes: u32,
    pub z_bytes: u32,
}

impl TileBudget {
    /// Placeholder until the PLJ110 pan_model tile-buffer sizes are measured (16 KiB colour, 8 KiB z,
    /// halved). Tile sizes derived from it are unverified on hardware.
    pub const UNVERIFIED: TileBudget = TileBudget { rt_bytes: 8 << 10, z_bytes: 4 << 10 };
    /// PLJ110's GPU (gpu_id 0xe8800010, Mali-G1, PAN_PROD_ID(14, 8, x)): pan_model.c MODEL_TB_SIZES(65536, 65536),
    /// halved for pipelining (pan_query_optimal_tib_size / _z_tib_size). PanVK, and the old General line, size
    /// tiles from this: a 4-byte target gets 64x64 tiles. 515/516: with the 32x32 placeholder tiles every draw
    /// pass faulted DATA_INVALID on the tiler context.
    pub const PLJ110: TileBudget = TileBudget { rt_bytes: 32 << 10, z_bytes: 32 << 10 };
}

/// Largest sample count the planner lowers (Metal on iOS: 1, 2 and 4; 8 and 16 are refused).
pub const MAX_SAMPLES: u32 = 4;

/// The hardware sample pattern of a sample count (pan_sample_pattern, PAN_ARCH 14: 2x and 4x use the rotated grids).
pub fn sample_pattern_of(samples: u32) -> Result<u32, PlanError> {
    match samples {
        1 => Ok(sample_pattern::SINGLE_SAMPLED),
        2 => Ok(sample_pattern::ROTATED_2X_GRID),
        4 => Ok(sample_pattern::ROTATED_4X_GRID),
        _ => Err(PlanError::Unsupported("sample count (1, 2 and 4 are lowered)")),
    }
}

/// Bytes of one sample-position block of the LUT (pan_samples.c struct mali_sample_positions: 64 words).
pub const SAMPLE_POSITION_BLOCK_BYTES: u64 = 256;

/// A sample position in 1/16 pixel units, centred on the pixel (SAMPLE16 of pan_samples.c).
const fn sample16(x: i32, y: i32) -> (u16, u16) {
    (((x + 8) * 16) as u16, ((y + 8) * 16) as u16)
}
const fn sample8(x: i32, y: i32) -> (u16, u16) {
    sample16(x * 2, y * 2)
}
const fn sample4(x: i32, y: i32) -> (u16, u16) {
    sample16(x * 4, y * 4)
}

// The LUT rows, in MALI_SAMPLE_PATTERN order (pan_samples.c sample_position_lut).
const LUT_SINGLE: &[(u16, u16)] = &[sample4(0, 0)];
const LUT_ORDERED_4X: &[(u16, u16)] = &[sample4(-1, -1), sample4(1, -1), sample4(-1, 1), sample4(1, 1)];
const LUT_ROTATED_4X: &[(u16, u16)] = &[sample8(-1, -3), sample8(3, -1), sample8(-3, 1), sample8(1, 3)];
const LUT_D3D_8X: &[(u16, u16)] = &[
    sample16(1, -3), sample16(-1, 3), sample16(5, 1), sample16(-3, -5), sample16(-5, 5), sample16(-7, -1), sample16(3, 7), sample16(7, -7),
];
const LUT_D3D_16X: &[(u16, u16)] = &[
    sample16(1, 1), sample16(-1, -3), sample16(-3, 2), sample16(4, -1), sample16(-5, -2), sample16(2, 5), sample16(5, 3), sample16(3, -5),
    sample16(-2, 6), sample16(0, -7), sample16(-4, -6), sample16(-6, 4), sample16(-8, 0), sample16(7, -4), sample16(6, 7), sample16(-7, -8),
];
const LUT_ROTATED_2X: &[(u16, u16)] = &[sample4(1, 1), sample4(-1, -1)];

/// The sample-position LUT uploaded for multisampled passes: one 256-byte block per pattern, indexed by the pattern
/// value (pan_samples.c sample_position_lut and pan_upload_sample_positions). The origin is the pixel centre.
pub fn sample_position_lut() -> Vec<u8> {
    let rows: [&[(u16, u16)]; 6] = [LUT_SINGLE, LUT_ORDERED_4X, LUT_ROTATED_4X, LUT_D3D_8X, LUT_D3D_16X, LUT_ROTATED_2X];
    let (ox, oy) = sample16(0, 0);
    let mut out = Vec::with_capacity(rows.len() * SAMPLE_POSITION_BLOCK_BYTES as usize);
    for row in rows {
        let mut block = [0u8; SAMPLE_POSITION_BLOCK_BYTES as usize];
        for (i, (x, y)) in row.iter().enumerate() {
            block[4 * i..4 * i + 2].copy_from_slice(&x.to_le_bytes());
            block[4 * i + 2..4 * i + 4].copy_from_slice(&y.to_le_bytes());
        }
        // 32 positions (128 bytes), then the origin.
        block[128..130].copy_from_slice(&ox.to_le_bytes());
        block[130..132].copy_from_slice(&oy.to_le_bytes());
        out.extend_from_slice(&block);
    }
    out
}

/// Offset of a pattern's block inside [`sample_position_lut`] (pan_samples.c pan_sample_positions_offset).
pub fn sample_positions_offset(pattern: u32) -> u64 {
    u64::from(pattern) * SAMPLE_POSITION_BLOCK_BYTES
}

/// Largest effective tile on arch 12+ (pan_max_effective_tile_size: 64x64; 32x32 is arch 10..11).
pub const MAX_TILE_PX: u32 = 64 * 64;
/// Colour buffer allocations are 1 KiB aligned (FLAGS_1 color_buffer_allocation granularity).
pub const TILE_ALLOC_ALIGN: u32 = 1024;
/// Largest framebuffer edge the descriptors take (Mali FRAME_SIZE is 16 bits per axis, AFBC-free).
pub const MAX_FRAME_EDGE: u32 = 16384;
/// Size of the per-layer framebuffer header (panvk_fb_layer_state, aligned to 64).
pub const LAYER_STATE_BYTES: u64 = 64;
pub const DESC_BYTES: u64 = 64;
/// Null render target: R8G8B8A8 internal format (panvk: MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A8).
const NULL_RT_INTERNAL_FORMAT: u32 = color_buffer_internal_format::R8G8B8A8;

fn ceil_log2(x: u32) -> u32 {
    if x <= 1 {
        0
    } else {
        32 - (x - 1).leading_zeros()
    }
}

/// Tile size of a pass (pan_select_fb_tile_size).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TileLayout {
    pub tile_px: u32,
    /// Colour tile-buffer bytes the fragment job allocates (FLAGS_1 color_buffer_allocation).
    pub rt_alloc_bytes: u32,
}

/// Selects the tile size from the summed tile-buffer bytes per pixel of the colour targets
/// (pan_format_tib_size), the sample count and the device budget.
pub fn select_tile(tib_bytes_per_sa: u32, samples: u32, b: TileBudget) -> Result<TileLayout, PlanError> {
    if samples == 0 {
        return Err(PlanError::InvalidArgument("sample count"));
    }
    let rt_per_px = tib_bytes_per_sa.checked_mul(samples).ok_or(PlanError::Exhausted("tile buffer bytes"))?;
    let z_per_px = 4 * samples;
    let mut tile = (b.rt_bytes >> ceil_log2(rt_per_px)).min(b.z_bytes >> ceil_log2(z_per_px));
    // Pipelining is disabled when the optimistic half of the budget is too small for a tile.
    if tile < 4 * 4 {
        tile *= 2;
    }
    tile = tile.min(MAX_TILE_PX);
    if !tile.is_power_of_two() || tile < 4 * 4 {
        return Err(PlanError::Exhausted("tile too small for the colour targets"));
    }
    let alloc = (rt_per_px * tile).div_ceil(TILE_ALLOC_ALIGN) * TILE_ALLOC_ALIGN;
    if alloc > 2 * b.rt_bytes {
        return Err(PlanError::Exhausted("tile colour buffer over the budget"));
    }
    Ok(TileLayout { tile_px: tile, rt_alloc_bytes: alloc })
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Channel {
    ty: u32,
    normalized: bool,
    size: u32,
    shift: u32,
    /// Source RGBA component (output swizzle), None when the format does not carry it.
    src: Option<usize>,
}

/// Channels of a format in memory order, decoded from util_format (MtlFormat.chans / swz).
fn channels(f: &MtlFormat) -> Vec<Channel> {
    let mut out = Vec::new();
    for c in 0..4usize {
        let v = f.chans[c];
        let size = (v >> 4) & 0x3f;
        if size == 0 {
            continue;
        }
        let src = (0..4usize).find(|&o| (f.swz >> (3 * o)) & 7 == c as u32);
        out.push(Channel { ty: v & 7, normalized: (v >> 3) & 1 == 1, size, shift: v >> 10, src });
    }
    out
}

fn quantize(x: f64, ch: &Channel) -> Result<u64, PlanError> {
    let x = if x.is_nan() { 0.0 } else { x };
    let mask = (1u64 << ch.size) - 1;
    let q: i64 = match (ch.ty, ch.normalized) {
        // UTIL_FORMAT_TYPE_UNSIGNED (1)
        (1, true) => (x.clamp(0.0, 1.0) * mask as f64).round() as i64,
        (1, false) => x.round().clamp(0.0, mask as f64) as i64,
        // UTIL_FORMAT_TYPE_SIGNED (2)
        (2, true) => {
            let m = ((1u64 << (ch.size - 1)) - 1) as f64;
            (x.clamp(-1.0, 1.0) * m).round() as i64
        }
        (2, false) => {
            let half = (1u64 << (ch.size - 1)) as f64;
            x.round().clamp(-half, half - 1.0) as i64
        }
        _ => return Err(PlanError::Unsupported("clear of this channel type")),
    };
    Ok(q as u64 & mask)
}

/// IEEE binary16 bits of an f32, round to nearest even (overflow to infinity, subnormals kept).
fn f32_to_f16_bits(v: f32) -> u16 {
    let b = v.to_bits();
    let sign = ((b >> 16) & 0x8000) as u16;
    let exp = ((b >> 23) & 0xff) as i32;
    let man = b & 0x7f_ffff;
    if exp == 0xff {
        return sign | 0x7c00 | if man != 0 { 0x200 } else { 0 };
    }
    let e = exp - 127 + 15;
    if e >= 0x1f {
        return sign | 0x7c00;
    }
    if e <= 0 {
        if e < -10 {
            return sign;
        }
        let m = man | 0x80_0000;
        let shift = (14 - e) as u32;
        let half = 1u32 << (shift - 1);
        let r = m >> shift;
        let rem = m & ((1 << shift) - 1);
        let r = if rem > half || (rem == half && r & 1 == 1) { r + 1 } else { r };
        return sign | r as u16;
    }
    let r = man >> 13;
    let rem = man & 0x1fff;
    let mut h = ((e as u32) << 10) | r;
    if rem > 0x1000 || (rem == 0x1000 && r & 1 == 1) {
        h += 1;
    }
    sign | h as u16
}

/// The clear words of a colour attachment (pan_pack_color): RT clear colour words in the tile
/// buffer's layout. Float targets take one 32-bit word per 32-bit channel (channel index order);
/// every other format packs its channels at their memory shifts (MtlFormat.chans), spilling
/// across words for the raw 64/128-bit formats (RGBA16*, RG32*, RGBA32* integer and unorm/snorm).
/// Depth/stencil and compressed formats are refused (they never reach a colour clear).
pub fn clear_words(f: &MtlFormat, rgba: [f64; 4]) -> Result<[u32; 4], PlanError> {
    if f.is_depth() || f.is_stencil() || f.is_compressed() || f.is_astc() {
        return Err(PlanError::Unsupported("clear of a depth, stencil or compressed format"));
    }
    let chans = channels(f);
    if chans.is_empty() {
        return Err(PlanError::Unsupported("clear of a format without channels"));
    }
    if let Some(w) = tib_clear_word(f, &chans, rgba) {
        return Ok([w; 4]);
    }
    let value = |ch: &Channel| ch.src.map_or(0.0, |o| rgba[o]);
    let mut out = [0u32; 4];
    if chans.iter().any(|c| c.ty == 4) && chans.iter().all(|c| c.ty == 4 && c.size == 16) {
        // Half-float targets (RGBA16Float, 510 chronod): Mesa pan_pack_color packs the colour in the format's
        // memory layout, here IEEE half channels at their shifts.
        let mut packed = 0u64;
        for ch in &chans {
            packed |= u64::from(f32_to_f16_bits(value(ch) as f32)) << ch.shift;
        }
        out[0] = packed as u32;
        out[1] = (packed >> 32) as u32;
        return Ok(out);
    }
    if chans.iter().any(|c| c.ty == 4) {
        for ch in &chans {
            if ch.ty != 4 || ch.size != 32 {
                return Err(PlanError::Unsupported("float clear needs 32-bit float channels"));
            }
            out[(ch.shift / 32) as usize] = (value(ch) as f32).to_bits();
        }
        return Ok(out);
    }
    let bits: u32 = chans.iter().map(|c| c.size).sum();
    if bits > 128 {
        return Err(PlanError::Unsupported("clear of a format wider than 128 bits"));
    }
    let mut packed = 0u128;
    for ch in &chans {
        packed |= u128::from(quantize(value(ch), ch)?) << ch.shift;
    }
    for (i, w) in out.iter_mut().enumerate() {
        *w = (packed >> (32 * i)) as u32;
    }
    Ok(out)
}

/// Clear word of a UNORM target held in a fixed-point tile-buffer layout (pan_pack_color, non-dithered):
/// R from bit 0, then G, B, A, whatever the memory order. The RT writeback swizzle reorders on store,
/// so packing a BGRA8 clear in memory order swapped red and blue (530 self-test: red read back as blue).
fn tib_clear_word(f: &MtlFormat, chans: &[Channel], rgba: [f64; 4]) -> Option<u32> {
    use crate::mali_v14::enums::color_buffer_internal_format as cbi;
    // (int, frac) bits of R, G, B, A (pan_clear.c tib_layouts).
    let l: [(u32, u32); 4] = match f.rt_internal {
        cbi::R8G8B8A8 => [(8, 0), (8, 0), (8, 0), (8, 0)],
        cbi::R10G10B10A2 => [(10, 0), (10, 0), (10, 0), (2, 0)],
        cbi::R8G8B8A2 => [(8, 2), (8, 2), (8, 2), (2, 0)],
        cbi::R4G4B4A4 => [(4, 4), (4, 4), (4, 4), (4, 4)],
        cbi::R5G6B5A0 => [(5, 5), (6, 4), (5, 5), (0, 2)],
        cbi::R5G5B5A1 => [(5, 5), (5, 5), (5, 5), (1, 1)],
        _ => return None,
    };
    if f.is_float() || f.is_pure_int() || chans.iter().any(|c| !(c.ty == 1 && c.normalized)) {
        return None;
    }
    let sat = |x: f64| if x.is_nan() { 0.0 } else { x.clamp(0.0, 1.0) };
    let mut c = rgba.map(sat);
    if !chans.iter().any(|ch| ch.src == Some(3)) {
        c[3] = 1.0;
    }
    if f.is_srgb() {
        for v in c.iter_mut().take(3) {
            let x = *v as f32;
            *v = f64::from(if x <= 0.0031308 { x * 12.92 } else { 1.055 * x.powf(1.0 / 2.4) - 0.055 });
        }
    }
    let mut word = 0u32;
    let mut shift = 0u32;
    for i in 0..4 {
        let (int, frac) = l[i];
        let m = ((1u32 << int) - 1) as f32;
        let v = ((c[i] as f32) * m).round_ties_even() as u32;
        word |= (v << frac) << shift;
        shift += int + frac;
    }
    Some(word)
}

/// Depth clear word of the layer state (util_bitpack_float of the clear depth).
pub fn depth_clear_bits(depth: f64) -> u32 {
    (depth as f32).to_bits()
}

/// Stencil clear value (the low 8 bits, Z_CLEAR-style masking of FragmentFlags2.s_clear).
pub fn stencil_clear_value(v: f64) -> u32 {
    if v.is_nan() || v <= 0.0 {
        0
    } else {
        ((v as u64) & 0xff) as u32
    }
}

/// One attachment plane resolved by the emitter: the texel-0 address of the (level, layer) the
/// attachment names, its strides and the view format.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Plane {
    pub base: u64,
    pub row_stride: u64,
    pub surface_stride: u64,
    pub width: u32,
    pub height: u32,
    /// plj110nm_image_layout LINEAR (true) or U_INTERLEAVED_16X16 (false).
    pub linear: bool,
    pub samples: u32,
    pub format: MtlFormat,
}

/// A colour attachment of the pass.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct ColorIn {
    /// None for a null attachment slot.
    pub plane: Option<Plane>,
    pub load: u32,
    pub store: u32,
    pub clear: [f64; 4],
    /// The single-sample resolve view of a MultisampleResolve attachment (None otherwise).
    pub resolve: Option<Plane>,
}

/// A depth or stencil attachment of the pass.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct DepthIn {
    pub plane: Plane,
    pub load: u32,
    pub store: u32,
    pub clear: f64,
    /// The single-sample resolve view of a MultisampleResolve attachment (None otherwise).
    pub resolve: Option<Plane>,
}

/// The render pass, after the emitter resolved its views.
#[derive(Clone, Debug, PartialEq)]
pub struct PassIn {
    pub width: u32,
    pub height: u32,
    pub layers: u32,
    pub sample_count: u32,
    pub color: Vec<ColorIn>,
    pub depth: Option<DepthIn>,
    pub stencil: Option<DepthIn>,
}

/// Staging values of RUN_FRAGMENT2 (the FRAGMENT sr registers of the job).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FragmentRegs {
    pub bbox_min: u32,
    pub bbox_max: u32,
    pub frame_size: u32,
    pub flags0: u32,
    pub flags1: u32,
    pub flags2: u32,
    pub z_clear: u32,
    pub rtd: u64,
    pub dbd: u64,
    /// TILER_DESCRIPTOR_POINTER: the pass's TILER_CONTEXT (0 for a pass without draws).
    pub tiler: u64,
    /// FRAME_SHADER_DCD_POINTER: the layer state's frame shader DCD array (0 without frame shaders).
    pub frame_dcd: u64,
    /// SAMPLE_POSITION_ARRAY_POINTER: the pass's pattern block in the sample-position LUT (0 for a single-sample pass).
    pub sample_positions: u64,
}

/// The encoded framebuffer descriptor of a pass (one layer) and its fragment job registers.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PassEncoding {
    /// Layer state, ZS_CRC_EXTENSION (if any), then the RENDER_TARGET array; upload at `fbd_va`.
    pub fbd: Vec<u8>,
    pub fragment: FragmentRegs,
    pub tile: TileLayout,
    pub rt_count: u32,
}

/// Bytes of the framebuffer descriptor of a pass: the layer state, the ZS extension when present,
/// one RENDER_TARGET per colour slot (at least one).
pub fn fbd_bytes(has_zs: bool, color_count: u32) -> u64 {
    let rts = u64::from(color_count.max(1));
    LAYER_STATE_BYTES + if has_zs { DESC_BYTES } else { 0 } + DESC_BYTES * rts
}

/// Packs one generated descriptor into its 64-byte image (16 words, zero padded).
fn pack64(f: impl FnOnce(&mut [u32]) -> Result<(), PackError>) -> Result<[u8; 64], PlanError> {
    let mut w = [0u32; 16];
    f(&mut w).map_err(|e| PlanError::InvalidArgument(e.field))?;
    let mut out = [0u8; 64];
    for (i, v) in w.iter().enumerate() {
        out[4 * i..4 * i + 4].copy_from_slice(&v.to_le_bytes());
    }
    Ok(out)
}

/// The first word of a packed small descriptor (FRAGMENT_FLAGS_*, FRAME_SIZE, bounding box words).
fn word0(f: impl FnOnce(&mut [u32]) -> Result<(), PackError>) -> Result<u32, PlanError> {
    let mut w = [0u32; 16];
    f(&mut w).map_err(|e| PlanError::InvalidArgument(e.field))?;
    Ok(w[0])
}

fn word1(f: impl FnOnce(&mut [u32]) -> Result<(), PackError>) -> Result<u32, PlanError> {
    let mut w = [0u32; 16];
    f(&mut w).map_err(|e| PlanError::InvalidArgument(e.field))?;
    Ok(w[1])
}

fn check_plane(p: &Plane, w: u32, h: u32, samples: u32, what: &'static str) -> Result<(), PlanError> {
    if p.samples != samples {
        return Err(PlanError::Malformed("attachment sample count differs from the render pass"));
    }
    if p.width < w || p.height < h {
        return Err(PlanError::Malformed(what));
    }
    if p.base % 64 != 0 {
        return Err(PlanError::InvalidArgument("attachment base alignment"));
    }
    Ok(())
}

fn block_of(linear: bool) -> u32 {
    if linear {
        block_format::LINEAR
    } else {
        block_format::TILED_U_INTERLEAVED
    }
}

fn split64(v: u64) -> (u32, u32) {
    (v as u32, (v >> 32) as u32)
}

/// Checks the load action of an attachment and returns its clear value when it clears.
fn load_clear(load_action: u32) -> Result<bool, PlanError> {
    match load_action {
        load::DONT_CARE => Ok(false),
        load::CLEAR => Ok(true),
        // Preserved contents: no clean tile. The preload shader (see preload_needs) fills the tile buffer.
        load::LOAD => Ok(false),
        _ => Err(PlanError::Unsupported("load action")),
    }
}

/// Checks the store action: Some(true) = written back, Some(false) = discarded.
fn store_write(store_action: u32) -> Result<bool, PlanError> {
    match store_action {
        store::DONT_CARE => Ok(false),
        // Single-sample: a multisample resolve is the identity on the attachment itself.
        store::STORE | store::MULTISAMPLE_RESOLVE => Ok(true),
        store::STORE_AND_MULTISAMPLE_RESOLVE => Err(PlanError::Unsupported("StoreAndMultisampleResolve is not lowered")),
        _ => Err(PlanError::Unsupported("store action")),
    }
}

/// The store of a depth or stencil attachment. MultisampleResolve writes sample 0 to the resolve view (see
/// [`zs_target`]); StoreAndMultisampleResolve would need the one ZS writeback to store every sample and resolve
/// sample 0 at once, so it is not lowered.
fn zs_write(store_action: u32, samples: u32) -> Result<bool, PlanError> {
    if samples > 1 && store_action == store::STORE_AND_MULTISAMPLE_RESOLVE {
        return Err(PlanError::Unsupported("depth/stencil StoreAndMultisampleResolve is not lowered"));
    }
    store_write(store_action)
}

/// The buffer a written depth or stencil attachment writes back to, and its MSAA mode. A stored multisample
/// plane writes every sample (LAYERED). MultisampleResolve writes the single-sample resolve view with SINGLE:
/// PanVK's Z/S resolve only supports SAMPLE_0 (pan_fb.c resolve_msaa_can_fold) and translate_msaa_copy_op maps
/// SAMPLE_0 to MALI_MSAA_SINGLE, which is Metal's MTLMultisampleDepthResolveFilterSample0 (min/max are refused
/// before the planner, so no other filter reaches here). Stencil resolves sample 0 the same way.
fn zs_target(d: &DepthIn, samples: u32) -> Result<(Plane, u32), PlanError> {
    if samples == 1 {
        if d.resolve.is_some() {
            return Err(PlanError::Unsupported("resolve view on a single-sample render pass"));
        }
        return Ok((d.plane, msaa::SINGLE));
    }
    if d.store == store::MULTISAMPLE_RESOLVE {
        let r = d.resolve.ok_or(PlanError::Unsupported("depth/stencil MultisampleResolve without a resolve view"))?;
        return Ok((r, msaa::SINGLE));
    }
    Ok((d.plane, msaa::LAYERED))
}

/// The buffer a written colour attachment writes back to, and its MSAA mode (pan_desc.c mali_sampling_mode and
/// pan_emit_rt writeback_msaa). A single-sample pass writes its plane (SINGLE). A multisample attachment stores every
/// sample (LAYERED). MultisampleResolve writes the single-sample resolve view with AVERAGE, as PanVK resolves in the
/// tile writeback (panvk_vX_cmd_draw.c: in_bounds.msaa = resolve mode, resolve directly into the view).
fn colour_target(c: &ColorIn, pl: Plane, samples: u32) -> Result<(Plane, u32), PlanError> {
    if samples == 1 {
        if c.resolve.is_some() {
            return Err(PlanError::Unsupported("resolve view on a single-sample render pass"));
        }
        return Ok((pl, msaa::SINGLE));
    }
    if c.store == store::MULTISAMPLE_RESOLVE {
        let r = c.resolve.ok_or(PlanError::Unsupported("MultisampleResolve without a resolve view"))?;
        // pan_format_supports_msaa_average: the format must be blendable (pan_format.h).
        if !pl.format.blendable() {
            return Err(PlanError::Unsupported("MSAA average resolve of a format without hardware blending"));
        }
        return Ok((r, msaa::AVERAGE));
    }
    Ok((pl, msaa::LAYERED))
}

/// Pre-frame shader slots of the frame shader DCD array (PanVK cmd_get_frame_shaders): the colour preload at
/// index 0 (pre_frame_0), the depth/stencil preload at index 1 (pre_frame_1); index 2 is the post-frame slot.
pub const PRELOAD_COLOR_SLOT: u64 = 0;
pub const PRELOAD_ZS_SLOT: u64 = 1;
/// Bytes of one DRAW descriptor of the frame shader array (32 words, 64-byte aligned).
pub const DRAW_DESC_BYTES: u64 = 128;
/// Key flags of the depth/stencil preload meta shader (contract section 4, PRELOAD_ZS).
pub const PRELOAD_FLAG_DEPTH: u32 = 1;
pub const PRELOAD_FLAG_STENCIL: u32 = 2;
/// Sample-count flags of the colour preload and resolve keys (PLJ110NMC_META_FLAG_SAMPLES_2 / _4).
pub const PRELOAD_FLAG_SAMPLES_2: u32 = 4;
pub const PRELOAD_FLAG_SAMPLES_4: u32 = 8;

/// The key flags of a multisampled source (PRELOAD_COLOR, PRELOAD_COLOR_MRT, RESOLVE_COLOR): none for one sample.
pub fn preload_sample_flags(samples: u32) -> Result<u32, PlanError> {
    match samples {
        1 => Ok(0),
        2 => Ok(PRELOAD_FLAG_SAMPLES_2),
        4 => Ok(PRELOAD_FLAG_SAMPLES_4),
        _ => Err(PlanError::Unsupported("sample count (1, 2 and 4 are lowered)")),
    }
}

/// Frame shader state of a pass: the pre-frame 0/1 and post-frame modes (MALI_PRE_POST_FRAME_SHADER_MODE) and the
/// DCD array the layer state points at (0 when the pass has no frame shaders).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct FrameShaders {
    pub modes: [u32; 3],
    pub dcd_pointer: u64,
}

/// Colour outputs the preload shaders can write (the framebuffer has at most 8 colour attachments).
pub const PRELOAD_MAX_RT: usize = 8;

/// The attachments of a pass that need the preload: LOAD with a store that writes the attachment back. A discarded
/// attachment (DONT_CARE load, or a discard store) needs none. `color_mask` has bit i set for colour attachment i.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PreloadNeeds {
    pub color_mask: u32,
    pub depth: bool,
    pub stencil: bool,
}

impl PreloadNeeds {
    pub fn color(&self) -> bool {
        self.color_mask != 0
    }
    pub fn zs(&self) -> bool {
        self.depth || self.stencil
    }
    pub fn any(&self) -> bool {
        self.color() || self.zs()
    }
}

/// Which attachments of a pass are preloaded (see [`PreloadNeeds`]). Any colour attachment may load; the colour
/// preload writes every loaded output in one draw (PanVK fb colour preload).
pub fn preload_needs(p: &PassIn) -> Result<PreloadNeeds, PlanError> {
    let mut n = PreloadNeeds::default();
    for (i, c) in p.color.iter().enumerate() {
        if c.plane.is_some() && c.load == load::LOAD && store_write(c.store)? {
            if i >= PRELOAD_MAX_RT {
                return Err(PlanError::InvalidArgument("colour attachment count"));
            }
            n.color_mask |= 1 << i;
        }
    }
    if let Some(d) = p.depth {
        n.depth = d.load == load::LOAD && store_write(d.store)?;
    }
    if let Some(s) = p.stencil {
        n.stencil = s.load == load::LOAD && store_write(s.store)?;
    }
    // A multisampled colour preload fetches every sample (txf_ms) and shades per sample (see preload_draw). The
    // depth/stencil preload has no per-sample form here, so LOAD of depth or stencil in such a pass is refused.
    if p.sample_count > 1 && n.zs() {
        return Err(PlanError::Unsupported("LOAD of depth/stencil in a multisampled render pass (per-sample ZS preload is not lowered)"));
    }
    Ok(n)
}

/// True when the pass clears an attachment it writes back: a clean tile write (PanVK force_clean_tile).
pub fn clean_tile_any(p: &PassIn) -> bool {
    let clean = |load_action: u32, store_action: u32| load_action == load::CLEAR && store_write(store_action).unwrap_or(false);
    p.color.iter().any(|c| c.plane.is_some() && clean(c.load, c.store))
        || p.depth.is_some_and(|d| clean(d.load, d.store))
        || p.stencil.is_some_and(|s| clean(s.load, s.store))
}

/// PanVK pan_fix_frame_shader_mode: an INTERSECT pre-frame shader runs ALWAYS when the pass cleans tiles.
pub fn fix_frame_mode(mode: u32, force_clean_tile: bool) -> u32 {
    if force_clean_tile && mode == pre_post_frame_shader_mode::INTERSECT {
        pre_post_frame_shader_mode::ALWAYS
    } else {
        mode
    }
}

/// Inputs of one preload DRAW descriptor (PanVK cmd_emit_dcd). The emitter resolves the shader and its tables.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PreloadDrawIn {
    /// Colour preload (true) or depth/stencil preload.
    pub color: bool,
    /// Colour outputs the preload writes (bit i = output i; RENDER_TARGET_MASK and the write mask). 0 for ZS.
    pub rt_mask: u32,
    /// SHADER_PROGRAM of the preload fragment shader.
    pub spd: u64,
    /// Fragment resource table word (address | count), FAU block address and its 64-bit word count.
    pub srt: u64,
    pub fau: u64,
    pub fau_words: u32,
    /// Thread storage (LOCAL_STORAGE of an empty stage).
    pub tsd: u64,
    /// DEPTH_STENCIL descriptor (always set, as PanVK does for colour preloads too).
    pub depth_stencil: u64,
    /// BLEND descriptors (colour preload only): address of one 16-byte descriptor per colour attachment of the
    /// pass, and their count (PanVK cmd_emit_dcd: bd_count = fb->rt_count).
    pub blend: u64,
    pub blend_count: u32,
    /// Multisampled colour preload: shade per sample (DCD evaluate_per_sample), so every sample is preloaded.
    pub per_sample: bool,
}

/// The preload DRAW descriptor (128 bytes). Colour: pixels may be forwarded to the kill path, early ZS, one target
/// written. Depth/stencil: late ZS updates (the shader writes them), no colour writes.
pub fn preload_draw(i: &PreloadDrawIn) -> Result<[u8; 128], PlanError> {
    let kill = if i.color { pixel_kill::FORCE_EARLY } else { pixel_kill::FORCE_LATE };
    let mut d = Draw::default();
    d.flags_0 = DCDFlags0 {
        allow_forward_pixel_to_kill: i.color,
        allow_forward_pixel_to_be_killed: true,
        pixel_kill_operation: kill,
        zs_update_operation: kill,
        evaluate_per_sample: i.per_sample,
        clean_fragment_write: true,
        ..DCDFlags0::default()
    };
    d.flags_1 = DCDFlags1 { sample_mask: 0xffff, render_target_mask: i.rt_mask };
    d.flags_2 = DCDFlags2 {
        write_mask: i.rt_mask,
        read_mask: 0,
        no_shader_depth_read: true,
        no_shader_stencil_read: true,
        ..DCDFlags2::default()
    };
    if i.color {
        d.blend_count = i.blend_count;
        d.blend = i.blend;
    }
    d.depth_stencil = i.depth_stencil;
    d.fragment_resources = i.srt;
    d.fragment_shader = i.spd;
    d.thread_storage = i.tsd;
    d.fragment_fau = FAUPointer { pointer: i.fau, count: i.fau_words };
    let mut w = [0u32; 32];
    d.pack_into(&mut w).map_err(|e| PlanError::InvalidArgument(e.field))?;
    let mut out = [0u8; 128];
    for (k, v) in w.iter().enumerate() {
        out[4 * k..4 * k + 4].copy_from_slice(&v.to_le_bytes());
    }
    Ok(out)
}

/// Encodes a render pass without draws for a framebuffer whose layer state lives at `fbd_va`
/// (64-byte aligned). Pure: the same input gives the same descriptors. No frame shaders.
pub fn encode_pass(p: &PassIn, fbd_va: u64, budget: TileBudget) -> Result<PassEncoding, PlanError> {
    encode_pass_with_bbox(p, fbd_va, budget, FrameShaders::default(), None)
}

/// [`encode_pass`] with the pass's frame shaders (the preload modes and the DCD array of its LOAD attachments).
pub fn encode_pass_with(p: &PassIn, fbd_va: u64, budget: TileBudget, frames: FrameShaders) -> Result<PassEncoding, PlanError> {
    encode_pass_with_bbox(p, fbd_va, budget, frames, None)
}

/// Returns true when skipping untouched tiles outside the drawn scissor union is semantically
/// identical to processing the full framebuffer: no attachment clears and no MSAA resolve runs.
pub fn can_narrow_bbox(p: &PassIn) -> bool {
    for c in &p.color {
        if c.plane.is_some()
            && (c.load == load::CLEAR
                || c.resolve.is_some()
                || c.store == store::MULTISAMPLE_RESOLVE
                || c.store == store::STORE_AND_MULTISAMPLE_RESOLVE)
        {
            return false;
        }
    }
    let zs_blocks = |d: &DepthIn| {
        d.load == load::CLEAR
            || d.resolve.is_some()
            || d.store == store::MULTISAMPLE_RESOLVE
            || d.store == store::STORE_AND_MULTISAMPLE_RESOLVE
    };
    if p.depth.is_some_and(|d| zs_blocks(&d)) {
        return false;
    }
    if p.stencil.is_some_and(|s| zs_blocks(&s)) {
        return false;
    }
    true
}

/// [`encode_pass_with`] with an optional inclusive pixel bounding box `[min_x, min_y, max_x, max_y]`
/// covering every draw in the pass. Narrowed only when [`can_narrow_bbox`] holds, and aligned outward
/// to Mali's effective tile edge so partial tiles are never written back without preload.
pub fn encode_pass_with_bbox(
    p: &PassIn,
    fbd_va: u64,
    budget: TileBudget,
    frames: FrameShaders,
    dirty_bbox: Option<[u32; 4]>,
) -> Result<PassEncoding, PlanError> {
    if p.layers > 1 {
        return Err(PlanError::Unsupported("layered render target (renderTargetArrayLength > 1)"));
    }
    let sc = p.sample_count;
    let pattern = sample_pattern_of(sc)?;
    if p.color.len() > 8 {
        return Err(PlanError::InvalidArgument("colour attachment count"));
    }
    if p.width == 0 || p.height == 0 || p.width > MAX_FRAME_EDGE || p.height > MAX_FRAME_EDGE {
        return Err(PlanError::InvalidArgument("render pass size"));
    }
    if fbd_va % 64 != 0 {
        return Err(PlanError::InvalidArgument("framebuffer descriptor alignment"));
    }

    // Colour formats and their tile-buffer bytes (pan_select_fb_tile_size sums every attached target).
    let mut tib = 0u32;
    for c in &p.color {
        let Some(pl) = c.plane else { continue };
        check_plane(&pl, p.width, p.height, sc, "colour attachment smaller than the render pass")?;
        if let Some(r) = c.resolve {
            check_plane(&r, p.width, p.height, 1, "resolve attachment smaller than the render pass")?;
        }
        colour_target(c, pl, sc)?;
        let f = pl.format;
        if f.is_depth() || f.is_stencil() || f.is_compressed() || f.is_astc() || !f.renderable() {
            return Err(PlanError::Unsupported("colour attachment format is not renderable"));
        }
        tib = tib.checked_add(f.tib_bytes).ok_or(PlanError::Exhausted("tile buffer bytes"))?;
    }
    if let Some(d) = p.depth {
        check_plane(&d.plane, p.width, p.height, sc, "depth attachment smaller than the render pass")?;
        match d.plane.format.mtl {
            mtl_zs::DEPTH32_FLOAT | mtl_zs::DEPTH16_UNORM => {}
            mtl_zs::DEPTH32_FLOAT_STENCIL8 => {
                // The emitter resolves a combined texture to its Z32 plane view (zs_plane), so a combined format
                // reaches the planner only from a caller that did not split it. Mali's ZS_CRC targets are separate
                // planes, so the split is the pair of views: depth slot Depth32Float, stencil slot Stencil8.
                return Err(PlanError::Unsupported("combined Depth32Float_Stencil8 attachment: pass its Depth32Float (depth) and Stencil8 (stencil) plane views"))
            }
            _ => return Err(PlanError::Unsupported("depth attachment format")),
        }
        if let Some(r) = d.resolve {
            check_plane(&r, p.width, p.height, 1, "depth resolve attachment smaller than the render pass")?;
            if r.format.mtl != d.plane.format.mtl {
                return Err(PlanError::Unsupported("depth resolve view format differs from the depth attachment"));
            }
        }
        zs_target(&d, sc)?;
    }
    if let Some(s) = p.stencil {
        check_plane(&s.plane, p.width, p.height, sc, "stencil attachment smaller than the render pass")?;
        if s.plane.format.mtl != mtl_zs::STENCIL8 {
            return Err(PlanError::Unsupported("stencil attachment format (Stencil8 only, separate view)"));
        }
        if let Some(r) = s.resolve {
            check_plane(&r, p.width, p.height, 1, "stencil resolve attachment smaller than the render pass")?;
            if r.format.mtl != s.plane.format.mtl {
                return Err(PlanError::Unsupported("stencil resolve view format differs from the stencil attachment"));
            }
        }
        zs_target(&s, sc)?;
    }
    let tile = select_tile(tib, sc, budget)?;
    let rt_count = p.color.len().max(1) as u32;
    let has_zs = p.depth.is_some() || p.stencil.is_some();

    // ZS_CRC_EXTENSION (zs and s targets; no CRC) and the per-target clean tile / write flags.
    let mut z_clear = 0u32;
    let mut s_clear = 0u32;
    let mut z_write = false;
    let mut s_write = false;
    let mut z_internal = z_internal_format::D24;
    let mut zs_bytes = None;
    if has_zs {
        let mut zs = ZSCRCExtension::default();
        if let Some(d) = p.depth {
            let write = zs_write(d.store, sc)?;
            let clear = load_clear(d.load)?;
            let (write_format, zfmt) = match d.plane.format.mtl {
                mtl_zs::DEPTH32_FLOAT => (zs_format::D32, z_internal_format::D32),
                _ => (zs_format::D16, z_internal_format::D16),
            };
            z_internal = zfmt;
            z_write = write;
            if clear {
                z_clear = depth_clear_bits(d.clear);
            }
            let (target, target_msaa) = zs_target(&d, sc)?;
            let (lo, hi) = split64(target.surface_stride);
            zs.zs = Some(ZSTarget {
                write_format,
                block_format: block_of(target.linear),
                msaa: target_msaa,
                clean_tile_write_enable: clear && write,
                base: target.base,
                row_stride: target.row_stride as u32,
                surface_stride_hi: hi,
                surface_stride: lo,
            });
        }
        if let Some(s) = p.stencil {
            let write = zs_write(s.store, sc)?;
            let clear = load_clear(s.load)?;
            s_write = write;
            if clear {
                s_clear = stencil_clear_value(s.clear);
            }
            let (target, target_msaa) = zs_target(&s, sc)?;
            let (lo, hi) = split64(target.surface_stride);
            zs.s = Some(STarget {
                write_format: s_format::S8,
                block_format: block_of(target.linear),
                msaa: target_msaa,
                clean_tile_write_enable: clear && write,
                base: target.base,
                row_stride: target.row_stride as u32,
                surface_stride_hi: hi,
                surface_stride: lo,
            });
        }
        zs_bytes = Some(pack64(|w| zs.pack_into(w))?);
    }

    // RENDER_TARGET array. cbuf_offset advances by every attached target's tile bytes (pan_emit_rts).
    let mut rts: Vec<[u8; 64]> = Vec::with_capacity(rt_count as usize);
    let mut cbuf_offset = 0u32;
    for i in 0..rt_count as usize {
        let c = p.color.get(i).copied();
        let clear_words_of = |c: &ColorIn, f: &MtlFormat| -> Result<RTClear, PlanError> {
            if load_clear(c.load)? {
                let w = clear_words(f, c.clear)?;
                Ok(RTClear { color_0: w[0], color_1: w[1], color_2: w[2], color_3: w[3] })
            } else {
                Ok(RTClear::default())
            }
        };
        match c.and_then(|c| c.plane.map(|pl| (c, pl))) {
            None => {
                // Null slot (or a missing view): discard form, no write, no clean tile.
                let rt = RGBRenderTarget {
                    internal_buffer_offset: cbuf_offset,
                    dithering_enable: true,
                    internal_format: NULL_RT_INTERNAL_FORMAT,
                    writeback_block_format: block_format::TILED_U_INTERLEAVED,
                    ..Default::default()
                };
                rts.push(pack64(|w| rt.pack_into(w))?);
            }
            Some((c, pl)) => {
                let write = store_write(c.store)?;
                let clear = load_clear(c.load)?;
                let f = pl.format;
                let clear_rt = if write { clear_words_of(&c, &f)? } else { RTClear::default() };
                let (target, wb_msaa) = if write { colour_target(&c, pl, sc)? } else { (pl, msaa::SINGLE) };
                let (lo, hi) = split64(target.surface_stride);
                let rt = if write {
                    RGBRenderTarget {
                        write_enable: true,
                        writeback_block_format: block_of(target.linear),
                        writeback_format: f.rt_writeback,
                        internal_format: f.rt_internal,
                        swizzle: f.rt_swizzle,
                        srgb: f.is_srgb(),
                        internal_buffer_offset: cbuf_offset,
                        clean_tile_write_enable: clear,
                        dithering_enable: true,
                        writeback_msaa: wb_msaa,
                        clear: clear_rt,
                        writeback_buffer: RTBuffer { base: target.base, row_stride: target.row_stride as u32, surface_stride_hi: hi, surface_stride: lo },
                        ..Default::default()
                    }
                } else {
                    // Discarded attachment (DONT_CARE store, memoryless): no writeback, but the tile keeps the
                    // attachment's own internal format. Fragment shaders still write it through the blend unit and
                    // read it back with LD_TILE (framebuffer fetch) using this format's conversion; an RGBA8 tile
                    // under an RG16F conversion read the coverage of iconservicesagent's mask pass as ~0, so every
                    // icon came out transparent (r65 pass#37). PanVK never discards a bound colour attachment.
                    RGBRenderTarget {
                        internal_buffer_offset: cbuf_offset,
                        dithering_enable: true,
                        internal_format: f.rt_internal,
                        writeback_block_format: block_format::TILED_U_INTERLEAVED,
                        clear: clear_words_of(&c, &f)?,
                        ..Default::default()
                    }
                };
                rts.push(pack64(|w| rt.pack_into(w))?);
                // Every sample of the tile is stored (pan_desc.c pan_emit_rts: bytes per pixel x tile size x samples).
                cbuf_offset += f.tib_bytes * tile.tile_px * sc;
            }
        }
    }

    // Layer state: plain C struct (panvk_fb_layer_state). Pointers are absolute GPU addresses.
    let zs_va = fbd_va + LAYER_STATE_BYTES;
    let dbd = if has_zs { zs_va } else { 0 };
    let rtd = zs_va + if has_zs { DESC_BYTES } else { 0 };

    let flags0 = word0(|w| {
        FragmentFlags0 {
            pre_frame_0: frames.modes[0],
            pre_frame_1: frames.modes[1],
            post_frame: frames.modes[2],
            hsr_prepass_filter_enable: true,
            hsr_hierarchical_optimizations_enable: true,
            ..Default::default()
        }
        .pack_into(w)
    })?;
    let flags2 = word0(|w| {
        FragmentFlags2 {
            s_clear,
            s_write_enable: s_write,
            z_internal_format: z_internal,
            z_write_enable: z_write,
            ..Default::default()
        }
        .pack_into(w)
    })?;
    let flags1 = word0(|w| {
        FragmentFlags1 {
            sample_count: sc,
            sample_pattern: pattern,
            effective_tile_size: tile.tile_px,
            first_provoking_vertex: true,
            render_target_count: rt_count,
            color_buffer_allocation: tile.rt_alloc_bytes,
            ..Default::default()
        }
        .pack_into(w)
    })?;
    let (bx0, by0, bx1, by1) = match dirty_bbox.filter(|_| can_narrow_bbox(p)) {
        Some([x0, y0, x1, y1]) if x0 <= x1 && y0 <= y1 && x0 < p.width && y0 < p.height => {
            let cx1 = x1.min(p.width - 1);
            let cy1 = y1.min(p.height - 1);
            let align = if tile.tile_px >= 2048 {
                64
            } else if tile.tile_px >= 512 {
                32
            } else {
                16
            };
            let ax0 = (x0 / align) * align;
            let ay0 = (y0 / align) * align;
            let ax1 = ((cx1 + 1).div_ceil(align) * align).saturating_sub(1).min(p.width - 1);
            let ay1 = ((cy1 + 1).div_ceil(align) * align).saturating_sub(1).min(p.height - 1);
            (ax0, ay0, ax1, ay1)
        }
        _ => (0, 0, p.width - 1, p.height - 1),
    };
    let bbox_min = word0(|w| FragmentBoundingBox { bound_min_x: bx0, bound_min_y: by0, bound_max_x: bx1, bound_max_y: by1 }.pack_into(w))?;
    let bbox_max = word1(|w| FragmentBoundingBox { bound_min_x: bx0, bound_min_y: by0, bound_max_x: bx1, bound_max_y: by1 }.pack_into(w))?;
    let frame_size = word0(|w| FrameSize { width: p.width, height: p.height }.pack_into(w))?;

    let mut fbd = Vec::with_capacity(fbd_bytes(has_zs, p.color.len() as u32) as usize);
    let mut layer = [0u8; LAYER_STATE_BYTES as usize];
    layer[16..20].copy_from_slice(&flags0.to_le_bytes());
    layer[20..24].copy_from_slice(&flags2.to_le_bytes());
    layer[24..28].copy_from_slice(&z_clear.to_le_bytes());
    layer[32..40].copy_from_slice(&frames.dcd_pointer.to_le_bytes());
    layer[40..48].copy_from_slice(&dbd.to_le_bytes());
    layer[48..56].copy_from_slice(&rtd.to_le_bytes());
    fbd.extend_from_slice(&layer);
    if let Some(z) = zs_bytes {
        fbd.extend_from_slice(&z);
    }
    for rt in &rts {
        fbd.extend_from_slice(rt);
    }
    debug_assert_eq!(fbd.len() as u64, fbd_bytes(has_zs, p.color.len() as u32));

    Ok(PassEncoding {
        fbd,
        fragment: FragmentRegs { bbox_min, bbox_max, frame_size, flags0, flags1, flags2, z_clear, rtd, dbd, tiler: 0, frame_dcd: frames.dcd_pointer, sample_positions: 0 },
        tile,
        rt_count,
    })
}

/// Starts the fragment subqueue stream: its subqueue requires the fragment resource and the
/// scoreboards (PanVK init_subqueue). Emitted once per fragment stream.
pub fn start_fragment(cs: &mut Cs) -> Result<(), PlanError> {
    cs.req_resource(false, true, false, false)?;
    cs.init_scoreboards()
}

/// One render pass's fragment job: the staging registers, RUN_FRAGMENT2, then a wait on the job's
/// iterator scoreboard so the next pass (or the end of the stream) sees its tile writes.
/// Register numbers are the FRAGMENT sr registers of the generated v14 layout (fragment_sr).
pub fn emit_fragment(cs: &mut Cs, f: &FragmentRegs) -> Result<(), PlanError> {
    emit_fragment_pass(cs, f, true)
}

/// Same as [`emit_fragment`], with `flush_l2` selecting whether to clean L2 to DRAM (`true`, for
/// the final pass of a submission) or only LSC to L2 (`false`, for intermediate passes consumed on
/// the same GPU).
pub fn emit_fragment_pass(cs: &mut Cs, f: &FragmentRegs, flush_l2: bool) -> Result<(), PlanError> {
    use crate::mali_v14::enums::fragment_sr as sr;
    // Dependencies have completed and cleaned their writes. Drop cached reads before
    // sampling the results, including when a frame shader preloads or resolves an attachment.
    cs.invalidate_all()?;
    cs.move32(sr::BBOX_MIN, f.bbox_min)?;
    cs.move32(sr::BBOX_MAX, f.bbox_max)?;
    cs.move32(sr::FRAME_SIZE, f.frame_size)?;
    cs.move64(sr::SAMPLE_POSITION_ARRAY_POINTER, f.sample_positions)?;
    cs.move32(sr::FLAGS_1, f.flags1)?;
    cs.move32(sr::FLAGS_0, f.flags0)?;
    cs.move32(sr::FLAGS_2, f.flags2)?;
    cs.move32(sr::Z_CLEAR, f.z_clear)?;
    cs.move64(sr::TILER_DESCRIPTOR_POINTER, f.tiler)?;
    cs.move64(sr::RTD_POINTER, f.rtd)?;
    cs.move64(sr::DBD_POINTER, f.dbd)?;
    cs.move64(sr::FRAME_ARG, 0)?;
    cs.move64(sr::FRAME_SHADER_DCD_POINTER, f.frame_dcd)?;
    cs.run_fragment2(tile_render_order::Z_ORDER)?;
    cs.wait(SB_MASK_ITER0)?;
    if f.tiler != 0 {
        // PanVK issue_fragment_jobs (td_count 1): FINISH_FRAGMENT with the tiler context's completed top/bottom
        // (words 10..13, +40) returns the pass's heap chunks and counts the fragment completion in the heap
        // context (514: without the heap protocol the tiler faulted DATA_INVALID).
        let (top, addr) = (crate::cs::SCRATCH, crate::cs::SCRATCH + 16);
        cs.move48(addr, f.tiler)?;
        cs.load_multiple(top, 0xf, addr, 40)?;
        cs.wait(1 << crate::cs::SB_LS)?;
        cs.finish_fragment(top + 2, top, 0, crate::cs::SB_DEFERRED_SYNC)?;
        return if flush_l2 {
            cs.flush_all_wait(1 << crate::cs::SB_DEFERRED_SYNC)
        } else {
            cs.flush_lsc_wait(1 << crate::cs::SB_DEFERRED_SYNC)
        };
    }
    if flush_l2 { cs.flush_all() } else { cs.flush_lsc() }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::formats;

    fn fmt(mtl: u32) -> MtlFormat {
        *formats::lookup(mtl).expect("format in the table")
    }

    fn plane(mtl: u32, w: u32, h: u32) -> Plane {
        let f = fmt(mtl);
        Plane { base: 0x4000, row_stride: u64::from(w * f.tib_bytes), surface_stride: u64::from(w * h * f.tib_bytes), width: w, height: h, linear: true, samples: 1, format: f }
    }

    fn color(mtl: u32, load: u32, store: u32, clear: [f64; 4]) -> ColorIn {
        ColorIn { plane: Some(plane(mtl, 64, 48)), load, store, clear, resolve: None }
    }

    fn pass(color: Vec<ColorIn>) -> PassIn {
        PassIn { width: 64, height: 48, layers: 1, sample_count: 1, color, depth: None, stencil: None }
    }

    #[test]
    fn clear_words_pack_unorm_in_tile_buffer_order() {
        // R at bit 0, A at bit 24, whatever the memory order.
        assert_eq!(clear_words(&fmt(70), [1.0, 0.0, 0.0, 1.0]).unwrap()[0], 0xff00_00ff);
        // BGRA8 too: the tile buffer is R-first and the writeback swizzle reorders (530).
        assert_eq!(clear_words(&fmt(80), [1.0, 0.0, 0.0, 1.0]).unwrap()[0], 0xff00_00ff);
        // Quarter steps are exact: 0.25 * 255 = 63.75 -> 64 (0x40) in the G byte.
        assert_eq!(clear_words(&fmt(70), [0.0, 0.25, 0.0, 0.0]).unwrap()[0], 0x0000_4000);
        // Out of range values clamp; NaN packs as zero.
        assert_eq!(clear_words(&fmt(70), [2.0, -1.0, f64::NAN, 1.0]).unwrap()[0], 0xff00_00ff);
        // R8: an R8G8B8A8 tile-buffer word like pan_pack_color (every channel packed, alpha forced to 1).
        assert_eq!(clear_words(&fmt(10), [1.0, 0.0, 0.0, 0.0]).unwrap()[0], 0xff00_00ff);
    }

    #[test]
    fn clear_words_float32_take_one_word_per_channel() {
        // RGBA32Float (125): four 32-bit channels.
        let w = clear_words(&fmt(125), [1.0, 2.0, -0.5, 4.0]).unwrap();
        assert_eq!(w, [1.0f32.to_bits(), 2.0f32.to_bits(), (-0.5f32).to_bits(), 4.0f32.to_bits()]);
    }

    #[test]
    fn clear_words_pack_wide_raw_formats_across_words() {
        // RGBA16Unorm (110): 16-bit channels at shifts 0/16/32/48.
        assert_eq!(clear_words(&fmt(110), [1.0, 0.5, 0.0, 1.0]).unwrap(), [0x8000_ffff, 0xffff_0000, 0, 0]);
        // RGBA16Snorm (112): signed normalized, -1 packs as -32767.
        assert_eq!(clear_words(&fmt(112), [1.0, -1.0, 0.0, 0.5]).unwrap(), [0x8001_7fff, 0x4000_0000, 0, 0]);
        // RG32Sint (104) and RGBA32Uint (123): one 32-bit channel per word.
        assert_eq!(clear_words(&fmt(104), [-1.0, 2.0, 0.0, 0.0]).unwrap(), [0xffff_ffff, 2, 0, 0]);
        assert_eq!(clear_words(&fmt(123), [1.0, 2.0, 3.0, 4.0]).unwrap(), [1, 2, 3, 4]);
        // RGBA16Uint (113) clamps like the narrow integer formats.
        assert_eq!(clear_words(&fmt(113), [70000.0, -1.0, 0.0, 0.0]).unwrap(), [0x0000_ffff, 0, 0, 0]);
    }

    #[test]
    fn clear_words_refuse_what_is_not_packed() {
        assert!(matches!(clear_words(&fmt(252), [1.0; 4]), Err(PlanError::Unsupported(_))), "depth");
        assert!(matches!(clear_words(&fmt(253), [1.0; 4]), Err(PlanError::Unsupported(_))), "stencil");
    }

    #[test]
    fn clear_words_pack_half_float_targets() {
        // RGBA16Float is a RAW tile format (not blendable): Mesa pan_pack_color packs it in memory order.
        assert_eq!(clear_words(&fmt(115), [1.0, -2.0, 0.5, 0.0]).unwrap(), [0xc000_3c00, 0x0000_3800, 0, 0]);
        assert_eq!(f32_to_f16_bits(65504.0), 0x7bff);
        assert_eq!(f32_to_f16_bits(1e9), 0x7c00);
        assert_eq!(f32_to_f16_bits(5.960_464_5e-8), 0x0001);
    }

    #[test]
    fn depth_and_stencil_clear_values() {
        assert_eq!(depth_clear_bits(1.0), 0x3f80_0000);
        assert_eq!(depth_clear_bits(0.0), 0);
        assert_eq!(stencil_clear_value(511.0), 0xff);
        assert_eq!(stencil_clear_value(-3.0), 0);
        assert_eq!(stencil_clear_value(f64::NAN), 0);
    }

    #[test]
    fn tile_size_follows_the_pan_fb_formula() {
        // 4 bytes per pixel: rt budget 8192 >> 2 = 2048, z budget 4096 >> 2 = 1024 -> 1024 px (32x32).
        let t = select_tile(4, 1, TileBudget::UNVERIFIED).unwrap();
        assert_eq!(t, TileLayout { tile_px: 1024, rt_alloc_bytes: 4096 });
        // Two 8-byte targets: 8192 >> 4 = 512 px, below the z limit, allocation rounds to 1 KiB.
        let t = select_tile(16, 1, TileBudget::UNVERIFIED).unwrap();
        assert_eq!(t.tile_px, 512);
        assert_eq!(t.rt_alloc_bytes % TILE_ALLOC_ALIGN, 0);
        // Very wide tile buffers: the halved tile is still too small, refused.
        assert!(matches!(select_tile(4000, 1, TileBudget::UNVERIFIED), Err(PlanError::Exhausted(_))));
        assert!(matches!(select_tile(4, 0, TileBudget::UNVERIFIED), Err(PlanError::InvalidArgument(_))));
        // PLJ110 (Mali-G1): 32768 >> 2 = 8192 px on both budgets, clamped to the arch-12+ maximum 64x64, like PanVK.
        let t = select_tile(4, 1, TileBudget::PLJ110).unwrap();
        assert_eq!(t, TileLayout { tile_px: 4096, rt_alloc_bytes: 16384 });
        // RGBA16Float (8 bytes): 32768 >> 3 = 4096 px.
        assert_eq!(select_tile(8, 1, TileBudget::PLJ110).unwrap().tile_px, 4096);
        // 4x MSAA on a 4-byte target: 32768 >> 4 = 2048 px.
        assert_eq!(select_tile(4, 4, TileBudget::PLJ110).unwrap().tile_px, 2048);
    }

    #[test]
    fn fbd_size_matches_the_layout() {
        assert_eq!(fbd_bytes(false, 1), 128);
        assert_eq!(fbd_bytes(true, 2), 64 + 64 + 2 * 64);
        assert_eq!(fbd_bytes(false, 0), 128, "at least one render target slot");
    }

    #[test]
    fn encode_pass_points_rtd_and_dbd_inside_the_descriptor() {
        let p = pass(vec![color(80, load::CLEAR, store::STORE, [0.0; 4])]);
        let e = encode_pass(&p, 0x9000, TileBudget::UNVERIFIED).unwrap();
        assert_eq!(e.fbd.len() as u64, fbd_bytes(false, 1));
        assert_eq!(e.fragment.rtd, 0x9000 + 64);
        assert_eq!(e.fragment.dbd, 0);
        assert_eq!(e.rt_count, 1);
        assert_eq!(e.tile.tile_px, 1024);
        // Frame and bounding box are the pass size.
        assert_eq!(e.fragment.frame_size, { let mut w = [0u32; 16]; FrameSize { width: 64, height: 48 }.pack_into(&mut w).unwrap(); w[0] });
    }

    #[test]
    fn dont_care_load_and_discard_store_write_nothing() {
        let p = pass(vec![color(80, load::DONT_CARE, store::DONT_CARE, [1.0; 4])]);
        let e = encode_pass(&p, 0x9000, TileBudget::UNVERIFIED).unwrap();
        let rt = &e.fbd[64..128];
        // A discarded attachment writes nothing back and has no clean tile or clear words, but keeps its format.
        let mut expect = RGBRenderTarget { internal_format: fmt(80).rt_internal, writeback_block_format: block_format::TILED_U_INTERLEAVED, dithering_enable: true, internal_buffer_offset: 0, ..Default::default() };
        expect.clear = RTClear::default();
        let mut w = [0u32; 16];
        expect.pack_into(&mut w).unwrap();
        assert_eq!(rt, words_bytes(&w).as_slice());
    }

    #[test]
    fn memoryless_attachment_keeps_its_tile_format_for_framebuffer_fetch() {
        // iconservicesagent mask pass: RGBA16F IOSurface stored, RG16F coverage memoryless (read by LD_TILE).
        let p = pass(vec![color(115, load::CLEAR, store::STORE, [0.0; 4]), color(65, load::CLEAR, store::DONT_CARE, [0.0; 4])]);
        let e = encode_pass(&p, 0x9000, TileBudget::UNVERIFIED).unwrap();
        let rt1 = &e.fbd[128..192];
        let w0 = u32::from_le_bytes(rt1[0..4].try_into().unwrap());
        let w1 = u32::from_le_bytes(rt1[4..8].try_into().unwrap());
        assert_eq!(fmt(65).rt_internal, color_buffer_internal_format::RG16F);
        assert_eq!(w0 >> 26, color_buffer_internal_format::RG16F, "tile format follows the attachment");
        assert_eq!(w1 & 1, 0, "no writeback");
        assert_eq!((w0 >> 4) & 0xfff, fmt(115).tib_bytes * e.tile.tile_px >> 4, "offset after the RGBA16F tile");
    }

    fn words_bytes(w: &[u32; 16]) -> Vec<u8> {
        w.iter().flat_map(|v| v.to_le_bytes()).collect()
    }

    #[test]
    fn refusals_name_their_reason() {
        let load_refused = pass(vec![color(80, load::CLEAR, store::STORE, [0.0; 4]), color(80, load::LOAD, store::STORE, [0.0; 4])]);
        assert_eq!(preload_needs(&load_refused).unwrap().color_mask, 0b10, "LOAD on colour 1 is preloaded");
        let resolve_refused = pass(vec![color(80, load::CLEAR, store::STORE_AND_MULTISAMPLE_RESOLVE, [0.0; 4])]);
        assert!(matches!(encode_pass(&resolve_refused, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))));
        let mut msaa = pass(vec![color(80, load::CLEAR, store::STORE, [0.0; 4])]);
        msaa.sample_count = 8;
        assert!(matches!(encode_pass(&msaa, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))), "8x is refused");
        let mut layered = pass(vec![color(80, load::CLEAR, store::STORE, [0.0; 4])]);
        layered.layers = 2;
        assert!(matches!(encode_pass(&layered, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))));
        let depth_in_color = pass(vec![color(252, load::CLEAR, store::STORE, [0.0; 4])]);
        assert!(matches!(encode_pass(&depth_in_color, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))));
        let mut no_size = pass(vec![]);
        no_size.width = 0;
        assert!(matches!(encode_pass(&no_size, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::InvalidArgument(_))));
        let small = PassIn { color: vec![ColorIn { plane: Some(plane(80, 16, 16)), load: load::CLEAR, store: store::STORE, clear: [0.0; 4], resolve: None }], ..pass(vec![]) };
        assert!(matches!(encode_pass(&small, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Malformed(_))), "attachment smaller than the pass");
    }

    #[test]
    fn depth_and_stencil_attachments_take_the_accepted_formats() {
        let d = DepthIn { plane: plane(252, 64, 48), load: load::CLEAR, store: store::STORE, clear: 0.5, resolve: None };
        let mut p = pass(vec![]);
        p.depth = Some(d);
        let e = encode_pass(&p, 0x9000, TileBudget::UNVERIFIED).unwrap();
        assert_eq!(e.fragment.z_clear, 0.5f32.to_bits());
        assert_ne!(e.fragment.dbd, 0);
        assert_eq!(e.fbd.len() as u64, fbd_bytes(true, 1));
        // Depth32Float_Stencil8 in the depth slot: the split plane is not lowered.
        let mut split = pass(vec![]);
        split.depth = Some(DepthIn { plane: plane(260, 64, 48), load: load::CLEAR, store: store::STORE, clear: 1.0, resolve: None });
        assert!(matches!(encode_pass(&split, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))));
        // Stencil-only passes take the S target alone (no Z target, default D24 internal format); a stencil slot needs Stencil8.
        let mut only_s = pass(vec![]);
        only_s.stencil = Some(DepthIn { plane: plane(253, 64, 48), load: load::CLEAR, store: store::STORE, clear: 3.0, resolve: None });
        let e = encode_pass(&only_s, 0x9000, TileBudget::UNVERIFIED).unwrap();
        assert_eq!(e.fragment.z_clear, 0, "no depth clear without a depth attachment");
        assert_eq!(e.fbd.len() as u64, fbd_bytes(true, 0));
        assert_eq!(e.fragment.flags2 & 0xff, 3, "FragmentFlags2.s_clear holds the stencil clear value");
        let mut wrong_s = pass(vec![]);
        wrong_s.depth = Some(DepthIn { plane: plane(252, 64, 48), load: load::DONT_CARE, store: store::DONT_CARE, clear: 0.0, resolve: None });
        wrong_s.stencil = Some(DepthIn { plane: plane(252, 64, 48), load: load::DONT_CARE, store: store::DONT_CARE, clear: 0.0, resolve: None });
        assert!(matches!(encode_pass(&wrong_s, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))));
    }
}

#[cfg(test)]
mod msaa_tests {
    use super::*;
    use crate::mali_v14::enums::sample_pattern;

    fn plane_ms(mtl: u32, samples: u32) -> Plane {
        let format = *crate::formats::lookup(mtl).expect("format in the table");
        let (w, h) = (64u32, 48u32);
        Plane { base: 0x4000, row_stride: u64::from(w * format.tib_bytes), surface_stride: u64::from(w * h * format.tib_bytes), width: w, height: h, linear: true, samples, format }
    }

    #[test]
    fn sample_patterns_follow_pan_sample_pattern() {
        assert_eq!(sample_pattern_of(1).unwrap(), sample_pattern::SINGLE_SAMPLED);
        assert_eq!(sample_pattern_of(2).unwrap(), sample_pattern::ROTATED_2X_GRID);
        assert_eq!(sample_pattern_of(4).unwrap(), sample_pattern::ROTATED_4X_GRID);
        assert!(matches!(sample_pattern_of(8), Err(PlanError::Unsupported(_))));
        assert!(matches!(sample_pattern_of(16), Err(PlanError::Unsupported(_))));
    }

    #[test]
    fn sample_position_lut_blocks_are_indexed_by_pattern() {
        let lut = sample_position_lut();
        assert_eq!(lut.len(), 6 * SAMPLE_POSITION_BLOCK_BYTES as usize);
        let off = sample_positions_offset(sample_pattern::ROTATED_4X_GRID) as usize;
        assert_eq!(off, 2 * 256);
        // Rotated 4x: (-1,-3) and (3,-1) in 1/8 pixel steps around the centre, in 1/16 units: (96, 32) and (224, 96).
        assert_eq!(&lut[off..off + 8], &[96, 0, 32, 0, 224, 0, 96, 0]);
        // The origin (word 32) is the pixel centre (128, 128) for every pattern.
        for pattern in 0..6u32 {
            let o = sample_positions_offset(pattern) as usize + 128;
            assert_eq!(&lut[o..o + 4], &[128, 0, 128, 0]);
        }
    }

    #[test]
    fn tile_holds_every_sample() {
        // 4 B per sample: 2x -> 8 B per pixel (512 px), 4x -> 16 B per pixel (256 px); both fit the z budget.
        let t2 = select_tile(4, 2, TileBudget::UNVERIFIED).unwrap();
        assert_eq!((t2.tile_px, t2.rt_alloc_bytes), (512, 4096));
        let t4 = select_tile(4, 4, TileBudget::UNVERIFIED).unwrap();
        assert_eq!((t4.tile_px, t4.rt_alloc_bytes), (256, 4096));
    }

    #[test]
    fn multisample_resolve_plane_is_the_writeback_target() {
        let mut p = PassIn { width: 64, height: 48, layers: 1, sample_count: 4, color: Vec::new(), depth: None, stencil: None };
        p.color.push(ColorIn { plane: Some(plane_ms(80, 4)), load: load::CLEAR, store: store::MULTISAMPLE_RESOLVE, clear: [0.0; 4], resolve: Some(plane_ms(80, 1)) });
        let e = encode_pass(&p, 0x9000, TileBudget::UNVERIFIED).unwrap();
        // RT words: writeback_msaa bits 44..46 (word 1, bits 12..13): AVERAGE.
        assert_eq!((u32::from_le_bytes(e.fbd[68..72].try_into().unwrap()) >> 12) & 3, msaa::AVERAGE);
        // The same attachment stored (no resolve) writes back LAYERED.
        p.color[0].store = store::STORE;
        p.color[0].resolve = None;
        let e = encode_pass(&p, 0x9000, TileBudget::UNVERIFIED).unwrap();
        assert_eq!((u32::from_le_bytes(e.fbd[68..72].try_into().unwrap()) >> 12) & 3, msaa::LAYERED);
        assert_eq!(e.fragment.sample_positions, 0, "the emitter points multisampled passes at the LUT");
    }

    #[test]
    fn depth_and_stencil_multisample_resolve_write_sample0_to_the_resolve_view() {
        // ZS_CRC_EXTENSION sits after the 64-byte layer state: Z msaa is bits 8..10 of its first word and the Z
        // base at bit 256; S msaa is bits 24..26 and the S base at bit 384 (mali_v14 ZSTarget / STarget).
        let word0 = |e: &PassEncoding| u32::from_le_bytes(e.fbd[64..68].try_into().unwrap());
        let mut p = PassIn { width: 64, height: 48, layers: 1, sample_count: 4, color: Vec::new(), depth: None, stencil: None };
        let resolve = Plane { base: 0x8000, ..plane_ms(252, 1) };
        p.depth = Some(DepthIn { plane: plane_ms(252, 4), load: load::CLEAR, store: store::MULTISAMPLE_RESOLVE, clear: 1.0, resolve: Some(resolve) });
        let e = encode_pass(&p, 0x9000, TileBudget::UNVERIFIED).unwrap();
        assert_eq!((word0(&e) >> 8) & 3, msaa::SINGLE, "depth resolve writes sample 0, not an average or every sample");
        assert_eq!(u64::from_le_bytes(e.fbd[96..104].try_into().unwrap()), 0x8000, "the resolve view is the writeback target");
        assert!(!can_narrow_bbox(&p), "a depth resolve runs over the full framebuffer");
        // The same attachment stored (no resolve) writes every sample back LAYERED to its own plane.
        p.depth.as_mut().unwrap().store = store::STORE;
        p.depth.as_mut().unwrap().resolve = None;
        let e = encode_pass(&p, 0x9000, TileBudget::UNVERIFIED).unwrap();
        assert_eq!((word0(&e) >> 8) & 3, msaa::LAYERED);
        assert_eq!(u64::from_le_bytes(e.fbd[96..104].try_into().unwrap()), 0x4000);
        // Stencil resolves sample 0 into its resolve view the same way.
        p.depth = None;
        p.stencil = Some(DepthIn { plane: plane_ms(253, 4), load: load::CLEAR, store: store::MULTISAMPLE_RESOLVE, clear: 3.0, resolve: Some(Plane { base: 0x9000, ..plane_ms(253, 1) }) });
        let e = encode_pass(&p, 0x9000, TileBudget::UNVERIFIED).unwrap();
        assert_eq!((word0(&e) >> 24) & 3, msaa::SINGLE);
        assert_eq!(u64::from_le_bytes(e.fbd[112..120].try_into().unwrap()), 0x9000);
        // Refused: StoreAndMultisampleResolve (one writeback, two destinations), a resolve view of another
        // format, and a resolve view on a single-sample pass.
        p.stencil.as_mut().unwrap().store = store::STORE_AND_MULTISAMPLE_RESOLVE;
        assert!(matches!(encode_pass(&p, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))), "stencil StoreAndMultisampleResolve");
        p.stencil = None;
        p.depth = Some(DepthIn { plane: plane_ms(252, 4), load: load::CLEAR, store: store::MULTISAMPLE_RESOLVE, clear: 1.0, resolve: Some(plane_ms(80, 1)) });
        assert!(matches!(encode_pass(&p, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))), "depth resolve view format differs");
        p.sample_count = 1;
        p.depth.as_mut().unwrap().plane = plane_ms(252, 1);
        p.depth.as_mut().unwrap().resolve = Some(resolve);
        assert!(matches!(encode_pass(&p, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))), "resolve view on a single-sample pass");
    }

    #[test]
    fn multisample_passes_refuse_what_is_not_lowered() {
        let base = |store_action: u32| PassIn {
            width: 64,
            height: 48,
            layers: 1,
            sample_count: 4,
            color: vec![ColorIn { plane: Some(plane_ms(80, 4)), load: load::CLEAR, store: store_action, clear: [0.0; 4], resolve: None }],
            depth: None,
            stencil: None,
        };
        assert!(encode_pass(&base(store::STORE), 0x9000, TileBudget::UNVERIFIED).is_ok());
        assert!(matches!(encode_pass(&base(store::STORE_AND_MULTISAMPLE_RESOLVE), 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))));
        assert!(matches!(encode_pass(&base(store::MULTISAMPLE_RESOLVE), 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))));
        // LOAD of a colour attachment in a multisampled pass is preloaded per sample.
        let mut loads = base(store::STORE);
        loads.color[0].load = load::LOAD;
        assert_eq!(preload_needs(&loads).unwrap().color_mask, 1);
        let mut zs_load = base(store::STORE);
        zs_load.color.clear();
        zs_load.depth = Some(DepthIn { plane: plane_ms(252, 4), load: load::LOAD, store: store::STORE, clear: 0.0, resolve: None });
        assert!(matches!(preload_needs(&zs_load), Err(PlanError::Unsupported(_))));
        let mut depth = base(store::STORE);
        depth.color.clear();
        depth.depth = Some(DepthIn { plane: plane_ms(252, 4), load: load::CLEAR, store: store::MULTISAMPLE_RESOLVE, clear: 1.0, resolve: None });
        assert!(matches!(encode_pass(&depth, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))));
        let mut eight = base(store::STORE);
        eight.sample_count = 8;
        assert!(matches!(encode_pass(&eight, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Unsupported(_))));
        let mut mismatch = base(store::STORE);
        mismatch.color[0].plane = Some(plane_ms(80, 2));
        assert!(matches!(encode_pass(&mismatch, 0x9000, TileBudget::UNVERIFIED), Err(PlanError::Malformed(_))));
    }

    #[test]
    fn dirty_bbox_narrows_load_only_and_aligns_to_tile_grid() {
        let mk_plane = |mtl: u32, w: u32, h: u32| -> Plane {
            let f = *crate::formats::lookup(mtl).unwrap();
            let row = ((w as u64) * (f.block_bytes as u64)).div_ceil(64) * 64;
            Plane { base: 0x10_0000, format: f, width: w, height: h, samples: 1, linear: true, row_stride: row, surface_stride: row * (h as u64) }
        };
        let unpack_bbox = |f: FragmentRegs| {
            (
                f.bbox_min & 0xffff,
                (f.bbox_min >> 16) & 0xffff,
                f.bbox_max & 0xffff,
                (f.bbox_max >> 16) & 0xffff,
            )
        };
        // Portrait 1254x2760 BGRA8 (tile_px=4096 => 64px alignment): LOAD+STORE narrows & aligns.
        let mut p = PassIn {
            width: 1254,
            height: 2760,
            layers: 1,
            sample_count: 1,
            color: vec![ColorIn { plane: Some(mk_plane(80, 1254, 2760)), load: load::LOAD, store: store::STORE, clear: [0.0; 4], resolve: None }],
            depth: None,
            stencil: None,
        };
        assert!(can_narrow_bbox(&p));
        let enc = encode_pass_with_bbox(&p, 0x9000, TileBudget::PLJ110, FrameShaders::default(), Some([100, 200, 279, 309])).unwrap();
        assert_eq!(unpack_bbox(enc.fragment), (64, 192, 319, 319));

        // Clamping near right/bottom edge on rotated landscape 2760x1254.
        let mut rot = PassIn {
            width: 2760,
            height: 1254,
            layers: 1,
            sample_count: 1,
            color: vec![ColorIn { plane: Some(mk_plane(80, 2760, 1254)), load: load::LOAD, store: store::STORE, clear: [0.0; 4], resolve: None }],
            depth: None,
            stencil: None,
        };
        let enc_rot = encode_pass_with_bbox(&rot, 0x9000, TileBudget::PLJ110, FrameShaders::default(), Some([2710, 1210, 2759, 1253])).unwrap();
        assert_eq!(unpack_bbox(enc_rot.fragment), (2688, 1152, 2759, 1253));

        // CLEAR color MUST keep full framebuffer.
        p.color[0].load = load::CLEAR;
        assert!(!can_narrow_bbox(&p));
        let enc_clr = encode_pass_with_bbox(&p, 0x9000, TileBudget::PLJ110, FrameShaders::default(), Some([100, 200, 279, 309])).unwrap();
        assert_eq!(unpack_bbox(enc_clr.fragment), (0, 0, 1253, 2759));

        // LOAD color + CLEAR depth MUST keep full framebuffer.
        p.color[0].load = load::LOAD;
        p.depth = Some(DepthIn { plane: mk_plane(252, 1254, 2760), load: load::CLEAR, store: store::STORE, clear: 1.0, resolve: None });
        assert!(!can_narrow_bbox(&p));
        let enc_dclr = encode_pass_with_bbox(&p, 0x9000, TileBudget::PLJ110, FrameShaders::default(), Some([100, 200, 279, 309])).unwrap();
        assert_eq!(unpack_bbox(enc_dclr.fragment), (0, 0, 1253, 2759));

        // MSAA resolve with LOAD MUST keep full framebuffer.
        rot.sample_count = 4;
        rot.color[0].plane = Some(Plane { samples: 4, ..mk_plane(80, 2760, 1254) });
        rot.color[0].resolve = Some(mk_plane(80, 2760, 1254));
        rot.color[0].store = store::MULTISAMPLE_RESOLVE;
        assert!(!can_narrow_bbox(&rot));
        let enc_ms = encode_pass_with_bbox(&rot, 0x9000, TileBudget::PLJ110, FrameShaders::default(), Some([100, 100, 150, 150])).unwrap();
        assert_eq!(unpack_bbox(enc_ms.fragment), (0, 0, 2759, 1253));
    }
}

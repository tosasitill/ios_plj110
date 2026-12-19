// SPDX-License-Identifier: MIT
//! Phase 4 descriptor objects (contract section 3): Metal sampler, depth/stencil and texture-view
//! state lowered to Mali v14 SAMPLER, DEPTH_STENCIL and TEXTURE descriptors, plus the plane array a
//! TEXTURE descriptor points at. Every word goes through the generated [mali_v14] packers; this
//! module only translates Metal enum values and mirrors PanVK (panvk_vX_sampler.c,
//! csf/panvk_vX_cmd_draw.c) and pan_texture.c GENX(pan_sampled_texture_emit) for PAN_ARCH 14.
//!
//! Pure and host-testable: no device, no GPU address is chosen here. The FFI layer supplies the
//! GPU addresses and owns the heaps.

use crate::formats;
use crate::mali_v14::enums;
use crate::mali_v14::{ASTC2DPlane, DepthStencil, GenericPlane, PackError, Sampler, Texture};
use crate::resource::{format_block, texture_layout, zs_plane, TextureDesc, TextureLayout, SLICE_ALIGN};
use crate::PlanError;
use plj110nm_schema::plj110nm_image_layout;

/// Bytes of one SAMPLER, DEPTH_STENCIL or TEXTURE / plane descriptor (8 words, 32-byte aligned).
pub const DESC_BYTES: usize = 32;

/// Metal enum values (Apple numeric values, as they cross the C ABI).
pub mod mtl {
    /// MTLSamplerMinMagFilter
    pub const FILTER_NEAREST: u32 = 0;
    pub const FILTER_LINEAR: u32 = 1;
    // Private filter value, matching the AIR inline sampler encoding.
    pub const FILTER_BICUBIC: u32 = 2;
    /// MTLSamplerMipFilter
    pub const MIP_NOT_MIPMAPPED: u32 = 0;
    pub const MIP_NEAREST: u32 = 1;
    pub const MIP_LINEAR: u32 = 2;
    /// MTLSamplerAddressMode
    pub const ADDRESS_CLAMP_TO_EDGE: u32 = 0;
    pub const ADDRESS_MIRROR_CLAMP_TO_EDGE: u32 = 1;
    pub const ADDRESS_REPEAT: u32 = 2;
    pub const ADDRESS_MIRROR_REPEAT: u32 = 3;
    pub const ADDRESS_CLAMP_TO_ZERO: u32 = 4;
    pub const ADDRESS_CLAMP_TO_BORDER_COLOR: u32 = 5;
    /// MTLSamplerBorderColor
    pub const BORDER_TRANSPARENT_BLACK: u32 = 0;
    pub const BORDER_OPAQUE_BLACK: u32 = 1;
    pub const BORDER_OPAQUE_WHITE: u32 = 2;
    /// MTLCompareFunction
    pub const COMPARE_NEVER: u32 = 0;
    pub const COMPARE_LESS: u32 = 1;
    pub const COMPARE_EQUAL: u32 = 2;
    pub const COMPARE_LESS_EQUAL: u32 = 3;
    pub const COMPARE_GREATER: u32 = 4;
    pub const COMPARE_NOT_EQUAL: u32 = 5;
    pub const COMPARE_GREATER_EQUAL: u32 = 6;
    pub const COMPARE_ALWAYS: u32 = 7;
    /// MTLStencilOperation
    pub const STENCIL_KEEP: u32 = 0;
    pub const STENCIL_ZERO: u32 = 1;
    pub const STENCIL_REPLACE: u32 = 2;
    pub const STENCIL_INCREMENT_CLAMP: u32 = 3;
    pub const STENCIL_DECREMENT_CLAMP: u32 = 4;
    pub const STENCIL_INVERT: u32 = 5;
    pub const STENCIL_INCREMENT_WRAP: u32 = 6;
    pub const STENCIL_DECREMENT_WRAP: u32 = 7;
    /// MTLTextureType
    pub const TEXTURE_TYPE_1D: u32 = 0;
    pub const TEXTURE_TYPE_1D_ARRAY: u32 = 1;
    pub const TEXTURE_TYPE_2D: u32 = 2;
    pub const TEXTURE_TYPE_2D_ARRAY: u32 = 3;
    pub const TEXTURE_TYPE_2D_MULTISAMPLE: u32 = 4;
    pub const TEXTURE_TYPE_CUBE: u32 = 5;
    pub const TEXTURE_TYPE_CUBE_ARRAY: u32 = 6;
    pub const TEXTURE_TYPE_3D: u32 = 7;
    pub const TEXTURE_TYPE_2D_MULTISAMPLE_ARRAY: u32 = 8;
    pub const TEXTURE_TYPE_BUFFER: u32 = 9;
    /// MTLTextureSwizzle
    pub const SWIZZLE_ZERO: u8 = 0;
    pub const SWIZZLE_ONE: u8 = 1;
    pub const SWIZZLE_RED: u8 = 2;
    pub const SWIZZLE_GREEN: u8 = 3;
    pub const SWIZZLE_BLUE: u8 = 4;
    pub const SWIZZLE_ALPHA: u8 = 5;
    /// MTLTextureUsage (bits)
    pub const USAGE_SHADER_READ: u32 = 0x1;
    pub const USAGE_SHADER_WRITE: u32 = 0x2;
    pub const USAGE_RENDER_TARGET: u32 = 0x4;
    pub const USAGE_PIXEL_FORMAT_VIEW: u32 = 0x10;
}

fn pack_err(e: PackError) -> PlanError {
    PlanError::InvalidArgument(e.field)
}

fn bytes_of(w: [u32; 8]) -> [u8; DESC_BYTES] {
    let mut b = [0u8; DESC_BYTES];
    for (i, x) in w.iter().enumerate() {
        b[4 * i..4 * i + 4].copy_from_slice(&x.to_le_bytes());
    }
    b
}

fn lo32(v: u64) -> u32 {
    v as u32
}

fn hi32(v: u64) -> u32 {
    (v >> 32) as u32
}

// ------------------------------------------------------------------ sampler

/// MTLSamplerDescriptor state the descriptor depends on (the object flags live in the FFI).
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct SamplerDesc {
    pub min_filter: u32,
    pub mag_filter: u32,
    pub mip_filter: u32,
    pub address_s: u32,
    pub address_t: u32,
    pub address_r: u32,
    pub border_color: u32,
    /// MTLCompareFunction; Never = no comparison.
    pub compare: u32,
    pub max_anisotropy: u32,
    pub normalized: bool,
    pub lod_average: bool,
    pub lod_min: f32,
    pub lod_max: f32,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Wrap {
    Hw(u32),
    ClampZero,
    ClampBorder,
}

fn wrap_mode(m: u32) -> Result<Wrap, PlanError> {
    Ok(match m {
        mtl::ADDRESS_CLAMP_TO_EDGE => Wrap::Hw(enums::wrap_mode::CLAMP_TO_EDGE),
        mtl::ADDRESS_MIRROR_CLAMP_TO_EDGE => Wrap::Hw(enums::wrap_mode::MIRRORED_CLAMP_TO_EDGE),
        mtl::ADDRESS_REPEAT => Wrap::Hw(enums::wrap_mode::REPEAT),
        mtl::ADDRESS_MIRROR_REPEAT => Wrap::Hw(enums::wrap_mode::MIRRORED_REPEAT),
        mtl::ADDRESS_CLAMP_TO_ZERO => Wrap::ClampZero,
        mtl::ADDRESS_CLAMP_TO_BORDER_COLOR => Wrap::ClampBorder,
        _ => return Err(PlanError::InvalidArgument("sampler address mode")),
    })
}

/// Vulkan compare ops are reversed against the hardware convention; PanVK flips them the same way
/// (pan_flip_compare_func in pan_encoder.h).
fn flip_compare(f: u32) -> u32 {
    match f {
        enums::func::LESS => enums::func::GREATER,
        enums::func::GREATER => enums::func::LESS,
        enums::func::LEQUAL => enums::func::GEQUAL,
        enums::func::GEQUAL => enums::func::LEQUAL,
        other => other,
    }
}

/// Mali v14 SAMPLER fields for a Metal sampler (panvk_sampler_fill_desc for PAN_ARCH 14).
pub fn sampler_fields(d: &SamplerDesc) -> Result<Sampler, PlanError> {
    let nearest = |v: u32, what: &'static str| match v {
        mtl::FILTER_NEAREST => Ok(true),
        // Mali v14 exposes nearest/linear. Use the same linear approximation
        // for filter 2 as the inline sampler path. Mip selection is independent.
        mtl::FILTER_LINEAR | mtl::FILTER_BICUBIC => Ok(false),
        _ => Err(PlanError::InvalidArgument(what)),
    };
    let minify_nearest = nearest(d.min_filter, "sampler min filter")?;
    let magnify_nearest = nearest(d.mag_filter, "sampler mag filter")?;
    // lodAverage (iOS) asks for one LOD per quad. Mali v14 has no such field; the
    // per-pixel LOD it computes instead differs only across a quad's derivative
    // spread. Refusing made RenderBox abort iconservicesagent (r53/r54), so accept it.
    let _ = d.lod_average;
    if !(1..=16).contains(&d.max_anisotropy) {
        return Err(PlanError::InvalidArgument("sampler maxAnisotropy"));
    }
    if !(d.lod_min.is_finite() && d.lod_max.is_finite() && d.lod_min >= 0.0 && d.lod_min <= d.lod_max) {
        return Err(PlanError::InvalidArgument("sampler lod clamp"));
    }
    let aniso = d.max_anisotropy > 1;
    let mipmap_mode = match d.mip_filter {
        mtl::MIP_NOT_MIPMAPPED => enums::mipmap_mode::NONE,
        mtl::MIP_NEAREST => enums::mipmap_mode::NEAREST,
        // PanVK: linear mips with anisotropy use the performance trilinear mode.
        mtl::MIP_LINEAR if aniso => enums::mipmap_mode::PERFORMANCE_TRILINEAR,
        mtl::MIP_LINEAR => enums::mipmap_mode::TRILINEAR,
        _ => return Err(PlanError::InvalidArgument("sampler mip filter")),
    };
    // Unnormalized coordinates ignore the R address mode (PanVK uses CLAMP_TO_EDGE there).
    let r_mode = if d.normalized { d.address_r } else { mtl::ADDRESS_CLAMP_TO_EDGE };
    let modes = [wrap_mode(d.address_s)?, wrap_mode(d.address_t)?, wrap_mode(r_mode)?];
    let uses_border = modes.contains(&Wrap::ClampBorder);
    let uses_zero = modes.contains(&Wrap::ClampZero);
    let border: [u32; 4] = match d.border_color {
        mtl::BORDER_TRANSPARENT_BLACK => [0, 0, 0, 0],
        mtl::BORDER_OPAQUE_BLACK => [0, 0, 0, 1.0f32.to_bits()],
        mtl::BORDER_OPAQUE_WHITE => [1.0f32.to_bits(); 4],
        _ => return Err(PlanError::InvalidArgument("sampler border colour")),
    };
    // Mali has one border colour per sampler: clamp-to-zero axes need the transparent one.
    if uses_zero && uses_border && border != [0, 0, 0, 0] {
        return Err(PlanError::Unsupported("clamp-to-zero and clamp-to-border-colour with a non-transparent colour"));
    }
    let border = if uses_border { border } else { [0; 4] };
    let hw = |w: Wrap| match w {
        Wrap::Hw(m) => m,
        Wrap::ClampZero | Wrap::ClampBorder => enums::wrap_mode::CLAMP_TO_BORDER,
    };
    if d.compare > mtl::COMPARE_ALWAYS {
        return Err(PlanError::InvalidArgument("sampler compare function"));
    }
    Ok(Sampler {
        reduction_mode: enums::reduction_mode::AVERAGE,
        wrap_mode_s: hw(modes[0]),
        wrap_mode_t: hw(modes[1]),
        wrap_mode_r: hw(modes[2]),
        round_to_nearest_even: !(minify_nearest && magnify_nearest),
        seamless_cube_map: true,
        normalized_coordinates: d.normalized,
        clamp_integer_array_indices: false,
        minify_nearest,
        magnify_nearest,
        mipmap_mode,
        minimum_lod: d.lod_min,
        maximum_lod: d.lod_max,
        compare_function: flip_compare(d.compare),
        maximum_anisotropy: if aniso { d.max_anisotropy } else { 1 },
        lod_algorithm: if aniso { enums::lod_algorithm::ANISOTROPIC } else { enums::lod_algorithm::ISOTROPIC },
        border_color_r: border[0],
        border_color_g: border[1],
        border_color_b: border[2],
        border_color_a: border[3],
        ..Sampler::default()
    })
}

/// Packed 32-byte SAMPLER descriptor.
pub fn sampler(d: &SamplerDesc) -> Result<[u8; DESC_BYTES], PlanError> {
    Ok(bytes_of(sampler_fields(d)?.pack().map_err(pack_err)?))
}

// ------------------------------------------------------------ depth / stencil

/// MTLStencilDescriptor for one face.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct StencilFace {
    pub compare: u32,
    pub fail: u32,
    pub depth_fail: u32,
    pub pass: u32,
    pub read_mask: u32,
    pub write_mask: u32,
}

/// MTLDepthStencilDescriptor.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct DepthStencilDesc {
    pub depth_compare: u32,
    pub depth_write: bool,
    pub stencil_enabled: bool,
    pub front: StencilFace,
    pub back: StencilFace,
}

fn stencil_op(v: u32) -> Result<u32, PlanError> {
    Ok(match v {
        mtl::STENCIL_KEEP => enums::stencil_op::KEEP,
        mtl::STENCIL_ZERO => enums::stencil_op::ZERO,
        mtl::STENCIL_REPLACE => enums::stencil_op::REPLACE,
        mtl::STENCIL_INCREMENT_CLAMP => enums::stencil_op::INCR_SAT,
        mtl::STENCIL_DECREMENT_CLAMP => enums::stencil_op::DECR_SAT,
        mtl::STENCIL_INVERT => enums::stencil_op::INVERT,
        mtl::STENCIL_INCREMENT_WRAP => enums::stencil_op::INCR_WRAP,
        mtl::STENCIL_DECREMENT_WRAP => enums::stencil_op::DECR_WRAP,
        _ => return Err(PlanError::InvalidArgument("stencil operation")),
    })
}

fn compare_func(v: u32) -> Result<u32, PlanError> {
    if v > mtl::COMPARE_ALWAYS {
        return Err(PlanError::InvalidArgument("compare function"));
    }
    Ok(v) // MTLCompareFunction and the Mali func enum share their numbering
}

/// Mali v14 DEPTH_STENCIL fields (translated as in panvk_vX_cmd_draw.c). The stencil reference
/// value is not part of the state object: SET_DEPTH_STENCIL_STATE carries it per encoder.
/// Stencil masks are 8 bits wide on the hardware, so Metal 32-bit masks are truncated to 8 bits.
/// The depth compare is used as given (PanVK does not flip it); with no depth attachment the
/// encoder must use the ALWAYS function instead.
pub fn depth_stencil_fields(d: &DepthStencilDesc) -> Result<DepthStencil, PlanError> {
    let face = |f: &StencilFace| -> Result<(u32, u32, u32, u32), PlanError> {
        Ok((compare_func(f.compare)?, stencil_op(f.fail)?, stencil_op(f.depth_fail)?, stencil_op(f.pass)?))
    };
    // Both faces are validated even when stencil is off; the ops only reach the words when it is on.
    let (fr, br) = (face(&d.front)?, face(&d.back)?);
    let (fc, ff, fdf, fdp) = if d.stencil_enabled { fr } else { (0, 0, 0, 0) };
    let (bc, bf, bdf, bdp) = if d.stencil_enabled { br } else { (0, 0, 0, 0) };
    Ok(DepthStencil {
        stencil_test_enable: d.stencil_enabled,
        front_compare_function: fc,
        front_stencil_fail: ff,
        front_depth_fail: fdf,
        front_depth_pass: fdp,
        back_compare_function: bc,
        back_stencil_fail: bf,
        back_depth_fail: bdf,
        back_depth_pass: bdp,
        front_write_mask: d.front.write_mask & 0xff,
        back_write_mask: d.back.write_mask & 0xff,
        front_value_mask: d.front.read_mask & 0xff,
        back_value_mask: d.back.read_mask & 0xff,
        depth_write_enable: d.depth_write,
        depth_function: compare_func(d.depth_compare)?,
        ..DepthStencil::default()
    })
}

/// Packed 32-byte DEPTH_STENCIL descriptor.
pub fn depth_stencil(d: &DepthStencilDesc) -> Result<[u8; DESC_BYTES], PlanError> {
    Ok(bytes_of(depth_stencil_fields(d)?.pack().map_err(pack_err)?))
}

/// The DEPTH_STENCIL descriptor of a preload draw (PanVK cmd_emit_dcd): ALWAYS compares, REPLACE ops, full masks.
/// A depth preload writes depth from the shader (depth_source SHADER); a stencil preload writes stencil from it.
pub fn preload_depth_stencil(depth: bool, stencil: bool) -> Result<[u8; DESC_BYTES], PlanError> {
    use crate::mali_v14::enums::{depth_source, stencil_op};
    let always = compare_func(mtl::COMPARE_ALWAYS)?;
    let replace = stencil_op::REPLACE;
    let fields = DepthStencil {
        depth_function: always,
        depth_write_enable: depth,
        depth_source: if depth { depth_source::SHADER } else { depth_source::MINIMUM },
        stencil_test_enable: stencil,
        stencil_from_shader: stencil,
        front_compare_function: always,
        front_stencil_fail: replace,
        front_depth_fail: replace,
        front_depth_pass: replace,
        back_compare_function: always,
        back_stencil_fail: replace,
        back_depth_fail: replace,
        back_depth_pass: replace,
        front_write_mask: 0xff,
        back_write_mask: 0xff,
        front_value_mask: 0xff,
        back_value_mask: 0xff,
        ..DepthStencil::default()
    };
    Ok(bytes_of(fields.pack().map_err(pack_err)?))
}

/// The DEPTH_STENCIL descriptor of a state with the encoder's stencil references and depth bias
/// (SET_DEPTH_STENCIL_STATE and SET_DEPTH_BIAS are folded into it for each draw). Bias enable is set
/// when any of the three bias values is non-zero.
pub fn depth_stencil_with(d: &DepthStencilDesc, refs: [u32; 2], bias: [f32; 3], fragment_flags: u32) -> Result<[u8; DESC_BYTES], PlanError> {
    let mut f = depth_stencil_fields(d)?;
    // PanVK pan_depth_source: ZS_EMIT determines where the value comes
    // from, independently of the state's depth write enable.
    use crate::{mali_v14::enums::depth_source, pipeline::refl};
    f.depth_source = if fragment_flags & refl::WRITES_DEPTH != 0 { depth_source::SHADER } else { depth_source::FIXED_FUNCTION };
    f.stencil_from_shader = fragment_flags & refl::WRITES_STENCIL != 0;
    f.front_reference_value = refs[0] & 0xff;
    f.back_reference_value = refs[1] & 0xff;
    f.depth_bias_enable = bias.iter().any(|v| *v != 0.0);
    f.depth_units = bias[0];
    f.depth_factor = bias[1];
    f.depth_bias_clamp = bias[2];
    Ok(bytes_of(f.pack().map_err(pack_err)?))
}

// ------------------------------------------------------------- texture views

/// A texture view: the underlying texture's geometry plus the view's own range and format
/// (PLJ110NmTextureViewDesc). The underlying texture starts byte_offset bytes into its resource.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TextureViewDesc {
    pub texture: TextureDesc,
    pub byte_offset: u64,
    pub pixel_format: u32,
    pub texture_type: u32,
    pub base_level: u32,
    pub level_count: u32,
    pub base_layer: u32,
    pub layer_count: u32,
    pub swizzle: [u8; 4],
    pub usage: u32,
}

/// Validated geometry shared by the TEXTURE descriptor and its plane array.
struct View {
    /// Byte offset of the plane from texel 0 of the texture (0 unless a plane of a combined texture).
    base_offset: u64,
    tex: TextureLayout,
    hw_format: u32,
    clump_format: u32,
    clump_ordering: u32,
    dimension: u32,
    width: u32,
    height: u32,
    depth: u32,
    samples: u32,
    array_size: u32,
    swizzle: u32,
    interleaved: bool,
    is_3d: bool,
    first_level: u32,
    level_count: u32,
    first_layer: u32,
    layer_count: u32,
    /// ASTC 2D view: (block_width, block_height) as Mali astc_2d_dimension, and decode_wide.
    astc: Option<(u32, u32, bool)>,
    /// MTLTextureTypeBuffer view: encoded as a 1D texture over a single linear plane
    /// (Mesa pan_buffer_texture_emit), so the plane is tight (no row stride padding).
    is_buffer: bool,
    /// Bytes per texel of the view format (the tight plane size of a buffer view).
    block_bytes: u32,
}

impl View {
    /// Plane entries: one per (layer, level); a 3D view has a single slice.
    fn plane_count(&self) -> u64 {
        let layers = if self.is_3d { 1 } else { u64::from(self.layer_count) };
        layers * u64::from(self.level_count)
    }
}

fn resolve(v: &TextureViewDesc) -> Result<View, PlanError> {
    let t = &v.texture;
    // A combined Depth32Float_Stencil8 texture is viewed through its Z32 or S8 plane (zs_plane gives its offset).
    let (base_offset, tex) = zs_plane(t, v.pixel_format)?;
    let f = formats::lookup(v.pixel_format).ok_or(PlanError::Unsupported("view pixel format"))?;
    // Depth and stencil views encode like any other sampled view: their format rows carry the
    // hardware format and clump format (bind includes SAMPLER_VIEW), and the LOAD preload has
    // always sampled attachments through this same encoding. Whether a depth/stencil view also
    // gets a descriptor-heap slot is the caller's usage decision, not an encoding difference.
    // ASTC is sampled through an ASTC 2D plane (Mesa pan_texture.c emit_astc_plane); the other
    // block formats (ETC2/EAC) take a generic plane whose clump format names the compression
    // (Mesa pan_emit_iview_plane: generic plane + pan_clump_format, extent in texels).
    let astc = if f.is_astc() {
        let dim = |n: u32| match n {
            4 => Ok(enums::astc_2d_dimension::_4),
            5 => Ok(enums::astc_2d_dimension::_5),
            6 => Ok(enums::astc_2d_dimension::_6),
            8 => Ok(enums::astc_2d_dimension::_8),
            10 => Ok(enums::astc_2d_dimension::_10),
            12 => Ok(enums::astc_2d_dimension::_12),
            _ => Err(PlanError::Unsupported("ASTC block size")),
        };
        // sRGB decodes to RGBA8 sRGB (narrow); linear LDR decodes wide (RGBA16F), Mesa's default.
        Some((dim(u32::from(f.block_w))?, dim(u32::from(f.block_h))?, !f.is_srgb()))
    } else {
        None
    };
    if t.format != formats::mtl::DEPTH32_FLOAT_STENCIL8 && format_block(v.pixel_format) != format_block(t.format) {
        return Err(PlanError::Unsupported("view changes the texel size of the texture"));
    }
    if v.usage & !(mtl::USAGE_SHADER_READ | mtl::USAGE_SHADER_WRITE | mtl::USAGE_RENDER_TARGET | mtl::USAGE_PIXEL_FORMAT_VIEW) != 0 {
        return Err(PlanError::InvalidArgument("view usage"));
    }
    let mut swizzle = 0u32;
    for (i, c) in v.swizzle.iter().enumerate() {
        let ch = match *c {
            mtl::SWIZZLE_ZERO => enums::channel::_0,
            mtl::SWIZZLE_ONE => enums::channel::_1,
            mtl::SWIZZLE_RED => enums::channel::R,
            mtl::SWIZZLE_GREEN => enums::channel::G,
            mtl::SWIZZLE_BLUE => enums::channel::B,
            mtl::SWIZZLE_ALPHA => enums::channel::A,
            _ => return Err(PlanError::InvalidArgument("view swizzle")),
        };
        swizzle |= ch << (3 * i);
    }
    // (dimension, arrayed, cube, 3D, multisampled, buffer)
    let (dimension, arrayed, cube, is_3d, multisample, is_buffer) = match v.texture_type {
        mtl::TEXTURE_TYPE_1D => (enums::texture_dimension::_1D, false, false, false, false, false),
        mtl::TEXTURE_TYPE_1D_ARRAY => (enums::texture_dimension::_1D, true, false, false, false, false),
        mtl::TEXTURE_TYPE_2D => (enums::texture_dimension::_2D, false, false, false, false, false),
        mtl::TEXTURE_TYPE_2D_ARRAY => (enums::texture_dimension::_2D, true, false, false, false, false),
        mtl::TEXTURE_TYPE_2D_MULTISAMPLE => (enums::texture_dimension::_2D, false, false, false, true, false),
        mtl::TEXTURE_TYPE_CUBE => (enums::texture_dimension::CUBE, false, true, false, false, false),
        mtl::TEXTURE_TYPE_CUBE_ARRAY => (enums::texture_dimension::CUBE, true, true, false, false, false),
        mtl::TEXTURE_TYPE_3D => (enums::texture_dimension::_3D, false, false, true, false, false),
        mtl::TEXTURE_TYPE_2D_MULTISAMPLE_ARRAY => (enums::texture_dimension::_2D, true, false, false, true, false),
        // A texture buffer is a 1D texture over one linear plane (Mesa pan_buffer_texture_emit).
        mtl::TEXTURE_TYPE_BUFFER => (enums::texture_dimension::_1D, false, false, false, false, true),
        _ => return Err(PlanError::InvalidArgument("view texture type")),
    };
    if v.level_count == 0 || v.base_level.checked_add(v.level_count).is_none_or(|e| e > t.levels) {
        return Err(PlanError::InvalidArgument("view level range"));
    }
    if v.layer_count == 0 || v.base_layer.checked_add(v.layer_count).is_none_or(|e| e > t.layers) {
        return Err(PlanError::InvalidArgument("view layer range"));
    }
    if is_3d {
        if t.layers != 1 || v.base_layer != 0 || v.layer_count != 1 {
            return Err(PlanError::InvalidArgument("3D view layer range"));
        }
    } else {
        if t.depth != 1 {
            return Err(PlanError::Unsupported("non-3D view of a 3D texture"));
        }
        if !arrayed && !cube && v.layer_count != 1 {
            return Err(PlanError::InvalidArgument("non-array view layer count"));
        }
    }
    if cube && (v.layer_count % 6 != 0 || v.base_layer % 6 != 0 || (!arrayed && v.layer_count != 6)) {
        return Err(PlanError::InvalidArgument("cube layer range"));
    }
    if multisample {
        if t.samples < 2 {
            return Err(PlanError::InvalidArgument("multisample view of a single-sample texture"));
        }
        if v.level_count != 1 || v.base_level != 0 {
            return Err(PlanError::InvalidArgument("multisample view with mip levels"));
        }
    } else if t.samples != 1 {
        return Err(PlanError::Unsupported("single-sample view of a multisample texture"));
    }
    if multisample && f.is_compressed() {
        return Err(PlanError::InvalidArgument("multisample compressed view"));
    }
    if is_buffer {
        // One row of tight texels: no mips, layers, tiling, compression or depth/stencil.
        if t.height != 1 || v.base_level != 0 || v.level_count != 1 || v.base_layer != 0 || v.layer_count != 1 {
            return Err(PlanError::InvalidArgument("texture buffer view geometry"));
        }
        if f.is_compressed() || f.is_depth() || f.is_stencil() {
            return Err(PlanError::Unsupported("texture buffer view format"));
        }
        if t.layout != plj110nm_image_layout::LINEAR {
            return Err(PlanError::Unsupported("texture buffer view layout (linear only)"));
        }
    }
    let (clump_ordering, interleaved) = match t.layout {
        plj110nm_image_layout::LINEAR => (enums::clump_ordering::LINEAR, false),
        plj110nm_image_layout::U_INTERLEAVED_16X16 => (enums::clump_ordering::TILED_U_INTERLEAVED, true),
        _ => return Err(PlanError::Unsupported("texture layout for views")),
    };
    let base = tex.levels[v.base_level as usize];
    Ok(View {
        base_offset,
        clump_format: f.clump,
        hw_format: f.hw,
        clump_ordering,
        dimension,
        width: base.width,
        height: if is_buffer { 1 } else { base.height },
        depth: if is_3d { base.depth } else { 1 },
        samples: if is_3d { 1 } else { t.samples },
        array_size: if cube { v.layer_count / 6 } else { v.layer_count },
        swizzle,
        interleaved,
        is_3d,
        first_level: v.base_level,
        level_count: v.level_count,
        first_layer: v.base_layer,
        layer_count: v.layer_count,
        astc,
        is_buffer,
        block_bytes: f.block_bytes,
        tex,
    })
}

/// Bytes the view needs inside its resource: byte_offset plus the texture's layout size.
pub fn texture_footprint(v: &TextureViewDesc) -> Result<u64, PlanError> {
    let tex = texture_layout(&v.texture)?;
    let t = &v.texture;
    // 528: a linear texture over a buffer (newTextureWithDescriptor:offset:bytesPerRow:) needs only
    // bytesPerRow * (rows - 1) + one row of texels, as Metal sizes the buffer; tex.size is page rounded and refused
    // CoreAnimation's A8 435x138 view (stride 448) of a buffer that holds exactly that.
    let tight = if t.row_stride != 0 && t.layout == plj110nm_image_layout::LINEAR && t.levels == 1 && t.layers == 1 && t.depth == 1 && t.samples <= 1 {
        let l = &tex.levels[0];
        let (bpb, bw, bh) = (u64::from(tex.block.0), tex.block.1, tex.block.2);
        let rows = u64::from(l.height.div_ceil(bh));
        l.row_stride * (rows - 1) + u64::from(l.width.div_ceil(bw)) * bpb
    } else {
        tex.size
    };
    v.byte_offset.checked_add(tight).ok_or(PlanError::InvalidArgument("view byte offset"))
}

/// True for a depth or stencil pixel format. Such a view with no shader usage is a render
/// attachment only (no descriptor-heap slot); with shader read/write usage it also encodes a
/// sampled TEXTURE descriptor through [texture], like the LOAD preload always has.
pub fn attachment_only_format(pixel_format: u32) -> bool {
    formats::lookup(pixel_format).is_some_and(|f| f.is_depth() || f.is_stencil())
}

/// Bytes of the plane array the TEXTURE descriptor points at (validates the view).
pub fn texture_payload_bytes(v: &TextureViewDesc) -> Result<u64, PlanError> {
    Ok(resolve(v)?.plane_count() * DESC_BYTES as u64)
}

/// Plane descriptor bytes of one view. The common view (one layer, few levels) fits
/// inline, so encoding a texture per draw does not heap-allocate; larger plane arrays
/// (cube arrays, deep mip chains) fall back to a Vec. Derefs to the byte slice.
#[derive(Clone, PartialEq, Eq)]
pub struct PlaneBytes {
    buf: [u8; 2 * DESC_BYTES],
    len: usize,
    heap: Option<Vec<u8>>,
}

impl PlaneBytes {
    fn with_capacity(bytes: usize) -> Self {
        Self {
            buf: [0; 2 * DESC_BYTES],
            len: 0,
            heap: (bytes > 2 * DESC_BYTES).then(|| Vec::with_capacity(bytes)),
        }
    }
    fn extend_from_slice(&mut self, data: &[u8]) {
        match &mut self.heap {
            Some(v) => v.extend_from_slice(data),
            None => {
                self.buf[self.len..self.len + data.len()].copy_from_slice(data);
                self.len += data.len();
            }
        }
    }
}

impl core::ops::Deref for PlaneBytes {
    type Target = [u8];
    fn deref(&self) -> &[u8] {
        match &self.heap {
            Some(v) => v,
            None => &self.buf[..self.len],
        }
    }
}

impl core::fmt::Debug for PlaneBytes {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        core::fmt::Debug::fmt(&**self, f)
    }
}

impl PartialEq<Vec<u8>> for PlaneBytes {
    fn eq(&self, other: &Vec<u8>) -> bool {
        &**self == other.as_slice()
    }
}

impl PartialEq<PlaneBytes> for Vec<u8> {
    fn eq(&self, other: &PlaneBytes) -> bool {
        self.as_slice() == &**other
    }
}

/// A TEXTURE descriptor and the plane array it points at.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TextureEncoding {
    pub descriptor: [u8; DESC_BYTES],
    /// Plane descriptors, layer-major then level (pan_emit_iview_texture_payload order).
    pub planes: PlaneBytes,
}

/// Lowers a view to a TEXTURE descriptor and its plane array.
/// base_va: GPU address of texel 0 of the underlying texture (resource address + byte_offset),
/// 64-byte aligned. payload_va: GPU address the plane array will live at (32-byte aligned,
/// texture_payload_bytes long); the descriptor surfaces field points there.
pub fn texture(v: &TextureViewDesc, base_va: u64, payload_va: u64) -> Result<TextureEncoding, PlanError> {
    texture_with(v, base_va, payload_va)
}

/// [texture] of a depth or stencil view read as a sampled texture (the LOAD preload of a depth/stencil attachment).
/// The same encoding as [texture]; kept as its own entry point for the preload callers.
pub fn texture_zs_sampled(v: &TextureViewDesc, base_va: u64, payload_va: u64) -> Result<TextureEncoding, PlanError> {
    texture_with(v, base_va, payload_va)
}

/// Bytes of the plane array of [texture_zs_sampled].
pub fn texture_payload_bytes_zs_sampled(v: &TextureViewDesc) -> Result<u64, PlanError> {
    texture_payload_bytes(v)
}

fn texture_with(v: &TextureViewDesc, base_va: u64, payload_va: u64) -> Result<TextureEncoding, PlanError> {
    let g = resolve(v)?;
    if base_va % SLICE_ALIGN != 0 {
        return Err(PlanError::InvalidArgument("texture base alignment"));
    }
    if payload_va % DESC_BYTES as u64 != 0 {
        return Err(PlanError::InvalidArgument("plane array alignment"));
    }
    let base_va = base_va + g.base_offset;
    let mut planes = PlaneBytes::with_capacity(g.plane_count() as usize * DESC_BYTES);
    let layers = if g.is_3d { 0..1 } else { g.first_layer..g.first_layer + g.layer_count };
    for layer in layers {
        for level in g.first_level..g.first_level + g.level_count {
            let l = g.tex.levels[level as usize];
            let (pointer, slice_stride) = if g.is_3d {
                (base_va + l.offset, l.surface_stride)
            } else {
                let ptr = base_va + l.offset + u64::from(layer) * g.tex.array_stride;
                (ptr, if g.samples > 1 { l.surface_stride } else { 0 })
            };
            // A multisample plane covers every sample (the per-sample stride times the sample count).
            let size = l.surface_stride * u64::from(l.depth) * u64::from(g.samples.max(1));
            let packed = if let Some((block_width, block_height, decode_wide)) = g.astc {
                ASTC2DPlane {
                    clump_ordering: g.clump_ordering,
                    decode_hdr: false,
                    decode_wide,
                    block_width,
                    block_height,
                    size: lo32(size),
                    size_hi: hi32(size),
                    pointer,
                    row_stride: l.row_stride as u32,
                    slice_stride_hi: hi32(slice_stride),
                    slice_stride: lo32(slice_stride),
                    width: l.width,
                    height: l.height,
                    ..ASTC2DPlane::default()
                }
                .pack()
                .map_err(pack_err)?
            } else {
                // A buffer view's plane is tight: size is the texels alone and there is no row
                // stride (Mesa pan_emit_bview_plane). Every other plane covers its layout slice.
                let (size, row_stride, plane_height) = if g.is_buffer {
                    (u64::from(g.width) * u64::from(g.block_bytes), 0, 1)
                } else {
                    (size, l.row_stride as u32, l.height)
                };
                GenericPlane {
                    clump_ordering: g.clump_ordering,
                    clump_format: g.clump_format,
                    size: lo32(size),
                    size_hi: hi32(size),
                    pointer,
                    row_stride,
                    slice_stride_hi: hi32(slice_stride),
                    slice_stride: lo32(slice_stride),
                    width: l.width,
                    height: plane_height,
                    ..GenericPlane::default()
                }
                .pack()
                .map_err(pack_err)?
            };
            planes.extend_from_slice(&bytes_of(packed));
        }
    }
    debug_assert_eq!(planes.len() as u64, g.plane_count() * DESC_BYTES as u64);
    let tex = Texture {
        dimension: g.dimension,
        format: g.hw_format,
        width: g.width,
        height: g.height,
        swizzle: g.swizzle,
        texel_interleave: g.interleaved,
        levels: g.level_count,
        sample_count: g.samples,
        maximum_lod: (g.level_count - 1) as f32,
        surfaces: payload_va,
        array_size: g.array_size,
        depth: g.depth,
        ..Texture::default()
    };
    Ok(TextureEncoding { descriptor: bytes_of(tex.pack().map_err(pack_err)?), planes })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::formats::lookup;

    /// Little-endian bit field [start, start+size) of a packed descriptor: the same layout the
    /// generated packers write with put(), read back without an unpacker.
    fn field(b: &[u8], start: u32, size: u32) -> u64 {
        let mut v = 0u64;
        for i in 0..size {
            let bit = start + i;
            if (b[(bit / 8) as usize] >> (bit % 8)) & 1 != 0 {
                v |= 1u64 << i;
            }
        }
        v
    }

    fn kind<T>(r: &Result<T, PlanError>) -> &'static str {
        match r {
            Ok(_) => "ok",
            Err(PlanError::Unsupported(_)) => "unsupported",
            Err(PlanError::InvalidArgument(_)) => "invalid",
            Err(_) => "other",
        }
    }

    fn samp(min: u32, mag: u32, mip: u32, s: u32, t: u32, r: u32) -> SamplerDesc {
        SamplerDesc {
            min_filter: min,
            mag_filter: mag,
            mip_filter: mip,
            address_s: s,
            address_t: t,
            address_r: r,
            border_color: mtl::BORDER_TRANSPARENT_BLACK,
            compare: mtl::COMPARE_NEVER,
            max_anisotropy: 1,
            normalized: true,
            lod_average: false,
            lod_min: 0.0,
            lod_max: 1000.0,
        }
    }

    #[test]
    fn descriptor_filter_two_matches_inline_linear_fallback() {
        for (min, mag) in [(2, 0), (0, 2), (2, 2)] {
            let mut d = samp(min, mag, mtl::MIP_LINEAR, mtl::ADDRESS_REPEAT, mtl::ADDRESS_REPEAT, mtl::ADDRESS_REPEAT);
            d.lod_average = true;
            let encoded = sampler(&d).unwrap();
            d.min_filter = min.min(1);
            d.mag_filter = mag.min(1);
            assert_eq!(encoded, sampler(&d).unwrap());
            d.min_filter = 3;
            assert_eq!(kind(&sampler(&d)), "invalid");
            d.min_filter = 1;
            d.mag_filter = u32::MAX;
            assert_eq!(kind(&sampler(&d)), "invalid");
        }
    }

    #[test]
    fn sampler_linear_repeat_anisotropic() {
        let mut d = samp(mtl::FILTER_LINEAR, mtl::FILTER_LINEAR, mtl::MIP_LINEAR, mtl::ADDRESS_REPEAT, mtl::ADDRESS_REPEAT, mtl::ADDRESS_REPEAT);
        d.max_anisotropy = 4;
        d.lod_max = 1.5;
        let b = sampler(&d).unwrap();
        assert_eq!(field(&b, 0, 4), 1, "type = SAMPLER");
        assert_eq!(field(&b, 8, 4), 8, "wrap R = REPEAT");
        assert_eq!(field(&b, 12, 4), 8, "wrap T = REPEAT");
        assert_eq!(field(&b, 16, 4), 8, "wrap S = REPEAT");
        assert_eq!(field(&b, 21, 1), 1, "round to nearest even (not both nearest)");
        assert_eq!(field(&b, 23, 1), 1, "seamless cube map");
        assert_eq!(field(&b, 25, 1), 1, "normalized coordinates");
        assert_eq!(field(&b, 27, 1), 0, "minify linear");
        assert_eq!(field(&b, 28, 1), 0, "magnify linear");
        assert_eq!(field(&b, 30, 2), enums::mipmap_mode::PERFORMANCE_TRILINEAR as u64, "aniso linear mips");
        assert_eq!(field(&b, 32, 13), 0, "minimum lod 0.0 in 8.5 fixed");
        assert_eq!(field(&b, 45, 3), 0, "compare never");
        assert_eq!(field(&b, 48, 13), 384, "maximum lod 1.5 in 8.5 fixed");
        assert_eq!(field(&b, 80, 5), 3, "max anisotropy 4 stored as 4-1");
        assert_eq!(field(&b, 88, 2), enums::lod_algorithm::ANISOTROPIC as u64);
        assert_eq!(field(&b, 128, 32), 0, "transparent border");
    }

    #[test]
    fn sampler_nearest_clamp_zero_and_flipped_compare() {
        let mut d = samp(mtl::FILTER_NEAREST, mtl::FILTER_NEAREST, mtl::MIP_NOT_MIPMAPPED, mtl::ADDRESS_CLAMP_TO_ZERO, mtl::ADDRESS_REPEAT, mtl::ADDRESS_CLAMP_TO_EDGE);
        d.compare = mtl::COMPARE_LESS;
        let b = sampler(&d).unwrap();
        assert_eq!(field(&b, 27, 1), 1, "minify nearest");
        assert_eq!(field(&b, 28, 1), 1, "magnify nearest");
        assert_eq!(field(&b, 21, 1), 0, "round-to-nearest-even off for nearest/nearest");
        assert_eq!(field(&b, 30, 2), enums::mipmap_mode::NONE as u64);
        assert_eq!(field(&b, 16, 4), enums::wrap_mode::CLAMP_TO_BORDER as u64, "ClampToZero is CLAMP_TO_BORDER");
        assert_eq!(field(&b, 12, 4), enums::wrap_mode::REPEAT as u64);
        assert_eq!(field(&b, 45, 3), enums::func::GREATER as u64, "Vulkan-style flip: Less becomes Greater (PanVK)");
        assert_eq!(field(&b, 80, 5), 0, "anisotropy off");
        assert_eq!(field(&b, 88, 2), enums::lod_algorithm::ISOTROPIC as u64);
        for w in 0..4 {
            assert_eq!(field(&b, 128 + 32 * w, 32), 0, "transparent border colour");
        }
    }

    #[test]
    fn sampler_mirror_clamp_border_colour_and_unnormalized_r() {
        let mut d = samp(mtl::FILTER_LINEAR, mtl::FILTER_LINEAR, mtl::MIP_NEAREST, mtl::ADDRESS_MIRROR_CLAMP_TO_EDGE, mtl::ADDRESS_CLAMP_TO_BORDER_COLOR, mtl::ADDRESS_REPEAT);
        d.border_color = mtl::BORDER_OPAQUE_WHITE;
        d.normalized = false;
        let b = sampler(&d).unwrap();
        assert_eq!(field(&b, 16, 4), enums::wrap_mode::MIRRORED_CLAMP_TO_EDGE as u64);
        assert_eq!(field(&b, 12, 4), enums::wrap_mode::CLAMP_TO_BORDER as u64);
        assert_eq!(field(&b, 8, 4), enums::wrap_mode::CLAMP_TO_EDGE as u64, "unnormalized: R forced to CLAMP_TO_EDGE");
        assert_eq!(field(&b, 25, 1), 0, "normalized off");
        for w in 0..4 {
            assert_eq!(field(&b, 128 + 32 * w, 32), 1.0f32.to_bits() as u64, "opaque white border channel {w}");
        }
    }

    #[test]
    fn sampler_opaque_black_border_only_when_used() {
        let mut d = samp(mtl::FILTER_LINEAR, mtl::FILTER_LINEAR, mtl::MIP_LINEAR, mtl::ADDRESS_CLAMP_TO_EDGE, mtl::ADDRESS_CLAMP_TO_EDGE, mtl::ADDRESS_CLAMP_TO_EDGE);
        d.border_color = mtl::BORDER_OPAQUE_BLACK;
        let b = sampler(&d).unwrap();
        assert_eq!(field(&b, 224, 32), 0, "no clamp-to-border axis: border words stay zero");
        d.address_t = mtl::ADDRESS_CLAMP_TO_BORDER_COLOR;
        let b = sampler(&d).unwrap();
        assert_eq!(field(&b, 224, 32), 1.0f32.to_bits() as u64, "alpha of opaque black");
        assert_eq!(field(&b, 128, 32), 0);
    }

    #[test]
    fn sampler_unsupported_and_invalid_inputs_are_refused() {
        let mut d = samp(mtl::FILTER_LINEAR, mtl::FILTER_LINEAR, mtl::MIP_LINEAR, mtl::ADDRESS_REPEAT, mtl::ADDRESS_REPEAT, mtl::ADDRESS_REPEAT);
        d.lod_average = true;
        assert_eq!(sampler(&d).unwrap(), { let mut e = d.clone(); e.lod_average = false; sampler(&e).unwrap() },
                   "lodAverage is accepted and encodes like per-pixel LOD");
        d.lod_average = false;
        d.max_anisotropy = 0;
        assert_eq!(kind(&sampler(&d)), "invalid");
        d.max_anisotropy = 17;
        assert_eq!(kind(&sampler(&d)), "invalid");
        d.max_anisotropy = 1;
        d.mip_filter = 3;
        assert_eq!(kind(&sampler(&d)), "invalid");
        d.mip_filter = mtl::MIP_LINEAR;
        d.address_s = 6;
        assert_eq!(kind(&sampler(&d)), "invalid", "unknown address mode");
        d.address_s = mtl::ADDRESS_CLAMP_TO_ZERO;
        d.address_t = mtl::ADDRESS_CLAMP_TO_BORDER_COLOR;
        d.border_color = mtl::BORDER_OPAQUE_BLACK;
        assert_eq!(kind(&sampler(&d)), "unsupported", "clamp-to-zero and a non-transparent border on one sampler");
        d.border_color = mtl::BORDER_TRANSPARENT_BLACK;
        assert_eq!(kind(&sampler(&d)), "ok");
        d.lod_min = 2.0;
        d.lod_max = 1.0;
        assert_eq!(kind(&sampler(&d)), "invalid", "lod min above max");
    }

    #[test]
    fn depth_stencil_masks_ops_and_depth_fields() {
        let d = DepthStencilDesc {
            depth_compare: mtl::COMPARE_LESS_EQUAL,
            depth_write: true,
            stencil_enabled: true,
            front: StencilFace { compare: mtl::COMPARE_ALWAYS, fail: mtl::STENCIL_REPLACE, depth_fail: mtl::STENCIL_KEEP, pass: mtl::STENCIL_INCREMENT_CLAMP, read_mask: 0xFFFF_FFFF, write_mask: 0x0F },
            back: StencilFace { compare: mtl::COMPARE_NEVER, fail: mtl::STENCIL_KEEP, depth_fail: mtl::STENCIL_KEEP, pass: mtl::STENCIL_DECREMENT_WRAP, read_mask: 0x80, write_mask: 0xFF },
        };
        let b = depth_stencil(&d).unwrap();
        assert_eq!(field(&b, 0, 4), 7, "type = DEPTH_STENCIL");
        assert_eq!(field(&b, 4, 3), enums::func::ALWAYS as u64, "front compare");
        assert_eq!(field(&b, 7, 3), enums::stencil_op::REPLACE as u64, "front fail");
        assert_eq!(field(&b, 10, 3), enums::stencil_op::KEEP as u64, "front depth fail");
        assert_eq!(field(&b, 13, 3), enums::stencil_op::INCR_SAT as u64, "front pass = IncrementClamp");
        assert_eq!(field(&b, 16, 3), enums::func::NEVER as u64, "back compare");
        assert_eq!(field(&b, 25, 3), enums::stencil_op::DECR_WRAP as u64, "back pass = DecrementWrap");
        assert_eq!(field(&b, 31, 1), 1, "stencil test enabled");
        assert_eq!(field(&b, 32, 8), 0x0F, "front write mask");
        assert_eq!(field(&b, 40, 8), 0xFF, "back write mask");
        assert_eq!(field(&b, 48, 8), 0xFF, "front read mask truncated to 8 bits");
        assert_eq!(field(&b, 56, 8), 0x80, "back read mask");
        assert_eq!(field(&b, 64, 16), 0, "reference values are per encoder, not in the state");
        assert_eq!(field(&b, 150, 1), 1, "depth cull enabled (PanVK default)");
        assert_eq!(field(&b, 153, 2), enums::depth_source::FIXED_FUNCTION as u64);
        assert_eq!(field(&b, 155, 1), 1, "depth write");
        assert_eq!(field(&b, 157, 3), enums::func::LEQUAL as u64, "depth function LessEqual");
    }

    #[test]
    fn shader_zs_sources_do_not_enable_writes_or_tests() {
        use crate::pipeline::refl;
        let d = DepthStencilDesc { depth_compare: mtl::COMPARE_ALWAYS, depth_write: false, stencil_enabled: false, front: Default::default(), back: Default::default() };
        for flags in [0, refl::WRITES_DEPTH, refl::WRITES_STENCIL, refl::WRITES_DEPTH | refl::WRITES_STENCIL] {
            let b = depth_stencil_with(&d, [0; 2], [0.0; 3], flags).unwrap();
            assert_eq!(field(&b, 153, 2), if flags & refl::WRITES_DEPTH != 0 { 3 } else { 2 });
            assert_eq!(field(&b, 30, 1), u64::from(flags & refl::WRITES_STENCIL != 0));
            assert_eq!(field(&b, 155, 1), 0);
            assert_eq!(field(&b, 31, 1), 0);
        }
    }

    #[test]
    fn depth_stencil_disabled_stencil_keeps_ops_zero() {
        let mut d = DepthStencilDesc {
            depth_compare: mtl::COMPARE_ALWAYS,
            depth_write: false,
            stencil_enabled: false,
            front: StencilFace { compare: mtl::COMPARE_GREATER, fail: mtl::STENCIL_ZERO, depth_fail: mtl::STENCIL_ZERO, pass: mtl::STENCIL_ZERO, read_mask: 0x3, write_mask: 0x1 },
            back: StencilFace::default(),
        };
        let b = depth_stencil(&d).unwrap();
        assert_eq!(field(&b, 31, 1), 0);
        assert_eq!(field(&b, 4, 3), 0);
        assert_eq!(field(&b, 7, 3), 0);
        assert_eq!(field(&b, 48, 8), 0x3, "masks are still written");
        d.front.compare = 99;
        assert_eq!(kind(&depth_stencil(&d)), "invalid", "compare function out of range");
        d.front.compare = mtl::COMPARE_NEVER;
        d.front.fail = 42;
        assert_eq!(kind(&depth_stencil(&d)), "invalid", "stencil op out of range");
    }

    /// Single-level or multi-level view of a texture with the identity swizzle.
    fn view(fmt: u32, w: u32, h: u32, levels: u32, ttype: u32, layers: u32, layer_count: u32, layout: u16) -> TextureViewDesc {
        TextureViewDesc {
            texture: TextureDesc { format: fmt, width: w, height: h, depth: 1, layers, levels, samples: 1, layout, row_stride: 0 },
            byte_offset: 0,
            pixel_format: fmt,
            texture_type: ttype,
            base_level: 0,
            level_count: levels,
            base_layer: 0,
            layer_count,
            swizzle: [mtl::SWIZZLE_RED, mtl::SWIZZLE_GREEN, mtl::SWIZZLE_BLUE, mtl::SWIZZLE_ALPHA],
            usage: mtl::USAGE_SHADER_READ,
        }
    }

    const BGRA8: u32 = 80;
    const RGBA8: u32 = 70;
    const BASE: u64 = 0x1000_0000;
    const PAYLOAD: u64 = 0x2000_0000;

    #[test]
    fn backboard_color_targets_need_only_public_planner_bits() {
        for fmt in [BGRA8, 115 /* RGBA16Float */] {
            for layout in [plj110nm_image_layout::LINEAR, plj110nm_image_layout::U_INTERLEAVED_16X16] {
                let mut v = view(fmt, 170, 74, 1, mtl::TEXTURE_TYPE_2D, 1, 1, layout);
                v.usage = 0x10005;
                assert!(matches!(texture_payload_bytes(&v), Err(PlanError::InvalidArgument("view usage"))));
                v.usage = mtl::USAGE_SHADER_READ | mtl::USAGE_RENDER_TARGET;
                let bytes = texture_payload_bytes(&v).unwrap();
                assert!(bytes > 0);
                assert_eq!(texture(&v, BASE, PAYLOAD).unwrap().planes.len() as u64, bytes);
            }
        }
    }

    #[test]
    fn linear_buffer_view_footprint_is_tight() {
        // 528: CA's A8Unorm 435x138 texture over a buffer at offset 64, bytesPerRow 448.
        let mut v = view(1, 435, 138, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
        v.texture.row_stride = 448;
        v.byte_offset = 64;
        assert_eq!(texture_footprint(&v).unwrap(), 64 + 448 * 137 + 435);
        // Mipmapped or tiled textures keep the full layout size.
        let t = view(RGBA8, 64, 40, 3, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::U_INTERLEAVED_16X16);
        assert_eq!(texture_footprint(&t).unwrap(), texture_layout(&t.texture).unwrap().size);
    }

    #[test]
    fn texture_2d_linear_bgra8() {
        let v = view(BGRA8, 100, 10, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
        assert_eq!(texture_payload_bytes(&v).unwrap(), 32);
        let e = texture(&v, BASE, PAYLOAD).unwrap();
        let d = &e.descriptor;
        let l = texture_layout(&v.texture).unwrap().levels[0];
        assert_eq!(l.row_stride, 448, "100 texels x 4 B aligned to 64 B");
        assert_eq!(field(d, 0, 4), 2, "type = TEXTURE");
        assert_eq!(field(d, 4, 3), enums::texture_dimension::_2D as u64);
        assert_eq!(field(d, 10, 22), lookup(BGRA8).unwrap().hw as u64, "pan_format hw word");
        assert_eq!(field(d, 32, 16), 99);
        assert_eq!(field(d, 48, 16), 9);
        assert_eq!(field(d, 64, 12), 0x688, "identity swizzle RGBA");
        assert_eq!(field(d, 76, 1), 0, "linear: no texel interleave");
        assert_eq!(field(d, 80, 5), 0, "one level");
        assert_eq!(field(d, 109, 3), 0, "one sample");
        assert_eq!(field(d, 112, 13), 0, "maximum lod = levels - 1");
        assert_eq!(field(d, 128, 64), PAYLOAD, "surfaces points at the plane array");
        assert_eq!(field(d, 192, 16), 0, "array size 1");
        assert_eq!(field(d, 224, 16), 0, "depth 1");
        let p = &e.planes[..];
        assert_eq!(field(p, 0, 4), enums::descriptor_type::PLANE as u64);
        assert_eq!(field(p, 4, 4), enums::plane_type::GENERIC as u64);
        assert_eq!(field(p, 8, 4), enums::clump_ordering::LINEAR as u64);
        assert_eq!(field(p, 24, 8), lookup(BGRA8).unwrap().clump as u64);
        assert_eq!(field(p, 32, 32), l.surface_stride, "plane size");
        assert_eq!(field(p, 64, 48), BASE + l.offset, "plane pointer");
        assert_eq!(field(p, 128, 27), l.row_stride);
        assert_eq!(field(p, 192, 32), 0, "slice stride: single sample");
        assert_eq!(field(p, 224, 16), 99, "plane width - 1");
        assert_eq!(field(p, 240, 16), 9, "plane height - 1");
    }

    #[test]
    fn texture_2d_u_interleaved_rgba8_three_mips() {
        let v = view(RGBA8, 64, 40, 3, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::U_INTERLEAVED_16X16);
        assert_eq!(texture_payload_bytes(&v).unwrap(), 3 * 32);
        let e = texture(&v, BASE, PAYLOAD).unwrap();
        let d = &e.descriptor;
        let tl = texture_layout(&v.texture).unwrap();
        assert_eq!(field(d, 76, 1), 1, "texel interleave on the u-interleaved layout");
        assert_eq!(field(d, 80, 5), 2, "three levels");
        assert_eq!(field(d, 112, 13), 2 * 256, "maximum lod 2.0 in 8.5 fixed");
        assert_eq!(field(d, 10, 22), lookup(RGBA8).unwrap().hw as u64);
        assert_eq!(e.planes.len(), 3 * 32);
        let sizes = [(64u64, 40u64), (32, 20), (16, 10)];
        for (i, (w, h)) in sizes.iter().enumerate() {
            let p = &e.planes[32 * i..32 * i + 32];
            assert_eq!(field(p, 8, 4), enums::clump_ordering::TILED_U_INTERLEAVED as u64, "level {i} ordering");
            assert_eq!(field(p, 64, 48), BASE + tl.levels[i].offset, "level {i} pointer");
            assert_eq!(field(p, 128, 27), tl.levels[i].row_stride, "level {i} row stride");
            assert_eq!(field(p, 224, 16), w - 1, "level {i} width - 1");
            assert_eq!(field(p, 240, 16), h - 1, "level {i} height - 1");
        }
    }

    #[test]
    fn texture_cube_planes_per_face() {
        let v = view(RGBA8, 16, 16, 1, mtl::TEXTURE_TYPE_CUBE, 6, 6, plj110nm_image_layout::LINEAR);
        assert_eq!(texture_payload_bytes(&v).unwrap(), 6 * 32);
        let e = texture(&v, BASE, PAYLOAD).unwrap();
        let tl = texture_layout(&v.texture).unwrap();
        assert_eq!(field(&e.descriptor, 4, 3), enums::texture_dimension::CUBE as u64, "cube dimension");
        assert_eq!(field(&e.descriptor, 192, 16), 0, "one cube: array size 1");
        for face in 0..6usize {
            let p = &e.planes[32 * face..32 * face + 32];
            assert_eq!(field(p, 64, 48), BASE + face as u64 * tl.array_stride, "face {face} pointer");
        }
    }

    #[test]
    fn texture_2d_array_planes_are_layer_major() {
        let v = view(RGBA8, 8, 8, 2, mtl::TEXTURE_TYPE_2D_ARRAY, 4, 4, plj110nm_image_layout::LINEAR);
        assert_eq!(texture_payload_bytes(&v).unwrap(), 8 * 32);
        let e = texture(&v, BASE, PAYLOAD).unwrap();
        let tl = texture_layout(&v.texture).unwrap();
        assert_eq!(field(&e.descriptor, 4, 3), enums::texture_dimension::_2D as u64);
        assert_eq!(field(&e.descriptor, 192, 16), 3, "four layers stored as 4-1");
        assert_eq!(field(&e.descriptor, 80, 5), 1, "two levels");
        for layer in 0..4usize {
            for level in 0..2usize {
                let i = layer * 2 + level;
                let p = &e.planes[32 * i..32 * i + 32];
                let want = BASE + tl.levels[level].offset + layer as u64 * tl.array_stride;
                assert_eq!(field(p, 64, 48), want, "layer {layer} level {level}");
            }
        }
    }

    #[test]
    fn astc_views_emit_an_astc_2d_plane() {
        // 546: MobileSlideShow's 4092x868 ASTC_4x4 thumbnail atlas (format 204).
        let v = view(204, 4092, 868, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
        let e = texture(&v, 0x10_0000, 0x20_0000).unwrap();
        let p = &e.planes[..DESC_BYTES];
        assert_eq!(field(p, 4, 4), enums::plane_type::ASTC_2D as u64);
        assert_eq!(field(p, 25, 1), 1, "linear LDR decodes wide");
        assert_eq!((field(p, 26, 3), field(p, 29, 3)), (enums::astc_2d_dimension::_4 as u64, enums::astc_2d_dimension::_4 as u64));
        assert_eq!(field(p, 64, 64), 0x10_0000, "plane pointer");
        // 4092 px = 1023 blocks of 16 B, rounded to the 64-byte linear row alignment.
        assert_eq!(field(p, 128, 27), 16384);
        // sRGB 8x5: narrow decode, 8 -> dimension 4, 5 -> 1.
        let v = view(192, 64, 40, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
        let e = texture(&v, 0x10_0000, 0x20_0000).unwrap();
        let p = &e.planes[..DESC_BYTES];
        assert_eq!((field(p, 25, 1), field(p, 26, 3), field(p, 29, 3)), (0, 4, 1));
    }

    #[test]
    fn etc2_eac_views_emit_generic_planes_with_clump_formats() {
        // ETC2_RGBA8 (178): generic plane, clump format 37, extent in texels at every level.
        let v = view(178, 64, 40, 3, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
        let e = texture(&v, BASE, PAYLOAD).unwrap();
        assert_eq!(field(&e.descriptor, 10, 22), lookup(178).unwrap().hw as u64, "decoded RGBA8 hw word");
        assert_eq!(field(&e.descriptor, 32, 16), 63);
        assert_eq!(field(&e.descriptor, 48, 16), 39);
        let tl = texture_layout(&v.texture).unwrap();
        assert_eq!(tl.levels[0].row_stride, 256, "16 blocks of 16 B");
        for (i, (w, h)) in [(64u64, 40u64), (32, 20), (16, 10)].iter().enumerate() {
            let pl = &e.planes[32 * i..32 * i + 32];
            assert_eq!(field(pl, 4, 4), enums::plane_type::GENERIC as u64, "level {i} generic plane");
            assert_eq!(field(pl, 24, 8), 37, "level {i} ETC2_RGBA8 clump format");
            assert_eq!(field(pl, 224, 16), w - 1, "level {i} plane width in texels");
            assert_eq!(field(pl, 240, 16), h - 1, "level {i} plane height in texels");
            assert_eq!(field(pl, 128, 27), tl.levels[i].row_stride, "level {i} row stride");
        }
        // EAC R11 (170, 8 B blocks) and ETC2_RGB8 (180) on the tiled layout keep their clump formats.
        for (fmt, clump) in [(170u32, 33u64), (172, 34), (174, 35), (176, 36), (179, 37), (180, 32), (181, 32), (182, 38), (183, 38)] {
            let v = view(fmt, 32, 32, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::U_INTERLEAVED_16X16);
            let e = texture(&v, BASE, PAYLOAD).unwrap();
            assert_eq!(field(&e.descriptor, 10, 22), lookup(fmt).unwrap().hw as u64, "format {fmt} hw word");
            assert_eq!(field(&e.planes, 24, 8), clump, "format {fmt} clump format");
            assert_eq!(field(&e.planes, 8, 4), enums::clump_ordering::TILED_U_INTERLEAVED as u64, "format {fmt} ordering");
        }
    }

    #[test]
    fn depth_stencil_views_encode_as_sampled_textures() {
        // Depth16, Depth32Float, Stencil8, Depth24_Stencil8: the format table's hw/clump words.
        for fmt in [250u32, 252, 253, 255] {
            let v = view(fmt, 64, 48, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
            let e = texture(&v, BASE, PAYLOAD).unwrap();
            assert_eq!(e, texture_zs_sampled(&v, BASE, PAYLOAD).unwrap(), "format {fmt} plain == preload encoding");
            assert_eq!(field(&e.descriptor, 10, 22), lookup(fmt).unwrap().hw as u64, "format {fmt} hw word");
            assert_eq!(field(&e.planes, 24, 8), lookup(fmt).unwrap().clump as u64, "format {fmt} clump format");
            assert_eq!(texture_payload_bytes(&v).unwrap(), 32);
        }
        // X24Stencil8 view (262) of a Depth24_Stencil8 texture (255): same 4-byte texel, X24S8 clump.
        let mut v = view(255, 64, 48, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
        v.pixel_format = 262;
        let e = texture(&v, BASE, PAYLOAD).unwrap();
        assert_eq!(field(&e.descriptor, 10, 22), lookup(262).unwrap().hw as u64);
        assert_eq!(field(&e.planes, 24, 8), lookup(262).unwrap().clump as u64);
        // Multisample depth view (depth2d_ms) keeps its sample count.
        let mut v = view(252, 64, 48, 1, mtl::TEXTURE_TYPE_2D_MULTISAMPLE, 1, 1, plj110nm_image_layout::U_INTERLEAVED_16X16);
        v.texture.samples = 4;
        let e = texture(&v, BASE, PAYLOAD).unwrap();
        assert_eq!(field(&e.descriptor, 109, 3), 2, "four samples stored as log2");
    }

    #[test]
    fn texture_buffer_view_is_a_tight_1d_plane() {
        let v = view(RGBA8, 100, 1, 1, mtl::TEXTURE_TYPE_BUFFER, 1, 1, plj110nm_image_layout::LINEAR);
        assert_eq!(texture_payload_bytes(&v).unwrap(), 32, "one plane");
        let e = texture(&v, BASE, PAYLOAD).unwrap();
        assert_eq!(field(&e.descriptor, 4, 3), enums::texture_dimension::_1D as u64, "1D dimension");
        assert_eq!(field(&e.descriptor, 32, 16), 99, "width in elements");
        assert_eq!(field(&e.descriptor, 48, 16), 0, "height 1");
        assert_eq!(field(&e.descriptor, 80, 5), 0, "one level");
        let pl = &e.planes[..];
        assert_eq!(field(pl, 4, 4), enums::plane_type::GENERIC as u64);
        assert_eq!(field(pl, 8, 4), enums::clump_ordering::LINEAR as u64);
        assert_eq!(field(pl, 24, 8), lookup(RGBA8).unwrap().clump as u64);
        assert_eq!(field(pl, 32, 32), 400, "tight size: 100 texels x 4 B, no row padding");
        assert_eq!(field(pl, 64, 48), BASE, "plane pointer");
        assert_eq!(field(pl, 128, 27), 0, "no row stride (pan_emit_bview_plane)");
        assert_eq!(field(pl, 224, 16), 99);
        assert_eq!(field(pl, 240, 16), 0);
        // An explicit bytesPerRow (buffer-backed) does not change the tight plane.
        let mut vb = v;
        vb.texture.row_stride = 448;
        assert_eq!(texture(&vb, BASE, PAYLOAD).unwrap(), e);
        // Refusals: tiled layout, compressed/depth formats, mip or layer ranges, tall geometry.
        let tiled = view(RGBA8, 100, 1, 1, mtl::TEXTURE_TYPE_BUFFER, 1, 1, plj110nm_image_layout::U_INTERLEAVED_16X16);
        assert_eq!(kind(&texture_payload_bytes(&tiled)), "unsupported", "tiled texture buffer");
        let etc = view(178, 64, 1, 1, mtl::TEXTURE_TYPE_BUFFER, 1, 1, plj110nm_image_layout::LINEAR);
        assert_eq!(kind(&texture_payload_bytes(&etc)), "unsupported", "compressed texture buffer");
        let depth = view(252, 64, 1, 1, mtl::TEXTURE_TYPE_BUFFER, 1, 1, plj110nm_image_layout::LINEAR);
        assert_eq!(kind(&texture_payload_bytes(&depth)), "unsupported", "depth texture buffer");
        let tall = view(RGBA8, 8, 8, 1, mtl::TEXTURE_TYPE_BUFFER, 1, 1, plj110nm_image_layout::LINEAR);
        assert_eq!(kind(&texture_payload_bytes(&tall)), "invalid", "buffer view of a tall texture");
        let mut mips = v;
        mips.texture.levels = 2;
        mips.level_count = 2;
        assert_eq!(kind(&texture_payload_bytes(&mips)), "invalid", "buffer view with mips");
    }

    #[test]
    fn texture_views_refuse_what_is_not_lowered_or_does_not_fit() {
        // multisample compressed view
        let mut v = view(178, 16, 16, 1, mtl::TEXTURE_TYPE_2D_MULTISAMPLE, 1, 1, plj110nm_image_layout::LINEAR);
        v.texture.samples = 4;
        assert_eq!(kind(&texture_payload_bytes(&v)), "invalid", "multisample ETC2 view");
        let mut v = view(RGBA8, 8, 8, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
        v.pixel_format = 20;
        assert_eq!(kind(&texture_payload_bytes(&v)), "unsupported", "R16 view over RGBA8 changes the texel size");
        v.pixel_format = BGRA8;
        assert_eq!(kind(&texture_payload_bytes(&v)), "ok", "BGRA8 over RGBA8 keeps the texel size");
        // ranges
        let v = view(RGBA8, 16, 16, 1, mtl::TEXTURE_TYPE_CUBE, 6, 5, plj110nm_image_layout::LINEAR);
        assert_eq!(kind(&texture_payload_bytes(&v)), "invalid", "cube with 5 layers");
        let mut v = view(RGBA8, 8, 8, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
        v.base_level = 1;
        assert_eq!(kind(&texture_payload_bytes(&v)), "invalid", "level beyond the texture");
        let mut v = view(RGBA8, 8, 8, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
        v.swizzle[0] = 9;
        assert_eq!(kind(&texture_payload_bytes(&v)), "invalid", "swizzle value");
        let mut v = view(RGBA8, 8, 8, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
        v.usage = 0x100;
        assert_eq!(kind(&texture_payload_bytes(&v)), "invalid", "unknown usage bit");
        // alignment of the addresses handed in
        let v = view(BGRA8, 100, 10, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
        assert_eq!(kind(&texture(&v, BASE + 32, PAYLOAD)), "invalid", "base not 64-byte aligned");
        assert_eq!(kind(&texture(&v, BASE, PAYLOAD + 8)), "invalid", "plane array not 32-byte aligned");
    }

    #[test]
    fn texture_footprint_includes_byte_offset() {
        let mut v = view(BGRA8, 100, 10, 1, mtl::TEXTURE_TYPE_2D, 1, 1, plj110nm_image_layout::LINEAR);
        let size = texture_layout(&v.texture).unwrap().size;
        assert_eq!(texture_footprint(&v).unwrap(), size);
        v.byte_offset = 64;
        assert_eq!(texture_footprint(&v).unwrap(), size + 64);
    }
}


#[cfg(test)]
mod zs_view_tests {
    use super::*;

    fn combined(pixel: u32) -> TextureViewDesc {
        TextureViewDesc {
            texture: TextureDesc { format: 260, width: 64, height: 48, depth: 1, layers: 1, levels: 1, samples: 1, layout: plj110nm_image_layout::LINEAR, row_stride: 0 },
            byte_offset: 0,
            pixel_format: pixel,
            texture_type: mtl::TEXTURE_TYPE_2D,
            base_level: 0,
            level_count: 1,
            base_layer: 0,
            layer_count: 1,
            swizzle: [mtl::SWIZZLE_RED, mtl::SWIZZLE_GREEN, mtl::SWIZZLE_BLUE, mtl::SWIZZLE_ALPHA],
            usage: mtl::USAGE_RENDER_TARGET,
        }
    }

    /// The S8 plane view of a combined texture encodes exactly like a standalone Stencil8 texture at the plane offset.
    #[test]
    fn plane_views_encode_like_the_standalone_planes() {
        const BASE: u64 = 0x1000_0000;
        const PAYLOAD: u64 = 0x2000_0000;
        let zs_size = texture_layout(&TextureDesc { format: 252, width: 64, height: 48, depth: 1, layers: 1, levels: 1, samples: 1, layout: plj110nm_image_layout::LINEAR, row_stride: 0 }).unwrap().size;
        let mut s_alone = combined(253);
        s_alone.texture.format = 253;
        let got = texture_zs_sampled(&combined(253), BASE, PAYLOAD).unwrap();
        let want = texture_zs_sampled(&s_alone, BASE + zs_size, PAYLOAD).unwrap();
        assert_eq!(got, want);
        let mut z_alone = combined(252);
        z_alone.texture.format = 252;
        assert_eq!(texture_zs_sampled(&combined(252), BASE, PAYLOAD).unwrap(), texture_zs_sampled(&z_alone, BASE, PAYLOAD).unwrap());
    }

    #[test]
    fn combined_pixel_format_views_stay_refused() {
        assert!(matches!(texture_zs_sampled(&combined(260), 0x1000_0000, 0x2000_0000), Err(PlanError::Unsupported(_))));
        assert!(matches!(texture(&combined(260), 0x1000_0000, 0x2000_0000), Err(PlanError::Unsupported(_))), "the combined format itself is not a view");
        assert!(matches!(texture(&combined(261), 0x1000_0000, 0x2000_0000), Err(PlanError::Unsupported(_))), "X32Stencil8 over the two-plane layout is not lowered");
        // The plane views encode through the plain entry point too (sampled depth/stencil).
        assert_eq!(texture(&combined(252), 0x1000_0000, 0x2000_0000).unwrap(),
                   texture_zs_sampled(&combined(252), 0x1000_0000, 0x2000_0000).unwrap());
        assert_eq!(texture(&combined(253), 0x1000_0000, 0x2000_0000).unwrap(),
                   texture_zs_sampled(&combined(253), 0x1000_0000, 0x2000_0000).unwrap());
    }
}

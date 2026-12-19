// SPDX-License-Identifier: MIT
//! Pipeline state lowered to Mali v14 descriptors (contract section 3): the SHADER_PROGRAM
//! descriptors of a compiled shader and the fixed-function BLEND descriptor of a render target.
//!
//! Pure and host-testable; every word goes through the generated [mali_v14] packers. The FFI layer
//! owns the GPU memory and the handle tables (rust/plj110nm-ffi/src/device/pipelines.rs).
//!
//! Shader programs follow PanVK v14 (src/panfrost/vulkan/panvk_vX_shader.c, PAN_ARCH >= 12 branch):
//! a vertex shader gets the points and the triangles position programs (triangles start at
//! no_psiz_offset); a fragment or compute shader gets one program each. When the compiler reports a
//! secondary IDVS section, a varying program at secondary_offset is added too. That program is the
//! PAN_ARCH < 12 "spds.var" of PanVK: v14 PanVK does not create it, the contract asks for it.
//!
//! Blend follows Mesa src/panfrost/lib/pan_blend.c (to_mali_function, can_fixed_function_equation,
//! pan_blend_is_opaque, pan_blend_reads_dest, pan_blend_to_fixed_function_equation) and
//! panvk_vX_blend.c emit_blend_desc. What the fixed-function unit cannot express (min/max, dual
//! source, saturate, float factors outside the hardware set, formats without blend support) is
//! refused with PlanError::Unsupported: it needs a blend shader, which is out of scope.
//! The descriptor carries blend_constant = 0 and BlendState::uses_blend_constant tells the emitter
//! to write the per-encoder constant word (its homogeneous-constant check belongs there as well).

use crate::mali_v14::enums;
use crate::mali_v14::{
    Blend, BlendEquation, BlendFixedFunction, BlendFunction, BlendShader, InternalBlend, InternalConversion, PackError, Preload,
    ShaderProgram,
};
use crate::MtlFormat;
use crate::PlanError;

/// Metal enum values (Apple Metal headers) of the render-target blend state.
pub mod mtl {
    pub mod blend_factor {
        pub const ZERO: u32 = 0;
        pub const ONE: u32 = 1;
        pub const SOURCE_COLOR: u32 = 2;
        pub const ONE_MINUS_SOURCE_COLOR: u32 = 3;
        pub const SOURCE_ALPHA: u32 = 4;
        pub const ONE_MINUS_SOURCE_ALPHA: u32 = 5;
        pub const DESTINATION_COLOR: u32 = 6;
        pub const ONE_MINUS_DESTINATION_COLOR: u32 = 7;
        pub const DESTINATION_ALPHA: u32 = 8;
        pub const ONE_MINUS_DESTINATION_ALPHA: u32 = 9;
        pub const SOURCE_ALPHA_SATURATED: u32 = 10;
        pub const BLEND_COLOR: u32 = 11;
        pub const ONE_MINUS_BLEND_COLOR: u32 = 12;
        pub const BLEND_ALPHA: u32 = 13;
        pub const ONE_MINUS_BLEND_ALPHA: u32 = 14;
        pub const SOURCE1_COLOR: u32 = 15;
        pub const ONE_MINUS_SOURCE1_COLOR: u32 = 16;
        pub const SOURCE1_ALPHA: u32 = 17;
        pub const ONE_MINUS_SOURCE1_ALPHA: u32 = 18;
    }
    pub mod blend_operation {
        pub const ADD: u32 = 0;
        pub const SUBTRACT: u32 = 1;
        pub const REVERSE_SUBTRACT: u32 = 2;
        pub const MIN: u32 = 3;
        pub const MAX: u32 = 4;
    }
    pub mod color_write_mask {
        pub const RED: u32 = 8;
        pub const GREEN: u32 = 4;
        pub const BLUE: u32 = 2;
        pub const ALPHA: u32 = 1;
        pub const ALL: u32 = 0xf;
    }
}

/// Compiler reflection bits used here (cpp/include/plj110nm_compiler.h, PLJ110NMC_REFL_*).
pub mod refl {
    pub const CAN_DISCARD: u32 = 1 << 0;
    pub const WRITES_DEPTH: u32 = 1 << 1;
    pub const WRITES_STENCIL: u32 = 1 << 2;
    pub const WRITES_SAMPLE_MASK: u32 = 1 << 3;
    pub const READS_PRIMITIVE_ID: u32 = 1 << 7;
    pub const EARLY_FRAGMENT_TESTS: u32 = 1 << 9;
    pub const WRITES_GLOBAL: u32 = 1 << 13;
    pub const CONTAINS_BARRIER: u32 = 1 << 12;
    pub const IDVS: u32 = 1 << 16;
    pub const IDVS_SECONDARY: u32 = 1 << 17;
    pub const WRITES_POINT_SIZE: u32 = 1 << 18;
    pub const NEEDS_EXT_FIFO: u32 = 1 << 26;
    pub const USES_LD_VAR: u32 = 1 << 20;
    pub const FTZ_FP16: u32 = 1 << 27;
    /// Fragment shader compiled with PLJ110NMC_FLAG_BLEND_DESCRIPTORS (cpp/include/plj110nm_compiler.h): outputs go through blend_pan.
    pub const BLEND_DESCRIPTORS: u32 = 1 << 29;
    /// Fragment shader evaluates per sample (PLJ110NMC_REFL_SAMPLE_SHADING).
    pub const SAMPLE_SHADING: u32 = 1 << 8;
    pub const FTZ_FP32: u32 = 1 << 28;
}

/// PLJ110NmcStage values (cpp/include/plj110nm_compiler.h), the frontend's PLJ110NmShaderInfo.stage.
pub mod stage {
    pub const VERTEX: u32 = 0;
    pub const FRAGMENT: u32 = 1;
    pub const COMPUTE: u32 = 2;
}

fn pack_err(e: PackError) -> PlanError {
    PlanError::InvalidArgument(e.field)
}

// ------------------------------------------------------------------ shader programs

/// The part of a compiled shader the SHADER_PROGRAM descriptors depend on.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct ShaderLayout {
    pub stage: u32,
    pub flags: u32,
    pub work_reg_count: u32,
    pub preload: u64,
    pub secondary_offset: u32,
    pub secondary_work_reg_count: u32,
    pub secondary_preload: u64,
    pub no_psiz_offset: u32,
}

/// Which section of the shader a SHADER_PROGRAM descriptor runs.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ProgramRole {
    /// Fragment or compute entry point.
    Main,
    /// Vertex position program for points (IDVS position shader, full section).
    Points,
    /// Vertex position program for triangles (no point-size write).
    Triangles,
    /// IDVS varying program at the secondary section.
    Varying,
}

/// One SHADER_PROGRAM descriptor: its role and its 8 packed words (32 bytes, little-endian).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ProgramDesc {
    pub role: ProgramRole,
    pub words: [u32; 8],
}

/// Register allocation of a shader with work_reg_count registers (pan_register_allocation).
pub fn register_allocation(work_reg_count: u32) -> u32 {
    if work_reg_count <= 32 {
        enums::shader_register_allocation::_32_PER_THREAD
    } else {
        enums::shader_register_allocation::_64_PER_THREAD
    }
}

fn ftz_mode(flags: u32) -> Result<u32, PlanError> {
    match (flags & refl::FTZ_FP32 != 0, flags & refl::FTZ_FP16 != 0) {
        (true, true) => Ok(enums::flush_to_zero_mode::ALWAYS),
        (true, false) => Ok(enums::flush_to_zero_mode::DX11),
        (false, false) => Ok(enums::flush_to_zero_mode::PRESERVE_SUBNORMALS),
        (false, true) => Err(PlanError::Malformed("FP16 flush without FP32 flush")),
    }
}

/// An IDVS section offset: 128-byte aligned and inside the binary.
fn section_offset(off: u32, binary_bytes: u64) -> Result<u64, PlanError> {
    if off % 128 != 0 || u64::from(off) >= binary_bytes {
        return Err(PlanError::InvalidArgument("IDVS section offset"));
    }
    Ok(u64::from(off))
}

fn program(stage_id: u32, coverage_gl: bool, work: u32, binary: u64, preload: u64, ftz: u32, helper: bool) -> Result<[u32; 8], PlanError> {
    let p = ShaderProgram {
        stage: stage_id,
        fragment_coverage_bitmask_type: if coverage_gl { enums::coverage_bitmask_type::GL } else { enums::coverage_bitmask_type::DX },
        flush_to_zero_mode: ftz,
        requires_helper_threads: helper,
        register_allocation: register_allocation(work),
        preload: Preload { r48_r63: (preload >> 48) as u32, ..Preload::default() },
        binary,
        ..ShaderProgram::default()
    };
    p.pack().map_err(pack_err)
}

/// The SHADER_PROGRAM descriptors of a shader whose binary (binary_bytes long) is mapped at binary_va.
/// Vertex: points and triangles position programs, plus a varying program when the secondary IDVS
/// section exists. Fragment and compute: one program.
pub fn shader_programs(l: &ShaderLayout, binary_va: u64, binary_bytes: u64) -> Result<Vec<ProgramDesc>, PlanError> {
    if binary_va % 128 != 0 {
        return Err(PlanError::InvalidArgument("shader binary address alignment"));
    }
    let ftz = ftz_mode(l.flags)?;
    let one = |role, words| ProgramDesc { role, words };
    match l.stage {
        stage::VERTEX => {
            if l.flags & refl::IDVS == 0 {
                return Err(PlanError::Unsupported("vertex shader without IDVS"));
            }
            let tri = section_offset(l.no_psiz_offset, binary_bytes)?;
            let mut out = vec![
                one(ProgramRole::Points, program(enums::shader_stage::VERTEX, false, l.work_reg_count, binary_va, l.preload, ftz, false)?),
                one(ProgramRole::Triangles, program(enums::shader_stage::VERTEX, false, l.work_reg_count, binary_va + tri, l.preload, ftz, false)?),
            ];
            if l.flags & refl::IDVS_SECONDARY != 0 {
                let sec = section_offset(l.secondary_offset, binary_bytes)?;
                out.push(one(
                    ProgramRole::Varying,
                    program(enums::shader_stage::VERTEX, false, l.secondary_work_reg_count, binary_va + sec, l.secondary_preload, ftz, false)?,
                ));
            }
            Ok(out)
        }
        stage::FRAGMENT => {
            let helper = l.flags & refl::CONTAINS_BARRIER != 0;
            Ok(vec![one(
                ProgramRole::Main,
                program(enums::shader_stage::FRAGMENT, true, l.work_reg_count, binary_va, l.preload, ftz, helper)?,
            )])
        }
        stage::COMPUTE => Ok(vec![one(
            ProgramRole::Main,
            program(enums::shader_stage::COMPUTE, false, l.work_reg_count, binary_va, l.preload, ftz, false)?,
        )]),
        _ => Err(PlanError::InvalidArgument("shader stage")),
    }
}

// ------------------------------------------------------------------ blend

/// One render target of a render pipeline, Metal values (MTLRenderPipelineColorAttachmentDescriptor).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BlendTarget {
    pub pixel_format: u32,
    pub write_mask: u32,
    pub blend_enabled: bool,
    pub rgb_op: u32,
    pub alpha_op: u32,
    pub src_rgb: u32,
    pub dst_rgb: u32,
    pub src_alpha: u32,
    pub dst_alpha: u32,
}

/// The precomputed BLEND descriptor of one render target.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BlendState {
    /// Mali v14 BLEND descriptor words (16 bytes; the descriptor is 64-byte aligned in memory).
    pub words: [u32; 4],
    /// The equation reads the blend constant; the per-encoder constant word goes into BLEND.blend_constant.
    pub uses_blend_constant: bool,
    /// Colour mask of the target (0 when the target is off).
    pub write_mask: u32,
    /// Channels the constant factors read: bits 0..2 colour, bit 3 alpha (PanVK blend constant mask).
    pub constant_mask: u32,
    /// Bits of blend_constant inside `words`, probed from the packer (one bit per constant bit, low first).
    pub constant_bits: [u32; 4],
    /// The target needs a blend shader: pan_blend_needs_shader (panvk_vX_blend.c:212-265) is true. words is then the shader-mode descriptor.
    pub shader_required: bool,
    /// Shader-mode BLEND words with the blend shader PC (set by with_blend_shader); None until a shader is built.
    pub shader: Option<[u32; 4]>,
    /// Shader-mode BLEND words with PC 0; with_blend_shader patches the PC (word 3, bits 4..31).
    pub shader_base: [u32; 4],
}

/// Pipe-style blend factor: a base factor and whether it is inverted (OneMinus...).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Base {
    Zero,
    One,
    SrcColor,
    SrcAlpha,
    DstColor,
    DstAlpha,
    ConstColor,
    ConstAlpha,
    SrcAlphaSaturate,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Factor {
    base: Base,
    inv: bool,
}

impl Factor {
    const ZERO: Factor = Factor { base: Base::Zero, inv: false };
    const ONE: Factor = Factor { base: Base::One, inv: false };
    const fn of(base: Base) -> Factor {
        Factor { base, inv: false }
    }
    const fn inv_of(base: Base) -> Factor {
        Factor { base, inv: true }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Func {
    Add,
    Subtract,
    ReverseSubtract,
    Min,
    Max,
}

/// The blend equation as Metal states it, with the alpha factors already moved to ALPHA variants.
#[derive(Clone, Copy, Debug)]
struct Eq {
    enable: bool,
    rgb_func: Func,
    rgb_src: Factor,
    rgb_dst: Factor,
    alpha_func: Func,
    alpha_src: Factor,
    alpha_dst: Factor,
    color_mask: u32,
}

fn metal_factor(f: u32) -> Result<Factor, PlanError> {
    use mtl::blend_factor as m;
    Ok(match f {
        m::ZERO => Factor::ZERO,
        m::ONE => Factor::ONE,
        m::SOURCE_COLOR => Factor::of(Base::SrcColor),
        m::ONE_MINUS_SOURCE_COLOR => Factor::inv_of(Base::SrcColor),
        m::SOURCE_ALPHA => Factor::of(Base::SrcAlpha),
        m::ONE_MINUS_SOURCE_ALPHA => Factor::inv_of(Base::SrcAlpha),
        m::DESTINATION_COLOR => Factor::of(Base::DstColor),
        m::ONE_MINUS_DESTINATION_COLOR => Factor::inv_of(Base::DstColor),
        m::DESTINATION_ALPHA => Factor::of(Base::DstAlpha),
        m::ONE_MINUS_DESTINATION_ALPHA => Factor::inv_of(Base::DstAlpha),
        m::SOURCE_ALPHA_SATURATED => Factor::of(Base::SrcAlphaSaturate),
        m::BLEND_COLOR => Factor::of(Base::ConstColor),
        m::ONE_MINUS_BLEND_COLOR => Factor::inv_of(Base::ConstColor),
        m::BLEND_ALPHA => Factor::of(Base::ConstAlpha),
        m::ONE_MINUS_BLEND_ALPHA => Factor::inv_of(Base::ConstAlpha),
        m::SOURCE1_COLOR | m::ONE_MINUS_SOURCE1_COLOR | m::SOURCE1_ALPHA | m::ONE_MINUS_SOURCE1_ALPHA => {
            return Err(PlanError::Unsupported("dual-source blend factor needs a blend shader"))
        }
        _ => return Err(PlanError::InvalidArgument("blend factor")),
    })
}

fn metal_func(op: u32) -> Result<Func, PlanError> {
    use mtl::blend_operation as o;
    Ok(match op {
        o::ADD => Func::Add,
        o::SUBTRACT => Func::Subtract,
        o::REVERSE_SUBTRACT => Func::ReverseSubtract,
        o::MIN => Func::Min,
        o::MAX => Func::Max,
        _ => return Err(PlanError::InvalidArgument("blend operation")),
    })
}

/// util_blendfactor_to_alpha: the alpha channel reads the ALPHA variant of a COLOR factor.
fn to_alpha(f: Factor) -> Factor {
    let base = match f.base {
        Base::SrcColor => Base::SrcAlpha,
        Base::DstColor => Base::DstAlpha,
        Base::ConstColor => Base::ConstAlpha,
        other => other,
    };
    Factor { base, inv: f.inv }
}

/// Metal write mask (R=8 G=4 B=2 A=1) to Mali colour mask (bit 0 R .. bit 3 A, as pan_blend).
fn color_mask(write: u32) -> u32 {
    let mut m = 0;
    if write & mtl::color_write_mask::RED != 0 {
        m |= 1;
    }
    if write & mtl::color_write_mask::GREEN != 0 {
        m |= 2;
    }
    if write & mtl::color_write_mask::BLUE != 0 {
        m |= 4;
    }
    if write & mtl::color_write_mask::ALPHA != 0 {
        m |= 8;
    }
    m
}

fn is_min_max(f: Func) -> bool {
    matches!(f, Func::Min | Func::Max)
}

/// pan_blend_is_opaque: the blend can be a plain store of the source.
fn is_opaque(e: &Eq) -> bool {
    if e.color_mask != 0xf {
        return false;
    }
    if !e.enable {
        return true;
    }
    e.rgb_src == Factor::ONE
        && e.rgb_dst == Factor::ZERO
        && matches!(e.rgb_func, Func::Add | Func::Subtract)
        && e.alpha_src == Factor::ONE
        && e.alpha_dst == Factor::ZERO
        && matches!(e.alpha_func, Func::Add | Func::Subtract)
}

fn is_dest_factor(f: Factor, alpha: bool) -> bool {
    f.base == Base::DstAlpha || f.base == Base::DstColor || (f.base == Base::SrcAlphaSaturate && !alpha)
}

/// pan_blend_reads_dest: the blend needs the destination (partial write or destination-dependent factors).
fn reads_dest(e: &Eq) -> bool {
    if e.color_mask != 0 && e.color_mask != 0xf {
        return true;
    }
    if !e.enable {
        return false;
    }
    if is_min_max(e.rgb_func) || is_min_max(e.alpha_func) {
        return true;
    }
    is_dest_factor(e.rgb_src, false) || is_dest_factor(e.alpha_src, true) || e.rgb_dst != Factor::ZERO || e.alpha_dst != Factor::ZERO
}

fn factor_is_supported(f: Factor) -> bool {
    f.base != Base::SrcAlphaSaturate
}

fn factor_is_supported_for_float(f: Factor) -> bool {
    f == Factor::ZERO || f == Factor::ONE || f == Factor::of(Base::SrcAlpha) || f == Factor::inv_of(Base::SrcAlpha)
}

/// The 2*src*dest form (src*dest + dest*src), encodable as dest * (2*src) with SRC_X_2.
fn is_2srcdest(func: Func, src: Factor, dst: Factor, is_alpha: bool) -> bool {
    func == Func::Add
        && (src == Factor::of(Base::DstColor) || (src == Factor::of(Base::DstAlpha) && is_alpha))
        && (dst == Factor::of(Base::SrcColor) || (dst == Factor::of(Base::SrcAlpha) && is_alpha))
}

/// can_fixed_function_equation (supports_2src is true from Bifrost on, i.e. v14).
fn can_fixed_function(func: Func, src: Factor, dst: Factor, is_alpha: bool, is_float: bool) -> bool {
    if !matches!(func, Func::Add | Func::Subtract | Func::ReverseSubtract) {
        return false;
    }
    if is_float {
        if func == Func::Add && src == Factor::ZERO && (dst == Factor::inv_of(Base::SrcColor) || dst == Factor::of(Base::DstAlpha)) {
            return true;
        }
        return factor_is_supported_for_float(src) && factor_is_supported_for_float(dst);
    }
    if is_2srcdest(func, src, dst, is_alpha) {
        return true;
    }
    if !factor_is_supported(src) || !factor_is_supported(dst) {
        return false;
    }
    src.base == dst.base || src.base == Base::One || dst.base == Base::One
}

/// to_c_factor. ZERO and ONE both map to C_ZERO: ONE is C_ZERO with the caller's invert flag set
/// (src_inverted / dest_inverted include the ONE case), as in Mesa.
fn to_c(f: Factor) -> Result<u32, PlanError> {
    use enums::blend_operand_c as c;
    Ok(match f.base {
        Base::Zero | Base::One => c::ZERO,
        Base::SrcAlpha => c::SRC_ALPHA,
        Base::DstAlpha => c::DEST_ALPHA,
        Base::SrcColor => c::SRC,
        Base::DstColor => c::DEST,
        Base::ConstColor | Base::ConstAlpha => c::CONSTANT,
        Base::SrcAlphaSaturate => return Err(PlanError::Unsupported("source-alpha-saturate blend factor")),
    })
}

/// to_mali_function: one channel's equation as A + (B * C) with negate/invert flags.
fn mali_function(func: Func, src: Factor, dst: Factor, is_alpha: bool) -> Result<BlendFunction, PlanError> {
    use enums::blend_operand_a as a;
    use enums::blend_operand_b as b;
    let src_inv = src.inv ^ (src.base == Base::One);
    let dst_inv = dst.inv ^ (dst.base == Base::One);
    let mut f = BlendFunction::default();
    if src == Factor::ZERO {
        f.a = a::ZERO;
        f.b = b::DEST;
        f.negate_b = func == Func::Subtract;
        f.invert_c = dst_inv;
        f.c = to_c(dst)?;
    } else if src == Factor::ONE {
        f.a = a::SRC;
        f.b = b::DEST;
        f.negate_b = func == Func::Subtract;
        f.negate_a = func == Func::ReverseSubtract;
        f.invert_c = dst_inv;
        f.c = to_c(dst)?;
    } else if dst == Factor::ZERO {
        f.a = a::ZERO;
        f.b = b::SRC;
        f.negate_b = func == Func::ReverseSubtract;
        f.invert_c = src_inv;
        f.c = to_c(src)?;
    } else if dst == Factor::ONE {
        f.a = a::DEST;
        f.b = b::SRC;
        f.negate_a = func == Func::Subtract;
        f.negate_b = func == Func::ReverseSubtract;
        f.invert_c = src_inv;
        f.c = to_c(src)?;
    } else if src == dst {
        f.a = a::ZERO;
        f.invert_c = src_inv;
        f.c = to_c(src)?;
        f.b = match func {
            Func::Add => b::SRC_PLUS_DEST,
            Func::ReverseSubtract => {
                f.negate_b = true;
                b::SRC_MINUS_DEST
            }
            Func::Subtract => b::SRC_MINUS_DEST,
            _ => return Err(PlanError::Unsupported("blend operation needs a blend shader")),
        };
    } else if is_2srcdest(func, src, dst, is_alpha) {
        f.a = a::ZERO;
        f.b = b::DEST;
        f.c = enums::blend_operand_c::SRC_X_2;
    } else {
        if src.base != dst.base || src_inv == dst_inv {
            return Err(PlanError::Unsupported("blend factors are not a fixed-function pair"));
        }
        f.a = a::DEST;
        f.invert_c = src_inv;
        f.c = to_c(src)?;
        match func {
            Func::Add => f.b = b::SRC_MINUS_DEST,
            Func::ReverseSubtract => {
                f.b = b::SRC_PLUS_DEST;
                f.negate_b = true;
            }
            Func::Subtract => {
                f.b = b::SRC_PLUS_DEST;
                f.negate_a = true;
            }
            _ => return Err(PlanError::Unsupported("blend operation needs a blend shader")),
        }
    }
    Ok(f)
}

/// The replace equation (pan_blend_to_fixed_function_equation with blending off): SRC, SRC, ZERO.
fn replace_function() -> BlendFunction {
    BlendFunction {
        a: enums::blend_operand_a::SRC,
        b: enums::blend_operand_b::SRC,
        c: enums::blend_operand_c::ZERO,
        ..BlendFunction::default()
    }
}

fn pack_blend(b: &Blend) -> Result<[u32; 4], PlanError> {
    b.pack().map_err(pack_err)
}

/// BlendState of an unused render target (BLEND enable 0, mode OFF).
pub fn blend_off() -> Result<BlendState, PlanError> {
    let b = Blend {
        enable: false,
        internal: InternalBlend { mode: enums::blend_mode::OFF, ..InternalBlend::default() },
        ..Blend::default()
    };
    Ok(BlendState { words: pack_blend(&b)?, uses_blend_constant: false, write_mask: 0, constant_mask: 0, constant_bits: [0; 4], shader_required: false, shader: None, shader_base: [0; 4] })
}

/// Fragment FAU byte offsets shared by a fragment shader compiled with PLJ110NMC_FLAG_BLEND_DESCRIPTORS and its blend
/// shaders (cpp/include/plj110nm_compiler.h PLJ110NMC_BLEND_CONST_FAU_BASE / PLJ110NMC_BLEND_DESC_FAU_BASE).
pub const BLEND_CONST_FAU: usize = 768;
pub const BLEND_DESC_FAU: usize = 784;

/// The target's shader-mode BLEND words with the blend shader's code address pc (PanVK: mode SHADER, shader.pc;
/// v14 has no return field, panvk_vX_blend.c:146-152 is PAN_ARCH < 9). pc must be 16-byte aligned.
pub fn with_blend_shader(st: &BlendState, pc: u32) -> Result<BlendState, PlanError> {
    if pc & 0xf != 0 {
        return Err(PlanError::InvalidArgument("blend shader PC"));
    }
    // PC field: word 3, bits 4..31 (BlendShader PC at 1:4 of the internal descriptor at word 2).
    let mut shader = st.shader_base;
    shader[3] = (shader[3] & 0xf) | (pc & !0xf);
    Ok(BlendState { shader: Some(shader), words: if st.shader_required { shader } else { st.words }, ..*st })
}

/// The internal OPAQUE descriptor (words 2..3 of the BLEND descriptor, as u64) that keys a blend shader of colour
/// target rt (PanVK pan_blend_get_internal_desc; the conversion memory format is in the high word).
pub fn internal_desc(fmt: &MtlFormat, rt: u32) -> Result<u64, PlanError> {
    let mut mem = if fmt.blend_fmt != 0 { fmt.blend_fmt } else { fmt.hw };
    if mem == 0 {
        return Err(PlanError::Unsupported("render target format has no fixed-function memory format"));
    }
    if mem & 0xff == enums::rgb_component_order::RGB1 {
        mem = (mem & !0xff) | enums::rgb_component_order::RGBA;
    }
    let b = Blend {
        internal: InternalBlend {
            mode: enums::blend_mode::OPAQUE,
            shader: None,
            fixed_function: Some(BlendFixedFunction { num_comps: 4, rt, conversion: InternalConversion { memory_format: mem, raw: false } }),
        },
        ..Blend::default()
    };
    let w = pack_blend(&b)?;
    Ok(u64::from(w[2]) | (u64::from(w[3]) << 32))
}

/// The BLEND descriptor of render target rt. target is the format of the attachment (None for
/// MTLPixelFormatInvalid); write_mask 0 makes the target unused too. Refused with
/// PlanError::Unsupported when the state needs a blend shader.
pub fn blend_state(t: &BlendTarget, target: Option<&MtlFormat>, rt: u32) -> Result<BlendState, PlanError> {
    if t.write_mask > mtl::color_write_mask::ALL {
        return Err(PlanError::InvalidArgument("color write mask"));
    }
    let (fmt, mask) = match target {
        Some(f) if t.write_mask != 0 => (f, color_mask(t.write_mask)),
        _ => return blend_off(),
    };
    let eq = if t.blend_enabled {
        Eq {
            enable: true,
            rgb_func: metal_func(t.rgb_op)?,
            rgb_src: metal_factor(t.src_rgb)?,
            rgb_dst: metal_factor(t.dst_rgb)?,
            alpha_func: metal_func(t.alpha_op)?,
            alpha_src: to_alpha(metal_factor(t.src_alpha)?),
            alpha_dst: to_alpha(metal_factor(t.dst_alpha)?),
            color_mask: mask,
        }
    } else {
        Eq {
            enable: false,
            rgb_func: Func::Add,
            rgb_src: Factor::ONE,
            rgb_dst: Factor::ZERO,
            alpha_func: Func::Add,
            alpha_src: Factor::ONE,
            alpha_dst: Factor::ZERO,
            color_mask: mask,
        }
    };
    let opaque = is_opaque(&eq);
    let is_float = fmt.is_float();
    // pan_blend_needs_shader (panvk_vX_blend.c:212-265): a format the hardware cannot blend, or an equation the
    // fixed-function unit cannot express, runs a blend shader.
    let shader_required = !opaque
        && (!fmt.blendable()
            || (eq.enable
                && !(can_fixed_function(eq.rgb_func, eq.rgb_src, eq.rgb_dst, false, is_float)
                    && can_fixed_function(eq.alpha_func, eq.alpha_src, eq.alpha_dst, true, is_float))));
    let memory_format = if fmt.blend_fmt != 0 { fmt.blend_fmt } else { fmt.hw };
    if memory_format == 0 {
        return Err(PlanError::Unsupported("render target format has no fixed-function memory format"));
    }
    // The fixed-function unit does not take RGB1 as the component order: use RGBA (panvk_vX_blend.c).
    let mut mem = memory_format;
    if !opaque && mem & 0xff == enums::rgb_component_order::RGB1 {
        mem = (mem & !0xff) | enums::rgb_component_order::RGBA;
    }
    let (rgb, alpha) = if eq.enable && !shader_required {
        (
            mali_function(eq.rgb_func, eq.rgb_src, eq.rgb_dst, false)?,
            mali_function(eq.alpha_func, eq.alpha_src, eq.alpha_dst, true)?,
        )
    } else {
        (replace_function(), replace_function())
    };
    // Fixed-function descriptor (OPAQUE or FIXED_FUNCTION) and the shader-mode descriptor (PC patched later).
    let common = |internal: InternalBlend| Blend {
        load_destination: reads_dest(&eq),
        alpha_to_one: false,
        enable: true,
        srgb: fmt.is_srgb(),
        round_to_fb_precision: true,
        blend_constant: 0,
        equation: BlendEquation { rgb, alpha, color_mask: mask },
        internal,
    };
    let ff = common(InternalBlend {
        mode: if opaque { enums::blend_mode::OPAQUE } else { enums::blend_mode::FIXED_FUNCTION },
        shader: None,
        fixed_function: Some(BlendFixedFunction {
            num_comps: 4,
            rt,
            conversion: InternalConversion { memory_format: mem, raw: false },
        }),
    });
    let sh = common(InternalBlend { mode: enums::blend_mode::SHADER, shader: Some(BlendShader { pc: 0 }), fixed_function: None });
    let shader_base = pack_blend(&sh)?;
    let blend = if shader_required { sh } else { ff };
    let uses_const = eq.enable
        && [eq.rgb_src, eq.rgb_dst, eq.alpha_src, eq.alpha_dst]
            .iter()
            .any(|f| matches!(f.base, Base::ConstColor | Base::ConstAlpha));
    let words = pack_blend(&blend)?;
    // Probe the packer: the bits that change with blend_constant are the field's bits.
    // The field width is the widest constant the packer takes; probing with it sets exactly the field's bits.
    let width = (1..=32u32)
        .rev()
        .find(|w| {
            let mut b = blend;
            b.blend_constant = if *w == 32 { u32::MAX } else { (1u32 << w) - 1 };
            b.pack().is_ok()
        })
        .ok_or(PlanError::Unsupported("blend constant field"))?;
    let mut probe = blend;
    probe.blend_constant = if width == 32 { u32::MAX } else { (1u32 << width) - 1 };
    let all = pack_blend(&probe)?;
    let mut constant_bits = [0u32; 4];
    for i in 0..4 {
        constant_bits[i] = all[i] ^ words[i];
    }
    let constant_mask = [eq.rgb_src, eq.rgb_dst, eq.alpha_src, eq.alpha_dst].iter().fold(0u32, |m, f| match f.base {
        Base::ConstColor => m | 0b0111,
        Base::ConstAlpha => m | 0b1000,
        _ => m,
    });
    Ok(BlendState {
        words,
        uses_blend_constant: uses_const && !shader_required,
        write_mask: mask,
        constant_mask,
        constant_bits,
        shader_required,
        shader: None,
        shader_base,
    })
}

/// The BLEND words with blend_constant set to `constant` (its low bits go to the probed field bits in order).
pub fn blend_words_with_constant(s: &BlendState, constant: u32) -> [u32; 4] {
    let mut w = s.words;
    let mut k = 0u32;
    for (i, bits) in s.constant_bits.iter().enumerate() {
        for b in 0..32 {
            if bits >> b & 1 == 1 {
                let v = constant >> k & 1;
                w[i] = (w[i] & !(1 << b)) | (v << b);
                k += 1;
            }
        }
    }
    w
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::formats::lookup;

    fn rgba8() -> &'static MtlFormat {
        lookup(70).expect("R8G8B8A8_UNORM")
    }

    fn target(src: u32, dst: u32) -> BlendTarget {
        BlendTarget {
            pixel_format: 70,
            write_mask: mtl::color_write_mask::ALL,
            blend_enabled: true,
            rgb_op: mtl::blend_operation::ADD,
            alpha_op: mtl::blend_operation::ADD,
            src_rgb: src,
            dst_rgb: dst,
            src_alpha: src,
            dst_alpha: dst,
        }
    }

    /// MIN is not a fixed-function equation (pan_blend_can_fixed_function, panvk_vX_blend.c:212-265).
    fn min_target() -> BlendTarget {
        BlendTarget { rgb_op: 3, alpha_op: 3, ..target(1, 1) }
    }

    #[test]
    fn min_equation_needs_blend_shader_and_patches_pc() {
        let s = blend_state(&min_target(), Some(rgba8()), 0).unwrap();
        assert!(s.shader_required);
        assert_eq!(s.words, s.shader_base);
        assert_eq!(s.shader, None);
        assert!(!s.uses_blend_constant);
        let p = with_blend_shader(&s, 0x1_2000).unwrap();
        assert_eq!(p.shader, Some([s.shader_base[0], s.shader_base[1], s.shader_base[2], s.shader_base[3] | 0x1_2000]));
        assert_eq!(p.words, p.shader.unwrap());
        // PC is 16-byte aligned: the low nibble of word 3 is the mode bits, untouched.
        assert!(with_blend_shader(&s, 0x1_2008).is_err());
    }

    #[test]
    fn fixed_function_target_keeps_fixed_function_words() {
        use mtl::blend_factor::{ONE_MINUS_SOURCE_ALPHA, SOURCE_ALPHA};
        let s = blend_state(&target(SOURCE_ALPHA, ONE_MINUS_SOURCE_ALPHA), Some(rgba8()), 0).unwrap();
        assert!(!s.shader_required);
        let p = with_blend_shader(&s, 0x1_2000).unwrap();
        assert_eq!(p.words, s.words);
        assert_eq!(p.shader.unwrap()[3] & !0xf, 0x1_2000);
    }

    #[test]
    fn internal_desc_is_opaque_with_rt_and_components() {
        let d = internal_desc(rgba8(), 2).unwrap();
        assert_eq!(d & 3, u64::from(enums::blend_mode::OPAQUE));
        assert_eq!((d >> 3) & 3, 3); // num_comps - 1 at 0:3 of the fixed-function half
        assert_eq!((d >> 16) & 0xf, 2); // RT at 0:16
    }

    #[test]
    fn src_alpha_one_minus_src_alpha_is_fixed_function() {
        use mtl::blend_factor::{ONE_MINUS_SOURCE_ALPHA, SOURCE_ALPHA};
        let s = blend_state(&target(SOURCE_ALPHA, ONE_MINUS_SOURCE_ALPHA), Some(rgba8()), 0).unwrap();
        // load_destination | enable | round_to_fb_precision
        assert_eq!(s.words[0], 0xa01);
        // rgb = alpha = DEST + (SRC - DEST) * SRC_ALPHA, mask RGBA: a=3 b=0 c=5 -> 0x503 per channel
        assert_eq!(s.words[1], 0xf050_3503);
        // mode FIXED_FUNCTION (2), num_comps - 1 = 3 at bit 3
        assert_eq!(s.words[2], 0x1a);
        // memory format of R8G8B8A8 (blend_fmt)
        assert_eq!(s.words[3], 0x000e_d000);
        assert!(!s.uses_blend_constant);
    }

    #[test]
    fn disabled_full_mask_is_opaque_replace() {
        let mut t = target(mtl::blend_factor::ONE, mtl::blend_factor::ZERO);
        t.blend_enabled = false;
        let s = blend_state(&t, Some(rgba8()), 0).unwrap();
        assert_eq!(s.words, [0xa00, 0xf012_2122, 0x19, 0x000e_d000]);
    }

    #[test]
    fn partial_mask_without_blend_loads_destination() {
        let mut t = target(mtl::blend_factor::ONE, mtl::blend_factor::ZERO);
        t.blend_enabled = false;
        t.write_mask = mtl::color_write_mask::RED | mtl::color_write_mask::GREEN | mtl::color_write_mask::BLUE;
        let s = blend_state(&t, Some(rgba8()), 0).unwrap();
        assert_eq!(s.words, [0xa01, 0x7012_2122, 0x1a, 0x000e_d000]);
    }

    #[test]
    fn unused_target_is_off() {
        let s = blend_state(&target(0, 0), None, 1).unwrap();
        assert_eq!(s.words, [0, 0, enums::blend_mode::OFF, 0]);
        let mut t = target(mtl::blend_factor::ONE, mtl::blend_factor::ZERO);
        t.write_mask = 0;
        assert_eq!(blend_state(&t, Some(rgba8()), 0).unwrap().words, s.words);
    }

    #[test]
    fn constant_factor_sets_uses_blend_constant() {
        let s = blend_state(&target(mtl::blend_factor::BLEND_COLOR, mtl::blend_factor::ONE_MINUS_BLEND_COLOR), Some(rgba8()), 0).unwrap();
        assert!(s.uses_blend_constant);
    }

    #[test]
    fn unrepresentable_equations_are_refused() {
        let mut min = target(mtl::blend_factor::ONE, mtl::blend_factor::ONE);
        min.rgb_op = mtl::blend_operation::MIN;
        // MIN is not fixed-function: the target runs a blend shader (pan_blend_needs_shader), it is not refused.
        assert!(blend_state(&min, Some(rgba8()), 0).unwrap().shader_required);

        let dual = target(mtl::blend_factor::SOURCE1_COLOR, mtl::blend_factor::ONE_MINUS_SOURCE1_COLOR);
        assert!(matches!(blend_state(&dual, Some(rgba8()), 0), Err(PlanError::Unsupported(_))));

        let sat = target(mtl::blend_factor::SOURCE_ALPHA_SATURATED, mtl::blend_factor::ONE);
        assert!(blend_state(&sat, Some(rgba8()), 0).unwrap().shader_required);

        // Float targets only take ZERO, ONE and (INV_)SRC_ALPHA in fixed function; other factors run a blend shader.
        let float = lookup(25).expect("R16_FLOAT");
        let dst_color = target(mtl::blend_factor::SOURCE_ALPHA, mtl::blend_factor::DESTINATION_COLOR);
        assert!(blend_state(&dst_color, Some(float), 0).unwrap().shader_required);
        let ok = target(mtl::blend_factor::ONE, mtl::blend_factor::ONE);
        assert!(blend_state(&ok, Some(float), 0).is_ok());

        let mut bad_mask = target(mtl::blend_factor::ONE, mtl::blend_factor::ZERO);
        bad_mask.write_mask = 0x10;
        assert!(matches!(blend_state(&bad_mask, Some(rgba8()), 0), Err(PlanError::InvalidArgument(_))));
    }

    fn vs_layout() -> ShaderLayout {
        ShaderLayout {
            stage: stage::VERTEX,
            flags: refl::IDVS | refl::IDVS_SECONDARY,
            work_reg_count: 32,
            preload: 1 << 48,
            secondary_offset: 256,
            secondary_work_reg_count: 64,
            secondary_preload: 0,
            no_psiz_offset: 128,
        }
    }

    #[test]
    fn vertex_idvs_programs_point_triangle_and_varying() {
        let progs = shader_programs(&vs_layout(), 0x4000_0000, 512).unwrap();
        let roles: Vec<_> = progs.iter().map(|p| p.role).collect();
        assert_eq!(roles, [ProgramRole::Points, ProgramRole::Triangles, ProgramRole::Varying]);
        let va = |p: &ProgramDesc| u64::from(p.words[2]) | (u64::from(p.words[3]) << 32);
        assert_eq!(va(&progs[0]), 0x4000_0000);
        assert_eq!(va(&progs[1]), 0x4000_0080);
        assert_eq!(va(&progs[2]), 0x4000_0100);
        for p in &progs {
            assert_eq!(p.words[0] & 0xf, enums::descriptor_type::SHADER, "descriptor type");
            assert_eq!((p.words[0] >> 4) & 0xf, enums::shader_stage::VERTEX);
        }
        assert_eq!(progs[0].words[0] >> 30, enums::shader_register_allocation::_32_PER_THREAD);
        assert_eq!(progs[2].words[0] >> 30, enums::shader_register_allocation::_64_PER_THREAD);
        assert_eq!(progs[0].words[1] & 0xffff, 1, "preload r48-r63 from preload >> 48");
    }

    #[test]
    fn vertex_without_secondary_has_two_programs_and_needs_idvs() {
        let mut l = vs_layout();
        l.flags = refl::IDVS;
        assert_eq!(shader_programs(&l, 0x4000_0000, 512).unwrap().len(), 2);
        l.flags = 0;
        assert!(matches!(shader_programs(&l, 0x4000_0000, 512), Err(PlanError::Unsupported(_))));
        let mut bad = vs_layout();
        bad.no_psiz_offset = 100;
        assert!(matches!(shader_programs(&bad, 0x4000_0000, 512), Err(PlanError::InvalidArgument(_))));
    }

    #[test]
    fn fragment_and_compute_one_program_each() {
        let fs = ShaderLayout { stage: stage::FRAGMENT, flags: refl::CONTAINS_BARRIER | refl::FTZ_FP32, work_reg_count: 16, ..ShaderLayout::default() };
        let p = shader_programs(&fs, 0x4000_0000, 256).unwrap();
        assert_eq!(p.len(), 1);
        assert_eq!(p[0].role, ProgramRole::Main);
        assert_eq!((p[0].words[0] >> 4) & 0xf, enums::shader_stage::FRAGMENT);
        assert_eq!((p[0].words[0] >> 8) & 1, enums::coverage_bitmask_type::GL, "GL coverage for fragment");
        assert_eq!((p[0].words[0] >> 28) & 1, 1, "requires helper threads with a barrier");
        assert_eq!((p[0].words[0] >> 17) & 3, enums::flush_to_zero_mode::DX11);
        assert_eq!(p[0].words[0] >> 30, enums::shader_register_allocation::_32_PER_THREAD);

        let cs = ShaderLayout { stage: stage::COMPUTE, work_reg_count: 48, ..ShaderLayout::default() };
        let c = shader_programs(&cs, 0x4000_0000, 256).unwrap();
        assert_eq!(c.len(), 1);
        assert_eq!((c[0].words[0] >> 4) & 0xf, enums::shader_stage::COMPUTE);
        assert_eq!(c[0].words[0] >> 30, enums::shader_register_allocation::_64_PER_THREAD);

        let bad_ftz = ShaderLayout { stage: stage::COMPUTE, flags: refl::FTZ_FP16, ..ShaderLayout::default() };
        assert!(matches!(shader_programs(&bad_ftz, 0x4000_0000, 256), Err(PlanError::Malformed(_))));
        assert!(matches!(shader_programs(&cs, 0x4000_0040, 256), Err(PlanError::InvalidArgument(_))));
        let unknown = ShaderLayout { stage: 9, ..ShaderLayout::default() };
        assert!(matches!(shader_programs(&unknown, 0x4000_0000, 256), Err(PlanError::InvalidArgument(_))));
    }

    #[test]
    fn raw_tilebuffer_formats_fallback_to_hw_memory_format() {
        let r32f = lookup(55).unwrap();
        let rgba16u = lookup(110).unwrap();
        let opaque_r32f = BlendTarget {
            pixel_format: 55,
            blend_enabled: false,
            ..target(mtl::blend_factor::ONE, mtl::blend_factor::ZERO)
        };
        let bs_r32f = blend_state(&opaque_r32f, Some(r32f), 2).unwrap();
        assert!(!bs_r32f.shader_required);
        assert_eq!(bs_r32f.words[3] & 0x3f_ffff, r32f.hw);
        let opaque_rgba16u = BlendTarget { pixel_format: 110, ..opaque_r32f };
        let bs_rgba16u = blend_state(&opaque_rgba16u, Some(rgba16u), 0).unwrap();
        assert!(!bs_rgba16u.shader_required);
        assert_eq!(bs_rgba16u.words[3] & 0x3f_ffff, rgba16u.hw);
        let blended = BlendTarget {
            pixel_format: 55,
            blend_enabled: true,
            rgb_op: mtl::blend_operation::ADD,
            alpha_op: mtl::blend_operation::ADD,
            src_rgb: mtl::blend_factor::SOURCE_ALPHA,
            dst_rgb: mtl::blend_factor::ONE_MINUS_SOURCE_ALPHA,
            src_alpha: mtl::blend_factor::ONE,
            dst_alpha: mtl::blend_factor::ZERO,
            write_mask: mtl::color_write_mask::ALL,
        };
        assert!(blend_state(&blended, Some(r32f), 2).unwrap().shader_required);
        assert_eq!((internal_desc(r32f, 2).unwrap() >> 32) as u32 & 0x3f_ffff, r32f.hw & !0xff);
    }
}

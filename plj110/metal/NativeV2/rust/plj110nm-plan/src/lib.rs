// SPDX-License-Identifier: MIT
//! Host-testable planning layer of the PLJ110 native Metal line (no OS, IOKit or ObjC dependency).
//!
//! - [`batch`]: the CommandPlan arena the encoders record into, serialized as `command_batch.schema`,
//!   and the checked reader the emitter consumes.
//! - [`fence`]: fence timelines, Metal event bookkeeping and the bounded CPU-wait policy.
//! - [`va`]: GPU virtual address allocation inside the kernel's render VA window.
//! - [`csf`]: CSF command-stream instruction encoding, bit-identical to the kernel's `plj110_render_cs.inc`.
//! - [`pipeline`]: shader program descriptors and fixed-function blend (render pipeline state).
//! - [`resource`]: Phase 2 resource planning (pools, heaps, purgeable, residency, dirty ranges,
//!   texture layout, IOSurface root/shadow, YCbCr planes).
//! - [`emit`]: lowering of a validated batch to CSF user streams (vertex/tiler, fragment, compute)
//!   plus their descriptors, upload data and cache-maintenance range list (PanVK v14 CSF mirror).
//! - [`cs`]: CSF instruction builder over the generated `mali_v14` packers.
//! - [`desc`]: Metal object state -> Mali v14 descriptors (shader programs, samplers, textures,
//!   blend, depth/stencil, render targets, tiler).
//! - [`formats`]: generated MTLPixelFormat table.
//! - [`ring`]: capped, fence-recycled upload ring.

pub mod batch;
pub mod cs;
pub mod csf;
pub mod desc;
pub mod dispatch;
pub mod draw;
pub mod emit;
pub mod fence;
pub mod formats;
pub mod hazard;
mod formats_v14;
pub mod mali_v14;
pub mod mesh;
pub mod pipeline;
pub mod resource;
pub mod rate;
pub mod ray;
pub mod render;
pub mod ring;
pub mod tessellation;
pub mod upload;
pub mod va;

/// One row of the generated MTLPixelFormat table (see [`formats`]).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MtlFormat {
    pub mtl: u32,
    pub name: &'static str,
    /// `pan_format.hw`: TEXTURE.format word (index << 12 | srgb << 20 | component order).
    pub hw: u32,
    /// `pan_clump_format` for the plane descriptor.
    pub clump: u32,
    pub bind: u32,
    /// get_rt_formats(): color_buffer_internal_format, writeback format, writeback swizzle.
    pub rt_internal: u32,
    pub rt_writeback: u32,
    pub rt_swizzle: u32,
    pub block_bytes: u32,
    pub block_w: u32,
    pub block_h: u32,
    /// Tile-buffer bytes per pixel (pan_select_fb_tile_size input).
    pub tib_bytes: u32,
    pub flags: u32,
    /// pan_blendable_format.bifrost[0]: fixed-function blend conversion memory format.
    pub blend_fmt: u32,
    /// Size of channel 0 in bits (blend-constant packing).
    pub chan_bits: u32,
    /// util_format channel i: type | normalized << 3 | size << 4 | shift << 10 (clear packing).
    pub chans: [u32; 4],
    /// util_format swizzle, 3 bits per RGBA output (PIPE_SWIZZLE_*).
    pub swz: u32,
    /// UTIL_FORMAT_LAYOUT_PLAIN.
    pub plain: bool,
}

/// Errors of the planning layer; the FFI maps them to `PLJ110NM_ERR_*`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum PlanError {
    InvalidArgument(&'static str),
    Malformed(&'static str),
    Unsupported(&'static str),
    Exhausted(&'static str),
}

impl core::fmt::Display for PlanError {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        match self {
            Self::InvalidArgument(s) => write!(f, "invalid argument: {s}"),
            Self::Malformed(s) => write!(f, "malformed batch: {s}"),
            Self::Unsupported(s) => write!(f, "unsupported: {s}"),
            Self::Exhausted(s) => write!(f, "exhausted: {s}"),
        }
    }
}

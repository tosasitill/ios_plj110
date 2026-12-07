// SPDX-License-Identifier: MIT
//! Host-testable planning layer of the X9 native Metal line (no OS, IOKit or ObjC dependency).
//!
//! - [`batch`]: the CommandPlan arena the encoders record into, serialized as `command_batch.schema`,
//!   and the checked reader the emitter consumes.
//! - [`fence`]: fence timelines, Metal event bookkeeping and the bounded CPU-wait policy.
//! - [`va`]: GPU virtual address allocation inside the kernel's render VA window.
//! - [`csf`]: CSF command-stream instruction encoding, bit-identical to the kernel's `x9_render_cs.inc`.
//! - [`resource`]: Phase 2 resource planning (pools, heaps, purgeable, residency, dirty ranges,
//!   texture layout, IOSurface root/shadow, YCbCr planes).
//! - [`emit`]: lowering of a validated batch to a CSF stream plus its cache-maintenance range list.

pub mod batch;
pub mod csf;
pub mod emit;
pub mod fence;
pub mod mali_v14;
pub mod resource;
pub mod va;

/// Errors of the planning layer; the FFI maps them to `X9NM_ERR_*`.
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

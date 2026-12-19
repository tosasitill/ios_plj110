// SPDX-License-Identifier: MIT
//! Generated from schema/fence_contract.schema by tools/gen_schema.py. Do not edit.
#![allow(non_camel_case_types, dead_code)]
use crate::resource_contract::*;

pub const PLJ110NM_FENCE_CONTRACT_ABI_MAJOR: u32 = 0;
pub const PLJ110NM_FENCE_CONTRACT_ABI_MINOR: u32 = 1;
pub const PLJ110NM_FENCE_WAIT_DEFAULT_MS: u64 = 30000;
pub const PLJ110NM_FENCE_WAIT_MIN_MS: u64 = 1000;
pub const PLJ110NM_FENCE_WAIT_MAX_MS: u64 = 120000;

/// PLJ110NmFenceOpKind (values, u32).
pub mod plj110nm_fence_op_kind {
    pub const INVALID: u32 = 0;
    pub const WAIT: u32 = 1;
    pub const SIGNAL: u32 = 2;
    pub const MEMORY_BARRIER: u32 = 3;
    pub const EVENT_SIGNAL: u32 = 4;
    pub const EVENT_WAIT: u32 = 5;
    pub const FENCE_UPDATE: u32 = 6;
    pub const FENCE_WAIT: u32 = 7;
}

/// PLJ110NmStageMask (bitflags, u32).
pub mod plj110nm_stage_mask {
    pub const VERTEX: u32 = 1;
    pub const FRAGMENT: u32 = 2;
    pub const TILE: u32 = 4;
    pub const COMPUTE: u32 = 8;
    pub const BLIT: u32 = 16;
    pub const HOST: u32 = 32;
    pub const ALL: u32 = 255;
}

/// PLJ110NmFenceStatus (values, u32).
pub mod plj110nm_fence_status {
    pub const PENDING: u32 = 0;
    pub const COMPLETE: u32 = 1;
    pub const ERROR: u32 = 2;
    pub const LOST: u32 = 3;
    pub const TIMEOUT: u32 = 4;
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmFenceToken {
    pub backend_kind: u32,
    pub queue_id: u32,
    pub generation: u64,
    pub value: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmFenceToken>() == 24);
const _: () = assert!(core::mem::align_of::<PLJ110NmFenceToken>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFenceToken, backend_kind) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFenceToken, queue_id) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFenceToken, generation) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFenceToken, value) == 16);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmFenceDependency {
    pub token: PLJ110NmFenceToken,
    pub op_kind: u32,
    pub stage_mask: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmFenceDependency>() == 32);
const _: () = assert!(core::mem::align_of::<PLJ110NmFenceDependency>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFenceDependency, token) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFenceDependency, op_kind) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFenceDependency, stage_mask) == 28);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmRetireRecord {
    pub fence: PLJ110NmFenceToken,
    pub resource: PLJ110NmResourceToken,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmRetireRecord>() == 40);
const _: () = assert!(core::mem::align_of::<PLJ110NmRetireRecord>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRetireRecord, fence) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRetireRecord, resource) == 24);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmTimelinePoint {
    pub timeline_id: u64,
    pub value: u64,
    pub gpu_timestamp: u64,
    pub status: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmTimelinePoint>() == 32);
const _: () = assert!(core::mem::align_of::<PLJ110NmTimelinePoint>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmTimelinePoint, timeline_id) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmTimelinePoint, value) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmTimelinePoint, gpu_timestamp) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmTimelinePoint, status) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmTimelinePoint, reserved) == 28);

/// (struct, field, offset) rows for tools/gen_schema.py --verify.
pub const FENCE_CONTRACT_LAYOUT: &[(&str, &str, usize)] = &[
    ("PLJ110NmFenceToken", "", core::mem::size_of::<PLJ110NmFenceToken>()),
    ("PLJ110NmFenceToken", "backend_kind", core::mem::offset_of!(PLJ110NmFenceToken, backend_kind)),
    ("PLJ110NmFenceToken", "queue_id", core::mem::offset_of!(PLJ110NmFenceToken, queue_id)),
    ("PLJ110NmFenceToken", "generation", core::mem::offset_of!(PLJ110NmFenceToken, generation)),
    ("PLJ110NmFenceToken", "value", core::mem::offset_of!(PLJ110NmFenceToken, value)),
    ("PLJ110NmFenceDependency", "", core::mem::size_of::<PLJ110NmFenceDependency>()),
    ("PLJ110NmFenceDependency", "token", core::mem::offset_of!(PLJ110NmFenceDependency, token)),
    ("PLJ110NmFenceDependency", "op_kind", core::mem::offset_of!(PLJ110NmFenceDependency, op_kind)),
    ("PLJ110NmFenceDependency", "stage_mask", core::mem::offset_of!(PLJ110NmFenceDependency, stage_mask)),
    ("PLJ110NmRetireRecord", "", core::mem::size_of::<PLJ110NmRetireRecord>()),
    ("PLJ110NmRetireRecord", "fence", core::mem::offset_of!(PLJ110NmRetireRecord, fence)),
    ("PLJ110NmRetireRecord", "resource", core::mem::offset_of!(PLJ110NmRetireRecord, resource)),
    ("PLJ110NmTimelinePoint", "", core::mem::size_of::<PLJ110NmTimelinePoint>()),
    ("PLJ110NmTimelinePoint", "timeline_id", core::mem::offset_of!(PLJ110NmTimelinePoint, timeline_id)),
    ("PLJ110NmTimelinePoint", "value", core::mem::offset_of!(PLJ110NmTimelinePoint, value)),
    ("PLJ110NmTimelinePoint", "gpu_timestamp", core::mem::offset_of!(PLJ110NmTimelinePoint, gpu_timestamp)),
    ("PLJ110NmTimelinePoint", "status", core::mem::offset_of!(PLJ110NmTimelinePoint, status)),
    ("PLJ110NmTimelinePoint", "reserved", core::mem::offset_of!(PLJ110NmTimelinePoint, reserved)),
];

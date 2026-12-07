// SPDX-License-Identifier: MIT
//! Generated from schema/fence_contract.schema by tools/gen_schema.py. Do not edit.
#![allow(non_camel_case_types, dead_code)]
use crate::resource_contract::*;

pub const X9NM_FENCE_CONTRACT_ABI_MAJOR: u32 = 0;
pub const X9NM_FENCE_CONTRACT_ABI_MINOR: u32 = 1;
pub const X9NM_FENCE_WAIT_DEFAULT_MS: u64 = 30000;
pub const X9NM_FENCE_WAIT_MIN_MS: u64 = 1000;
pub const X9NM_FENCE_WAIT_MAX_MS: u64 = 120000;

/// X9nmFenceOpKind (values, u32).
pub mod x9nm_fence_op_kind {
    pub const INVALID: u32 = 0;
    pub const WAIT: u32 = 1;
    pub const SIGNAL: u32 = 2;
    pub const MEMORY_BARRIER: u32 = 3;
    pub const EVENT_SIGNAL: u32 = 4;
    pub const EVENT_WAIT: u32 = 5;
    pub const FENCE_UPDATE: u32 = 6;
    pub const FENCE_WAIT: u32 = 7;
}

/// X9nmStageMask (bitflags, u32).
pub mod x9nm_stage_mask {
    pub const VERTEX: u32 = 1;
    pub const FRAGMENT: u32 = 2;
    pub const TILE: u32 = 4;
    pub const COMPUTE: u32 = 8;
    pub const BLIT: u32 = 16;
    pub const HOST: u32 = 32;
    pub const ALL: u32 = 255;
}

/// X9nmFenceStatus (values, u32).
pub mod x9nm_fence_status {
    pub const PENDING: u32 = 0;
    pub const COMPLETE: u32 = 1;
    pub const ERROR: u32 = 2;
    pub const LOST: u32 = 3;
    pub const TIMEOUT: u32 = 4;
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmFenceToken {
    pub backend_kind: u32,
    pub queue_id: u32,
    pub generation: u64,
    pub value: u64,
}
const _: () = assert!(core::mem::size_of::<X9nmFenceToken>() == 24);
const _: () = assert!(core::mem::align_of::<X9nmFenceToken>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmFenceToken, backend_kind) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmFenceToken, queue_id) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmFenceToken, generation) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmFenceToken, value) == 16);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmFenceDependency {
    pub token: X9nmFenceToken,
    pub op_kind: u32,
    pub stage_mask: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmFenceDependency>() == 32);
const _: () = assert!(core::mem::align_of::<X9nmFenceDependency>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmFenceDependency, token) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmFenceDependency, op_kind) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmFenceDependency, stage_mask) == 28);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmRetireRecord {
    pub fence: X9nmFenceToken,
    pub resource: X9nmResourceToken,
}
const _: () = assert!(core::mem::size_of::<X9nmRetireRecord>() == 40);
const _: () = assert!(core::mem::align_of::<X9nmRetireRecord>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmRetireRecord, fence) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmRetireRecord, resource) == 24);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmTimelinePoint {
    pub timeline_id: u64,
    pub value: u64,
    pub gpu_timestamp: u64,
    pub status: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmTimelinePoint>() == 32);
const _: () = assert!(core::mem::align_of::<X9nmTimelinePoint>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmTimelinePoint, timeline_id) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmTimelinePoint, value) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmTimelinePoint, gpu_timestamp) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmTimelinePoint, status) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmTimelinePoint, reserved) == 28);

/// (struct, field, offset) rows for tools/gen_schema.py --verify.
pub const FENCE_CONTRACT_LAYOUT: &[(&str, &str, usize)] = &[
    ("X9nmFenceToken", "", core::mem::size_of::<X9nmFenceToken>()),
    ("X9nmFenceToken", "backend_kind", core::mem::offset_of!(X9nmFenceToken, backend_kind)),
    ("X9nmFenceToken", "queue_id", core::mem::offset_of!(X9nmFenceToken, queue_id)),
    ("X9nmFenceToken", "generation", core::mem::offset_of!(X9nmFenceToken, generation)),
    ("X9nmFenceToken", "value", core::mem::offset_of!(X9nmFenceToken, value)),
    ("X9nmFenceDependency", "", core::mem::size_of::<X9nmFenceDependency>()),
    ("X9nmFenceDependency", "token", core::mem::offset_of!(X9nmFenceDependency, token)),
    ("X9nmFenceDependency", "op_kind", core::mem::offset_of!(X9nmFenceDependency, op_kind)),
    ("X9nmFenceDependency", "stage_mask", core::mem::offset_of!(X9nmFenceDependency, stage_mask)),
    ("X9nmRetireRecord", "", core::mem::size_of::<X9nmRetireRecord>()),
    ("X9nmRetireRecord", "fence", core::mem::offset_of!(X9nmRetireRecord, fence)),
    ("X9nmRetireRecord", "resource", core::mem::offset_of!(X9nmRetireRecord, resource)),
    ("X9nmTimelinePoint", "", core::mem::size_of::<X9nmTimelinePoint>()),
    ("X9nmTimelinePoint", "timeline_id", core::mem::offset_of!(X9nmTimelinePoint, timeline_id)),
    ("X9nmTimelinePoint", "value", core::mem::offset_of!(X9nmTimelinePoint, value)),
    ("X9nmTimelinePoint", "gpu_timestamp", core::mem::offset_of!(X9nmTimelinePoint, gpu_timestamp)),
    ("X9nmTimelinePoint", "status", core::mem::offset_of!(X9nmTimelinePoint, status)),
    ("X9nmTimelinePoint", "reserved", core::mem::offset_of!(X9nmTimelinePoint, reserved)),
];

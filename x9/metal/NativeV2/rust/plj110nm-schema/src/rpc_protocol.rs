// SPDX-License-Identifier: MIT
//! Generated from schema/rpc_protocol.schema by tools/gen_schema.py. Do not edit.
#![allow(non_camel_case_types, dead_code)]

pub const PLJ110_RENDER_RPC_PROTOCOL_ABI_MAJOR: u32 = 2;
pub const PLJ110_RENDER_RPC_PROTOCOL_ABI_MINOR: u32 = 0;
pub const PLJ110_RENDER_ABI_V1: u64 = 1;
pub const PLJ110_RENDER_ABI_V2: u64 = 2;
pub const PLJ110_RENDER_V2_MAX_STREAMS: u64 = 3;
pub const PLJ110_RENDER_V2_MAX_RANGES: u64 = 65536;
pub const PLJ110_RENDER_V2_MAX_DEPENDENCIES: u64 = 4096;
pub const PLJ110_RENDER_DISPLAY_TIMELINE: u64 = 1;
pub const PLJ110_RENDER_SCANOUT_FORMAT_BGRA8: u64 = 80;
pub const PLJ110_RENDER_SCANOUT_MAX: u64 = 4;
pub const PLJ110_RENDER_PRESENT_QUEUE: u64 = 8;

/// PLJ110RenderOperationV2 (values, u32).
pub mod plj110_render_operation_v2 {
    pub const GET_CAPS: u32 = 0;
    pub const ALLOCATE: u32 = 1;
    pub const IMPORT_HOST: u32 = 2;
    pub const RELEASE: u32 = 3;
    pub const MAP: u32 = 4;
    pub const UNMAP: u32 = 5;
    pub const CACHE: u32 = 6;
    pub const CREATE_GROUP: u32 = 7;
    pub const SUBMIT: u32 = 8;
    pub const WAIT: u32 = 9;
    pub const DESTROY_GROUP: u32 = 10;
    pub const TIMESTAMP: u32 = 11;
    pub const SUBMIT_ASYNC: u32 = 12;
    pub const FENCE_WAIT: u32 = 13;
    pub const SCOPE: u32 = 14;
    pub const SUBMIT_PLAN: u32 = 15;
    pub const ALLOC_SCANOUT: u32 = 16;
    pub const IMPORT_IOSURFACE_ROOT: u32 = 17;
    pub const FENCE_TIMELINE: u32 = 18;
    pub const RESIDENCY_COMMIT: u32 = 19;
    pub const QUERY_CAPS2: u32 = 20;
    pub const PRESENT_SCANOUT: u32 = 21;
    pub const RELEASE_SCANOUT: u32 = 22;
}

/// PLJ110RenderTimelineOp (values, u32).
pub mod plj110_render_timeline_op {
    pub const CREATE: u32 = 1;
    pub const QUERY: u32 = 2;
    pub const WAIT: u32 = 3;
    pub const DESTROY: u32 = 4;
}

/// PLJ110RenderGroupMode (values, u32).
pub mod plj110_render_group_mode {
    pub const HELD: u32 = 0;
    pub const LEASED: u32 = 1;
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderStreamV2 {
    pub index: u32,
    pub reserved: u32,
    pub gpu_address: u64,
    pub bytes: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderStreamV2>() == 24);
const _: () = assert!(core::mem::align_of::<PLJ110RenderStreamV2>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderStreamV2, index) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderStreamV2, reserved) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderStreamV2, gpu_address) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderStreamV2, bytes) == 16);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderSubmitPlan {
    pub abi: u32,
    pub group: u32,
    pub flags: u32,
    pub stream_count: u32,
    pub submission_id: u64,
    pub streams: [PLJ110RenderStreamV2; 3],
    pub range_table: u64,
    pub range_count: u32,
    pub dependency_count: u32,
    pub dependency_table: u64,
    pub timeline_id: u64,
    pub timeline_value: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderSubmitPlan>() == 136);
const _: () = assert!(core::mem::align_of::<PLJ110RenderSubmitPlan>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderSubmitPlan, abi) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderSubmitPlan, group) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderSubmitPlan, flags) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderSubmitPlan, stream_count) == 12);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderSubmitPlan, submission_id) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderSubmitPlan, streams) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderSubmitPlan, range_table) == 96);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderSubmitPlan, range_count) == 104);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderSubmitPlan, dependency_count) == 108);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderSubmitPlan, dependency_table) == 112);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderSubmitPlan, timeline_id) == 120);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderSubmitPlan, timeline_value) == 128);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderScanoutRequest {
    pub abi: u32,
    pub pixel_format: u32,
    pub width: u32,
    pub height: u32,
    pub layout: u32,
    pub flags: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderScanoutRequest>() == 24);
const _: () = assert!(core::mem::align_of::<PLJ110RenderScanoutRequest>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanoutRequest, abi) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanoutRequest, pixel_format) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanoutRequest, width) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanoutRequest, height) == 12);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanoutRequest, layout) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanoutRequest, flags) == 20);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderScanout {
    pub abi: u32,
    pub handle: u32,
    pub stride_bytes: u32,
    pub layout: u32,
    pub bytes: u64,
    pub seed: u32,
    pub slot: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderScanout>() == 32);
const _: () = assert!(core::mem::align_of::<PLJ110RenderScanout>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanout, abi) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanout, handle) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanout, stride_bytes) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanout, layout) == 12);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanout, bytes) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanout, seed) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanout, slot) == 28);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderIOSurfaceRootRequest {
    pub abi: u32,
    pub surface_id: u32,
    pub plane: u32,
    pub flags: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderIOSurfaceRootRequest>() == 16);
const _: () = assert!(core::mem::align_of::<PLJ110RenderIOSurfaceRootRequest>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderIOSurfaceRootRequest, abi) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderIOSurfaceRootRequest, surface_id) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderIOSurfaceRootRequest, plane) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderIOSurfaceRootRequest, flags) == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderIOSurfaceRoot {
    pub abi: u32,
    pub handle: u32,
    pub seed: u32,
    pub scanout_eligible: u32,
    pub offset: u64,
    pub bytes: u64,
    pub stride_bytes: u32,
    pub shadow_required: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderIOSurfaceRoot>() == 40);
const _: () = assert!(core::mem::align_of::<PLJ110RenderIOSurfaceRoot>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, abi) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, handle) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, seed) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, scanout_eligible) == 12);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, offset) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, bytes) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, stride_bytes) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, shadow_required) == 36);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderTimelineRequest {
    pub abi: u32,
    pub op: u32,
    pub timeline_id: u64,
    pub value: u64,
    pub timeout_ns: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderTimelineRequest>() == 32);
const _: () = assert!(core::mem::align_of::<PLJ110RenderTimelineRequest>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderTimelineRequest, abi) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderTimelineRequest, op) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderTimelineRequest, timeline_id) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderTimelineRequest, value) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderTimelineRequest, timeout_ns) == 24);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderTimelineReply {
    pub abi: u32,
    pub status: u32,
    pub timeline_id: u64,
    pub completed_value: u64,
    pub gpu_timestamp: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderTimelineReply>() == 32);
const _: () = assert!(core::mem::align_of::<PLJ110RenderTimelineReply>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderTimelineReply, abi) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderTimelineReply, status) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderTimelineReply, timeline_id) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderTimelineReply, completed_value) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderTimelineReply, gpu_timestamp) == 24);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderResidencyCommit {
    pub abi: u32,
    pub set_id: u32,
    pub add_count: u32,
    pub remove_count: u32,
    pub add_handles: u64,
    pub remove_handles: u64,
    pub generation: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderResidencyCommit>() == 40);
const _: () = assert!(core::mem::align_of::<PLJ110RenderResidencyCommit>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderResidencyCommit, abi) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderResidencyCommit, set_id) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderResidencyCommit, add_count) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderResidencyCommit, remove_count) == 12);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderResidencyCommit, add_handles) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderResidencyCommit, remove_handles) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderResidencyCommit, generation) == 32);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderCaps2 {
    pub abi: u32,
    pub bytes: u32,
    pub csg_slots: u32,
    pub streams_per_group: u32,
    pub tiler_features: u32,
    pub afbc_features: u32,
    pub afbc_scanout: u32,
    pub group_mode: u32,
    pub tiler_heap_global_limit: u64,
    pub tiler_chunk_bytes: u64,
    pub timeline_count: u32,
    pub residency_sets: u32,
    pub max_ranges: u32,
    pub max_dependencies: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderCaps2>() == 64);
const _: () = assert!(core::mem::align_of::<PLJ110RenderCaps2>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, abi) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, bytes) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, csg_slots) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, streams_per_group) == 12);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, tiler_features) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, afbc_features) == 20);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, afbc_scanout) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, group_mode) == 28);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, tiler_heap_global_limit) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, tiler_chunk_bytes) == 40);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, timeline_count) == 48);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, residency_sets) == 52);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, max_ranges) == 56);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2, max_dependencies) == 60);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderPresentRequest {
    pub abi: u32,
    pub scanout: u32,
    pub submission_id: u64,
    pub present_id: u64,
    pub target_time_ns: u64,
    pub min_duration_ns: u64,
    pub flags: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderPresentRequest>() == 48);
const _: () = assert!(core::mem::align_of::<PLJ110RenderPresentRequest>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentRequest, abi) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentRequest, scanout) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentRequest, submission_id) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentRequest, present_id) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentRequest, target_time_ns) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentRequest, min_duration_ns) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentRequest, flags) == 40);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentRequest, reserved) == 44);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderPresentReply {
    pub abi: u32,
    pub shown_scanout: u32,
    pub display_fence: u64,
    pub bound_submission: u64,
    pub queued: u64,
    pub flipped: u64,
    pub dropped: u64,
    pub superseded: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderPresentReply>() == 56);
const _: () = assert!(core::mem::align_of::<PLJ110RenderPresentReply>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentReply, abi) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentReply, shown_scanout) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentReply, display_fence) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentReply, bound_submission) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentReply, queued) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentReply, flipped) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentReply, dropped) == 40);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderPresentReply, superseded) == 48);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderScanoutRelease {
    pub abi: u32,
    pub handle: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderScanoutRelease>() == 8);
const _: () = assert!(core::mem::align_of::<PLJ110RenderScanoutRelease>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanoutRelease, abi) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderScanoutRelease, handle) == 4);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110RenderCaps2Ext {
    pub base: PLJ110RenderCaps2,
    pub scanout_count: u32,
    pub scanout_width: u32,
    pub scanout_height: u32,
    pub scanout_stride: u32,
    pub scanout_bytes: u64,
    pub scanout_format: u32,
    pub display_hz: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110RenderCaps2Ext>() == 96);
const _: () = assert!(core::mem::align_of::<PLJ110RenderCaps2Ext>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2Ext, base) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2Ext, scanout_count) == 64);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2Ext, scanout_width) == 68);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2Ext, scanout_height) == 72);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2Ext, scanout_stride) == 76);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2Ext, scanout_bytes) == 80);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2Ext, scanout_format) == 88);
const _: () = assert!(core::mem::offset_of!(PLJ110RenderCaps2Ext, display_hz) == 92);

/// (struct, field, offset) rows for tools/gen_schema.py --verify.
pub const RPC_PROTOCOL_LAYOUT: &[(&str, &str, usize)] = &[
    ("PLJ110RenderStreamV2", "", core::mem::size_of::<PLJ110RenderStreamV2>()),
    ("PLJ110RenderStreamV2", "index", core::mem::offset_of!(PLJ110RenderStreamV2, index)),
    ("PLJ110RenderStreamV2", "reserved", core::mem::offset_of!(PLJ110RenderStreamV2, reserved)),
    ("PLJ110RenderStreamV2", "gpu_address", core::mem::offset_of!(PLJ110RenderStreamV2, gpu_address)),
    ("PLJ110RenderStreamV2", "bytes", core::mem::offset_of!(PLJ110RenderStreamV2, bytes)),
    ("PLJ110RenderSubmitPlan", "", core::mem::size_of::<PLJ110RenderSubmitPlan>()),
    ("PLJ110RenderSubmitPlan", "abi", core::mem::offset_of!(PLJ110RenderSubmitPlan, abi)),
    ("PLJ110RenderSubmitPlan", "group", core::mem::offset_of!(PLJ110RenderSubmitPlan, group)),
    ("PLJ110RenderSubmitPlan", "flags", core::mem::offset_of!(PLJ110RenderSubmitPlan, flags)),
    ("PLJ110RenderSubmitPlan", "stream_count", core::mem::offset_of!(PLJ110RenderSubmitPlan, stream_count)),
    ("PLJ110RenderSubmitPlan", "submission_id", core::mem::offset_of!(PLJ110RenderSubmitPlan, submission_id)),
    ("PLJ110RenderSubmitPlan", "streams", core::mem::offset_of!(PLJ110RenderSubmitPlan, streams)),
    ("PLJ110RenderSubmitPlan", "range_table", core::mem::offset_of!(PLJ110RenderSubmitPlan, range_table)),
    ("PLJ110RenderSubmitPlan", "range_count", core::mem::offset_of!(PLJ110RenderSubmitPlan, range_count)),
    ("PLJ110RenderSubmitPlan", "dependency_count", core::mem::offset_of!(PLJ110RenderSubmitPlan, dependency_count)),
    ("PLJ110RenderSubmitPlan", "dependency_table", core::mem::offset_of!(PLJ110RenderSubmitPlan, dependency_table)),
    ("PLJ110RenderSubmitPlan", "timeline_id", core::mem::offset_of!(PLJ110RenderSubmitPlan, timeline_id)),
    ("PLJ110RenderSubmitPlan", "timeline_value", core::mem::offset_of!(PLJ110RenderSubmitPlan, timeline_value)),
    ("PLJ110RenderScanoutRequest", "", core::mem::size_of::<PLJ110RenderScanoutRequest>()),
    ("PLJ110RenderScanoutRequest", "abi", core::mem::offset_of!(PLJ110RenderScanoutRequest, abi)),
    ("PLJ110RenderScanoutRequest", "pixel_format", core::mem::offset_of!(PLJ110RenderScanoutRequest, pixel_format)),
    ("PLJ110RenderScanoutRequest", "width", core::mem::offset_of!(PLJ110RenderScanoutRequest, width)),
    ("PLJ110RenderScanoutRequest", "height", core::mem::offset_of!(PLJ110RenderScanoutRequest, height)),
    ("PLJ110RenderScanoutRequest", "layout", core::mem::offset_of!(PLJ110RenderScanoutRequest, layout)),
    ("PLJ110RenderScanoutRequest", "flags", core::mem::offset_of!(PLJ110RenderScanoutRequest, flags)),
    ("PLJ110RenderScanout", "", core::mem::size_of::<PLJ110RenderScanout>()),
    ("PLJ110RenderScanout", "abi", core::mem::offset_of!(PLJ110RenderScanout, abi)),
    ("PLJ110RenderScanout", "handle", core::mem::offset_of!(PLJ110RenderScanout, handle)),
    ("PLJ110RenderScanout", "stride_bytes", core::mem::offset_of!(PLJ110RenderScanout, stride_bytes)),
    ("PLJ110RenderScanout", "layout", core::mem::offset_of!(PLJ110RenderScanout, layout)),
    ("PLJ110RenderScanout", "bytes", core::mem::offset_of!(PLJ110RenderScanout, bytes)),
    ("PLJ110RenderScanout", "seed", core::mem::offset_of!(PLJ110RenderScanout, seed)),
    ("PLJ110RenderScanout", "slot", core::mem::offset_of!(PLJ110RenderScanout, slot)),
    ("PLJ110RenderIOSurfaceRootRequest", "", core::mem::size_of::<PLJ110RenderIOSurfaceRootRequest>()),
    ("PLJ110RenderIOSurfaceRootRequest", "abi", core::mem::offset_of!(PLJ110RenderIOSurfaceRootRequest, abi)),
    ("PLJ110RenderIOSurfaceRootRequest", "surface_id", core::mem::offset_of!(PLJ110RenderIOSurfaceRootRequest, surface_id)),
    ("PLJ110RenderIOSurfaceRootRequest", "plane", core::mem::offset_of!(PLJ110RenderIOSurfaceRootRequest, plane)),
    ("PLJ110RenderIOSurfaceRootRequest", "flags", core::mem::offset_of!(PLJ110RenderIOSurfaceRootRequest, flags)),
    ("PLJ110RenderIOSurfaceRoot", "", core::mem::size_of::<PLJ110RenderIOSurfaceRoot>()),
    ("PLJ110RenderIOSurfaceRoot", "abi", core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, abi)),
    ("PLJ110RenderIOSurfaceRoot", "handle", core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, handle)),
    ("PLJ110RenderIOSurfaceRoot", "seed", core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, seed)),
    ("PLJ110RenderIOSurfaceRoot", "scanout_eligible", core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, scanout_eligible)),
    ("PLJ110RenderIOSurfaceRoot", "offset", core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, offset)),
    ("PLJ110RenderIOSurfaceRoot", "bytes", core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, bytes)),
    ("PLJ110RenderIOSurfaceRoot", "stride_bytes", core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, stride_bytes)),
    ("PLJ110RenderIOSurfaceRoot", "shadow_required", core::mem::offset_of!(PLJ110RenderIOSurfaceRoot, shadow_required)),
    ("PLJ110RenderTimelineRequest", "", core::mem::size_of::<PLJ110RenderTimelineRequest>()),
    ("PLJ110RenderTimelineRequest", "abi", core::mem::offset_of!(PLJ110RenderTimelineRequest, abi)),
    ("PLJ110RenderTimelineRequest", "op", core::mem::offset_of!(PLJ110RenderTimelineRequest, op)),
    ("PLJ110RenderTimelineRequest", "timeline_id", core::mem::offset_of!(PLJ110RenderTimelineRequest, timeline_id)),
    ("PLJ110RenderTimelineRequest", "value", core::mem::offset_of!(PLJ110RenderTimelineRequest, value)),
    ("PLJ110RenderTimelineRequest", "timeout_ns", core::mem::offset_of!(PLJ110RenderTimelineRequest, timeout_ns)),
    ("PLJ110RenderTimelineReply", "", core::mem::size_of::<PLJ110RenderTimelineReply>()),
    ("PLJ110RenderTimelineReply", "abi", core::mem::offset_of!(PLJ110RenderTimelineReply, abi)),
    ("PLJ110RenderTimelineReply", "status", core::mem::offset_of!(PLJ110RenderTimelineReply, status)),
    ("PLJ110RenderTimelineReply", "timeline_id", core::mem::offset_of!(PLJ110RenderTimelineReply, timeline_id)),
    ("PLJ110RenderTimelineReply", "completed_value", core::mem::offset_of!(PLJ110RenderTimelineReply, completed_value)),
    ("PLJ110RenderTimelineReply", "gpu_timestamp", core::mem::offset_of!(PLJ110RenderTimelineReply, gpu_timestamp)),
    ("PLJ110RenderResidencyCommit", "", core::mem::size_of::<PLJ110RenderResidencyCommit>()),
    ("PLJ110RenderResidencyCommit", "abi", core::mem::offset_of!(PLJ110RenderResidencyCommit, abi)),
    ("PLJ110RenderResidencyCommit", "set_id", core::mem::offset_of!(PLJ110RenderResidencyCommit, set_id)),
    ("PLJ110RenderResidencyCommit", "add_count", core::mem::offset_of!(PLJ110RenderResidencyCommit, add_count)),
    ("PLJ110RenderResidencyCommit", "remove_count", core::mem::offset_of!(PLJ110RenderResidencyCommit, remove_count)),
    ("PLJ110RenderResidencyCommit", "add_handles", core::mem::offset_of!(PLJ110RenderResidencyCommit, add_handles)),
    ("PLJ110RenderResidencyCommit", "remove_handles", core::mem::offset_of!(PLJ110RenderResidencyCommit, remove_handles)),
    ("PLJ110RenderResidencyCommit", "generation", core::mem::offset_of!(PLJ110RenderResidencyCommit, generation)),
    ("PLJ110RenderCaps2", "", core::mem::size_of::<PLJ110RenderCaps2>()),
    ("PLJ110RenderCaps2", "abi", core::mem::offset_of!(PLJ110RenderCaps2, abi)),
    ("PLJ110RenderCaps2", "bytes", core::mem::offset_of!(PLJ110RenderCaps2, bytes)),
    ("PLJ110RenderCaps2", "csg_slots", core::mem::offset_of!(PLJ110RenderCaps2, csg_slots)),
    ("PLJ110RenderCaps2", "streams_per_group", core::mem::offset_of!(PLJ110RenderCaps2, streams_per_group)),
    ("PLJ110RenderCaps2", "tiler_features", core::mem::offset_of!(PLJ110RenderCaps2, tiler_features)),
    ("PLJ110RenderCaps2", "afbc_features", core::mem::offset_of!(PLJ110RenderCaps2, afbc_features)),
    ("PLJ110RenderCaps2", "afbc_scanout", core::mem::offset_of!(PLJ110RenderCaps2, afbc_scanout)),
    ("PLJ110RenderCaps2", "group_mode", core::mem::offset_of!(PLJ110RenderCaps2, group_mode)),
    ("PLJ110RenderCaps2", "tiler_heap_global_limit", core::mem::offset_of!(PLJ110RenderCaps2, tiler_heap_global_limit)),
    ("PLJ110RenderCaps2", "tiler_chunk_bytes", core::mem::offset_of!(PLJ110RenderCaps2, tiler_chunk_bytes)),
    ("PLJ110RenderCaps2", "timeline_count", core::mem::offset_of!(PLJ110RenderCaps2, timeline_count)),
    ("PLJ110RenderCaps2", "residency_sets", core::mem::offset_of!(PLJ110RenderCaps2, residency_sets)),
    ("PLJ110RenderCaps2", "max_ranges", core::mem::offset_of!(PLJ110RenderCaps2, max_ranges)),
    ("PLJ110RenderCaps2", "max_dependencies", core::mem::offset_of!(PLJ110RenderCaps2, max_dependencies)),
    ("PLJ110RenderPresentRequest", "", core::mem::size_of::<PLJ110RenderPresentRequest>()),
    ("PLJ110RenderPresentRequest", "abi", core::mem::offset_of!(PLJ110RenderPresentRequest, abi)),
    ("PLJ110RenderPresentRequest", "scanout", core::mem::offset_of!(PLJ110RenderPresentRequest, scanout)),
    ("PLJ110RenderPresentRequest", "submission_id", core::mem::offset_of!(PLJ110RenderPresentRequest, submission_id)),
    ("PLJ110RenderPresentRequest", "present_id", core::mem::offset_of!(PLJ110RenderPresentRequest, present_id)),
    ("PLJ110RenderPresentRequest", "target_time_ns", core::mem::offset_of!(PLJ110RenderPresentRequest, target_time_ns)),
    ("PLJ110RenderPresentRequest", "min_duration_ns", core::mem::offset_of!(PLJ110RenderPresentRequest, min_duration_ns)),
    ("PLJ110RenderPresentRequest", "flags", core::mem::offset_of!(PLJ110RenderPresentRequest, flags)),
    ("PLJ110RenderPresentRequest", "reserved", core::mem::offset_of!(PLJ110RenderPresentRequest, reserved)),
    ("PLJ110RenderPresentReply", "", core::mem::size_of::<PLJ110RenderPresentReply>()),
    ("PLJ110RenderPresentReply", "abi", core::mem::offset_of!(PLJ110RenderPresentReply, abi)),
    ("PLJ110RenderPresentReply", "shown_scanout", core::mem::offset_of!(PLJ110RenderPresentReply, shown_scanout)),
    ("PLJ110RenderPresentReply", "display_fence", core::mem::offset_of!(PLJ110RenderPresentReply, display_fence)),
    ("PLJ110RenderPresentReply", "bound_submission", core::mem::offset_of!(PLJ110RenderPresentReply, bound_submission)),
    ("PLJ110RenderPresentReply", "queued", core::mem::offset_of!(PLJ110RenderPresentReply, queued)),
    ("PLJ110RenderPresentReply", "flipped", core::mem::offset_of!(PLJ110RenderPresentReply, flipped)),
    ("PLJ110RenderPresentReply", "dropped", core::mem::offset_of!(PLJ110RenderPresentReply, dropped)),
    ("PLJ110RenderPresentReply", "superseded", core::mem::offset_of!(PLJ110RenderPresentReply, superseded)),
    ("PLJ110RenderScanoutRelease", "", core::mem::size_of::<PLJ110RenderScanoutRelease>()),
    ("PLJ110RenderScanoutRelease", "abi", core::mem::offset_of!(PLJ110RenderScanoutRelease, abi)),
    ("PLJ110RenderScanoutRelease", "handle", core::mem::offset_of!(PLJ110RenderScanoutRelease, handle)),
    ("PLJ110RenderCaps2Ext", "", core::mem::size_of::<PLJ110RenderCaps2Ext>()),
    ("PLJ110RenderCaps2Ext", "base", core::mem::offset_of!(PLJ110RenderCaps2Ext, base)),
    ("PLJ110RenderCaps2Ext", "scanout_count", core::mem::offset_of!(PLJ110RenderCaps2Ext, scanout_count)),
    ("PLJ110RenderCaps2Ext", "scanout_width", core::mem::offset_of!(PLJ110RenderCaps2Ext, scanout_width)),
    ("PLJ110RenderCaps2Ext", "scanout_height", core::mem::offset_of!(PLJ110RenderCaps2Ext, scanout_height)),
    ("PLJ110RenderCaps2Ext", "scanout_stride", core::mem::offset_of!(PLJ110RenderCaps2Ext, scanout_stride)),
    ("PLJ110RenderCaps2Ext", "scanout_bytes", core::mem::offset_of!(PLJ110RenderCaps2Ext, scanout_bytes)),
    ("PLJ110RenderCaps2Ext", "scanout_format", core::mem::offset_of!(PLJ110RenderCaps2Ext, scanout_format)),
    ("PLJ110RenderCaps2Ext", "display_hz", core::mem::offset_of!(PLJ110RenderCaps2Ext, display_hz)),
];

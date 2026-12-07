// SPDX-License-Identifier: MIT
//! Generated from schema/rpc_protocol.schema by tools/gen_schema.py. Do not edit.
#![allow(non_camel_case_types, dead_code)]

pub const X9_RENDER_RPC_PROTOCOL_ABI_MAJOR: u32 = 2;
pub const X9_RENDER_RPC_PROTOCOL_ABI_MINOR: u32 = 0;
pub const X9_RENDER_ABI_V1: u64 = 1;
pub const X9_RENDER_ABI_V2: u64 = 2;
pub const X9_RENDER_V2_MAX_STREAMS: u64 = 3;
pub const X9_RENDER_V2_MAX_RANGES: u64 = 65536;
pub const X9_RENDER_V2_MAX_DEPENDENCIES: u64 = 4096;
pub const X9_RENDER_DISPLAY_TIMELINE: u64 = 1;
pub const X9_RENDER_SCANOUT_FORMAT_BGRA8: u64 = 80;
pub const X9_RENDER_SCANOUT_MAX: u64 = 4;
pub const X9_RENDER_PRESENT_QUEUE: u64 = 8;

/// X9RenderOperationV2 (values, u32).
pub mod x9_render_operation_v2 {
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

/// X9RenderTimelineOp (values, u32).
pub mod x9_render_timeline_op {
    pub const CREATE: u32 = 1;
    pub const QUERY: u32 = 2;
    pub const WAIT: u32 = 3;
    pub const DESTROY: u32 = 4;
}

/// X9RenderGroupMode (values, u32).
pub mod x9_render_group_mode {
    pub const HELD: u32 = 0;
    pub const LEASED: u32 = 1;
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderStreamV2 {
    pub index: u32,
    pub reserved: u32,
    pub gpu_address: u64,
    pub bytes: u64,
}
const _: () = assert!(core::mem::size_of::<X9RenderStreamV2>() == 24);
const _: () = assert!(core::mem::align_of::<X9RenderStreamV2>() == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderStreamV2, index) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderStreamV2, reserved) == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderStreamV2, gpu_address) == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderStreamV2, bytes) == 16);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderSubmitPlan {
    pub abi: u32,
    pub group: u32,
    pub flags: u32,
    pub stream_count: u32,
    pub submission_id: u64,
    pub streams: [X9RenderStreamV2; 3],
    pub range_table: u64,
    pub range_count: u32,
    pub dependency_count: u32,
    pub dependency_table: u64,
    pub timeline_id: u64,
    pub timeline_value: u64,
}
const _: () = assert!(core::mem::size_of::<X9RenderSubmitPlan>() == 136);
const _: () = assert!(core::mem::align_of::<X9RenderSubmitPlan>() == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderSubmitPlan, abi) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderSubmitPlan, group) == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderSubmitPlan, flags) == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderSubmitPlan, stream_count) == 12);
const _: () = assert!(core::mem::offset_of!(X9RenderSubmitPlan, submission_id) == 16);
const _: () = assert!(core::mem::offset_of!(X9RenderSubmitPlan, streams) == 24);
const _: () = assert!(core::mem::offset_of!(X9RenderSubmitPlan, range_table) == 96);
const _: () = assert!(core::mem::offset_of!(X9RenderSubmitPlan, range_count) == 104);
const _: () = assert!(core::mem::offset_of!(X9RenderSubmitPlan, dependency_count) == 108);
const _: () = assert!(core::mem::offset_of!(X9RenderSubmitPlan, dependency_table) == 112);
const _: () = assert!(core::mem::offset_of!(X9RenderSubmitPlan, timeline_id) == 120);
const _: () = assert!(core::mem::offset_of!(X9RenderSubmitPlan, timeline_value) == 128);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderScanoutRequest {
    pub abi: u32,
    pub pixel_format: u32,
    pub width: u32,
    pub height: u32,
    pub layout: u32,
    pub flags: u32,
}
const _: () = assert!(core::mem::size_of::<X9RenderScanoutRequest>() == 24);
const _: () = assert!(core::mem::align_of::<X9RenderScanoutRequest>() == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderScanoutRequest, abi) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderScanoutRequest, pixel_format) == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderScanoutRequest, width) == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderScanoutRequest, height) == 12);
const _: () = assert!(core::mem::offset_of!(X9RenderScanoutRequest, layout) == 16);
const _: () = assert!(core::mem::offset_of!(X9RenderScanoutRequest, flags) == 20);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderScanout {
    pub abi: u32,
    pub handle: u32,
    pub stride_bytes: u32,
    pub layout: u32,
    pub bytes: u64,
    pub seed: u32,
    pub slot: u32,
}
const _: () = assert!(core::mem::size_of::<X9RenderScanout>() == 32);
const _: () = assert!(core::mem::align_of::<X9RenderScanout>() == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderScanout, abi) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderScanout, handle) == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderScanout, stride_bytes) == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderScanout, layout) == 12);
const _: () = assert!(core::mem::offset_of!(X9RenderScanout, bytes) == 16);
const _: () = assert!(core::mem::offset_of!(X9RenderScanout, seed) == 24);
const _: () = assert!(core::mem::offset_of!(X9RenderScanout, slot) == 28);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderIOSurfaceRootRequest {
    pub abi: u32,
    pub surface_id: u32,
    pub plane: u32,
    pub flags: u32,
}
const _: () = assert!(core::mem::size_of::<X9RenderIOSurfaceRootRequest>() == 16);
const _: () = assert!(core::mem::align_of::<X9RenderIOSurfaceRootRequest>() == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderIOSurfaceRootRequest, abi) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderIOSurfaceRootRequest, surface_id) == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderIOSurfaceRootRequest, plane) == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderIOSurfaceRootRequest, flags) == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderIOSurfaceRoot {
    pub abi: u32,
    pub handle: u32,
    pub seed: u32,
    pub scanout_eligible: u32,
    pub offset: u64,
    pub bytes: u64,
    pub stride_bytes: u32,
    pub shadow_required: u32,
}
const _: () = assert!(core::mem::size_of::<X9RenderIOSurfaceRoot>() == 40);
const _: () = assert!(core::mem::align_of::<X9RenderIOSurfaceRoot>() == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderIOSurfaceRoot, abi) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderIOSurfaceRoot, handle) == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderIOSurfaceRoot, seed) == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderIOSurfaceRoot, scanout_eligible) == 12);
const _: () = assert!(core::mem::offset_of!(X9RenderIOSurfaceRoot, offset) == 16);
const _: () = assert!(core::mem::offset_of!(X9RenderIOSurfaceRoot, bytes) == 24);
const _: () = assert!(core::mem::offset_of!(X9RenderIOSurfaceRoot, stride_bytes) == 32);
const _: () = assert!(core::mem::offset_of!(X9RenderIOSurfaceRoot, shadow_required) == 36);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderTimelineRequest {
    pub abi: u32,
    pub op: u32,
    pub timeline_id: u64,
    pub value: u64,
    pub timeout_ns: u64,
}
const _: () = assert!(core::mem::size_of::<X9RenderTimelineRequest>() == 32);
const _: () = assert!(core::mem::align_of::<X9RenderTimelineRequest>() == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderTimelineRequest, abi) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderTimelineRequest, op) == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderTimelineRequest, timeline_id) == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderTimelineRequest, value) == 16);
const _: () = assert!(core::mem::offset_of!(X9RenderTimelineRequest, timeout_ns) == 24);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderTimelineReply {
    pub abi: u32,
    pub status: u32,
    pub timeline_id: u64,
    pub completed_value: u64,
    pub gpu_timestamp: u64,
}
const _: () = assert!(core::mem::size_of::<X9RenderTimelineReply>() == 32);
const _: () = assert!(core::mem::align_of::<X9RenderTimelineReply>() == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderTimelineReply, abi) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderTimelineReply, status) == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderTimelineReply, timeline_id) == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderTimelineReply, completed_value) == 16);
const _: () = assert!(core::mem::offset_of!(X9RenderTimelineReply, gpu_timestamp) == 24);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderResidencyCommit {
    pub abi: u32,
    pub set_id: u32,
    pub add_count: u32,
    pub remove_count: u32,
    pub add_handles: u64,
    pub remove_handles: u64,
    pub generation: u64,
}
const _: () = assert!(core::mem::size_of::<X9RenderResidencyCommit>() == 40);
const _: () = assert!(core::mem::align_of::<X9RenderResidencyCommit>() == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderResidencyCommit, abi) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderResidencyCommit, set_id) == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderResidencyCommit, add_count) == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderResidencyCommit, remove_count) == 12);
const _: () = assert!(core::mem::offset_of!(X9RenderResidencyCommit, add_handles) == 16);
const _: () = assert!(core::mem::offset_of!(X9RenderResidencyCommit, remove_handles) == 24);
const _: () = assert!(core::mem::offset_of!(X9RenderResidencyCommit, generation) == 32);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderCaps2 {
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
const _: () = assert!(core::mem::size_of::<X9RenderCaps2>() == 64);
const _: () = assert!(core::mem::align_of::<X9RenderCaps2>() == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, abi) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, bytes) == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, csg_slots) == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, streams_per_group) == 12);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, tiler_features) == 16);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, afbc_features) == 20);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, afbc_scanout) == 24);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, group_mode) == 28);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, tiler_heap_global_limit) == 32);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, tiler_chunk_bytes) == 40);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, timeline_count) == 48);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, residency_sets) == 52);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, max_ranges) == 56);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2, max_dependencies) == 60);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderPresentRequest {
    pub abi: u32,
    pub scanout: u32,
    pub submission_id: u64,
    pub present_id: u64,
    pub target_time_ns: u64,
    pub min_duration_ns: u64,
    pub flags: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<X9RenderPresentRequest>() == 48);
const _: () = assert!(core::mem::align_of::<X9RenderPresentRequest>() == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentRequest, abi) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentRequest, scanout) == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentRequest, submission_id) == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentRequest, present_id) == 16);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentRequest, target_time_ns) == 24);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentRequest, min_duration_ns) == 32);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentRequest, flags) == 40);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentRequest, reserved) == 44);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderPresentReply {
    pub abi: u32,
    pub shown_scanout: u32,
    pub display_fence: u64,
    pub bound_submission: u64,
    pub queued: u64,
    pub flipped: u64,
    pub dropped: u64,
    pub superseded: u64,
}
const _: () = assert!(core::mem::size_of::<X9RenderPresentReply>() == 56);
const _: () = assert!(core::mem::align_of::<X9RenderPresentReply>() == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentReply, abi) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentReply, shown_scanout) == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentReply, display_fence) == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentReply, bound_submission) == 16);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentReply, queued) == 24);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentReply, flipped) == 32);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentReply, dropped) == 40);
const _: () = assert!(core::mem::offset_of!(X9RenderPresentReply, superseded) == 48);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderScanoutRelease {
    pub abi: u32,
    pub handle: u32,
}
const _: () = assert!(core::mem::size_of::<X9RenderScanoutRelease>() == 8);
const _: () = assert!(core::mem::align_of::<X9RenderScanoutRelease>() == 4);
const _: () = assert!(core::mem::offset_of!(X9RenderScanoutRelease, abi) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderScanoutRelease, handle) == 4);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9RenderCaps2Ext {
    pub base: X9RenderCaps2,
    pub scanout_count: u32,
    pub scanout_width: u32,
    pub scanout_height: u32,
    pub scanout_stride: u32,
    pub scanout_bytes: u64,
    pub scanout_format: u32,
    pub display_hz: u32,
}
const _: () = assert!(core::mem::size_of::<X9RenderCaps2Ext>() == 96);
const _: () = assert!(core::mem::align_of::<X9RenderCaps2Ext>() == 8);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2Ext, base) == 0);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2Ext, scanout_count) == 64);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2Ext, scanout_width) == 68);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2Ext, scanout_height) == 72);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2Ext, scanout_stride) == 76);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2Ext, scanout_bytes) == 80);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2Ext, scanout_format) == 88);
const _: () = assert!(core::mem::offset_of!(X9RenderCaps2Ext, display_hz) == 92);

/// (struct, field, offset) rows for tools/gen_schema.py --verify.
pub const RPC_PROTOCOL_LAYOUT: &[(&str, &str, usize)] = &[
    ("X9RenderStreamV2", "", core::mem::size_of::<X9RenderStreamV2>()),
    ("X9RenderStreamV2", "index", core::mem::offset_of!(X9RenderStreamV2, index)),
    ("X9RenderStreamV2", "reserved", core::mem::offset_of!(X9RenderStreamV2, reserved)),
    ("X9RenderStreamV2", "gpu_address", core::mem::offset_of!(X9RenderStreamV2, gpu_address)),
    ("X9RenderStreamV2", "bytes", core::mem::offset_of!(X9RenderStreamV2, bytes)),
    ("X9RenderSubmitPlan", "", core::mem::size_of::<X9RenderSubmitPlan>()),
    ("X9RenderSubmitPlan", "abi", core::mem::offset_of!(X9RenderSubmitPlan, abi)),
    ("X9RenderSubmitPlan", "group", core::mem::offset_of!(X9RenderSubmitPlan, group)),
    ("X9RenderSubmitPlan", "flags", core::mem::offset_of!(X9RenderSubmitPlan, flags)),
    ("X9RenderSubmitPlan", "stream_count", core::mem::offset_of!(X9RenderSubmitPlan, stream_count)),
    ("X9RenderSubmitPlan", "submission_id", core::mem::offset_of!(X9RenderSubmitPlan, submission_id)),
    ("X9RenderSubmitPlan", "streams", core::mem::offset_of!(X9RenderSubmitPlan, streams)),
    ("X9RenderSubmitPlan", "range_table", core::mem::offset_of!(X9RenderSubmitPlan, range_table)),
    ("X9RenderSubmitPlan", "range_count", core::mem::offset_of!(X9RenderSubmitPlan, range_count)),
    ("X9RenderSubmitPlan", "dependency_count", core::mem::offset_of!(X9RenderSubmitPlan, dependency_count)),
    ("X9RenderSubmitPlan", "dependency_table", core::mem::offset_of!(X9RenderSubmitPlan, dependency_table)),
    ("X9RenderSubmitPlan", "timeline_id", core::mem::offset_of!(X9RenderSubmitPlan, timeline_id)),
    ("X9RenderSubmitPlan", "timeline_value", core::mem::offset_of!(X9RenderSubmitPlan, timeline_value)),
    ("X9RenderScanoutRequest", "", core::mem::size_of::<X9RenderScanoutRequest>()),
    ("X9RenderScanoutRequest", "abi", core::mem::offset_of!(X9RenderScanoutRequest, abi)),
    ("X9RenderScanoutRequest", "pixel_format", core::mem::offset_of!(X9RenderScanoutRequest, pixel_format)),
    ("X9RenderScanoutRequest", "width", core::mem::offset_of!(X9RenderScanoutRequest, width)),
    ("X9RenderScanoutRequest", "height", core::mem::offset_of!(X9RenderScanoutRequest, height)),
    ("X9RenderScanoutRequest", "layout", core::mem::offset_of!(X9RenderScanoutRequest, layout)),
    ("X9RenderScanoutRequest", "flags", core::mem::offset_of!(X9RenderScanoutRequest, flags)),
    ("X9RenderScanout", "", core::mem::size_of::<X9RenderScanout>()),
    ("X9RenderScanout", "abi", core::mem::offset_of!(X9RenderScanout, abi)),
    ("X9RenderScanout", "handle", core::mem::offset_of!(X9RenderScanout, handle)),
    ("X9RenderScanout", "stride_bytes", core::mem::offset_of!(X9RenderScanout, stride_bytes)),
    ("X9RenderScanout", "layout", core::mem::offset_of!(X9RenderScanout, layout)),
    ("X9RenderScanout", "bytes", core::mem::offset_of!(X9RenderScanout, bytes)),
    ("X9RenderScanout", "seed", core::mem::offset_of!(X9RenderScanout, seed)),
    ("X9RenderScanout", "slot", core::mem::offset_of!(X9RenderScanout, slot)),
    ("X9RenderIOSurfaceRootRequest", "", core::mem::size_of::<X9RenderIOSurfaceRootRequest>()),
    ("X9RenderIOSurfaceRootRequest", "abi", core::mem::offset_of!(X9RenderIOSurfaceRootRequest, abi)),
    ("X9RenderIOSurfaceRootRequest", "surface_id", core::mem::offset_of!(X9RenderIOSurfaceRootRequest, surface_id)),
    ("X9RenderIOSurfaceRootRequest", "plane", core::mem::offset_of!(X9RenderIOSurfaceRootRequest, plane)),
    ("X9RenderIOSurfaceRootRequest", "flags", core::mem::offset_of!(X9RenderIOSurfaceRootRequest, flags)),
    ("X9RenderIOSurfaceRoot", "", core::mem::size_of::<X9RenderIOSurfaceRoot>()),
    ("X9RenderIOSurfaceRoot", "abi", core::mem::offset_of!(X9RenderIOSurfaceRoot, abi)),
    ("X9RenderIOSurfaceRoot", "handle", core::mem::offset_of!(X9RenderIOSurfaceRoot, handle)),
    ("X9RenderIOSurfaceRoot", "seed", core::mem::offset_of!(X9RenderIOSurfaceRoot, seed)),
    ("X9RenderIOSurfaceRoot", "scanout_eligible", core::mem::offset_of!(X9RenderIOSurfaceRoot, scanout_eligible)),
    ("X9RenderIOSurfaceRoot", "offset", core::mem::offset_of!(X9RenderIOSurfaceRoot, offset)),
    ("X9RenderIOSurfaceRoot", "bytes", core::mem::offset_of!(X9RenderIOSurfaceRoot, bytes)),
    ("X9RenderIOSurfaceRoot", "stride_bytes", core::mem::offset_of!(X9RenderIOSurfaceRoot, stride_bytes)),
    ("X9RenderIOSurfaceRoot", "shadow_required", core::mem::offset_of!(X9RenderIOSurfaceRoot, shadow_required)),
    ("X9RenderTimelineRequest", "", core::mem::size_of::<X9RenderTimelineRequest>()),
    ("X9RenderTimelineRequest", "abi", core::mem::offset_of!(X9RenderTimelineRequest, abi)),
    ("X9RenderTimelineRequest", "op", core::mem::offset_of!(X9RenderTimelineRequest, op)),
    ("X9RenderTimelineRequest", "timeline_id", core::mem::offset_of!(X9RenderTimelineRequest, timeline_id)),
    ("X9RenderTimelineRequest", "value", core::mem::offset_of!(X9RenderTimelineRequest, value)),
    ("X9RenderTimelineRequest", "timeout_ns", core::mem::offset_of!(X9RenderTimelineRequest, timeout_ns)),
    ("X9RenderTimelineReply", "", core::mem::size_of::<X9RenderTimelineReply>()),
    ("X9RenderTimelineReply", "abi", core::mem::offset_of!(X9RenderTimelineReply, abi)),
    ("X9RenderTimelineReply", "status", core::mem::offset_of!(X9RenderTimelineReply, status)),
    ("X9RenderTimelineReply", "timeline_id", core::mem::offset_of!(X9RenderTimelineReply, timeline_id)),
    ("X9RenderTimelineReply", "completed_value", core::mem::offset_of!(X9RenderTimelineReply, completed_value)),
    ("X9RenderTimelineReply", "gpu_timestamp", core::mem::offset_of!(X9RenderTimelineReply, gpu_timestamp)),
    ("X9RenderResidencyCommit", "", core::mem::size_of::<X9RenderResidencyCommit>()),
    ("X9RenderResidencyCommit", "abi", core::mem::offset_of!(X9RenderResidencyCommit, abi)),
    ("X9RenderResidencyCommit", "set_id", core::mem::offset_of!(X9RenderResidencyCommit, set_id)),
    ("X9RenderResidencyCommit", "add_count", core::mem::offset_of!(X9RenderResidencyCommit, add_count)),
    ("X9RenderResidencyCommit", "remove_count", core::mem::offset_of!(X9RenderResidencyCommit, remove_count)),
    ("X9RenderResidencyCommit", "add_handles", core::mem::offset_of!(X9RenderResidencyCommit, add_handles)),
    ("X9RenderResidencyCommit", "remove_handles", core::mem::offset_of!(X9RenderResidencyCommit, remove_handles)),
    ("X9RenderResidencyCommit", "generation", core::mem::offset_of!(X9RenderResidencyCommit, generation)),
    ("X9RenderCaps2", "", core::mem::size_of::<X9RenderCaps2>()),
    ("X9RenderCaps2", "abi", core::mem::offset_of!(X9RenderCaps2, abi)),
    ("X9RenderCaps2", "bytes", core::mem::offset_of!(X9RenderCaps2, bytes)),
    ("X9RenderCaps2", "csg_slots", core::mem::offset_of!(X9RenderCaps2, csg_slots)),
    ("X9RenderCaps2", "streams_per_group", core::mem::offset_of!(X9RenderCaps2, streams_per_group)),
    ("X9RenderCaps2", "tiler_features", core::mem::offset_of!(X9RenderCaps2, tiler_features)),
    ("X9RenderCaps2", "afbc_features", core::mem::offset_of!(X9RenderCaps2, afbc_features)),
    ("X9RenderCaps2", "afbc_scanout", core::mem::offset_of!(X9RenderCaps2, afbc_scanout)),
    ("X9RenderCaps2", "group_mode", core::mem::offset_of!(X9RenderCaps2, group_mode)),
    ("X9RenderCaps2", "tiler_heap_global_limit", core::mem::offset_of!(X9RenderCaps2, tiler_heap_global_limit)),
    ("X9RenderCaps2", "tiler_chunk_bytes", core::mem::offset_of!(X9RenderCaps2, tiler_chunk_bytes)),
    ("X9RenderCaps2", "timeline_count", core::mem::offset_of!(X9RenderCaps2, timeline_count)),
    ("X9RenderCaps2", "residency_sets", core::mem::offset_of!(X9RenderCaps2, residency_sets)),
    ("X9RenderCaps2", "max_ranges", core::mem::offset_of!(X9RenderCaps2, max_ranges)),
    ("X9RenderCaps2", "max_dependencies", core::mem::offset_of!(X9RenderCaps2, max_dependencies)),
    ("X9RenderPresentRequest", "", core::mem::size_of::<X9RenderPresentRequest>()),
    ("X9RenderPresentRequest", "abi", core::mem::offset_of!(X9RenderPresentRequest, abi)),
    ("X9RenderPresentRequest", "scanout", core::mem::offset_of!(X9RenderPresentRequest, scanout)),
    ("X9RenderPresentRequest", "submission_id", core::mem::offset_of!(X9RenderPresentRequest, submission_id)),
    ("X9RenderPresentRequest", "present_id", core::mem::offset_of!(X9RenderPresentRequest, present_id)),
    ("X9RenderPresentRequest", "target_time_ns", core::mem::offset_of!(X9RenderPresentRequest, target_time_ns)),
    ("X9RenderPresentRequest", "min_duration_ns", core::mem::offset_of!(X9RenderPresentRequest, min_duration_ns)),
    ("X9RenderPresentRequest", "flags", core::mem::offset_of!(X9RenderPresentRequest, flags)),
    ("X9RenderPresentRequest", "reserved", core::mem::offset_of!(X9RenderPresentRequest, reserved)),
    ("X9RenderPresentReply", "", core::mem::size_of::<X9RenderPresentReply>()),
    ("X9RenderPresentReply", "abi", core::mem::offset_of!(X9RenderPresentReply, abi)),
    ("X9RenderPresentReply", "shown_scanout", core::mem::offset_of!(X9RenderPresentReply, shown_scanout)),
    ("X9RenderPresentReply", "display_fence", core::mem::offset_of!(X9RenderPresentReply, display_fence)),
    ("X9RenderPresentReply", "bound_submission", core::mem::offset_of!(X9RenderPresentReply, bound_submission)),
    ("X9RenderPresentReply", "queued", core::mem::offset_of!(X9RenderPresentReply, queued)),
    ("X9RenderPresentReply", "flipped", core::mem::offset_of!(X9RenderPresentReply, flipped)),
    ("X9RenderPresentReply", "dropped", core::mem::offset_of!(X9RenderPresentReply, dropped)),
    ("X9RenderPresentReply", "superseded", core::mem::offset_of!(X9RenderPresentReply, superseded)),
    ("X9RenderScanoutRelease", "", core::mem::size_of::<X9RenderScanoutRelease>()),
    ("X9RenderScanoutRelease", "abi", core::mem::offset_of!(X9RenderScanoutRelease, abi)),
    ("X9RenderScanoutRelease", "handle", core::mem::offset_of!(X9RenderScanoutRelease, handle)),
    ("X9RenderCaps2Ext", "", core::mem::size_of::<X9RenderCaps2Ext>()),
    ("X9RenderCaps2Ext", "base", core::mem::offset_of!(X9RenderCaps2Ext, base)),
    ("X9RenderCaps2Ext", "scanout_count", core::mem::offset_of!(X9RenderCaps2Ext, scanout_count)),
    ("X9RenderCaps2Ext", "scanout_width", core::mem::offset_of!(X9RenderCaps2Ext, scanout_width)),
    ("X9RenderCaps2Ext", "scanout_height", core::mem::offset_of!(X9RenderCaps2Ext, scanout_height)),
    ("X9RenderCaps2Ext", "scanout_stride", core::mem::offset_of!(X9RenderCaps2Ext, scanout_stride)),
    ("X9RenderCaps2Ext", "scanout_bytes", core::mem::offset_of!(X9RenderCaps2Ext, scanout_bytes)),
    ("X9RenderCaps2Ext", "scanout_format", core::mem::offset_of!(X9RenderCaps2Ext, scanout_format)),
    ("X9RenderCaps2Ext", "display_hz", core::mem::offset_of!(X9RenderCaps2Ext, display_hz)),
];

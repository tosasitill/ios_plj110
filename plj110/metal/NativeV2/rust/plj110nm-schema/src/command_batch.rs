// SPDX-License-Identifier: MIT
//! Generated from schema/command_batch.schema by tools/gen_schema.py. Do not edit.
#![allow(non_camel_case_types, dead_code)]
use crate::resource_contract::*;
use crate::fence_contract::*;

pub const PLJ110NM_COMMAND_BATCH_ABI_MAJOR: u32 = 0;
pub const PLJ110NM_COMMAND_BATCH_ABI_MINOR: u32 = 2;
pub const PLJ110NM_BATCH_MAGIC: u64 = 0x58394342;
pub const PLJ110NM_BATCH_MAX_BYTES: u64 = 67108864;
pub const PLJ110NM_BATCH_MAX_COMMANDS: u64 = 65536;
pub const PLJ110NM_BATCH_MAX_RESOURCES: u64 = 16384;
pub const PLJ110NM_BATCH_MAX_RANGES: u64 = 65536;
pub const PLJ110NM_BATCH_MAX_DEPENDENCIES: u64 = 4096;

/// PLJ110NmOpcode (values, u16).
pub mod plj110nm_opcode {
    pub const NOP: u16 = 0;
    pub const BEGIN_RENDER_PASS: u16 = 1;
    pub const END_RENDER_PASS: u16 = 2;
    pub const BEGIN_COMPUTE_PASS: u16 = 3;
    pub const END_COMPUTE_PASS: u16 = 4;
    pub const BEGIN_BLIT_PASS: u16 = 5;
    pub const END_BLIT_PASS: u16 = 6;
    pub const BIND_COMPUTE_PIPELINE: u16 = 10;
    pub const DISPATCH: u16 = 11;
    pub const DISPATCH_INDIRECT: u16 = 12;
    pub const BLIT_FILL_BUFFER: u16 = 20;
    pub const BLIT_COPY_BUFFER: u16 = 21;
    pub const BLIT_COPY_BUFFER_TO_TEXTURE: u16 = 22;
    pub const BLIT_COPY_TEXTURE_TO_BUFFER: u16 = 23;
    pub const BLIT_COPY_TEXTURE: u16 = 24;
    pub const BLIT_GENERATE_MIPMAPS: u16 = 26;
    pub const BARRIER: u16 = 30;
    pub const WRITE_TIMESTAMP: u16 = 31;
    pub const WAIT_FENCE: u16 = 32;
    pub const SIGNAL_FENCE: u16 = 33;
    pub const USE_RESOURCE: u16 = 34;
    pub const DRAW: u16 = 40;
    pub const DRAW_INDEXED: u16 = 41;
    pub const BIND_RENDER_PIPELINE: u16 = 42;
    pub const SET_VIEWPORT_SCISSOR: u16 = 43;
    pub const SET_VERTEX_BUFFERS: u16 = 44;
    pub const SET_DEPTH_STENCIL_STATE: u16 = 45;
    pub const SET_BLEND_COLOR: u16 = 46;
    pub const SET_BINDINGS: u16 = 47;
    pub const SET_RASTER: u16 = 48;
    pub const SET_THREADGROUP_MEMORY: u16 = 49;
    pub const SET_STAGE_IN_REGION: u16 = 50;
    pub const DRAW_INDIRECT: u16 = 52;
    pub const DRAW_INDEXED_INDIRECT: u16 = 53;
    pub const SET_DEPTH_BIAS: u16 = 54;
    pub const SET_VISIBILITY_RESULT: u16 = 55;
    pub const SET_SAMPLE_MASK: u16 = 56;
    pub const PRESENT_DRAWABLE: u16 = 60;
    pub const DISPATCH_TILE: u16 = 13;
}

/// PLJ110NmBatchFlags (bitflags, u32).
pub mod plj110nm_batch_flags {
    pub const HAS_PRESENT: u32 = 1;
    pub const NEEDS_TILER: u32 = 2;
    pub const NEEDS_FRAGMENT: u32 = 4;
    pub const NEEDS_COMPUTE: u32 = 8;
}

/// PLJ110NmBindKind (values, u32).
pub mod plj110nm_bind_kind {
    pub const BUFFER: u32 = 1;
    pub const BYTES: u32 = 2;
    pub const TEXTURE: u32 = 3;
    pub const SAMPLER: u32 = 4;
    pub const BUFFER_OFFSET: u32 = 5;
}

/// PLJ110NmViewportScissorFlags (bitflags, u32).
pub mod plj110nm_viewport_scissor_flags {
    pub const VIEWPORT_VALID: u32 = 1;
    pub const SCISSOR_VALID: u32 = 2;
}

/// PLJ110NmRenderPassFlags (bitflags, u32).
pub mod plj110nm_render_pass_flags {
    pub const DEFAULT_RASTER_SIZE: u32 = 1;
}

/// PLJ110NmBindStage (bitflags, u32).
pub mod plj110nm_bind_stage {
    pub const VERTEX: u32 = 1;
    pub const FRAGMENT: u32 = 2;
    pub const COMPUTE: u32 = 4;
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmBatchHeader {
    pub magic: u32,
    pub abi_major: u16,
    pub abi_minor: u16,
    pub total_bytes: u32,
    pub checksum: u32,
    pub batch_id: u64,
    pub address_space_generation: u64,
    pub command_offset: u32,
    pub command_count: u32,
    pub resource_offset: u32,
    pub resource_count: u32,
    pub range_offset: u32,
    pub range_count: u32,
    pub dependency_offset: u32,
    pub dependency_count: u32,
    pub payload_offset: u32,
    pub payload_bytes: u32,
    pub queue_id: u32,
    pub flags: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmBatchHeader>() == 80);
const _: () = assert!(core::mem::align_of::<PLJ110NmBatchHeader>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, magic) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, abi_major) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, abi_minor) == 6);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, total_bytes) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, checksum) == 12);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, batch_id) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, address_space_generation) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, command_offset) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, command_count) == 36);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, resource_offset) == 40);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, resource_count) == 44);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, range_offset) == 48);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, range_count) == 52);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, dependency_offset) == 56);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, dependency_count) == 60);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, payload_offset) == 64);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, payload_bytes) == 68);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, queue_id) == 72);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBatchHeader, flags) == 76);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmCommand {
    pub opcode: u16,
    pub flags: u16,
    pub payload_offset: u32,
    pub payload_bytes: u32,
    pub pass_id: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmCommand>() == 16);
const _: () = assert!(core::mem::align_of::<PLJ110NmCommand>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCommand, opcode) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCommand, flags) == 2);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCommand, payload_offset) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCommand, payload_bytes) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCommand, pass_id) == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmBarrierPayload {
    pub before_stages: u32,
    pub after_stages: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmBarrierPayload>() == 8);
const _: () = assert!(core::mem::align_of::<PLJ110NmBarrierPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBarrierPayload, before_stages) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBarrierPayload, after_stages) == 4);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmFencePayload {
    pub dependency: PLJ110NmFenceDependency,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmFencePayload>() == 32);
const _: () = assert!(core::mem::align_of::<PLJ110NmFencePayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFencePayload, dependency) == 0);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmUseResourcePayload {
    pub resource: PLJ110NmResourceToken,
    pub access: u32,
    pub stages: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmUseResourcePayload>() == 24);
const _: () = assert!(core::mem::align_of::<PLJ110NmUseResourcePayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmUseResourcePayload, resource) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmUseResourcePayload, access) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmUseResourcePayload, stages) == 20);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmFillBufferPayload {
    pub dst: PLJ110NmResourceToken,
    pub offset: u64,
    pub bytes: u64,
    pub value: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmFillBufferPayload>() == 40);
const _: () = assert!(core::mem::align_of::<PLJ110NmFillBufferPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFillBufferPayload, dst) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFillBufferPayload, offset) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFillBufferPayload, bytes) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFillBufferPayload, value) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110NmFillBufferPayload, reserved) == 36);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmCopyBufferPayload {
    pub src: PLJ110NmResourceToken,
    pub dst: PLJ110NmResourceToken,
    pub src_offset: u64,
    pub dst_offset: u64,
    pub bytes: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmCopyBufferPayload>() == 56);
const _: () = assert!(core::mem::align_of::<PLJ110NmCopyBufferPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferPayload, src) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferPayload, dst) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferPayload, src_offset) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferPayload, dst_offset) == 40);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferPayload, bytes) == 48);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmTimestampPayload {
    pub dst: PLJ110NmResourceToken,
    pub offset: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmTimestampPayload>() == 24);
const _: () = assert!(core::mem::align_of::<PLJ110NmTimestampPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmTimestampPayload, dst) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmTimestampPayload, offset) == 16);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmBindPipelinePayload {
    pub pipeline: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmBindPipelinePayload>() == 8);
const _: () = assert!(core::mem::align_of::<PLJ110NmBindPipelinePayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBindPipelinePayload, pipeline) == 0);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmDispatchPayload {
    pub groups: [u32; 3],
    pub group_size: [u32; 3],
    pub grid: [u32; 3],
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmDispatchPayload>() == 40);
const _: () = assert!(core::mem::align_of::<PLJ110NmDispatchPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchPayload, groups) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchPayload, group_size) == 12);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchPayload, grid) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchPayload, reserved) == 36);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmDispatchTilePayload {
    pub pipeline: u64,
    pub groups: [u32; 3],
    pub group_size: [u32; 3],
    pub reserved: u32,
    pub reserved2: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmDispatchTilePayload>() == 40);
const _: () = assert!(core::mem::align_of::<PLJ110NmDispatchTilePayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchTilePayload, pipeline) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchTilePayload, groups) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchTilePayload, group_size) == 20);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchTilePayload, reserved) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchTilePayload, reserved2) == 36);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmDispatchIndirectPayload {
    pub buffer: PLJ110NmResourceToken,
    pub offset: u64,
    pub group_size: [u32; 3],
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmDispatchIndirectPayload>() == 40);
const _: () = assert!(core::mem::align_of::<PLJ110NmDispatchIndirectPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchIndirectPayload, buffer) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchIndirectPayload, offset) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchIndirectPayload, group_size) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDispatchIndirectPayload, reserved) == 36);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmCopyBufferTexturePayload {
    pub buffer: PLJ110NmResourceToken,
    pub buffer_offset: u64,
    pub bytes_per_row: u64,
    pub bytes_per_image: u64,
    pub texture: u64,
    pub level: u32,
    pub slice: u32,
    pub origin: [u32; 3],
    pub size: [u32; 3],
    pub options: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmCopyBufferTexturePayload>() == 88);
const _: () = assert!(core::mem::align_of::<PLJ110NmCopyBufferTexturePayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, buffer) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, buffer_offset) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, bytes_per_row) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, bytes_per_image) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, texture) == 40);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, level) == 48);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, slice) == 52);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, origin) == 56);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, size) == 68);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, options) == 80);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, reserved) == 84);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmCopyTexturePayload {
    pub src: u64,
    pub dst: u64,
    pub src_level: u32,
    pub src_slice: u32,
    pub dst_level: u32,
    pub dst_slice: u32,
    pub src_origin: [u32; 3],
    pub dst_origin: [u32; 3],
    pub size: [u32; 3],
    pub slice_count: u32,
    pub level_count: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmCopyTexturePayload>() == 80);
const _: () = assert!(core::mem::align_of::<PLJ110NmCopyTexturePayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyTexturePayload, src) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyTexturePayload, dst) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyTexturePayload, src_level) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyTexturePayload, src_slice) == 20);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyTexturePayload, dst_level) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyTexturePayload, dst_slice) == 28);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyTexturePayload, src_origin) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyTexturePayload, dst_origin) == 44);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyTexturePayload, size) == 56);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyTexturePayload, slice_count) == 68);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyTexturePayload, level_count) == 72);
const _: () = assert!(core::mem::offset_of!(PLJ110NmCopyTexturePayload, reserved) == 76);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmMipmapPayload {
    pub texture: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmMipmapPayload>() == 8);
const _: () = assert!(core::mem::align_of::<PLJ110NmMipmapPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmMipmapPayload, texture) == 0);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmDrawPayload {
    pub primitive: u32,
    pub vertex_start: u32,
    pub vertex_count: u32,
    pub instance_count: u32,
    pub base_instance: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmDrawPayload>() == 24);
const _: () = assert!(core::mem::align_of::<PLJ110NmDrawPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawPayload, primitive) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawPayload, vertex_start) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawPayload, vertex_count) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawPayload, instance_count) == 12);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawPayload, base_instance) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawPayload, reserved) == 20);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmDrawIndexedPayload {
    pub primitive: u32,
    pub index_type: u32,
    pub index_buffer: PLJ110NmResourceToken,
    pub index_offset: u64,
    pub index_count: u32,
    pub instance_count: u32,
    pub base_vertex: i32,
    pub base_instance: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmDrawIndexedPayload>() == 48);
const _: () = assert!(core::mem::align_of::<PLJ110NmDrawIndexedPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedPayload, primitive) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedPayload, index_type) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedPayload, index_buffer) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedPayload, index_offset) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedPayload, index_count) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedPayload, instance_count) == 36);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedPayload, base_vertex) == 40);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedPayload, base_instance) == 44);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmDrawIndirectPayload {
    pub primitive: u32,
    pub reserved: u32,
    pub indirect: PLJ110NmResourceToken,
    pub indirect_offset: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmDrawIndirectPayload>() == 32);
const _: () = assert!(core::mem::align_of::<PLJ110NmDrawIndirectPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndirectPayload, primitive) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndirectPayload, reserved) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndirectPayload, indirect) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndirectPayload, indirect_offset) == 24);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmDrawIndexedIndirectPayload {
    pub primitive: u32,
    pub index_type: u32,
    pub index_buffer: PLJ110NmResourceToken,
    pub index_offset: u64,
    pub indirect: PLJ110NmResourceToken,
    pub indirect_offset: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmDrawIndexedIndirectPayload>() == 56);
const _: () = assert!(core::mem::align_of::<PLJ110NmDrawIndexedIndirectPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedIndirectPayload, primitive) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedIndirectPayload, index_type) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedIndirectPayload, index_buffer) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedIndirectPayload, index_offset) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedIndirectPayload, indirect) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDrawIndexedIndirectPayload, indirect_offset) == 48);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct PLJ110NmViewportScissorPayload {
    pub viewport: [f32; 6],
    pub scissor: [u32; 4],
    pub flags: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmViewportScissorPayload>() == 48);
const _: () = assert!(core::mem::align_of::<PLJ110NmViewportScissorPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmViewportScissorPayload, viewport) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmViewportScissorPayload, scissor) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmViewportScissorPayload, flags) == 40);
const _: () = assert!(core::mem::offset_of!(PLJ110NmViewportScissorPayload, reserved) == 44);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmDepthStencilPayload {
    pub state: u64,
    pub front_ref: u32,
    pub back_ref: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmDepthStencilPayload>() == 16);
const _: () = assert!(core::mem::align_of::<PLJ110NmDepthStencilPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDepthStencilPayload, state) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDepthStencilPayload, front_ref) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDepthStencilPayload, back_ref) == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct PLJ110NmBlendColorPayload {
    pub rgba: [f32; 4],
}
const _: () = assert!(core::mem::size_of::<PLJ110NmBlendColorPayload>() == 16);
const _: () = assert!(core::mem::align_of::<PLJ110NmBlendColorPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBlendColorPayload, rgba) == 0);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmSampleMaskPayload {
    pub mask: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmSampleMaskPayload>() == 4);
const _: () = assert!(core::mem::align_of::<PLJ110NmSampleMaskPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmSampleMaskPayload, mask) == 0);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct PLJ110NmBindPayload {
    pub stage: u32,
    pub kind: u32,
    pub index: u32,
    pub tail_bytes: u32,
    pub resource: PLJ110NmResourceToken,
    pub handle: u64,
    pub offset: u64,
    pub length: u64,
    pub lod_min: f32,
    pub lod_max: f32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmBindPayload>() == 64);
const _: () = assert!(core::mem::align_of::<PLJ110NmBindPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBindPayload, stage) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBindPayload, kind) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBindPayload, index) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBindPayload, tail_bytes) == 12);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBindPayload, resource) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBindPayload, handle) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBindPayload, offset) == 40);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBindPayload, length) == 48);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBindPayload, lod_min) == 56);
const _: () = assert!(core::mem::offset_of!(PLJ110NmBindPayload, lod_max) == 60);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmRasterPayload {
    pub cull_mode: u32,
    pub front_winding: u32,
    pub fill_mode: u32,
    pub depth_clip_mode: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmRasterPayload>() == 16);
const _: () = assert!(core::mem::align_of::<PLJ110NmRasterPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRasterPayload, cull_mode) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRasterPayload, front_winding) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRasterPayload, fill_mode) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRasterPayload, depth_clip_mode) == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct PLJ110NmDepthBiasPayload {
    pub bias: f32,
    pub slope: f32,
    pub clamp: f32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmDepthBiasPayload>() == 16);
const _: () = assert!(core::mem::align_of::<PLJ110NmDepthBiasPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDepthBiasPayload, bias) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDepthBiasPayload, slope) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDepthBiasPayload, clamp) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmDepthBiasPayload, reserved) == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmVisibilityPayload {
    pub mode: u32,
    pub reserved: u32,
    pub offset: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmVisibilityPayload>() == 16);
const _: () = assert!(core::mem::align_of::<PLJ110NmVisibilityPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmVisibilityPayload, mode) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmVisibilityPayload, reserved) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmVisibilityPayload, offset) == 8);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmThreadgroupMemoryPayload {
    pub index: u32,
    pub bytes: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmThreadgroupMemoryPayload>() == 8);
const _: () = assert!(core::mem::align_of::<PLJ110NmThreadgroupMemoryPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmThreadgroupMemoryPayload, index) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmThreadgroupMemoryPayload, bytes) == 4);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct PLJ110NmAttachment {
    pub view: u64,
    pub resolve_view: u64,
    pub level: u32,
    pub slice: u32,
    pub depth_plane: u32,
    pub resolve_level: u32,
    pub resolve_slice: u32,
    pub resolve_depth_plane: u32,
    pub load_action: u32,
    pub store_action: u32,
    pub clear: [f64; 4],
}
const _: () = assert!(core::mem::size_of::<PLJ110NmAttachment>() == 80);
const _: () = assert!(core::mem::align_of::<PLJ110NmAttachment>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmAttachment, view) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmAttachment, resolve_view) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmAttachment, level) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmAttachment, slice) == 20);
const _: () = assert!(core::mem::offset_of!(PLJ110NmAttachment, depth_plane) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmAttachment, resolve_level) == 28);
const _: () = assert!(core::mem::offset_of!(PLJ110NmAttachment, resolve_slice) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110NmAttachment, resolve_depth_plane) == 36);
const _: () = assert!(core::mem::offset_of!(PLJ110NmAttachment, load_action) == 40);
const _: () = assert!(core::mem::offset_of!(PLJ110NmAttachment, store_action) == 44);
const _: () = assert!(core::mem::offset_of!(PLJ110NmAttachment, clear) == 48);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct PLJ110NmRenderPassPayload {
    pub width: u32,
    pub height: u32,
    pub layers: u32,
    pub sample_count: u32,
    pub color: [PLJ110NmAttachment; 8],
    pub depth: PLJ110NmAttachment,
    pub stencil: PLJ110NmAttachment,
    pub visibility_buffer: PLJ110NmResourceToken,
    pub color_count: u32,
    pub flags: u32,
    pub tile_width: u32,
    pub tile_height: u32,
    pub reserved: [u32; 2],
}
const _: () = assert!(core::mem::size_of::<PLJ110NmRenderPassPayload>() == 856);
const _: () = assert!(core::mem::align_of::<PLJ110NmRenderPassPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, width) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, height) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, layers) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, sample_count) == 12);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, color) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, depth) == 656);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, stencil) == 736);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, visibility_buffer) == 816);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, color_count) == 832);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, flags) == 836);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, tile_width) == 840);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, tile_height) == 844);
const _: () = assert!(core::mem::offset_of!(PLJ110NmRenderPassPayload, reserved) == 848);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmPresentPayload {
    pub scanout: u64,
    pub source: PLJ110NmResourceToken,
    pub source_view: u64,
    pub present_id: u64,
    pub target_time_ns: u64,
    pub min_duration_ns: u64,
    pub flags: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmPresentPayload>() == 64);
const _: () = assert!(core::mem::align_of::<PLJ110NmPresentPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmPresentPayload, scanout) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmPresentPayload, source) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmPresentPayload, source_view) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmPresentPayload, present_id) == 32);
const _: () = assert!(core::mem::offset_of!(PLJ110NmPresentPayload, target_time_ns) == 40);
const _: () = assert!(core::mem::offset_of!(PLJ110NmPresentPayload, min_duration_ns) == 48);
const _: () = assert!(core::mem::offset_of!(PLJ110NmPresentPayload, flags) == 56);
const _: () = assert!(core::mem::offset_of!(PLJ110NmPresentPayload, reserved) == 60);

/// (struct, field, offset) rows for tools/gen_schema.py --verify.
pub const COMMAND_BATCH_LAYOUT: &[(&str, &str, usize)] = &[
    ("PLJ110NmBatchHeader", "", core::mem::size_of::<PLJ110NmBatchHeader>()),
    ("PLJ110NmBatchHeader", "magic", core::mem::offset_of!(PLJ110NmBatchHeader, magic)),
    ("PLJ110NmBatchHeader", "abi_major", core::mem::offset_of!(PLJ110NmBatchHeader, abi_major)),
    ("PLJ110NmBatchHeader", "abi_minor", core::mem::offset_of!(PLJ110NmBatchHeader, abi_minor)),
    ("PLJ110NmBatchHeader", "total_bytes", core::mem::offset_of!(PLJ110NmBatchHeader, total_bytes)),
    ("PLJ110NmBatchHeader", "checksum", core::mem::offset_of!(PLJ110NmBatchHeader, checksum)),
    ("PLJ110NmBatchHeader", "batch_id", core::mem::offset_of!(PLJ110NmBatchHeader, batch_id)),
    ("PLJ110NmBatchHeader", "address_space_generation", core::mem::offset_of!(PLJ110NmBatchHeader, address_space_generation)),
    ("PLJ110NmBatchHeader", "command_offset", core::mem::offset_of!(PLJ110NmBatchHeader, command_offset)),
    ("PLJ110NmBatchHeader", "command_count", core::mem::offset_of!(PLJ110NmBatchHeader, command_count)),
    ("PLJ110NmBatchHeader", "resource_offset", core::mem::offset_of!(PLJ110NmBatchHeader, resource_offset)),
    ("PLJ110NmBatchHeader", "resource_count", core::mem::offset_of!(PLJ110NmBatchHeader, resource_count)),
    ("PLJ110NmBatchHeader", "range_offset", core::mem::offset_of!(PLJ110NmBatchHeader, range_offset)),
    ("PLJ110NmBatchHeader", "range_count", core::mem::offset_of!(PLJ110NmBatchHeader, range_count)),
    ("PLJ110NmBatchHeader", "dependency_offset", core::mem::offset_of!(PLJ110NmBatchHeader, dependency_offset)),
    ("PLJ110NmBatchHeader", "dependency_count", core::mem::offset_of!(PLJ110NmBatchHeader, dependency_count)),
    ("PLJ110NmBatchHeader", "payload_offset", core::mem::offset_of!(PLJ110NmBatchHeader, payload_offset)),
    ("PLJ110NmBatchHeader", "payload_bytes", core::mem::offset_of!(PLJ110NmBatchHeader, payload_bytes)),
    ("PLJ110NmBatchHeader", "queue_id", core::mem::offset_of!(PLJ110NmBatchHeader, queue_id)),
    ("PLJ110NmBatchHeader", "flags", core::mem::offset_of!(PLJ110NmBatchHeader, flags)),
    ("PLJ110NmCommand", "", core::mem::size_of::<PLJ110NmCommand>()),
    ("PLJ110NmCommand", "opcode", core::mem::offset_of!(PLJ110NmCommand, opcode)),
    ("PLJ110NmCommand", "flags", core::mem::offset_of!(PLJ110NmCommand, flags)),
    ("PLJ110NmCommand", "payload_offset", core::mem::offset_of!(PLJ110NmCommand, payload_offset)),
    ("PLJ110NmCommand", "payload_bytes", core::mem::offset_of!(PLJ110NmCommand, payload_bytes)),
    ("PLJ110NmCommand", "pass_id", core::mem::offset_of!(PLJ110NmCommand, pass_id)),
    ("PLJ110NmBarrierPayload", "", core::mem::size_of::<PLJ110NmBarrierPayload>()),
    ("PLJ110NmBarrierPayload", "before_stages", core::mem::offset_of!(PLJ110NmBarrierPayload, before_stages)),
    ("PLJ110NmBarrierPayload", "after_stages", core::mem::offset_of!(PLJ110NmBarrierPayload, after_stages)),
    ("PLJ110NmFencePayload", "", core::mem::size_of::<PLJ110NmFencePayload>()),
    ("PLJ110NmFencePayload", "dependency", core::mem::offset_of!(PLJ110NmFencePayload, dependency)),
    ("PLJ110NmUseResourcePayload", "", core::mem::size_of::<PLJ110NmUseResourcePayload>()),
    ("PLJ110NmUseResourcePayload", "resource", core::mem::offset_of!(PLJ110NmUseResourcePayload, resource)),
    ("PLJ110NmUseResourcePayload", "access", core::mem::offset_of!(PLJ110NmUseResourcePayload, access)),
    ("PLJ110NmUseResourcePayload", "stages", core::mem::offset_of!(PLJ110NmUseResourcePayload, stages)),
    ("PLJ110NmFillBufferPayload", "", core::mem::size_of::<PLJ110NmFillBufferPayload>()),
    ("PLJ110NmFillBufferPayload", "dst", core::mem::offset_of!(PLJ110NmFillBufferPayload, dst)),
    ("PLJ110NmFillBufferPayload", "offset", core::mem::offset_of!(PLJ110NmFillBufferPayload, offset)),
    ("PLJ110NmFillBufferPayload", "bytes", core::mem::offset_of!(PLJ110NmFillBufferPayload, bytes)),
    ("PLJ110NmFillBufferPayload", "value", core::mem::offset_of!(PLJ110NmFillBufferPayload, value)),
    ("PLJ110NmFillBufferPayload", "reserved", core::mem::offset_of!(PLJ110NmFillBufferPayload, reserved)),
    ("PLJ110NmCopyBufferPayload", "", core::mem::size_of::<PLJ110NmCopyBufferPayload>()),
    ("PLJ110NmCopyBufferPayload", "src", core::mem::offset_of!(PLJ110NmCopyBufferPayload, src)),
    ("PLJ110NmCopyBufferPayload", "dst", core::mem::offset_of!(PLJ110NmCopyBufferPayload, dst)),
    ("PLJ110NmCopyBufferPayload", "src_offset", core::mem::offset_of!(PLJ110NmCopyBufferPayload, src_offset)),
    ("PLJ110NmCopyBufferPayload", "dst_offset", core::mem::offset_of!(PLJ110NmCopyBufferPayload, dst_offset)),
    ("PLJ110NmCopyBufferPayload", "bytes", core::mem::offset_of!(PLJ110NmCopyBufferPayload, bytes)),
    ("PLJ110NmTimestampPayload", "", core::mem::size_of::<PLJ110NmTimestampPayload>()),
    ("PLJ110NmTimestampPayload", "dst", core::mem::offset_of!(PLJ110NmTimestampPayload, dst)),
    ("PLJ110NmTimestampPayload", "offset", core::mem::offset_of!(PLJ110NmTimestampPayload, offset)),
    ("PLJ110NmBindPipelinePayload", "", core::mem::size_of::<PLJ110NmBindPipelinePayload>()),
    ("PLJ110NmBindPipelinePayload", "pipeline", core::mem::offset_of!(PLJ110NmBindPipelinePayload, pipeline)),
    ("PLJ110NmDispatchPayload", "", core::mem::size_of::<PLJ110NmDispatchPayload>()),
    ("PLJ110NmDispatchPayload", "groups", core::mem::offset_of!(PLJ110NmDispatchPayload, groups)),
    ("PLJ110NmDispatchPayload", "group_size", core::mem::offset_of!(PLJ110NmDispatchPayload, group_size)),
    ("PLJ110NmDispatchPayload", "grid", core::mem::offset_of!(PLJ110NmDispatchPayload, grid)),
    ("PLJ110NmDispatchPayload", "reserved", core::mem::offset_of!(PLJ110NmDispatchPayload, reserved)),
    ("PLJ110NmDispatchTilePayload", "", core::mem::size_of::<PLJ110NmDispatchTilePayload>()),
    ("PLJ110NmDispatchTilePayload", "pipeline", core::mem::offset_of!(PLJ110NmDispatchTilePayload, pipeline)),
    ("PLJ110NmDispatchTilePayload", "groups", core::mem::offset_of!(PLJ110NmDispatchTilePayload, groups)),
    ("PLJ110NmDispatchTilePayload", "group_size", core::mem::offset_of!(PLJ110NmDispatchTilePayload, group_size)),
    ("PLJ110NmDispatchTilePayload", "reserved", core::mem::offset_of!(PLJ110NmDispatchTilePayload, reserved)),
    ("PLJ110NmDispatchTilePayload", "reserved2", core::mem::offset_of!(PLJ110NmDispatchTilePayload, reserved2)),
    ("PLJ110NmDispatchIndirectPayload", "", core::mem::size_of::<PLJ110NmDispatchIndirectPayload>()),
    ("PLJ110NmDispatchIndirectPayload", "buffer", core::mem::offset_of!(PLJ110NmDispatchIndirectPayload, buffer)),
    ("PLJ110NmDispatchIndirectPayload", "offset", core::mem::offset_of!(PLJ110NmDispatchIndirectPayload, offset)),
    ("PLJ110NmDispatchIndirectPayload", "group_size", core::mem::offset_of!(PLJ110NmDispatchIndirectPayload, group_size)),
    ("PLJ110NmDispatchIndirectPayload", "reserved", core::mem::offset_of!(PLJ110NmDispatchIndirectPayload, reserved)),
    ("PLJ110NmCopyBufferTexturePayload", "", core::mem::size_of::<PLJ110NmCopyBufferTexturePayload>()),
    ("PLJ110NmCopyBufferTexturePayload", "buffer", core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, buffer)),
    ("PLJ110NmCopyBufferTexturePayload", "buffer_offset", core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, buffer_offset)),
    ("PLJ110NmCopyBufferTexturePayload", "bytes_per_row", core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, bytes_per_row)),
    ("PLJ110NmCopyBufferTexturePayload", "bytes_per_image", core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, bytes_per_image)),
    ("PLJ110NmCopyBufferTexturePayload", "texture", core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, texture)),
    ("PLJ110NmCopyBufferTexturePayload", "level", core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, level)),
    ("PLJ110NmCopyBufferTexturePayload", "slice", core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, slice)),
    ("PLJ110NmCopyBufferTexturePayload", "origin", core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, origin)),
    ("PLJ110NmCopyBufferTexturePayload", "size", core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, size)),
    ("PLJ110NmCopyBufferTexturePayload", "options", core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, options)),
    ("PLJ110NmCopyBufferTexturePayload", "reserved", core::mem::offset_of!(PLJ110NmCopyBufferTexturePayload, reserved)),
    ("PLJ110NmCopyTexturePayload", "", core::mem::size_of::<PLJ110NmCopyTexturePayload>()),
    ("PLJ110NmCopyTexturePayload", "src", core::mem::offset_of!(PLJ110NmCopyTexturePayload, src)),
    ("PLJ110NmCopyTexturePayload", "dst", core::mem::offset_of!(PLJ110NmCopyTexturePayload, dst)),
    ("PLJ110NmCopyTexturePayload", "src_level", core::mem::offset_of!(PLJ110NmCopyTexturePayload, src_level)),
    ("PLJ110NmCopyTexturePayload", "src_slice", core::mem::offset_of!(PLJ110NmCopyTexturePayload, src_slice)),
    ("PLJ110NmCopyTexturePayload", "dst_level", core::mem::offset_of!(PLJ110NmCopyTexturePayload, dst_level)),
    ("PLJ110NmCopyTexturePayload", "dst_slice", core::mem::offset_of!(PLJ110NmCopyTexturePayload, dst_slice)),
    ("PLJ110NmCopyTexturePayload", "src_origin", core::mem::offset_of!(PLJ110NmCopyTexturePayload, src_origin)),
    ("PLJ110NmCopyTexturePayload", "dst_origin", core::mem::offset_of!(PLJ110NmCopyTexturePayload, dst_origin)),
    ("PLJ110NmCopyTexturePayload", "size", core::mem::offset_of!(PLJ110NmCopyTexturePayload, size)),
    ("PLJ110NmCopyTexturePayload", "slice_count", core::mem::offset_of!(PLJ110NmCopyTexturePayload, slice_count)),
    ("PLJ110NmCopyTexturePayload", "level_count", core::mem::offset_of!(PLJ110NmCopyTexturePayload, level_count)),
    ("PLJ110NmCopyTexturePayload", "reserved", core::mem::offset_of!(PLJ110NmCopyTexturePayload, reserved)),
    ("PLJ110NmMipmapPayload", "", core::mem::size_of::<PLJ110NmMipmapPayload>()),
    ("PLJ110NmMipmapPayload", "texture", core::mem::offset_of!(PLJ110NmMipmapPayload, texture)),
    ("PLJ110NmDrawPayload", "", core::mem::size_of::<PLJ110NmDrawPayload>()),
    ("PLJ110NmDrawPayload", "primitive", core::mem::offset_of!(PLJ110NmDrawPayload, primitive)),
    ("PLJ110NmDrawPayload", "vertex_start", core::mem::offset_of!(PLJ110NmDrawPayload, vertex_start)),
    ("PLJ110NmDrawPayload", "vertex_count", core::mem::offset_of!(PLJ110NmDrawPayload, vertex_count)),
    ("PLJ110NmDrawPayload", "instance_count", core::mem::offset_of!(PLJ110NmDrawPayload, instance_count)),
    ("PLJ110NmDrawPayload", "base_instance", core::mem::offset_of!(PLJ110NmDrawPayload, base_instance)),
    ("PLJ110NmDrawPayload", "reserved", core::mem::offset_of!(PLJ110NmDrawPayload, reserved)),
    ("PLJ110NmDrawIndexedPayload", "", core::mem::size_of::<PLJ110NmDrawIndexedPayload>()),
    ("PLJ110NmDrawIndexedPayload", "primitive", core::mem::offset_of!(PLJ110NmDrawIndexedPayload, primitive)),
    ("PLJ110NmDrawIndexedPayload", "index_type", core::mem::offset_of!(PLJ110NmDrawIndexedPayload, index_type)),
    ("PLJ110NmDrawIndexedPayload", "index_buffer", core::mem::offset_of!(PLJ110NmDrawIndexedPayload, index_buffer)),
    ("PLJ110NmDrawIndexedPayload", "index_offset", core::mem::offset_of!(PLJ110NmDrawIndexedPayload, index_offset)),
    ("PLJ110NmDrawIndexedPayload", "index_count", core::mem::offset_of!(PLJ110NmDrawIndexedPayload, index_count)),
    ("PLJ110NmDrawIndexedPayload", "instance_count", core::mem::offset_of!(PLJ110NmDrawIndexedPayload, instance_count)),
    ("PLJ110NmDrawIndexedPayload", "base_vertex", core::mem::offset_of!(PLJ110NmDrawIndexedPayload, base_vertex)),
    ("PLJ110NmDrawIndexedPayload", "base_instance", core::mem::offset_of!(PLJ110NmDrawIndexedPayload, base_instance)),
    ("PLJ110NmDrawIndirectPayload", "", core::mem::size_of::<PLJ110NmDrawIndirectPayload>()),
    ("PLJ110NmDrawIndirectPayload", "primitive", core::mem::offset_of!(PLJ110NmDrawIndirectPayload, primitive)),
    ("PLJ110NmDrawIndirectPayload", "reserved", core::mem::offset_of!(PLJ110NmDrawIndirectPayload, reserved)),
    ("PLJ110NmDrawIndirectPayload", "indirect", core::mem::offset_of!(PLJ110NmDrawIndirectPayload, indirect)),
    ("PLJ110NmDrawIndirectPayload", "indirect_offset", core::mem::offset_of!(PLJ110NmDrawIndirectPayload, indirect_offset)),
    ("PLJ110NmDrawIndexedIndirectPayload", "", core::mem::size_of::<PLJ110NmDrawIndexedIndirectPayload>()),
    ("PLJ110NmDrawIndexedIndirectPayload", "primitive", core::mem::offset_of!(PLJ110NmDrawIndexedIndirectPayload, primitive)),
    ("PLJ110NmDrawIndexedIndirectPayload", "index_type", core::mem::offset_of!(PLJ110NmDrawIndexedIndirectPayload, index_type)),
    ("PLJ110NmDrawIndexedIndirectPayload", "index_buffer", core::mem::offset_of!(PLJ110NmDrawIndexedIndirectPayload, index_buffer)),
    ("PLJ110NmDrawIndexedIndirectPayload", "index_offset", core::mem::offset_of!(PLJ110NmDrawIndexedIndirectPayload, index_offset)),
    ("PLJ110NmDrawIndexedIndirectPayload", "indirect", core::mem::offset_of!(PLJ110NmDrawIndexedIndirectPayload, indirect)),
    ("PLJ110NmDrawIndexedIndirectPayload", "indirect_offset", core::mem::offset_of!(PLJ110NmDrawIndexedIndirectPayload, indirect_offset)),
    ("PLJ110NmViewportScissorPayload", "", core::mem::size_of::<PLJ110NmViewportScissorPayload>()),
    ("PLJ110NmViewportScissorPayload", "viewport", core::mem::offset_of!(PLJ110NmViewportScissorPayload, viewport)),
    ("PLJ110NmViewportScissorPayload", "scissor", core::mem::offset_of!(PLJ110NmViewportScissorPayload, scissor)),
    ("PLJ110NmViewportScissorPayload", "flags", core::mem::offset_of!(PLJ110NmViewportScissorPayload, flags)),
    ("PLJ110NmViewportScissorPayload", "reserved", core::mem::offset_of!(PLJ110NmViewportScissorPayload, reserved)),
    ("PLJ110NmDepthStencilPayload", "", core::mem::size_of::<PLJ110NmDepthStencilPayload>()),
    ("PLJ110NmDepthStencilPayload", "state", core::mem::offset_of!(PLJ110NmDepthStencilPayload, state)),
    ("PLJ110NmDepthStencilPayload", "front_ref", core::mem::offset_of!(PLJ110NmDepthStencilPayload, front_ref)),
    ("PLJ110NmDepthStencilPayload", "back_ref", core::mem::offset_of!(PLJ110NmDepthStencilPayload, back_ref)),
    ("PLJ110NmBlendColorPayload", "", core::mem::size_of::<PLJ110NmBlendColorPayload>()),
    ("PLJ110NmBlendColorPayload", "rgba", core::mem::offset_of!(PLJ110NmBlendColorPayload, rgba)),
    ("PLJ110NmSampleMaskPayload", "", core::mem::size_of::<PLJ110NmSampleMaskPayload>()),
    ("PLJ110NmSampleMaskPayload", "mask", core::mem::offset_of!(PLJ110NmSampleMaskPayload, mask)),
    ("PLJ110NmBindPayload", "", core::mem::size_of::<PLJ110NmBindPayload>()),
    ("PLJ110NmBindPayload", "stage", core::mem::offset_of!(PLJ110NmBindPayload, stage)),
    ("PLJ110NmBindPayload", "kind", core::mem::offset_of!(PLJ110NmBindPayload, kind)),
    ("PLJ110NmBindPayload", "index", core::mem::offset_of!(PLJ110NmBindPayload, index)),
    ("PLJ110NmBindPayload", "tail_bytes", core::mem::offset_of!(PLJ110NmBindPayload, tail_bytes)),
    ("PLJ110NmBindPayload", "resource", core::mem::offset_of!(PLJ110NmBindPayload, resource)),
    ("PLJ110NmBindPayload", "handle", core::mem::offset_of!(PLJ110NmBindPayload, handle)),
    ("PLJ110NmBindPayload", "offset", core::mem::offset_of!(PLJ110NmBindPayload, offset)),
    ("PLJ110NmBindPayload", "length", core::mem::offset_of!(PLJ110NmBindPayload, length)),
    ("PLJ110NmBindPayload", "lod_min", core::mem::offset_of!(PLJ110NmBindPayload, lod_min)),
    ("PLJ110NmBindPayload", "lod_max", core::mem::offset_of!(PLJ110NmBindPayload, lod_max)),
    ("PLJ110NmRasterPayload", "", core::mem::size_of::<PLJ110NmRasterPayload>()),
    ("PLJ110NmRasterPayload", "cull_mode", core::mem::offset_of!(PLJ110NmRasterPayload, cull_mode)),
    ("PLJ110NmRasterPayload", "front_winding", core::mem::offset_of!(PLJ110NmRasterPayload, front_winding)),
    ("PLJ110NmRasterPayload", "fill_mode", core::mem::offset_of!(PLJ110NmRasterPayload, fill_mode)),
    ("PLJ110NmRasterPayload", "depth_clip_mode", core::mem::offset_of!(PLJ110NmRasterPayload, depth_clip_mode)),
    ("PLJ110NmDepthBiasPayload", "", core::mem::size_of::<PLJ110NmDepthBiasPayload>()),
    ("PLJ110NmDepthBiasPayload", "bias", core::mem::offset_of!(PLJ110NmDepthBiasPayload, bias)),
    ("PLJ110NmDepthBiasPayload", "slope", core::mem::offset_of!(PLJ110NmDepthBiasPayload, slope)),
    ("PLJ110NmDepthBiasPayload", "clamp", core::mem::offset_of!(PLJ110NmDepthBiasPayload, clamp)),
    ("PLJ110NmDepthBiasPayload", "reserved", core::mem::offset_of!(PLJ110NmDepthBiasPayload, reserved)),
    ("PLJ110NmVisibilityPayload", "", core::mem::size_of::<PLJ110NmVisibilityPayload>()),
    ("PLJ110NmVisibilityPayload", "mode", core::mem::offset_of!(PLJ110NmVisibilityPayload, mode)),
    ("PLJ110NmVisibilityPayload", "reserved", core::mem::offset_of!(PLJ110NmVisibilityPayload, reserved)),
    ("PLJ110NmVisibilityPayload", "offset", core::mem::offset_of!(PLJ110NmVisibilityPayload, offset)),
    ("PLJ110NmThreadgroupMemoryPayload", "", core::mem::size_of::<PLJ110NmThreadgroupMemoryPayload>()),
    ("PLJ110NmThreadgroupMemoryPayload", "index", core::mem::offset_of!(PLJ110NmThreadgroupMemoryPayload, index)),
    ("PLJ110NmThreadgroupMemoryPayload", "bytes", core::mem::offset_of!(PLJ110NmThreadgroupMemoryPayload, bytes)),
    ("PLJ110NmAttachment", "", core::mem::size_of::<PLJ110NmAttachment>()),
    ("PLJ110NmAttachment", "view", core::mem::offset_of!(PLJ110NmAttachment, view)),
    ("PLJ110NmAttachment", "resolve_view", core::mem::offset_of!(PLJ110NmAttachment, resolve_view)),
    ("PLJ110NmAttachment", "level", core::mem::offset_of!(PLJ110NmAttachment, level)),
    ("PLJ110NmAttachment", "slice", core::mem::offset_of!(PLJ110NmAttachment, slice)),
    ("PLJ110NmAttachment", "depth_plane", core::mem::offset_of!(PLJ110NmAttachment, depth_plane)),
    ("PLJ110NmAttachment", "resolve_level", core::mem::offset_of!(PLJ110NmAttachment, resolve_level)),
    ("PLJ110NmAttachment", "resolve_slice", core::mem::offset_of!(PLJ110NmAttachment, resolve_slice)),
    ("PLJ110NmAttachment", "resolve_depth_plane", core::mem::offset_of!(PLJ110NmAttachment, resolve_depth_plane)),
    ("PLJ110NmAttachment", "load_action", core::mem::offset_of!(PLJ110NmAttachment, load_action)),
    ("PLJ110NmAttachment", "store_action", core::mem::offset_of!(PLJ110NmAttachment, store_action)),
    ("PLJ110NmAttachment", "clear", core::mem::offset_of!(PLJ110NmAttachment, clear)),
    ("PLJ110NmRenderPassPayload", "", core::mem::size_of::<PLJ110NmRenderPassPayload>()),
    ("PLJ110NmRenderPassPayload", "width", core::mem::offset_of!(PLJ110NmRenderPassPayload, width)),
    ("PLJ110NmRenderPassPayload", "height", core::mem::offset_of!(PLJ110NmRenderPassPayload, height)),
    ("PLJ110NmRenderPassPayload", "layers", core::mem::offset_of!(PLJ110NmRenderPassPayload, layers)),
    ("PLJ110NmRenderPassPayload", "sample_count", core::mem::offset_of!(PLJ110NmRenderPassPayload, sample_count)),
    ("PLJ110NmRenderPassPayload", "color", core::mem::offset_of!(PLJ110NmRenderPassPayload, color)),
    ("PLJ110NmRenderPassPayload", "depth", core::mem::offset_of!(PLJ110NmRenderPassPayload, depth)),
    ("PLJ110NmRenderPassPayload", "stencil", core::mem::offset_of!(PLJ110NmRenderPassPayload, stencil)),
    ("PLJ110NmRenderPassPayload", "visibility_buffer", core::mem::offset_of!(PLJ110NmRenderPassPayload, visibility_buffer)),
    ("PLJ110NmRenderPassPayload", "color_count", core::mem::offset_of!(PLJ110NmRenderPassPayload, color_count)),
    ("PLJ110NmRenderPassPayload", "flags", core::mem::offset_of!(PLJ110NmRenderPassPayload, flags)),
    ("PLJ110NmRenderPassPayload", "tile_width", core::mem::offset_of!(PLJ110NmRenderPassPayload, tile_width)),
    ("PLJ110NmRenderPassPayload", "tile_height", core::mem::offset_of!(PLJ110NmRenderPassPayload, tile_height)),
    ("PLJ110NmRenderPassPayload", "reserved", core::mem::offset_of!(PLJ110NmRenderPassPayload, reserved)),
    ("PLJ110NmPresentPayload", "", core::mem::size_of::<PLJ110NmPresentPayload>()),
    ("PLJ110NmPresentPayload", "scanout", core::mem::offset_of!(PLJ110NmPresentPayload, scanout)),
    ("PLJ110NmPresentPayload", "source", core::mem::offset_of!(PLJ110NmPresentPayload, source)),
    ("PLJ110NmPresentPayload", "source_view", core::mem::offset_of!(PLJ110NmPresentPayload, source_view)),
    ("PLJ110NmPresentPayload", "present_id", core::mem::offset_of!(PLJ110NmPresentPayload, present_id)),
    ("PLJ110NmPresentPayload", "target_time_ns", core::mem::offset_of!(PLJ110NmPresentPayload, target_time_ns)),
    ("PLJ110NmPresentPayload", "min_duration_ns", core::mem::offset_of!(PLJ110NmPresentPayload, min_duration_ns)),
    ("PLJ110NmPresentPayload", "flags", core::mem::offset_of!(PLJ110NmPresentPayload, flags)),
    ("PLJ110NmPresentPayload", "reserved", core::mem::offset_of!(PLJ110NmPresentPayload, reserved)),
];

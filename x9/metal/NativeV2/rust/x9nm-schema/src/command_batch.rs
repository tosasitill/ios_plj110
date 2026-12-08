// SPDX-License-Identifier: MIT
//! Generated from schema/command_batch.schema by tools/gen_schema.py. Do not edit.
#![allow(non_camel_case_types, dead_code)]
use crate::resource_contract::*;
use crate::fence_contract::*;

pub const X9NM_COMMAND_BATCH_ABI_MAJOR: u32 = 0;
pub const X9NM_COMMAND_BATCH_ABI_MINOR: u32 = 2;
pub const X9NM_BATCH_MAGIC: u64 = 0x58394342;
pub const X9NM_BATCH_MAX_BYTES: u64 = 67108864;
pub const X9NM_BATCH_MAX_COMMANDS: u64 = 65536;
pub const X9NM_BATCH_MAX_RESOURCES: u64 = 16384;
pub const X9NM_BATCH_MAX_RANGES: u64 = 65536;
pub const X9NM_BATCH_MAX_DEPENDENCIES: u64 = 4096;

/// X9nmOpcode (values, u16).
pub mod x9nm_opcode {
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
}

/// X9nmBatchFlags (bitflags, u32).
pub mod x9nm_batch_flags {
    pub const HAS_PRESENT: u32 = 1;
    pub const NEEDS_TILER: u32 = 2;
    pub const NEEDS_FRAGMENT: u32 = 4;
    pub const NEEDS_COMPUTE: u32 = 8;
}

/// X9nmBindKind (values, u32).
pub mod x9nm_bind_kind {
    pub const BUFFER: u32 = 1;
    pub const BYTES: u32 = 2;
    pub const TEXTURE: u32 = 3;
    pub const SAMPLER: u32 = 4;
    pub const BUFFER_OFFSET: u32 = 5;
}

/// X9nmViewportScissorFlags (bitflags, u32).
pub mod x9nm_viewport_scissor_flags {
    pub const VIEWPORT_VALID: u32 = 1;
    pub const SCISSOR_VALID: u32 = 2;
}

/// X9nmRenderPassFlags (bitflags, u32).
pub mod x9nm_render_pass_flags {
    pub const DEFAULT_RASTER_SIZE: u32 = 1;
}

/// X9nmBindStage (bitflags, u32).
pub mod x9nm_bind_stage {
    pub const VERTEX: u32 = 1;
    pub const FRAGMENT: u32 = 2;
    pub const COMPUTE: u32 = 4;
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmBatchHeader {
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
const _: () = assert!(core::mem::size_of::<X9nmBatchHeader>() == 80);
const _: () = assert!(core::mem::align_of::<X9nmBatchHeader>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, magic) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, abi_major) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, abi_minor) == 6);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, total_bytes) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, checksum) == 12);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, batch_id) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, address_space_generation) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, command_offset) == 32);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, command_count) == 36);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, resource_offset) == 40);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, resource_count) == 44);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, range_offset) == 48);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, range_count) == 52);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, dependency_offset) == 56);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, dependency_count) == 60);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, payload_offset) == 64);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, payload_bytes) == 68);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, queue_id) == 72);
const _: () = assert!(core::mem::offset_of!(X9nmBatchHeader, flags) == 76);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmCommand {
    pub opcode: u16,
    pub flags: u16,
    pub payload_offset: u32,
    pub payload_bytes: u32,
    pub pass_id: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmCommand>() == 16);
const _: () = assert!(core::mem::align_of::<X9nmCommand>() == 4);
const _: () = assert!(core::mem::offset_of!(X9nmCommand, opcode) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmCommand, flags) == 2);
const _: () = assert!(core::mem::offset_of!(X9nmCommand, payload_offset) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmCommand, payload_bytes) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmCommand, pass_id) == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmBarrierPayload {
    pub before_stages: u32,
    pub after_stages: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmBarrierPayload>() == 8);
const _: () = assert!(core::mem::align_of::<X9nmBarrierPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(X9nmBarrierPayload, before_stages) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmBarrierPayload, after_stages) == 4);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmFencePayload {
    pub dependency: X9nmFenceDependency,
}
const _: () = assert!(core::mem::size_of::<X9nmFencePayload>() == 32);
const _: () = assert!(core::mem::align_of::<X9nmFencePayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmFencePayload, dependency) == 0);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmUseResourcePayload {
    pub resource: X9nmResourceToken,
    pub access: u32,
    pub stages: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmUseResourcePayload>() == 24);
const _: () = assert!(core::mem::align_of::<X9nmUseResourcePayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmUseResourcePayload, resource) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmUseResourcePayload, access) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmUseResourcePayload, stages) == 20);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmFillBufferPayload {
    pub dst: X9nmResourceToken,
    pub offset: u64,
    pub bytes: u64,
    pub value: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmFillBufferPayload>() == 40);
const _: () = assert!(core::mem::align_of::<X9nmFillBufferPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmFillBufferPayload, dst) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmFillBufferPayload, offset) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmFillBufferPayload, bytes) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmFillBufferPayload, value) == 32);
const _: () = assert!(core::mem::offset_of!(X9nmFillBufferPayload, reserved) == 36);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmCopyBufferPayload {
    pub src: X9nmResourceToken,
    pub dst: X9nmResourceToken,
    pub src_offset: u64,
    pub dst_offset: u64,
    pub bytes: u64,
}
const _: () = assert!(core::mem::size_of::<X9nmCopyBufferPayload>() == 56);
const _: () = assert!(core::mem::align_of::<X9nmCopyBufferPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferPayload, src) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferPayload, dst) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferPayload, src_offset) == 32);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferPayload, dst_offset) == 40);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferPayload, bytes) == 48);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmTimestampPayload {
    pub dst: X9nmResourceToken,
    pub offset: u64,
}
const _: () = assert!(core::mem::size_of::<X9nmTimestampPayload>() == 24);
const _: () = assert!(core::mem::align_of::<X9nmTimestampPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmTimestampPayload, dst) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmTimestampPayload, offset) == 16);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmBindPipelinePayload {
    pub pipeline: u64,
}
const _: () = assert!(core::mem::size_of::<X9nmBindPipelinePayload>() == 8);
const _: () = assert!(core::mem::align_of::<X9nmBindPipelinePayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmBindPipelinePayload, pipeline) == 0);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmDispatchPayload {
    pub groups: [u32; 3],
    pub group_size: [u32; 3],
    pub grid: [u32; 3],
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmDispatchPayload>() == 40);
const _: () = assert!(core::mem::align_of::<X9nmDispatchPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(X9nmDispatchPayload, groups) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmDispatchPayload, group_size) == 12);
const _: () = assert!(core::mem::offset_of!(X9nmDispatchPayload, grid) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmDispatchPayload, reserved) == 36);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmDispatchIndirectPayload {
    pub buffer: X9nmResourceToken,
    pub offset: u64,
    pub group_size: [u32; 3],
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmDispatchIndirectPayload>() == 40);
const _: () = assert!(core::mem::align_of::<X9nmDispatchIndirectPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmDispatchIndirectPayload, buffer) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmDispatchIndirectPayload, offset) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmDispatchIndirectPayload, group_size) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmDispatchIndirectPayload, reserved) == 36);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmCopyBufferTexturePayload {
    pub buffer: X9nmResourceToken,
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
const _: () = assert!(core::mem::size_of::<X9nmCopyBufferTexturePayload>() == 88);
const _: () = assert!(core::mem::align_of::<X9nmCopyBufferTexturePayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferTexturePayload, buffer) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferTexturePayload, buffer_offset) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferTexturePayload, bytes_per_row) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferTexturePayload, bytes_per_image) == 32);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferTexturePayload, texture) == 40);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferTexturePayload, level) == 48);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferTexturePayload, slice) == 52);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferTexturePayload, origin) == 56);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferTexturePayload, size) == 68);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferTexturePayload, options) == 80);
const _: () = assert!(core::mem::offset_of!(X9nmCopyBufferTexturePayload, reserved) == 84);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmCopyTexturePayload {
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
const _: () = assert!(core::mem::size_of::<X9nmCopyTexturePayload>() == 80);
const _: () = assert!(core::mem::align_of::<X9nmCopyTexturePayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmCopyTexturePayload, src) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmCopyTexturePayload, dst) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmCopyTexturePayload, src_level) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmCopyTexturePayload, src_slice) == 20);
const _: () = assert!(core::mem::offset_of!(X9nmCopyTexturePayload, dst_level) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmCopyTexturePayload, dst_slice) == 28);
const _: () = assert!(core::mem::offset_of!(X9nmCopyTexturePayload, src_origin) == 32);
const _: () = assert!(core::mem::offset_of!(X9nmCopyTexturePayload, dst_origin) == 44);
const _: () = assert!(core::mem::offset_of!(X9nmCopyTexturePayload, size) == 56);
const _: () = assert!(core::mem::offset_of!(X9nmCopyTexturePayload, slice_count) == 68);
const _: () = assert!(core::mem::offset_of!(X9nmCopyTexturePayload, level_count) == 72);
const _: () = assert!(core::mem::offset_of!(X9nmCopyTexturePayload, reserved) == 76);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmMipmapPayload {
    pub texture: u64,
}
const _: () = assert!(core::mem::size_of::<X9nmMipmapPayload>() == 8);
const _: () = assert!(core::mem::align_of::<X9nmMipmapPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmMipmapPayload, texture) == 0);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmDrawPayload {
    pub primitive: u32,
    pub vertex_start: u32,
    pub vertex_count: u32,
    pub instance_count: u32,
    pub base_instance: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmDrawPayload>() == 24);
const _: () = assert!(core::mem::align_of::<X9nmDrawPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(X9nmDrawPayload, primitive) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmDrawPayload, vertex_start) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmDrawPayload, vertex_count) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmDrawPayload, instance_count) == 12);
const _: () = assert!(core::mem::offset_of!(X9nmDrawPayload, base_instance) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmDrawPayload, reserved) == 20);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmDrawIndexedPayload {
    pub primitive: u32,
    pub index_type: u32,
    pub index_buffer: X9nmResourceToken,
    pub index_offset: u64,
    pub index_count: u32,
    pub instance_count: u32,
    pub base_vertex: i32,
    pub base_instance: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmDrawIndexedPayload>() == 48);
const _: () = assert!(core::mem::align_of::<X9nmDrawIndexedPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedPayload, primitive) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedPayload, index_type) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedPayload, index_buffer) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedPayload, index_offset) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedPayload, index_count) == 32);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedPayload, instance_count) == 36);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedPayload, base_vertex) == 40);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedPayload, base_instance) == 44);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmDrawIndirectPayload {
    pub primitive: u32,
    pub reserved: u32,
    pub indirect: X9nmResourceToken,
    pub indirect_offset: u64,
}
const _: () = assert!(core::mem::size_of::<X9nmDrawIndirectPayload>() == 32);
const _: () = assert!(core::mem::align_of::<X9nmDrawIndirectPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndirectPayload, primitive) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndirectPayload, reserved) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndirectPayload, indirect) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndirectPayload, indirect_offset) == 24);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmDrawIndexedIndirectPayload {
    pub primitive: u32,
    pub index_type: u32,
    pub index_buffer: X9nmResourceToken,
    pub index_offset: u64,
    pub indirect: X9nmResourceToken,
    pub indirect_offset: u64,
}
const _: () = assert!(core::mem::size_of::<X9nmDrawIndexedIndirectPayload>() == 56);
const _: () = assert!(core::mem::align_of::<X9nmDrawIndexedIndirectPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedIndirectPayload, primitive) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedIndirectPayload, index_type) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedIndirectPayload, index_buffer) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedIndirectPayload, index_offset) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedIndirectPayload, indirect) == 32);
const _: () = assert!(core::mem::offset_of!(X9nmDrawIndexedIndirectPayload, indirect_offset) == 48);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct X9nmViewportScissorPayload {
    pub viewport: [f32; 6],
    pub scissor: [u32; 4],
    pub flags: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmViewportScissorPayload>() == 48);
const _: () = assert!(core::mem::align_of::<X9nmViewportScissorPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(X9nmViewportScissorPayload, viewport) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmViewportScissorPayload, scissor) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmViewportScissorPayload, flags) == 40);
const _: () = assert!(core::mem::offset_of!(X9nmViewportScissorPayload, reserved) == 44);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmDepthStencilPayload {
    pub state: u64,
    pub front_ref: u32,
    pub back_ref: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmDepthStencilPayload>() == 16);
const _: () = assert!(core::mem::align_of::<X9nmDepthStencilPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmDepthStencilPayload, state) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmDepthStencilPayload, front_ref) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmDepthStencilPayload, back_ref) == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct X9nmBlendColorPayload {
    pub rgba: [f32; 4],
}
const _: () = assert!(core::mem::size_of::<X9nmBlendColorPayload>() == 16);
const _: () = assert!(core::mem::align_of::<X9nmBlendColorPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(X9nmBlendColorPayload, rgba) == 0);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmSampleMaskPayload {
    pub mask: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmSampleMaskPayload>() == 4);
const _: () = assert!(core::mem::align_of::<X9nmSampleMaskPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(X9nmSampleMaskPayload, mask) == 0);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct X9nmBindPayload {
    pub stage: u32,
    pub kind: u32,
    pub index: u32,
    pub tail_bytes: u32,
    pub resource: X9nmResourceToken,
    pub handle: u64,
    pub offset: u64,
    pub length: u64,
    pub lod_min: f32,
    pub lod_max: f32,
}
const _: () = assert!(core::mem::size_of::<X9nmBindPayload>() == 64);
const _: () = assert!(core::mem::align_of::<X9nmBindPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmBindPayload, stage) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmBindPayload, kind) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmBindPayload, index) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmBindPayload, tail_bytes) == 12);
const _: () = assert!(core::mem::offset_of!(X9nmBindPayload, resource) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmBindPayload, handle) == 32);
const _: () = assert!(core::mem::offset_of!(X9nmBindPayload, offset) == 40);
const _: () = assert!(core::mem::offset_of!(X9nmBindPayload, length) == 48);
const _: () = assert!(core::mem::offset_of!(X9nmBindPayload, lod_min) == 56);
const _: () = assert!(core::mem::offset_of!(X9nmBindPayload, lod_max) == 60);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmRasterPayload {
    pub cull_mode: u32,
    pub front_winding: u32,
    pub fill_mode: u32,
    pub depth_clip_mode: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmRasterPayload>() == 16);
const _: () = assert!(core::mem::align_of::<X9nmRasterPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(X9nmRasterPayload, cull_mode) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmRasterPayload, front_winding) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmRasterPayload, fill_mode) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmRasterPayload, depth_clip_mode) == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct X9nmDepthBiasPayload {
    pub bias: f32,
    pub slope: f32,
    pub clamp: f32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmDepthBiasPayload>() == 16);
const _: () = assert!(core::mem::align_of::<X9nmDepthBiasPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(X9nmDepthBiasPayload, bias) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmDepthBiasPayload, slope) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmDepthBiasPayload, clamp) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmDepthBiasPayload, reserved) == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmVisibilityPayload {
    pub mode: u32,
    pub reserved: u32,
    pub offset: u64,
}
const _: () = assert!(core::mem::size_of::<X9nmVisibilityPayload>() == 16);
const _: () = assert!(core::mem::align_of::<X9nmVisibilityPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmVisibilityPayload, mode) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmVisibilityPayload, reserved) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmVisibilityPayload, offset) == 8);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmThreadgroupMemoryPayload {
    pub index: u32,
    pub bytes: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmThreadgroupMemoryPayload>() == 8);
const _: () = assert!(core::mem::align_of::<X9nmThreadgroupMemoryPayload>() == 4);
const _: () = assert!(core::mem::offset_of!(X9nmThreadgroupMemoryPayload, index) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmThreadgroupMemoryPayload, bytes) == 4);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct X9nmAttachment {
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
const _: () = assert!(core::mem::size_of::<X9nmAttachment>() == 80);
const _: () = assert!(core::mem::align_of::<X9nmAttachment>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmAttachment, view) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmAttachment, resolve_view) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmAttachment, level) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmAttachment, slice) == 20);
const _: () = assert!(core::mem::offset_of!(X9nmAttachment, depth_plane) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmAttachment, resolve_level) == 28);
const _: () = assert!(core::mem::offset_of!(X9nmAttachment, resolve_slice) == 32);
const _: () = assert!(core::mem::offset_of!(X9nmAttachment, resolve_depth_plane) == 36);
const _: () = assert!(core::mem::offset_of!(X9nmAttachment, load_action) == 40);
const _: () = assert!(core::mem::offset_of!(X9nmAttachment, store_action) == 44);
const _: () = assert!(core::mem::offset_of!(X9nmAttachment, clear) == 48);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct X9nmRenderPassPayload {
    pub width: u32,
    pub height: u32,
    pub layers: u32,
    pub sample_count: u32,
    pub color: [X9nmAttachment; 8],
    pub depth: X9nmAttachment,
    pub stencil: X9nmAttachment,
    pub visibility_buffer: X9nmResourceToken,
    pub color_count: u32,
    pub flags: u32,
    pub tile_width: u32,
    pub tile_height: u32,
    pub reserved: [u32; 2],
}
const _: () = assert!(core::mem::size_of::<X9nmRenderPassPayload>() == 856);
const _: () = assert!(core::mem::align_of::<X9nmRenderPassPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, width) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, height) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, layers) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, sample_count) == 12);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, color) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, depth) == 656);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, stencil) == 736);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, visibility_buffer) == 816);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, color_count) == 832);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, flags) == 836);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, tile_width) == 840);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, tile_height) == 844);
const _: () = assert!(core::mem::offset_of!(X9nmRenderPassPayload, reserved) == 848);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmPresentPayload {
    pub scanout: u64,
    pub source: X9nmResourceToken,
    pub source_view: u64,
    pub present_id: u64,
    pub target_time_ns: u64,
    pub min_duration_ns: u64,
    pub flags: u32,
    pub reserved: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmPresentPayload>() == 64);
const _: () = assert!(core::mem::align_of::<X9nmPresentPayload>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmPresentPayload, scanout) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmPresentPayload, source) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmPresentPayload, source_view) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmPresentPayload, present_id) == 32);
const _: () = assert!(core::mem::offset_of!(X9nmPresentPayload, target_time_ns) == 40);
const _: () = assert!(core::mem::offset_of!(X9nmPresentPayload, min_duration_ns) == 48);
const _: () = assert!(core::mem::offset_of!(X9nmPresentPayload, flags) == 56);
const _: () = assert!(core::mem::offset_of!(X9nmPresentPayload, reserved) == 60);

/// (struct, field, offset) rows for tools/gen_schema.py --verify.
pub const COMMAND_BATCH_LAYOUT: &[(&str, &str, usize)] = &[
    ("X9nmBatchHeader", "", core::mem::size_of::<X9nmBatchHeader>()),
    ("X9nmBatchHeader", "magic", core::mem::offset_of!(X9nmBatchHeader, magic)),
    ("X9nmBatchHeader", "abi_major", core::mem::offset_of!(X9nmBatchHeader, abi_major)),
    ("X9nmBatchHeader", "abi_minor", core::mem::offset_of!(X9nmBatchHeader, abi_minor)),
    ("X9nmBatchHeader", "total_bytes", core::mem::offset_of!(X9nmBatchHeader, total_bytes)),
    ("X9nmBatchHeader", "checksum", core::mem::offset_of!(X9nmBatchHeader, checksum)),
    ("X9nmBatchHeader", "batch_id", core::mem::offset_of!(X9nmBatchHeader, batch_id)),
    ("X9nmBatchHeader", "address_space_generation", core::mem::offset_of!(X9nmBatchHeader, address_space_generation)),
    ("X9nmBatchHeader", "command_offset", core::mem::offset_of!(X9nmBatchHeader, command_offset)),
    ("X9nmBatchHeader", "command_count", core::mem::offset_of!(X9nmBatchHeader, command_count)),
    ("X9nmBatchHeader", "resource_offset", core::mem::offset_of!(X9nmBatchHeader, resource_offset)),
    ("X9nmBatchHeader", "resource_count", core::mem::offset_of!(X9nmBatchHeader, resource_count)),
    ("X9nmBatchHeader", "range_offset", core::mem::offset_of!(X9nmBatchHeader, range_offset)),
    ("X9nmBatchHeader", "range_count", core::mem::offset_of!(X9nmBatchHeader, range_count)),
    ("X9nmBatchHeader", "dependency_offset", core::mem::offset_of!(X9nmBatchHeader, dependency_offset)),
    ("X9nmBatchHeader", "dependency_count", core::mem::offset_of!(X9nmBatchHeader, dependency_count)),
    ("X9nmBatchHeader", "payload_offset", core::mem::offset_of!(X9nmBatchHeader, payload_offset)),
    ("X9nmBatchHeader", "payload_bytes", core::mem::offset_of!(X9nmBatchHeader, payload_bytes)),
    ("X9nmBatchHeader", "queue_id", core::mem::offset_of!(X9nmBatchHeader, queue_id)),
    ("X9nmBatchHeader", "flags", core::mem::offset_of!(X9nmBatchHeader, flags)),
    ("X9nmCommand", "", core::mem::size_of::<X9nmCommand>()),
    ("X9nmCommand", "opcode", core::mem::offset_of!(X9nmCommand, opcode)),
    ("X9nmCommand", "flags", core::mem::offset_of!(X9nmCommand, flags)),
    ("X9nmCommand", "payload_offset", core::mem::offset_of!(X9nmCommand, payload_offset)),
    ("X9nmCommand", "payload_bytes", core::mem::offset_of!(X9nmCommand, payload_bytes)),
    ("X9nmCommand", "pass_id", core::mem::offset_of!(X9nmCommand, pass_id)),
    ("X9nmBarrierPayload", "", core::mem::size_of::<X9nmBarrierPayload>()),
    ("X9nmBarrierPayload", "before_stages", core::mem::offset_of!(X9nmBarrierPayload, before_stages)),
    ("X9nmBarrierPayload", "after_stages", core::mem::offset_of!(X9nmBarrierPayload, after_stages)),
    ("X9nmFencePayload", "", core::mem::size_of::<X9nmFencePayload>()),
    ("X9nmFencePayload", "dependency", core::mem::offset_of!(X9nmFencePayload, dependency)),
    ("X9nmUseResourcePayload", "", core::mem::size_of::<X9nmUseResourcePayload>()),
    ("X9nmUseResourcePayload", "resource", core::mem::offset_of!(X9nmUseResourcePayload, resource)),
    ("X9nmUseResourcePayload", "access", core::mem::offset_of!(X9nmUseResourcePayload, access)),
    ("X9nmUseResourcePayload", "stages", core::mem::offset_of!(X9nmUseResourcePayload, stages)),
    ("X9nmFillBufferPayload", "", core::mem::size_of::<X9nmFillBufferPayload>()),
    ("X9nmFillBufferPayload", "dst", core::mem::offset_of!(X9nmFillBufferPayload, dst)),
    ("X9nmFillBufferPayload", "offset", core::mem::offset_of!(X9nmFillBufferPayload, offset)),
    ("X9nmFillBufferPayload", "bytes", core::mem::offset_of!(X9nmFillBufferPayload, bytes)),
    ("X9nmFillBufferPayload", "value", core::mem::offset_of!(X9nmFillBufferPayload, value)),
    ("X9nmFillBufferPayload", "reserved", core::mem::offset_of!(X9nmFillBufferPayload, reserved)),
    ("X9nmCopyBufferPayload", "", core::mem::size_of::<X9nmCopyBufferPayload>()),
    ("X9nmCopyBufferPayload", "src", core::mem::offset_of!(X9nmCopyBufferPayload, src)),
    ("X9nmCopyBufferPayload", "dst", core::mem::offset_of!(X9nmCopyBufferPayload, dst)),
    ("X9nmCopyBufferPayload", "src_offset", core::mem::offset_of!(X9nmCopyBufferPayload, src_offset)),
    ("X9nmCopyBufferPayload", "dst_offset", core::mem::offset_of!(X9nmCopyBufferPayload, dst_offset)),
    ("X9nmCopyBufferPayload", "bytes", core::mem::offset_of!(X9nmCopyBufferPayload, bytes)),
    ("X9nmTimestampPayload", "", core::mem::size_of::<X9nmTimestampPayload>()),
    ("X9nmTimestampPayload", "dst", core::mem::offset_of!(X9nmTimestampPayload, dst)),
    ("X9nmTimestampPayload", "offset", core::mem::offset_of!(X9nmTimestampPayload, offset)),
    ("X9nmBindPipelinePayload", "", core::mem::size_of::<X9nmBindPipelinePayload>()),
    ("X9nmBindPipelinePayload", "pipeline", core::mem::offset_of!(X9nmBindPipelinePayload, pipeline)),
    ("X9nmDispatchPayload", "", core::mem::size_of::<X9nmDispatchPayload>()),
    ("X9nmDispatchPayload", "groups", core::mem::offset_of!(X9nmDispatchPayload, groups)),
    ("X9nmDispatchPayload", "group_size", core::mem::offset_of!(X9nmDispatchPayload, group_size)),
    ("X9nmDispatchPayload", "grid", core::mem::offset_of!(X9nmDispatchPayload, grid)),
    ("X9nmDispatchPayload", "reserved", core::mem::offset_of!(X9nmDispatchPayload, reserved)),
    ("X9nmDispatchIndirectPayload", "", core::mem::size_of::<X9nmDispatchIndirectPayload>()),
    ("X9nmDispatchIndirectPayload", "buffer", core::mem::offset_of!(X9nmDispatchIndirectPayload, buffer)),
    ("X9nmDispatchIndirectPayload", "offset", core::mem::offset_of!(X9nmDispatchIndirectPayload, offset)),
    ("X9nmDispatchIndirectPayload", "group_size", core::mem::offset_of!(X9nmDispatchIndirectPayload, group_size)),
    ("X9nmDispatchIndirectPayload", "reserved", core::mem::offset_of!(X9nmDispatchIndirectPayload, reserved)),
    ("X9nmCopyBufferTexturePayload", "", core::mem::size_of::<X9nmCopyBufferTexturePayload>()),
    ("X9nmCopyBufferTexturePayload", "buffer", core::mem::offset_of!(X9nmCopyBufferTexturePayload, buffer)),
    ("X9nmCopyBufferTexturePayload", "buffer_offset", core::mem::offset_of!(X9nmCopyBufferTexturePayload, buffer_offset)),
    ("X9nmCopyBufferTexturePayload", "bytes_per_row", core::mem::offset_of!(X9nmCopyBufferTexturePayload, bytes_per_row)),
    ("X9nmCopyBufferTexturePayload", "bytes_per_image", core::mem::offset_of!(X9nmCopyBufferTexturePayload, bytes_per_image)),
    ("X9nmCopyBufferTexturePayload", "texture", core::mem::offset_of!(X9nmCopyBufferTexturePayload, texture)),
    ("X9nmCopyBufferTexturePayload", "level", core::mem::offset_of!(X9nmCopyBufferTexturePayload, level)),
    ("X9nmCopyBufferTexturePayload", "slice", core::mem::offset_of!(X9nmCopyBufferTexturePayload, slice)),
    ("X9nmCopyBufferTexturePayload", "origin", core::mem::offset_of!(X9nmCopyBufferTexturePayload, origin)),
    ("X9nmCopyBufferTexturePayload", "size", core::mem::offset_of!(X9nmCopyBufferTexturePayload, size)),
    ("X9nmCopyBufferTexturePayload", "options", core::mem::offset_of!(X9nmCopyBufferTexturePayload, options)),
    ("X9nmCopyBufferTexturePayload", "reserved", core::mem::offset_of!(X9nmCopyBufferTexturePayload, reserved)),
    ("X9nmCopyTexturePayload", "", core::mem::size_of::<X9nmCopyTexturePayload>()),
    ("X9nmCopyTexturePayload", "src", core::mem::offset_of!(X9nmCopyTexturePayload, src)),
    ("X9nmCopyTexturePayload", "dst", core::mem::offset_of!(X9nmCopyTexturePayload, dst)),
    ("X9nmCopyTexturePayload", "src_level", core::mem::offset_of!(X9nmCopyTexturePayload, src_level)),
    ("X9nmCopyTexturePayload", "src_slice", core::mem::offset_of!(X9nmCopyTexturePayload, src_slice)),
    ("X9nmCopyTexturePayload", "dst_level", core::mem::offset_of!(X9nmCopyTexturePayload, dst_level)),
    ("X9nmCopyTexturePayload", "dst_slice", core::mem::offset_of!(X9nmCopyTexturePayload, dst_slice)),
    ("X9nmCopyTexturePayload", "src_origin", core::mem::offset_of!(X9nmCopyTexturePayload, src_origin)),
    ("X9nmCopyTexturePayload", "dst_origin", core::mem::offset_of!(X9nmCopyTexturePayload, dst_origin)),
    ("X9nmCopyTexturePayload", "size", core::mem::offset_of!(X9nmCopyTexturePayload, size)),
    ("X9nmCopyTexturePayload", "slice_count", core::mem::offset_of!(X9nmCopyTexturePayload, slice_count)),
    ("X9nmCopyTexturePayload", "level_count", core::mem::offset_of!(X9nmCopyTexturePayload, level_count)),
    ("X9nmCopyTexturePayload", "reserved", core::mem::offset_of!(X9nmCopyTexturePayload, reserved)),
    ("X9nmMipmapPayload", "", core::mem::size_of::<X9nmMipmapPayload>()),
    ("X9nmMipmapPayload", "texture", core::mem::offset_of!(X9nmMipmapPayload, texture)),
    ("X9nmDrawPayload", "", core::mem::size_of::<X9nmDrawPayload>()),
    ("X9nmDrawPayload", "primitive", core::mem::offset_of!(X9nmDrawPayload, primitive)),
    ("X9nmDrawPayload", "vertex_start", core::mem::offset_of!(X9nmDrawPayload, vertex_start)),
    ("X9nmDrawPayload", "vertex_count", core::mem::offset_of!(X9nmDrawPayload, vertex_count)),
    ("X9nmDrawPayload", "instance_count", core::mem::offset_of!(X9nmDrawPayload, instance_count)),
    ("X9nmDrawPayload", "base_instance", core::mem::offset_of!(X9nmDrawPayload, base_instance)),
    ("X9nmDrawPayload", "reserved", core::mem::offset_of!(X9nmDrawPayload, reserved)),
    ("X9nmDrawIndexedPayload", "", core::mem::size_of::<X9nmDrawIndexedPayload>()),
    ("X9nmDrawIndexedPayload", "primitive", core::mem::offset_of!(X9nmDrawIndexedPayload, primitive)),
    ("X9nmDrawIndexedPayload", "index_type", core::mem::offset_of!(X9nmDrawIndexedPayload, index_type)),
    ("X9nmDrawIndexedPayload", "index_buffer", core::mem::offset_of!(X9nmDrawIndexedPayload, index_buffer)),
    ("X9nmDrawIndexedPayload", "index_offset", core::mem::offset_of!(X9nmDrawIndexedPayload, index_offset)),
    ("X9nmDrawIndexedPayload", "index_count", core::mem::offset_of!(X9nmDrawIndexedPayload, index_count)),
    ("X9nmDrawIndexedPayload", "instance_count", core::mem::offset_of!(X9nmDrawIndexedPayload, instance_count)),
    ("X9nmDrawIndexedPayload", "base_vertex", core::mem::offset_of!(X9nmDrawIndexedPayload, base_vertex)),
    ("X9nmDrawIndexedPayload", "base_instance", core::mem::offset_of!(X9nmDrawIndexedPayload, base_instance)),
    ("X9nmDrawIndirectPayload", "", core::mem::size_of::<X9nmDrawIndirectPayload>()),
    ("X9nmDrawIndirectPayload", "primitive", core::mem::offset_of!(X9nmDrawIndirectPayload, primitive)),
    ("X9nmDrawIndirectPayload", "reserved", core::mem::offset_of!(X9nmDrawIndirectPayload, reserved)),
    ("X9nmDrawIndirectPayload", "indirect", core::mem::offset_of!(X9nmDrawIndirectPayload, indirect)),
    ("X9nmDrawIndirectPayload", "indirect_offset", core::mem::offset_of!(X9nmDrawIndirectPayload, indirect_offset)),
    ("X9nmDrawIndexedIndirectPayload", "", core::mem::size_of::<X9nmDrawIndexedIndirectPayload>()),
    ("X9nmDrawIndexedIndirectPayload", "primitive", core::mem::offset_of!(X9nmDrawIndexedIndirectPayload, primitive)),
    ("X9nmDrawIndexedIndirectPayload", "index_type", core::mem::offset_of!(X9nmDrawIndexedIndirectPayload, index_type)),
    ("X9nmDrawIndexedIndirectPayload", "index_buffer", core::mem::offset_of!(X9nmDrawIndexedIndirectPayload, index_buffer)),
    ("X9nmDrawIndexedIndirectPayload", "index_offset", core::mem::offset_of!(X9nmDrawIndexedIndirectPayload, index_offset)),
    ("X9nmDrawIndexedIndirectPayload", "indirect", core::mem::offset_of!(X9nmDrawIndexedIndirectPayload, indirect)),
    ("X9nmDrawIndexedIndirectPayload", "indirect_offset", core::mem::offset_of!(X9nmDrawIndexedIndirectPayload, indirect_offset)),
    ("X9nmViewportScissorPayload", "", core::mem::size_of::<X9nmViewportScissorPayload>()),
    ("X9nmViewportScissorPayload", "viewport", core::mem::offset_of!(X9nmViewportScissorPayload, viewport)),
    ("X9nmViewportScissorPayload", "scissor", core::mem::offset_of!(X9nmViewportScissorPayload, scissor)),
    ("X9nmViewportScissorPayload", "flags", core::mem::offset_of!(X9nmViewportScissorPayload, flags)),
    ("X9nmViewportScissorPayload", "reserved", core::mem::offset_of!(X9nmViewportScissorPayload, reserved)),
    ("X9nmDepthStencilPayload", "", core::mem::size_of::<X9nmDepthStencilPayload>()),
    ("X9nmDepthStencilPayload", "state", core::mem::offset_of!(X9nmDepthStencilPayload, state)),
    ("X9nmDepthStencilPayload", "front_ref", core::mem::offset_of!(X9nmDepthStencilPayload, front_ref)),
    ("X9nmDepthStencilPayload", "back_ref", core::mem::offset_of!(X9nmDepthStencilPayload, back_ref)),
    ("X9nmBlendColorPayload", "", core::mem::size_of::<X9nmBlendColorPayload>()),
    ("X9nmBlendColorPayload", "rgba", core::mem::offset_of!(X9nmBlendColorPayload, rgba)),
    ("X9nmSampleMaskPayload", "", core::mem::size_of::<X9nmSampleMaskPayload>()),
    ("X9nmSampleMaskPayload", "mask", core::mem::offset_of!(X9nmSampleMaskPayload, mask)),
    ("X9nmBindPayload", "", core::mem::size_of::<X9nmBindPayload>()),
    ("X9nmBindPayload", "stage", core::mem::offset_of!(X9nmBindPayload, stage)),
    ("X9nmBindPayload", "kind", core::mem::offset_of!(X9nmBindPayload, kind)),
    ("X9nmBindPayload", "index", core::mem::offset_of!(X9nmBindPayload, index)),
    ("X9nmBindPayload", "tail_bytes", core::mem::offset_of!(X9nmBindPayload, tail_bytes)),
    ("X9nmBindPayload", "resource", core::mem::offset_of!(X9nmBindPayload, resource)),
    ("X9nmBindPayload", "handle", core::mem::offset_of!(X9nmBindPayload, handle)),
    ("X9nmBindPayload", "offset", core::mem::offset_of!(X9nmBindPayload, offset)),
    ("X9nmBindPayload", "length", core::mem::offset_of!(X9nmBindPayload, length)),
    ("X9nmBindPayload", "lod_min", core::mem::offset_of!(X9nmBindPayload, lod_min)),
    ("X9nmBindPayload", "lod_max", core::mem::offset_of!(X9nmBindPayload, lod_max)),
    ("X9nmRasterPayload", "", core::mem::size_of::<X9nmRasterPayload>()),
    ("X9nmRasterPayload", "cull_mode", core::mem::offset_of!(X9nmRasterPayload, cull_mode)),
    ("X9nmRasterPayload", "front_winding", core::mem::offset_of!(X9nmRasterPayload, front_winding)),
    ("X9nmRasterPayload", "fill_mode", core::mem::offset_of!(X9nmRasterPayload, fill_mode)),
    ("X9nmRasterPayload", "depth_clip_mode", core::mem::offset_of!(X9nmRasterPayload, depth_clip_mode)),
    ("X9nmDepthBiasPayload", "", core::mem::size_of::<X9nmDepthBiasPayload>()),
    ("X9nmDepthBiasPayload", "bias", core::mem::offset_of!(X9nmDepthBiasPayload, bias)),
    ("X9nmDepthBiasPayload", "slope", core::mem::offset_of!(X9nmDepthBiasPayload, slope)),
    ("X9nmDepthBiasPayload", "clamp", core::mem::offset_of!(X9nmDepthBiasPayload, clamp)),
    ("X9nmDepthBiasPayload", "reserved", core::mem::offset_of!(X9nmDepthBiasPayload, reserved)),
    ("X9nmVisibilityPayload", "", core::mem::size_of::<X9nmVisibilityPayload>()),
    ("X9nmVisibilityPayload", "mode", core::mem::offset_of!(X9nmVisibilityPayload, mode)),
    ("X9nmVisibilityPayload", "reserved", core::mem::offset_of!(X9nmVisibilityPayload, reserved)),
    ("X9nmVisibilityPayload", "offset", core::mem::offset_of!(X9nmVisibilityPayload, offset)),
    ("X9nmThreadgroupMemoryPayload", "", core::mem::size_of::<X9nmThreadgroupMemoryPayload>()),
    ("X9nmThreadgroupMemoryPayload", "index", core::mem::offset_of!(X9nmThreadgroupMemoryPayload, index)),
    ("X9nmThreadgroupMemoryPayload", "bytes", core::mem::offset_of!(X9nmThreadgroupMemoryPayload, bytes)),
    ("X9nmAttachment", "", core::mem::size_of::<X9nmAttachment>()),
    ("X9nmAttachment", "view", core::mem::offset_of!(X9nmAttachment, view)),
    ("X9nmAttachment", "resolve_view", core::mem::offset_of!(X9nmAttachment, resolve_view)),
    ("X9nmAttachment", "level", core::mem::offset_of!(X9nmAttachment, level)),
    ("X9nmAttachment", "slice", core::mem::offset_of!(X9nmAttachment, slice)),
    ("X9nmAttachment", "depth_plane", core::mem::offset_of!(X9nmAttachment, depth_plane)),
    ("X9nmAttachment", "resolve_level", core::mem::offset_of!(X9nmAttachment, resolve_level)),
    ("X9nmAttachment", "resolve_slice", core::mem::offset_of!(X9nmAttachment, resolve_slice)),
    ("X9nmAttachment", "resolve_depth_plane", core::mem::offset_of!(X9nmAttachment, resolve_depth_plane)),
    ("X9nmAttachment", "load_action", core::mem::offset_of!(X9nmAttachment, load_action)),
    ("X9nmAttachment", "store_action", core::mem::offset_of!(X9nmAttachment, store_action)),
    ("X9nmAttachment", "clear", core::mem::offset_of!(X9nmAttachment, clear)),
    ("X9nmRenderPassPayload", "", core::mem::size_of::<X9nmRenderPassPayload>()),
    ("X9nmRenderPassPayload", "width", core::mem::offset_of!(X9nmRenderPassPayload, width)),
    ("X9nmRenderPassPayload", "height", core::mem::offset_of!(X9nmRenderPassPayload, height)),
    ("X9nmRenderPassPayload", "layers", core::mem::offset_of!(X9nmRenderPassPayload, layers)),
    ("X9nmRenderPassPayload", "sample_count", core::mem::offset_of!(X9nmRenderPassPayload, sample_count)),
    ("X9nmRenderPassPayload", "color", core::mem::offset_of!(X9nmRenderPassPayload, color)),
    ("X9nmRenderPassPayload", "depth", core::mem::offset_of!(X9nmRenderPassPayload, depth)),
    ("X9nmRenderPassPayload", "stencil", core::mem::offset_of!(X9nmRenderPassPayload, stencil)),
    ("X9nmRenderPassPayload", "visibility_buffer", core::mem::offset_of!(X9nmRenderPassPayload, visibility_buffer)),
    ("X9nmRenderPassPayload", "color_count", core::mem::offset_of!(X9nmRenderPassPayload, color_count)),
    ("X9nmRenderPassPayload", "flags", core::mem::offset_of!(X9nmRenderPassPayload, flags)),
    ("X9nmRenderPassPayload", "tile_width", core::mem::offset_of!(X9nmRenderPassPayload, tile_width)),
    ("X9nmRenderPassPayload", "tile_height", core::mem::offset_of!(X9nmRenderPassPayload, tile_height)),
    ("X9nmRenderPassPayload", "reserved", core::mem::offset_of!(X9nmRenderPassPayload, reserved)),
    ("X9nmPresentPayload", "", core::mem::size_of::<X9nmPresentPayload>()),
    ("X9nmPresentPayload", "scanout", core::mem::offset_of!(X9nmPresentPayload, scanout)),
    ("X9nmPresentPayload", "source", core::mem::offset_of!(X9nmPresentPayload, source)),
    ("X9nmPresentPayload", "source_view", core::mem::offset_of!(X9nmPresentPayload, source_view)),
    ("X9nmPresentPayload", "present_id", core::mem::offset_of!(X9nmPresentPayload, present_id)),
    ("X9nmPresentPayload", "target_time_ns", core::mem::offset_of!(X9nmPresentPayload, target_time_ns)),
    ("X9nmPresentPayload", "min_duration_ns", core::mem::offset_of!(X9nmPresentPayload, min_duration_ns)),
    ("X9nmPresentPayload", "flags", core::mem::offset_of!(X9nmPresentPayload, flags)),
    ("X9nmPresentPayload", "reserved", core::mem::offset_of!(X9nmPresentPayload, reserved)),
];

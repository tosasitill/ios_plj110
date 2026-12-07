// SPDX-License-Identifier: MIT
//! Generated from schema/command_batch.schema by tools/gen_schema.py. Do not edit.
#![allow(non_camel_case_types, dead_code)]
use crate::resource_contract::*;
use crate::fence_contract::*;

pub const X9NM_COMMAND_BATCH_ABI_MAJOR: u32 = 0;
pub const X9NM_COMMAND_BATCH_ABI_MINOR: u32 = 1;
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
    pub const DRAW_INDIRECT: u16 = 52;
    pub const DRAW_INDEXED_INDIRECT: u16 = 53;
    pub const SET_DEPTH_BIAS: u16 = 54;
    pub const SET_VISIBILITY_RESULT: u16 = 55;
    pub const PRESENT_DRAWABLE: u16 = 60;
}

/// X9nmBatchFlags (bitflags, u32).
pub mod x9nm_batch_flags {
    pub const HAS_PRESENT: u32 = 1;
    pub const NEEDS_TILER: u32 = 2;
    pub const NEEDS_FRAGMENT: u32 = 4;
    pub const NEEDS_COMPUTE: u32 = 8;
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
];

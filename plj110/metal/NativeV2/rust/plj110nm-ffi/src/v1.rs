// SPDX-License-Identifier: MIT
//! Mirrors of the PLJ110Render ABI v1 records (plj110/metal/General/PLJ110RenderABI.h). Operations 0..14
//! keep these exact layouts in ABI v2.
#![allow(dead_code)]

pub const ABI: u32 = 1;
pub const OP_GET_CAPS: u32 = 0;
pub const OP_ALLOCATE: u32 = 1;
pub const OP_IMPORT_HOST: u32 = 2;
pub const OP_RELEASE: u32 = 3;
pub const OP_MAP: u32 = 4;
pub const OP_UNMAP: u32 = 5;
pub const OP_CACHE: u32 = 6;
pub const OP_CREATE_GROUP: u32 = 7;
pub const OP_SUBMIT: u32 = 8;
pub const OP_WAIT: u32 = 9;
pub const OP_DESTROY_GROUP: u32 = 10;
pub const OP_TIMESTAMP: u32 = 11;
pub const OP_SUBMIT_ASYNC: u32 = 12;
pub const OP_FENCE_WAIT: u32 = 13;

pub const GPU_READ: u32 = 1;
pub const GPU_WRITE: u32 = 2;
pub const GPU_EXECUTE: u32 = 4;
pub const CACHE_CLEAN: u32 = 1;
pub const CACHE_INVALIDATE: u32 = 2;
pub const CACHE_ATOM: u64 = 256;
pub const HOST_PAGE: u64 = 16384;
pub const MAX_WAIT_NS: u64 = 10_000_000_000;
pub const MAX_STREAM_BYTES: u64 = 1 << 20;
pub const BUFFER_LIMIT: u64 = 128 << 20;

pub const CAP_BUFFER_OBJECTS: u32 = 1;
pub const CAP_HOST_IMPORT: u32 = 2;
pub const CAP_CSF_SUBMIT: u32 = 4;
pub const CAP_TILER: u32 = 8;
pub const CAP_FRAGMENT: u32 = 16;
pub const CAP_SUBMISSION_CACHE_OWNERSHIP: u32 = 32;
pub const CAP_ASYNC_SUBMIT: u32 = 64;
pub const CAP_DEFERRED_CACHE: u32 = 128;
pub const REQUIRED_CAPS: u32 = CAP_BUFFER_OBJECTS | CAP_HOST_IMPORT | CAP_CSF_SUBMIT | CAP_TILER | CAP_FRAGMENT;
pub const MT6993_GPU_ID: u64 = 0xe880_0010;

pub const KIO_RETURN_SUCCESS: i32 = 0;
pub const KIO_RETURN_NO_MEMORY: i32 = 0xe00002bd_u32 as i32;
pub const KIO_RETURN_NO_RESOURCES: i32 = 0xe00002be_u32 as i32;
pub const KIO_RETURN_BAD_ARGUMENT: i32 = 0xe00002c2_u32 as i32;
pub const KIO_RETURN_UNSUPPORTED: i32 = 0xe00002c7_u32 as i32;
pub const KIO_RETURN_TIMEOUT: i32 = 0xe00002d6_u32 as i32;
pub const KIO_RETURN_NOT_READY: i32 = 0xe00002d8_u32 as i32;
pub const KIO_RETURN_NOT_PERMITTED: i32 = 0xe00002e2_u32 as i32;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Caps {
    pub abi: u32,
    pub bytes: u32,
    pub capabilities: u32,
    pub host_page_bytes: u32,
    pub gpu_id: u64,
    pub gpu_features: u64,
    pub shader_present: u64,
    pub timestamp_frequency: u64,
    pub core_features: u32,
    pub l2_features: u32,
    pub tiler_features: u32,
    pub mem_features: u32,
    pub mmu_features: u32,
    pub max_threads: u32,
    pub max_workgroup_threads: u32,
    pub max_barrier_threads: u32,
    pub thread_features: u32,
    pub tls_alloc: u32,
    pub texture_features: [u32; 4],
    pub afbc_features: u32,
    pub cs_registers: u32,
    pub cs_unpreserved_registers: u32,
    pub max_streams: u32,
    pub max_mappings: u32,
    pub reserved: u32,
    pub va_start: u64,
    pub va_end: u64,
    pub max_buffer_bytes: u64,
    pub max_client_bytes: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Allocation {
    pub abi: u32,
    pub flags: u32,
    pub bytes: u64,
    pub host_address: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Buffer {
    pub abi: u32,
    pub handle: u32,
    pub memory_type: u32,
    pub flags: u32,
    pub bytes: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Handle {
    pub abi: u32,
    pub handle: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Mapping {
    pub abi: u32,
    pub handle: u32,
    pub flags: u32,
    pub reserved: u32,
    pub buffer_offset: u64,
    pub gpu_address: u64,
    pub bytes: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct CacheRequest {
    pub abi: u32,
    pub handle: u32,
    pub operation: u32,
    pub reserved: u32,
    pub offset: u64,
    pub bytes: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Group {
    pub abi: u32,
    pub handle: u32,
    pub stream_count: u32,
    pub priority: u32,
    pub compute_mask: u64,
    pub fragment_mask: u64,
    pub tiler_mask: u64,
    pub max_compute: u32,
    pub max_fragment: u32,
    pub max_tiler: u32,
    pub reserved: u32,
    pub tiler_heap_bytes: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Stream {
    pub index: u32,
    pub reserved: u32,
    pub gpu_address: u64,
    pub bytes: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Submission {
    pub abi: u32,
    pub group: u32,
    pub stream_count: u32,
    pub flags: u32,
    pub submission_id: u64,
    pub streams: [Stream; 3],
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Completion {
    pub abi: u32,
    pub status: u32,
    pub group: u32,
    pub reserved: u32,
    pub submission_id: u64,
    pub completed_id: u64,
    pub fault_status: u32,
    pub exception_type: u32,
    pub fault_address: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct WaitRequest {
    pub abi: u32,
    pub group: u32,
    pub submission_id: u64,
    pub timeout_ns: u64,
}

const _: () = assert!(core::mem::size_of::<Caps>() == 160);
const _: () = assert!(core::mem::size_of::<Allocation>() == 24);
const _: () = assert!(core::mem::size_of::<Buffer>() == 24);
const _: () = assert!(core::mem::size_of::<Mapping>() == 40); // PLJ110RenderABI.h static_assert
const _: () = assert!(core::mem::size_of::<CacheRequest>() == 32);
const _: () = assert!(core::mem::size_of::<Group>() == 64);
const _: () = assert!(core::mem::size_of::<Submission>() == 96); // PLJ110RenderABI.h static_assert
const _: () = assert!(core::mem::size_of::<Completion>() == 48);
const _: () = assert!(core::mem::size_of::<WaitRequest>() == 24);

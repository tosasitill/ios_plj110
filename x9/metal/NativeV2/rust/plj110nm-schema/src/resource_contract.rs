// SPDX-License-Identifier: MIT
//! Generated from schema/resource_contract.schema by tools/gen_schema.py. Do not edit.
#![allow(non_camel_case_types, dead_code)]

pub const PLJ110NM_RESOURCE_CONTRACT_ABI_MAJOR: u32 = 0;
pub const PLJ110NM_RESOURCE_CONTRACT_ABI_MINOR: u32 = 1;
pub const PLJ110NM_HW_MT6993_GPU_ID: u64 = 0xe8800010;
pub const PLJ110NM_HW_HOST_PAGE_BYTES: u64 = 16384;
pub const PLJ110NM_HW_GPU_PAGE_BYTES: u64 = 4096;
pub const PLJ110NM_HW_CACHE_ATOM_BYTES: u64 = 256;
pub const PLJ110NM_HW_RENDER_MIN_VA: u64 = 0x0000000040000000;
pub const PLJ110NM_HW_RENDER_MAX_VA: u64 = 0x0000000400000000;
pub const PLJ110NM_HW_LK_FB_BASE: u64 = 0x00000000fc910000;
pub const PLJ110NM_HW_LK_FB_WIDTH: u64 = 1256;
pub const PLJ110NM_HW_LK_FB_HEIGHT: u64 = 2760;
pub const PLJ110NM_HW_LK_FB_STRIDE_BYTES: u64 = 5120;

/// PLJ110NmBackendKind (values, u32).
pub mod plj110nm_backend_kind {
    pub const INVALID: u32 = 0;
    pub const KERNEL_V1: u32 = 1;
    pub const KERNEL_V2: u32 = 2;
    pub const HOST_MOCK: u32 = 255;
}

/// PLJ110NmResourceKind (values, u16).
pub mod plj110nm_resource_kind {
    pub const INVALID: u16 = 0;
    pub const BUFFER: u16 = 1;
    pub const TEXTURE: u16 = 2;
    pub const TEXTURE_VIEW: u16 = 3;
    pub const HEAP: u16 = 4;
    pub const IOSURFACE_ROOT: u16 = 5;
    pub const IOSURFACE_SHADOW: u16 = 6;
    pub const SCANOUT: u16 = 7;
    pub const CS_STREAM: u16 = 8;
    pub const SHADER_BINARY: u16 = 9;
    pub const DESCRIPTOR_HEAP: u16 = 10;
    pub const TILER_HEAP: u16 = 11;
    pub const TRANSIENT_SLAB: u16 = 12;
}

/// PLJ110NmImageLayout (values, u16).
pub mod plj110nm_image_layout {
    pub const LINEAR: u16 = 0;
    pub const U_INTERLEAVED_16X16: u16 = 1;
    pub const AFBC: u16 = 2;
    pub const AFBC_SCANOUT: u16 = 3;
}

/// PLJ110NmCoherencyMode (values, u32).
pub mod plj110nm_coherency_mode {
    pub const INVALID: u32 = 0;
    pub const NON_COHERENT: u32 = 1;
    pub const HOST_IMPORT_EXPLICIT_MAINT: u32 = 2;
    pub const WRITE_COMBINED: u32 = 3;
}

/// PLJ110NmAccess (bitflags, u32).
pub mod plj110nm_access {
    pub const READ: u32 = 1;
    pub const WRITE: u32 = 2;
    pub const EXECUTE: u32 = 4;
}

/// PLJ110NmVisibilityFlags (bitflags, u32).
pub mod plj110nm_visibility_flags {
    pub const CLEAN_BEFORE_GPU: u32 = 1;
    pub const INVALIDATE_AFTER_GPU: u32 = 2;
    pub const SCANOUT_COMPATIBLE: u32 = 4;
    pub const EXTERNAL_SHARED: u32 = 8;
    pub const ALIASED_IN_HEAP: u32 = 16;
    pub const PURGEABLE: u32 = 32;
    pub const SEED_TRACKED: u32 = 64;
}

/// PLJ110NmRangeOp (values, u32).
pub mod plj110nm_range_op {
    pub const NONE: u32 = 0;
    pub const CLEAN: u32 = 1;
    pub const INVALIDATE: u32 = 2;
    pub const CLEAN_INVALIDATE: u32 = 3;
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmResourceToken {
    pub id: u64,
    pub generation: u32,
    pub kind: u16,
    pub flags: u16,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmResourceToken>() == 16);
const _: () = assert!(core::mem::align_of::<PLJ110NmResourceToken>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceToken, id) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceToken, generation) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceToken, kind) == 12);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceToken, flags) == 14);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmGpuAddress {
    pub va: u64,
    pub address_space_generation: u64,
    pub size_bytes: u64,
    pub align_bytes: u32,
    pub flags: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmGpuAddress>() == 32);
const _: () = assert!(core::mem::align_of::<PLJ110NmGpuAddress>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmGpuAddress, va) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmGpuAddress, address_space_generation) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmGpuAddress, size_bytes) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmGpuAddress, align_bytes) == 24);
const _: () = assert!(core::mem::offset_of!(PLJ110NmGpuAddress, flags) == 28);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmVisibility {
    pub coherency_mode: u32,
    pub cpu_access: u32,
    pub gpu_access: u32,
    pub flags: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmVisibility>() == 16);
const _: () = assert!(core::mem::align_of::<PLJ110NmVisibility>() == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmVisibility, coherency_mode) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmVisibility, cpu_access) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmVisibility, gpu_access) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmVisibility, flags) == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmResourceDescriptor {
    pub token: PLJ110NmResourceToken,
    pub gpu_addr: PLJ110NmGpuAddress,
    pub visibility: PLJ110NmVisibility,
    pub layout: u16,
    pub pixel_format: u16,
    pub width: u32,
    pub height: u32,
    pub stride_bytes: u32,
    pub iosurface_seed: u32,
    pub plane: u32,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmResourceDescriptor>() == 88);
const _: () = assert!(core::mem::align_of::<PLJ110NmResourceDescriptor>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceDescriptor, token) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceDescriptor, gpu_addr) == 16);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceDescriptor, visibility) == 48);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceDescriptor, layout) == 64);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceDescriptor, pixel_format) == 66);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceDescriptor, width) == 68);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceDescriptor, height) == 72);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceDescriptor, stride_bytes) == 76);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceDescriptor, iosurface_seed) == 80);
const _: () = assert!(core::mem::offset_of!(PLJ110NmResourceDescriptor, plane) == 84);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PLJ110NmPhysRange {
    pub bo_handle: u32,
    pub op: u32,
    pub offset: u64,
    pub bytes: u64,
}
const _: () = assert!(core::mem::size_of::<PLJ110NmPhysRange>() == 24);
const _: () = assert!(core::mem::align_of::<PLJ110NmPhysRange>() == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmPhysRange, bo_handle) == 0);
const _: () = assert!(core::mem::offset_of!(PLJ110NmPhysRange, op) == 4);
const _: () = assert!(core::mem::offset_of!(PLJ110NmPhysRange, offset) == 8);
const _: () = assert!(core::mem::offset_of!(PLJ110NmPhysRange, bytes) == 16);

/// (struct, field, offset) rows for tools/gen_schema.py --verify.
pub const RESOURCE_CONTRACT_LAYOUT: &[(&str, &str, usize)] = &[
    ("PLJ110NmResourceToken", "", core::mem::size_of::<PLJ110NmResourceToken>()),
    ("PLJ110NmResourceToken", "id", core::mem::offset_of!(PLJ110NmResourceToken, id)),
    ("PLJ110NmResourceToken", "generation", core::mem::offset_of!(PLJ110NmResourceToken, generation)),
    ("PLJ110NmResourceToken", "kind", core::mem::offset_of!(PLJ110NmResourceToken, kind)),
    ("PLJ110NmResourceToken", "flags", core::mem::offset_of!(PLJ110NmResourceToken, flags)),
    ("PLJ110NmGpuAddress", "", core::mem::size_of::<PLJ110NmGpuAddress>()),
    ("PLJ110NmGpuAddress", "va", core::mem::offset_of!(PLJ110NmGpuAddress, va)),
    ("PLJ110NmGpuAddress", "address_space_generation", core::mem::offset_of!(PLJ110NmGpuAddress, address_space_generation)),
    ("PLJ110NmGpuAddress", "size_bytes", core::mem::offset_of!(PLJ110NmGpuAddress, size_bytes)),
    ("PLJ110NmGpuAddress", "align_bytes", core::mem::offset_of!(PLJ110NmGpuAddress, align_bytes)),
    ("PLJ110NmGpuAddress", "flags", core::mem::offset_of!(PLJ110NmGpuAddress, flags)),
    ("PLJ110NmVisibility", "", core::mem::size_of::<PLJ110NmVisibility>()),
    ("PLJ110NmVisibility", "coherency_mode", core::mem::offset_of!(PLJ110NmVisibility, coherency_mode)),
    ("PLJ110NmVisibility", "cpu_access", core::mem::offset_of!(PLJ110NmVisibility, cpu_access)),
    ("PLJ110NmVisibility", "gpu_access", core::mem::offset_of!(PLJ110NmVisibility, gpu_access)),
    ("PLJ110NmVisibility", "flags", core::mem::offset_of!(PLJ110NmVisibility, flags)),
    ("PLJ110NmResourceDescriptor", "", core::mem::size_of::<PLJ110NmResourceDescriptor>()),
    ("PLJ110NmResourceDescriptor", "token", core::mem::offset_of!(PLJ110NmResourceDescriptor, token)),
    ("PLJ110NmResourceDescriptor", "gpu_addr", core::mem::offset_of!(PLJ110NmResourceDescriptor, gpu_addr)),
    ("PLJ110NmResourceDescriptor", "visibility", core::mem::offset_of!(PLJ110NmResourceDescriptor, visibility)),
    ("PLJ110NmResourceDescriptor", "layout", core::mem::offset_of!(PLJ110NmResourceDescriptor, layout)),
    ("PLJ110NmResourceDescriptor", "pixel_format", core::mem::offset_of!(PLJ110NmResourceDescriptor, pixel_format)),
    ("PLJ110NmResourceDescriptor", "width", core::mem::offset_of!(PLJ110NmResourceDescriptor, width)),
    ("PLJ110NmResourceDescriptor", "height", core::mem::offset_of!(PLJ110NmResourceDescriptor, height)),
    ("PLJ110NmResourceDescriptor", "stride_bytes", core::mem::offset_of!(PLJ110NmResourceDescriptor, stride_bytes)),
    ("PLJ110NmResourceDescriptor", "iosurface_seed", core::mem::offset_of!(PLJ110NmResourceDescriptor, iosurface_seed)),
    ("PLJ110NmResourceDescriptor", "plane", core::mem::offset_of!(PLJ110NmResourceDescriptor, plane)),
    ("PLJ110NmPhysRange", "", core::mem::size_of::<PLJ110NmPhysRange>()),
    ("PLJ110NmPhysRange", "bo_handle", core::mem::offset_of!(PLJ110NmPhysRange, bo_handle)),
    ("PLJ110NmPhysRange", "op", core::mem::offset_of!(PLJ110NmPhysRange, op)),
    ("PLJ110NmPhysRange", "offset", core::mem::offset_of!(PLJ110NmPhysRange, offset)),
    ("PLJ110NmPhysRange", "bytes", core::mem::offset_of!(PLJ110NmPhysRange, bytes)),
];

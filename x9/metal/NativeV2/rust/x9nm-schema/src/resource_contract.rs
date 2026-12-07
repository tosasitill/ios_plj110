// SPDX-License-Identifier: MIT
//! Generated from schema/resource_contract.schema by tools/gen_schema.py. Do not edit.
#![allow(non_camel_case_types, dead_code)]

pub const X9NM_RESOURCE_CONTRACT_ABI_MAJOR: u32 = 0;
pub const X9NM_RESOURCE_CONTRACT_ABI_MINOR: u32 = 1;
pub const X9NM_HW_MT6993_GPU_ID: u64 = 0xe8800010;
pub const X9NM_HW_HOST_PAGE_BYTES: u64 = 16384;
pub const X9NM_HW_GPU_PAGE_BYTES: u64 = 4096;
pub const X9NM_HW_CACHE_ATOM_BYTES: u64 = 256;
pub const X9NM_HW_RENDER_MIN_VA: u64 = 0x0000000040000000;
pub const X9NM_HW_RENDER_MAX_VA: u64 = 0x0000000400000000;
pub const X9NM_HW_LK_FB_BASE: u64 = 0x00000000fc910000;
pub const X9NM_HW_LK_FB_WIDTH: u64 = 1256;
pub const X9NM_HW_LK_FB_HEIGHT: u64 = 2760;
pub const X9NM_HW_LK_FB_STRIDE_BYTES: u64 = 5120;

/// X9nmBackendKind (values, u32).
pub mod x9nm_backend_kind {
    pub const INVALID: u32 = 0;
    pub const KERNEL_V1: u32 = 1;
    pub const KERNEL_V2: u32 = 2;
    pub const HOST_MOCK: u32 = 255;
}

/// X9nmResourceKind (values, u16).
pub mod x9nm_resource_kind {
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

/// X9nmImageLayout (values, u16).
pub mod x9nm_image_layout {
    pub const LINEAR: u16 = 0;
    pub const U_INTERLEAVED_16X16: u16 = 1;
    pub const AFBC: u16 = 2;
    pub const AFBC_SCANOUT: u16 = 3;
}

/// X9nmCoherencyMode (values, u32).
pub mod x9nm_coherency_mode {
    pub const INVALID: u32 = 0;
    pub const NON_COHERENT: u32 = 1;
    pub const HOST_IMPORT_EXPLICIT_MAINT: u32 = 2;
    pub const WRITE_COMBINED: u32 = 3;
}

/// X9nmAccess (bitflags, u32).
pub mod x9nm_access {
    pub const READ: u32 = 1;
    pub const WRITE: u32 = 2;
    pub const EXECUTE: u32 = 4;
}

/// X9nmVisibilityFlags (bitflags, u32).
pub mod x9nm_visibility_flags {
    pub const CLEAN_BEFORE_GPU: u32 = 1;
    pub const INVALIDATE_AFTER_GPU: u32 = 2;
    pub const SCANOUT_COMPATIBLE: u32 = 4;
    pub const EXTERNAL_SHARED: u32 = 8;
    pub const ALIASED_IN_HEAP: u32 = 16;
    pub const PURGEABLE: u32 = 32;
    pub const SEED_TRACKED: u32 = 64;
}

/// X9nmRangeOp (values, u32).
pub mod x9nm_range_op {
    pub const NONE: u32 = 0;
    pub const CLEAN: u32 = 1;
    pub const INVALIDATE: u32 = 2;
    pub const CLEAN_INVALIDATE: u32 = 3;
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmResourceToken {
    pub id: u64,
    pub generation: u32,
    pub kind: u16,
    pub flags: u16,
}
const _: () = assert!(core::mem::size_of::<X9nmResourceToken>() == 16);
const _: () = assert!(core::mem::align_of::<X9nmResourceToken>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmResourceToken, id) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmResourceToken, generation) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmResourceToken, kind) == 12);
const _: () = assert!(core::mem::offset_of!(X9nmResourceToken, flags) == 14);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmGpuAddress {
    pub va: u64,
    pub address_space_generation: u64,
    pub size_bytes: u64,
    pub align_bytes: u32,
    pub flags: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmGpuAddress>() == 32);
const _: () = assert!(core::mem::align_of::<X9nmGpuAddress>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmGpuAddress, va) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmGpuAddress, address_space_generation) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmGpuAddress, size_bytes) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmGpuAddress, align_bytes) == 24);
const _: () = assert!(core::mem::offset_of!(X9nmGpuAddress, flags) == 28);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmVisibility {
    pub coherency_mode: u32,
    pub cpu_access: u32,
    pub gpu_access: u32,
    pub flags: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmVisibility>() == 16);
const _: () = assert!(core::mem::align_of::<X9nmVisibility>() == 4);
const _: () = assert!(core::mem::offset_of!(X9nmVisibility, coherency_mode) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmVisibility, cpu_access) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmVisibility, gpu_access) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmVisibility, flags) == 12);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmResourceDescriptor {
    pub token: X9nmResourceToken,
    pub gpu_addr: X9nmGpuAddress,
    pub visibility: X9nmVisibility,
    pub layout: u16,
    pub pixel_format: u16,
    pub width: u32,
    pub height: u32,
    pub stride_bytes: u32,
    pub iosurface_seed: u32,
    pub plane: u32,
}
const _: () = assert!(core::mem::size_of::<X9nmResourceDescriptor>() == 88);
const _: () = assert!(core::mem::align_of::<X9nmResourceDescriptor>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmResourceDescriptor, token) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmResourceDescriptor, gpu_addr) == 16);
const _: () = assert!(core::mem::offset_of!(X9nmResourceDescriptor, visibility) == 48);
const _: () = assert!(core::mem::offset_of!(X9nmResourceDescriptor, layout) == 64);
const _: () = assert!(core::mem::offset_of!(X9nmResourceDescriptor, pixel_format) == 66);
const _: () = assert!(core::mem::offset_of!(X9nmResourceDescriptor, width) == 68);
const _: () = assert!(core::mem::offset_of!(X9nmResourceDescriptor, height) == 72);
const _: () = assert!(core::mem::offset_of!(X9nmResourceDescriptor, stride_bytes) == 76);
const _: () = assert!(core::mem::offset_of!(X9nmResourceDescriptor, iosurface_seed) == 80);
const _: () = assert!(core::mem::offset_of!(X9nmResourceDescriptor, plane) == 84);

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct X9nmPhysRange {
    pub bo_handle: u32,
    pub op: u32,
    pub offset: u64,
    pub bytes: u64,
}
const _: () = assert!(core::mem::size_of::<X9nmPhysRange>() == 24);
const _: () = assert!(core::mem::align_of::<X9nmPhysRange>() == 8);
const _: () = assert!(core::mem::offset_of!(X9nmPhysRange, bo_handle) == 0);
const _: () = assert!(core::mem::offset_of!(X9nmPhysRange, op) == 4);
const _: () = assert!(core::mem::offset_of!(X9nmPhysRange, offset) == 8);
const _: () = assert!(core::mem::offset_of!(X9nmPhysRange, bytes) == 16);

/// (struct, field, offset) rows for tools/gen_schema.py --verify.
pub const RESOURCE_CONTRACT_LAYOUT: &[(&str, &str, usize)] = &[
    ("X9nmResourceToken", "", core::mem::size_of::<X9nmResourceToken>()),
    ("X9nmResourceToken", "id", core::mem::offset_of!(X9nmResourceToken, id)),
    ("X9nmResourceToken", "generation", core::mem::offset_of!(X9nmResourceToken, generation)),
    ("X9nmResourceToken", "kind", core::mem::offset_of!(X9nmResourceToken, kind)),
    ("X9nmResourceToken", "flags", core::mem::offset_of!(X9nmResourceToken, flags)),
    ("X9nmGpuAddress", "", core::mem::size_of::<X9nmGpuAddress>()),
    ("X9nmGpuAddress", "va", core::mem::offset_of!(X9nmGpuAddress, va)),
    ("X9nmGpuAddress", "address_space_generation", core::mem::offset_of!(X9nmGpuAddress, address_space_generation)),
    ("X9nmGpuAddress", "size_bytes", core::mem::offset_of!(X9nmGpuAddress, size_bytes)),
    ("X9nmGpuAddress", "align_bytes", core::mem::offset_of!(X9nmGpuAddress, align_bytes)),
    ("X9nmGpuAddress", "flags", core::mem::offset_of!(X9nmGpuAddress, flags)),
    ("X9nmVisibility", "", core::mem::size_of::<X9nmVisibility>()),
    ("X9nmVisibility", "coherency_mode", core::mem::offset_of!(X9nmVisibility, coherency_mode)),
    ("X9nmVisibility", "cpu_access", core::mem::offset_of!(X9nmVisibility, cpu_access)),
    ("X9nmVisibility", "gpu_access", core::mem::offset_of!(X9nmVisibility, gpu_access)),
    ("X9nmVisibility", "flags", core::mem::offset_of!(X9nmVisibility, flags)),
    ("X9nmResourceDescriptor", "", core::mem::size_of::<X9nmResourceDescriptor>()),
    ("X9nmResourceDescriptor", "token", core::mem::offset_of!(X9nmResourceDescriptor, token)),
    ("X9nmResourceDescriptor", "gpu_addr", core::mem::offset_of!(X9nmResourceDescriptor, gpu_addr)),
    ("X9nmResourceDescriptor", "visibility", core::mem::offset_of!(X9nmResourceDescriptor, visibility)),
    ("X9nmResourceDescriptor", "layout", core::mem::offset_of!(X9nmResourceDescriptor, layout)),
    ("X9nmResourceDescriptor", "pixel_format", core::mem::offset_of!(X9nmResourceDescriptor, pixel_format)),
    ("X9nmResourceDescriptor", "width", core::mem::offset_of!(X9nmResourceDescriptor, width)),
    ("X9nmResourceDescriptor", "height", core::mem::offset_of!(X9nmResourceDescriptor, height)),
    ("X9nmResourceDescriptor", "stride_bytes", core::mem::offset_of!(X9nmResourceDescriptor, stride_bytes)),
    ("X9nmResourceDescriptor", "iosurface_seed", core::mem::offset_of!(X9nmResourceDescriptor, iosurface_seed)),
    ("X9nmResourceDescriptor", "plane", core::mem::offset_of!(X9nmResourceDescriptor, plane)),
    ("X9nmPhysRange", "", core::mem::size_of::<X9nmPhysRange>()),
    ("X9nmPhysRange", "bo_handle", core::mem::offset_of!(X9nmPhysRange, bo_handle)),
    ("X9nmPhysRange", "op", core::mem::offset_of!(X9nmPhysRange, op)),
    ("X9nmPhysRange", "offset", core::mem::offset_of!(X9nmPhysRange, offset)),
    ("X9nmPhysRange", "bytes", core::mem::offset_of!(X9nmPhysRange, bytes)),
];

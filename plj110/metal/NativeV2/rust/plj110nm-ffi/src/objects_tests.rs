// SPDX-License-Identifier: MIT
//! C-ABI tests of the Phase 4 descriptor objects against the tests.rs mock device: create and
//! destroy, heap slot reuse, descriptor bytes landing in the device heaps (checked against the
//! planner's encoding), refused resource ids and views, and heap exhaustion.

use super::*;
use crate::device::{SAMPLER_HEAP_CAP, TEXTURE_HEAP_CAP};
use crate::tests::{open, Mock};
use plj110nm_plan::desc as plan;
use plj110nm_plan::resource::TextureDesc;

/// The view under test: 64x40 RGBA8, three levels, U-interleaved 16x16 layout, identity swizzle.
fn plan_view(resource_bytes_unused: u64) -> plan::TextureViewDesc {
    let _ = resource_bytes_unused;
    plan::TextureViewDesc {
        texture: TextureDesc { format: 70, width: 64, height: 40, depth: 1, layers: 1, levels: 3, samples: 1, layout: plj110nm_schema::plj110nm_image_layout::U_INTERLEAVED_16X16, row_stride: 0 },
        byte_offset: 0,
        pixel_format: 70,
        texture_type: plan::mtl::TEXTURE_TYPE_2D,
        base_level: 0,
        level_count: 3,
        base_layer: 0,
        layer_count: 1,
        swizzle: [2, 3, 4, 5],
        usage: 1,
    }
}

fn view_in(resource: u64, v: &plan::TextureViewDesc) -> PLJ110NmTextureViewDesc {
    PLJ110NmTextureViewDesc {
        resource,
        byte_offset: v.byte_offset,
        texture: PLJ110NmTextureDesc {
            pixel_format: v.texture.format,
            width: v.texture.width,
            height: v.texture.height,
            depth: v.texture.depth,
            layers: v.texture.layers,
            levels: v.texture.levels,
            samples: v.texture.samples,
            layout: u32::from(v.texture.layout),
            row_stride: v.texture.row_stride,
        },
        pixel_format: v.pixel_format,
        texture_type: v.texture_type,
        base_level: v.base_level,
        level_count: v.level_count,
        base_layer: v.base_layer,
        layer_count: v.layer_count,
        swizzle: v.swizzle,
        usage: v.usage,
    }
}

fn sampler_in() -> PLJ110NmSamplerDesc {
    PLJ110NmSamplerDesc { min_filter: 1, mag_filter: 1, mip_filter: 2, s: 2, t: 2, r: 2, border_color: 0, compare: 0, max_anisotropy: 1, normalized: 1, lod_average: 0, support_argument_buffers: 1, lod_min: 0.0, lod_max: 16.0 }
}

fn create_sampler(dev: *mut PLJ110NmDevice) -> (u64, [u8; 32]) {
    let (mut h, mut bytes) = (0u64, [0u8; 32]);
    let s = sampler_in();
    assert_eq!(unsafe { plj110nm_sampler_create(dev, &s, &mut h, bytes.as_mut_ptr()) }, OK);
    (h, bytes)
}

fn sampler_slot(dev: *mut PLJ110NmDevice, h: u64) -> u64 {
    let mut id = u64::MAX;
    assert_eq!(unsafe { plj110nm_sampler_resource_id(dev, h, &mut id) }, OK);
    id
}

fn new_buffer(dev: *mut PLJ110NmDevice, bytes: u64) -> PLJ110NmResourceInfo {
    let mut info: PLJ110NmResourceInfo = unsafe { std::mem::zeroed() };
    assert_eq!(unsafe { plj110nm_buffer_create(dev, bytes, &mut info) }, OK);
    info
}

#[test]
fn sampler_fills_its_heap_slot_and_slots_are_reused() {
    let (_m, dev) = open(Mock::default());
    let (a, a_bytes) = create_sampler(dev);
    let (b, _) = create_sampler(dev);
    assert_ne!(a, b, "handles are distinct");
    assert_eq!(sampler_slot(dev, a), 1);
    assert_eq!(sampler_slot(dev, b), 2);
    let (_, heap) = unsafe { (*dev).0.heap_probe(1, 32, 32) };
    assert_eq!(heap, a_bytes.to_vec(), "descriptor bytes are in SAMPLER slot 1");
    unsafe { plj110nm_sampler_destroy(dev, a) };
    assert_eq!(unsafe { plj110nm_sampler_resource_id(dev, a, &mut 0) }, ERR_INVALID_ARG, "destroyed handle is gone");
    let (c, _) = create_sampler(dev);
    assert_eq!(sampler_slot(dev, c), 1, "slot 1 is reused once no commit is pending");
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn texture_view_writes_descriptor_and_plane_array_matching_the_planner() {
    let (_m, dev) = open(Mock::default());
    let buf = new_buffer(dev, 1 << 20);
    let pv = plan_view(0);
    let v = view_in(buf.id, &pv);
    let (mut h, mut desc) = (0u64, [0u8; 32]);
    assert_eq!(unsafe { plj110nm_texture_view_create(dev, &v, &mut h, desc.as_mut_ptr()) }, OK);
    let mut id = u64::MAX;
    assert_eq!(unsafe { plj110nm_texture_view_resource_id(dev, h, &mut id) }, OK);
    assert_eq!(id, 1, "first TEXTURE slot (0 reserved as null sentinel)");
    let (_, heap) = unsafe { (*dev).0.heap_probe(0, 32, 32) };
    assert_eq!(heap, desc.to_vec(), "descriptor bytes are in TEXTURE slot 1");
    // surfaces (bits 128..191) point into the plane pool; the planes there are the planner's encoding
    let surfaces = u64::from_le_bytes(desc[16..24].try_into().unwrap());
    let (pool_va, _) = unsafe { (*dev).0.heap_probe(2, 0, 0) };
    let off = surfaces - pool_va;
    let want = plan::texture(&pv, buf.gpu_va, surfaces).unwrap();
    let (_, planes) = unsafe { (*dev).0.heap_probe(2, off, want.planes.len()) };
    assert_eq!(planes, want.planes, "plane array in the pool");
    assert_eq!(want.descriptor, desc);
    unsafe { plj110nm_texture_view_destroy(dev, h) };
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn bad_resource_ids_and_oversized_views_are_refused() {
    let (_m, dev) = open(Mock::default());
    let small = new_buffer(dev, 4096);
    let (mut h, mut desc) = (0u64, [0u8; 32]);
    let pv = plan_view(0);
    let unknown = view_in(9999, &pv);
    assert_eq!(unsafe { plj110nm_texture_view_create(dev, &unknown, &mut h, desc.as_mut_ptr()) }, ERR_INVALID_ARG, "unknown resource id");
    let mut big = pv;
    big.texture.width = 512;
    big.texture.height = 512;
    big.texture.levels = 1;
    big.level_count = 1;
    let too_big = view_in(small.id, &big);
    assert_eq!(unsafe { plj110nm_texture_view_create(dev, &too_big, &mut h, desc.as_mut_ptr()) }, ERR_INVALID_ARG, "view larger than its resource");
    let big_enough = new_buffer(dev, 1 << 20);
    let mut unsupported = view_in(big_enough.id, &pv);
    unsupported.texture_type = plan::mtl::TEXTURE_TYPE_BUFFER;
    unsupported.texture.height = 1;
    unsupported.texture.levels = 1;
    unsupported.level_count = 1;
    assert_eq!(unsafe { plj110nm_texture_view_create(dev, &unsupported, &mut h, desc.as_mut_ptr()) }, ERR_UNSUPPORTED, "tiled texture buffer views are not lowered");
    let mut bad_layout = view_in(big_enough.id, &pv);
    bad_layout.texture.layout = 0x1_0000;
    assert_eq!(unsafe { plj110nm_texture_view_create(dev, &bad_layout, &mut h, desc.as_mut_ptr()) }, ERR_INVALID_ARG);
    assert_eq!(unsafe { plj110nm_texture_view_create(dev, std::ptr::null(), &mut h, desc.as_mut_ptr()) }, ERR_INVALID_ARG);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn sampled_depth_etc2_and_buffer_views_get_descriptor_slots() {
    let (_m, dev) = open(Mock::default());
    let buf = new_buffer(dev, 1 << 20);
    let mk = |format: u32, w: u32, h: u32, ttype: u32, layout: u16, usage: u32| {
        let pv = plan::TextureViewDesc {
            texture: TextureDesc { format, width: w, height: h, depth: 1, layers: 1, levels: 1, samples: 1, layout, row_stride: 0 },
            byte_offset: 0,
            pixel_format: format,
            texture_type: ttype,
            base_level: 0,
            level_count: 1,
            base_layer: 0,
            layer_count: 1,
            swizzle: [2, 3, 4, 5],
            usage,
        };
        (pv, view_in(buf.id, &pv))
    };
    let linear = plj110nm_schema::plj110nm_image_layout::LINEAR;
    // Depth32Float with shaderRead|renderTarget (shadow map): slot + sampled descriptor.
    let (pv, v) = mk(252, 64, 48, plan::mtl::TEXTURE_TYPE_2D, linear, plan::mtl::USAGE_SHADER_READ | plan::mtl::USAGE_RENDER_TARGET);
    let (mut h, mut desc) = (0u64, [0u8; 32]);
    assert_eq!(unsafe { plj110nm_texture_view_create(dev, &v, &mut h, desc.as_mut_ptr()) }, OK, "sampled depth view");
    let mut id = u64::MAX;
    assert_eq!(unsafe { plj110nm_texture_view_resource_id(dev, h, &mut id) }, OK);
    assert_eq!(id, 1, "sampled depth view takes TEXTURE slot 1 (0 reserved)");
    assert_ne!(desc, [0u8; 32], "sampled depth descriptor is encoded, not zeroed");
    let surfaces = u64::from_le_bytes(desc[16..24].try_into().unwrap());
    assert_eq!(plan::texture(&pv, buf.gpu_va, surfaces).unwrap().descriptor, desc, "descriptor matches the planner");
    unsafe { plj110nm_texture_view_destroy(dev, h) };
    // Depth32Float render-target only: attachment view, no slot, zero descriptor (unchanged path).
    let (_, v) = mk(252, 64, 48, plan::mtl::TEXTURE_TYPE_2D, linear, plan::mtl::USAGE_RENDER_TARGET);
    assert_eq!(unsafe { plj110nm_texture_view_create(dev, &v, &mut h, desc.as_mut_ptr()) }, OK, "attachment depth view");
    assert_eq!(desc, [0u8; 32], "attachment-only depth descriptor stays zero");
    assert_eq!(unsafe { plj110nm_texture_view_resource_id(dev, h, &mut id) }, ERR_INVALID_ARG, "attachment-only view has no slot");
    unsafe { plj110nm_texture_view_destroy(dev, h) };
    // Stencil8 sampled, ETC2_RGBA8 sampled, and a texture buffer view all take slots.
    for (format, w, hgt, ttype) in [
        (253u32, 64u32, 48u32, plan::mtl::TEXTURE_TYPE_2D),
        (178, 64, 40, plan::mtl::TEXTURE_TYPE_2D),
        (70, 100, 1, plan::mtl::TEXTURE_TYPE_BUFFER),
    ] {
        let (_, v) = mk(format, w, hgt, ttype, linear, plan::mtl::USAGE_SHADER_READ);
        assert_eq!(unsafe { plj110nm_texture_view_create(dev, &v, &mut h, desc.as_mut_ptr()) }, OK, "format {format} view");
        assert_eq!(unsafe { plj110nm_texture_view_resource_id(dev, h, &mut id) }, OK, "format {format} slot");
        assert_ne!(desc, [0u8; 32], "format {format} descriptor encoded");
        unsafe { plj110nm_texture_view_destroy(dev, h) };
    }
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn heap_exhaustion_is_no_memory_and_a_destroyed_slot_comes_back() {
    let (_m, dev) = open(Mock::default());
    let handles: Vec<u64> = (1..SAMPLER_HEAP_CAP).map(|_| create_sampler(dev).0).collect();
    let (mut h, mut bytes) = (0u64, [0u8; 32]);
    let s = sampler_in();
    assert_eq!(unsafe { plj110nm_sampler_create(dev, &s, &mut h, bytes.as_mut_ptr()) }, ERR_NO_MEMORY);
    unsafe { plj110nm_sampler_destroy(dev, handles[4]) };
    let (again, _) = create_sampler(dev);
    assert_eq!(sampler_slot(dev, again), 5);
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn depth_stencil_states_and_handle_kinds_stay_separate() {
    let (_m, dev) = open(Mock::default());
    let ds = PLJ110NmDepthStencilDesc {
        depth_compare: 3,
        depth_write: 1,
        stencil_enabled: 1,
        reserved: 0,
        front: PLJ110NmStencilDesc { compare: 7, fail: 2, depth_fail: 0, pass: 3, read_mask: 0xff, write_mask: 0xff },
        back: PLJ110NmStencilDesc::default(),
    };
    let mut state = 0u64;
    assert_eq!(unsafe { plj110nm_depth_stencil_create(dev, &ds, &mut state) }, OK);
    assert_ne!(state, 0);
    let want = plan::depth_stencil(&plan::DepthStencilDesc {
        depth_compare: 3,
        depth_write: true,
        stencil_enabled: true,
        front: plan::StencilFace { compare: 7, fail: 2, depth_fail: 0, pass: 3, read_mask: 0xff, write_mask: 0xff },
        back: plan::StencilFace::default(),
    })
    .unwrap();
    assert_eq!(unsafe { (*dev).0.depth_stencil_descriptor(state) }.ok(), Some(want));
    let mut bad = ds;
    bad.front.compare = 9;
    assert_eq!(unsafe { plj110nm_depth_stencil_create(dev, &bad, &mut state) }, ERR_INVALID_ARG, "compare out of range");
    assert_eq!(unsafe { plj110nm_depth_stencil_create(dev, std::ptr::null(), &mut state) }, ERR_INVALID_ARG);
    // destroying with another kind of handle, or an unknown one, changes nothing
    let (s, _) = create_sampler(dev);
    unsafe { plj110nm_texture_view_destroy(dev, s) };
    unsafe { plj110nm_depth_stencil_destroy(dev, s) };
    unsafe { plj110nm_depth_stencil_destroy(dev, 0xdead_beef) };
    assert_eq!(sampler_slot(dev, s), 1, "sampler untouched by the wrong-kind destroys");
    unsafe { plj110nm_depth_stencil_destroy(dev, state) };
    unsafe { plj110nm_device_close(dev) };
}

#[test]
fn descriptor_heap_info_reports_both_tables() {
    let (_m, dev) = open(Mock::default());
    let mut info = [0u64; 4];
    assert_eq!(unsafe { plj110nm_descriptor_heap_info(dev, &mut info) }, OK);
    assert_ne!(info[0], 0);
    assert_ne!(info[1], 0);
    assert_ne!(info[0], info[1]);
    assert_eq!(info[2], u64::from(TEXTURE_HEAP_CAP));
    assert_eq!(info[3], u64::from(SAMPLER_HEAP_CAP));
    assert_eq!(unsafe { plj110nm_descriptor_heap_info(dev, std::ptr::null_mut()) }, ERR_INVALID_ARG);
    unsafe { plj110nm_device_close(dev) };
}

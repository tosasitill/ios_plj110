// SPDX-License-Identifier: MIT
//! Render passes without draws through the C ABI: texture views of device buffers are the
//! attachments, the recorded batch commits through x9nm_batch_commit_recorded to the mock kernel,
//! and the submission must carry the fragment stream on the fragment subqueue.

use super::*;
use crate::tests::{open, Mock};
use x9nm_plan::desc as plan;
use x9nm_plan::mali_v14::enums::cs_opcode;
use x9nm_plan::render::{load, store};
use x9nm_plan::csf::{SUBQUEUE_COMPUTE, SUBQUEUE_FRAGMENT};

/// Recorder arrays built the way objc/x9nm_record.h does (8-byte aligned payloads).
#[derive(Default)]
struct Built {
    cmds: Vec<X9nmCommand>,
    payload: Vec<u8>,
}

impl Built {
    fn push(&mut self, opcode: u16, payload: &[u8]) {
        let (payload_offset, payload_bytes) = if payload.is_empty() {
            (0, 0)
        } else {
            let at = (self.payload.len() + 7) & !7;
            self.payload.resize(at, 0);
            self.payload.extend_from_slice(payload);
            (at as u32, payload.len() as u32)
        };
        self.cmds.push(X9nmCommand { opcode, flags: 0, payload_offset, payload_bytes, pass_id: 0 });
    }

    fn view(&self) -> X9nmRecorder {
        X9nmRecorder {
            cmds: self.cmds.as_ptr(),
            cmd_count: self.cmds.len() as u32,
            cmd_cap: self.cmds.capacity() as u32,
            payload: self.payload.as_ptr(),
            payload_bytes: self.payload.len() as u32,
            payload_cap: self.payload.capacity() as u32,
            resources: core::ptr::null(),
            resource_count: 0,
            resource_cap: 0,
            ranges: core::ptr::null(),
            range_count: 0,
            range_cap: 0,
            pass_id: 0,
            error: 0,
        }
    }
}

fn bytes_of<T: Copy>(v: &T) -> &[u8] {
    unsafe { core::slice::from_raw_parts((v as *const T).cast::<u8>(), core::mem::size_of::<T>()) }
}

fn buffer(dev: *mut X9nmDevice, bytes: u64) -> u64 {
    let mut info: X9nmResourceInfo = unsafe { std::mem::zeroed() };
    assert_eq!(unsafe { x9nm_buffer_create(dev, bytes, &mut info) }, OK);
    info.id
}

fn view(resource: u64, format: u32, pixel: u32) -> X9nmTextureViewDesc {
    X9nmTextureViewDesc {
        resource,
        byte_offset: 0,
        texture: X9nmTextureDesc {
            pixel_format: format,
            width: 64,
            height: 48,
            depth: 1,
            layers: 1,
            levels: 1,
            samples: 1,
            layout: u32::from(x9nm_schema::x9nm_image_layout::LINEAR),
            row_stride: 0,
        },
        pixel_format: pixel,
        texture_type: plan::mtl::TEXTURE_TYPE_2D,
        base_level: 0,
        level_count: 1,
        base_layer: 0,
        layer_count: 1,
        swizzle: [2, 3, 4, 5],
        usage: plan::mtl::USAGE_RENDER_TARGET,
    }
}

fn texture_view(dev: *mut X9nmDevice, v: &X9nmTextureViewDesc) -> u64 {
    let (mut h, mut desc) = (0u64, [0u8; 32]);
    assert_eq!(unsafe { x9nm_texture_view_create(dev, v, &mut h, desc.as_mut_ptr()) }, OK);
    h
}

fn attachment(view: u64, load: u32, store: u32, clear: [f64; 4]) -> X9nmAttachment {
    X9nmAttachment { view, load_action: load, store_action: store, clear, ..Default::default() }
}

/// BGRA8 colour cleared to (1,0,0,1) and Depth32Float cleared to 1.0, both written back.
fn clear_pass(color: u64, depth: u64) -> X9nmRenderPassPayload {
    let mut p = X9nmRenderPassPayload { width: 64, height: 48, sample_count: 1, color_count: 1, flags: 1, ..Default::default() };
    p.color[0] = attachment(color, load::CLEAR, store::STORE, [1.0, 0.0, 0.0, 1.0]);
    p.depth = attachment(depth, load::CLEAR, store::STORE, [1.0, 0.0, 0.0, 0.0]);
    p
}

fn queue(dev: *mut X9nmDevice) -> u32 {
    let mut q = 0;
    assert_eq!(unsafe { x9nm_queue_create(dev, &mut q) }, OK);
    q
}

#[test]
fn clear_pass_commits_its_fragment_stream_on_the_fragment_subqueue() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let depth = texture_view(dev, &view(buffer(dev, 1 << 20), 252, 252));
    let mut rec = Built::default();
    rec.push(x9nm_opcode::BEGIN_RENDER_PASS, bytes_of(&clear_pass(color, depth)));
    rec.push(x9nm_opcode::END_RENDER_PASS, &[]);
    let mut t = X9nmFenceToken::default();
    assert_eq!(unsafe { x9nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(unsafe { x9nm_fence_wait(dev, t, 0) }, OK);
    let mm = m.lock().unwrap();
    assert_eq!(mm.indices, vec![SUBQUEUE_COMPUTE, SUBQUEUE_FRAGMENT], "main stream then fragment stream in one submission");
    let frag = &mm.streams[1];
    assert!(frag.iter().any(|w| (w >> 56) as u32 == cs_opcode::RUN_FRAGMENT2), "RUN_FRAGMENT2 reached the GPU");
    assert_eq!(mm.streams[0], vec![0u64], "no compute work: the main stream is a NOP");
}

#[test]
fn unsupported_pass_is_refused_and_the_device_survives() {
    let (m, dev) = open(Mock::default());
    let q = queue(dev);
    let color = texture_view(dev, &view(buffer(dev, 1 << 20), 80, 80));
    let mut p = clear_pass(color, 0);
    p.color[0].load_action = load::LOAD;
    let mut rec = Built::default();
    rec.push(x9nm_opcode::BEGIN_RENDER_PASS, bytes_of(&p));
    rec.push(x9nm_opcode::END_RENDER_PASS, &[]);
    let mut t = X9nmFenceToken::default();
    assert_eq!(unsafe { x9nm_batch_commit_recorded(dev, q, &rec.view(), core::ptr::null(), 0, 0, &mut t) }, ERR_UNSUPPORTED);
    assert_eq!(m.lock().unwrap().streams.len(), 0, "nothing reached the kernel");

    let mut good = Built::default();
    p.color[0].load_action = load::CLEAR;
    good.push(x9nm_opcode::BEGIN_RENDER_PASS, bytes_of(&p));
    good.push(x9nm_opcode::END_RENDER_PASS, &[]);
    assert_eq!(unsafe { x9nm_batch_commit_recorded(dev, q, &good.view(), core::ptr::null(), 0, 0, &mut t) }, OK);
    assert_eq!(unsafe { x9nm_fence_wait(dev, t, 0) }, OK);
    assert_eq!(m.lock().unwrap().streams.len(), 2, "the valid pass reaches the GPU");
    unsafe { x9nm_device_close(dev) };
}

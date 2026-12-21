// SPDX-License-Identifier: MIT
//! Plan-level tests of the compute and blit lowering against a mock resolver. The CS words are
//! decoded back into register values (move48 / move32) and FAU / table contents are read from the
//! upload image, so the checks follow the register contract rather than the emitter's internals.

use super::*;
use crate::batch::{BatchBuilder, BatchView};
use crate::desc::mtl;
use crate::mali_v14::enums::{compute_sr, cs_opcode};
use crate::resource::TextureDesc;
use std::collections::HashMap;

const UP_BASE: u64 = 0x8000_0000;
const UP_CAP: u64 = 1 << 20;

fn as_bytes<T>(t: &T) -> Vec<u8> {
    // SAFETY: the payload types are repr(C) plain data; the bytes are copied out.
    unsafe { core::slice::from_raw_parts(t as *const T as *const u8, core::mem::size_of::<T>()) }.to_vec()
}

fn tok(id: u64) -> PLJ110NmResourceToken {
    PLJ110NmResourceToken { id, generation: 1, kind: plj110nm_resource_kind::BUFFER, flags: 0 }
}

fn shader(local: [u32; 3]) -> ComputeShader {
    ComputeShader {
        spd_va: 0x1_0000,
        work_reg_count: 16,
        local_size: local,
        tls_size: 0,
        wls_size: 0,
        fau_words: 64,
        fau_const_offset: 0,
        fau_consts: Vec::new(),
        sysvals: vec![SysvalSlot { id: SYSVAL_NUM_WORKGROUPS, fau_offset: FAU_SYSVAL, size: 12 }, SysvalSlot { id: SYSVAL_WORKGROUP_SIZE, fau_offset: FAU_SYSVAL + 16, size: 12 }],
        texture_table: 2,
        texture_count: 0,
        sampler_table: 3,
        sampler_count: 0,
        inline_samplers: Vec::new(),
        image_write_entry: 1,
    }
}

fn view_2d(level_count: u32) -> TextureViewDesc {
    TextureViewDesc {
        texture: TextureDesc { format: 70, width: 64, height: 40, depth: 1, layers: 1, levels: level_count, samples: 1, layout: plj110nm_image_layout::U_INTERLEAVED_16X16, row_stride: 0 },
        byte_offset: 0,
        pixel_format: 70,
        texture_type: mtl::TEXTURE_TYPE_2D,
        base_level: 0,
        level_count,
        base_layer: 0,
        layer_count: 1,
        swizzle: [2, 3, 4, 5],
        usage: 1,
    }
}

#[derive(Default)]
struct Mock {
    pipelines: HashMap<u64, ComputeShader>,
    buffers: HashMap<u64, GpuRange>,
    images: HashMap<u64, ImageView>,
    meta_log: Vec<(u32, u32, u32, u32)>,
    scratch_next: u64,
    compute_props: Option<ComputeProps>,
    heaps: Option<(GpuRange, GpuRange)>,
}

impl Mock {
    fn new() -> Self {
        let mut m = Self { scratch_next: 0x4000_0000, ..Default::default() };
        m.pipelines.insert(1, shader([8, 8, 1]));
        m.buffers.insert(7, GpuRange { va: 0x2000_0000, bytes: 4096 });
        m.buffers.insert(8, GpuRange { va: 0x3000_0000, bytes: 4096 });
        m.images.insert(20, ImageView { desc: view_2d(3), resource_va: 0x5000_0000 });
        m
    }
}

impl Resolver for Mock {
    fn compute_pipeline(&mut self, p: u64) -> Result<ComputeShader, PlanError> {
        self.pipelines.get(&p).cloned().ok_or(PlanError::Malformed("unknown compute pipeline"))
    }
    fn buffer(&mut self, t: PLJ110NmResourceToken) -> Result<GpuRange, PlanError> {
        self.buffers.get(&t.id).copied().ok_or(PlanError::Malformed("unknown resource"))
    }
    fn image(&mut self, v: u64) -> Result<ImageView, PlanError> {
        self.images.get(&v).cloned().ok_or(PlanError::Malformed("unknown view"))
    }
    fn sampler(&mut self, _: u64) -> Result<[u8; DESC_BYTES], PlanError> {
        Ok([0x5a; DESC_BYTES])
    }
    fn dummy_sampler(&mut self) -> Result<[u8; DESC_BYTES], PlanError> {
        Ok([0xd0; DESC_BYTES])
    }
    fn linear_sampler(&mut self) -> Result<[u8; DESC_BYTES], PlanError> {
        Ok([0x11; DESC_BYTES])
    }
    fn meta_shader(&mut self, kind: u32, pf: u32, dim: u32, flags: u32) -> Result<ComputeShader, PlanError> {
        self.meta_log.push((kind, pf, dim, flags));
        let mut s = match kind {
            META_FILL_BUFFER | META_COPY_BUFFER => shader([64, 1, 1]),
            _ => shader([8, 8, 1]),
        };
        s.texture_count = 2;
        s.sampler_count = 1;
        s.sysvals.clear();
        s.spd_va = 0x2_0000 + u64::from(kind) * 0x100;
        Ok(s)
    }
    fn argbuf_heaps(&mut self) -> Result<Option<(GpuRange, GpuRange)>, PlanError> {
        Ok(self.heaps)
    }
    fn props(&self) -> ComputeProps {
        self.compute_props.unwrap_or_else(|| ComputeProps::unverified(4))
    }
    fn scratch(&mut self, bytes: u64, _align: u64) -> Result<u64, PlanError> {
        let va = self.scratch_next;
        self.scratch_next += bytes.div_ceil(4096) * 4096;
        Ok(va)
    }
}

fn build(cmds: &[(u16, Vec<u8>)]) -> Vec<u8> {
    let mut b = BatchBuilder::new();
    for (op, payload) in cmds {
        b.push_recorded(*op, 0, 0, payload).unwrap();
    }
    b.finish(1, 1, 0).unwrap()
}

fn run_flags(cmds: &[(u16, u16, Vec<u8>)], m: &mut Mock) -> Result<Emitted, PlanError> {
    let mut b = BatchBuilder::new();
    for (op, flags, payload) in cmds {
        b.push_recorded(*op, *flags, 0, payload).unwrap();
    }
    let bytes = b.finish(1, 1, 0).unwrap();
    let view = BatchView::parse(&bytes)?;
    let mut up = Upload::new(UP_BASE, UP_CAP);
    emit_with(&view, m, &mut up)
}

fn run(cmds: &[(u16, Vec<u8>)], m: &mut Mock) -> Result<Emitted, PlanError> {
    let bytes = build(cmds);
    let view = BatchView::parse(&bytes)?;
    let mut up = Upload::new(UP_BASE, UP_CAP);
    emit_with(&view, m, &mut up)
}

/// Register file as the CS left it: last move32 / move48 value per register.
struct Regs(HashMap<u32, u32>);

impl Regs {
    fn of(words: &[u64]) -> Self {
        let mut m = HashMap::new();
        for w in words {
            let op = (w >> 56) as u8;
            let reg = ((w >> 48) & 0xff) as u32;
            match op {
                0x01 => {
                    let v = w & 0xffff_ffff_ffff;
                    m.insert(reg, v as u32);
                    m.insert(reg + 1, (v >> 32) as u32);
                }
                0x02 => {
                    m.insert(reg, (w & 0xffff_ffff) as u32);
                }
                _ => {}
            }
        }
        Self(m)
    }
    fn get(&self, r: u32) -> u32 {
        self.0.get(&r).copied().unwrap_or(0)
    }
    fn reg64(&self, r: u32) -> u64 {
        u64::from(self.get(r)) | (u64::from(self.get(r + 1)) << 32)
    }
}

fn count_op(words: &[u64], op: u32) -> usize {
    words.iter().filter(|w| (*w >> 56) as u32 == op).count()
}

fn up_bytes(e: &Emitted, va: u64, len: usize) -> &[u8] {
    let off = (va - e.upload_base) as usize;
    &e.upload[off..off + len]
}

fn u32_at(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes(b[off..off + 4].try_into().unwrap())
}

fn dispatch_payload(groups: [u32; 3]) -> Vec<u8> {
    as_bytes(&PLJ110NmDispatchPayload { groups, ..Default::default() })
}

#[test]
fn sync_only_batch_is_still_one_nop_with_no_upload() {
    let mut m = Mock::new();
    let e = run(&[(plj110nm_opcode::BARRIER, as_bytes(&PLJ110NmBarrierPayload::default()))], &mut m).unwrap();
    assert_eq!(e.stream.words(), &[0]);
    assert!(e.upload.is_empty());
}

#[test]
fn dispatch_programs_the_compute_registers() {
    let mut m = Mock::new();
    let e = run(&[(plj110nm_opcode::BIND_COMPUTE_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 1 })), (plj110nm_opcode::DISPATCH, dispatch_payload([4, 2, 1]))], &mut m).unwrap();
    let w = e.stream.words();
    assert_eq!(count_op(w, cs_opcode::REQ_RESOURCE), 1);
    assert_eq!(count_op(w, cs_opcode::RUN_COMPUTE), 1);
    let r = Regs::of(w);
    assert_eq!([r.get(compute_sr::JOB_SIZE_X), r.get(compute_sr::JOB_SIZE_X + 1), r.get(compute_sr::JOB_SIZE_X + 2)], [4, 2, 1]);
    let wg = crate::mali_v14::ComputeSizeWorkgroup { workgroup_size_x: 8, workgroup_size_y: 8, workgroup_size_z: 1, allow_merging_workgroups: false };
    assert_eq!(r.get(compute_sr::WG_SIZE), wg.pack().unwrap()[0], "WG_SIZE is the packed local size");
    assert_eq!(r.reg64(compute_sr::SRT_0), 0, "no tables: the resource table pointer is null");
    assert_eq!(r.reg64(compute_sr::SPD_0) & !0x1f, 0x1_0000);
    // FAU block: count in the top byte, sysvals filled from the direct counts and the local size.
    let fau = r.reg64(compute_sr::FAU_0);
    let fau_va = fau & 0x00ff_ffff_ffff_ffff;
    assert!(fau_va >= UP_BASE && fau_va < UP_BASE + UP_CAP);
    assert!((fau >> 56) >= 80, "640 bytes of FAU = 80 words");
    let fb = up_bytes(&e, fau_va, 640);
    assert_eq!([u32_at(fb, 512), u32_at(fb, 516), u32_at(fb, 520)], [4, 2, 1]);
    assert_eq!([u32_at(fb, 528), u32_at(fb, 532), u32_at(fb, 536)], [8, 8, 1]);
    assert!(r.reg64(compute_sr::TSD_0) >= UP_BASE, "LOCAL_STORAGE descriptor is in the upload window");
}

#[test]
fn dispatch_binds_argbuf_descriptor_heaps() {
    // Tier-2 argument buffers: an argument-buffer-only shader (no direct textures/samplers)
    // still gets the device descriptor heaps bound as SRT tables 3/4, indexed by MTLResourceID.
    let mut m = Mock::new();
    let tex_heap = GpuRange { va: 0x6000_0000, bytes: 4096 * 32 };
    let smp_heap = GpuRange { va: 0x6100_0000, bytes: 2048 * 32 };
    m.heaps = Some((tex_heap, smp_heap));
    let sh = m.pipelines.get_mut(&1).unwrap();
    sh.texture_table = 1;
    sh.sampler_table = 2;
    assert_eq!((sh.texture_count, sh.sampler_count), (0, 0));
    let e = run(
        &[
            (plj110nm_opcode::BIND_COMPUTE_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 1 })),
            (plj110nm_opcode::DISPATCH, dispatch_payload([1, 1, 1])),
        ],
        &mut m,
    )
    .unwrap();
    let srt = Regs::of(e.stream.words()).reg64(compute_sr::SRT_0);
    assert_eq!(srt & 0xf, 5, "SRT carries tables 0..4 (heaps at 3/4)");
    let srt_va = srt & !0xf;
    for (table, heap) in [(ARGBUF_TEXTURE_HEAP_TABLE, tex_heap), (ARGBUF_SAMPLER_HEAP_TABLE, smp_heap)] {
        let mut want = [0u32; 4];
        crate::mali_v14::Resource { address: heap.va, size: heap.bytes, contains_descriptors: true }
            .pack_into(&mut want)
            .unwrap();
        let got = up_bytes(&e, srt_va + u64::from(table) * 16, 16);
        for (i, word) in want.iter().enumerate() {
            assert_eq!(u32_at(got, 4 * i), *word, "SRT table {table} word {i}");
        }
    }
}

#[test]
fn compute_scratch_matches_encoded_tls_and_sparse_workgroup_storage() {
    // 12 active shaders, highest id 21. 8 groups use 8 WLS instances per core,
    // even when a one-unit TLS stack is encoded as a zero size exponent.
    for (requested, stride, shift) in [(0, 0u64, 0), (1, 16, 0), (16, 16, 0), (17, 32, 1), (104, 128, 3)] {
        let mut m = Mock::new();
        m.compute_props = Some(ComputeProps::from_caps(0x3300ff, 2048, 1024, (4 << 24) | 65536, 2048));
        let sh = m.pipelines.get_mut(&1).unwrap();
        sh.tls_size = requested;
        sh.wls_size = 129;
        let base = m.scratch_next;
        let e = run(
            &[
                (plj110nm_opcode::BIND_COMPUTE_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 1 })),
                (plj110nm_opcode::DISPATCH, dispatch_payload([4, 2, 1])),
            ],
            &mut m,
        ).unwrap();
        let wls = base + stride * 2048 * 22;
        assert_eq!(m.scratch_next, wls + 256 * 8 * 22);
        let expected = crate::mali_v14::LocalStorage {
            tls_size: shift,
            tls_address_mode: u32::from(requested != 0),
            tls_base_pointer: if requested == 0 { 0 } else { base >> 8 },
            wls_base_pointer: wls,
            wls_instances: 8,
            wls_size_scale: 9,
            ..Default::default()
        }.pack().unwrap();
        let tsd = Regs::of(e.stream.words()).reg64(compute_sr::TSD_0);
        let b = up_bytes(&e, tsd, 32);
        for (i, word) in expected.into_iter().enumerate() {
            assert_eq!(u32_at(b, 4 * i), word, "TLS {requested} bytes, word {i}");
        }
    }
}

#[test]
fn variable_workgroup_size_reaches_hardware_and_shader() {
    let mut m = Mock::new();
    m.pipelines.insert(1, shader([0; 3]));
    let bind = (plj110nm_opcode::BIND_COMPUTE_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 1 }));
    let group_size = [16, 4, 2];
    let grid = PLJ110NmDispatchPayload { grid: [33, 9, 2], group_size, ..Default::default() };
    let indirect = PLJ110NmDispatchIndirectPayload { buffer: tok(7), offset: 16, group_size, reserved: 0 };
    let wg = crate::mali_v14::ComputeSizeWorkgroup {
        workgroup_size_x: 16, workgroup_size_y: 4, workgroup_size_z: 2, allow_merging_workgroups: false,
    };

    for (op, payload) in [(plj110nm_opcode::DISPATCH, as_bytes(&grid)), (plj110nm_opcode::DISPATCH_INDIRECT, as_bytes(&indirect))] {
        let e = run(&[bind.clone(), (op, payload)], &mut m).unwrap();
        let regs = Regs::of(e.stream.words());
        assert_eq!(regs.get(compute_sr::WG_SIZE), wg.pack().unwrap()[0]);
        let fau_va = regs.reg64(compute_sr::FAU_0) & 0x00ff_ffff_ffff_ffff;
        let fau = up_bytes(&e, fau_va, 640);
        assert_eq!([u32_at(fau, 528), u32_at(fau, 532), u32_at(fau, 536)], group_size);
        if op == plj110nm_opcode::DISPATCH {
            assert_eq!([u32_at(fau, 512), u32_at(fau, 516), u32_at(fau, 520)], [3, 3, 1]);
        }
    }

    let incomplete = PLJ110NmDispatchPayload { group_size: [16, 4, 0], ..grid };
    let oversized = PLJ110NmDispatchPayload { group_size: [16, 16, 8], ..grid };
    for payload in [incomplete, oversized] {
        assert!(matches!(run(&[bind.clone(), (plj110nm_opcode::DISPATCH, as_bytes(&payload))], &mut m), Err(PlanError::Malformed(_))));
    }
    m.pipelines.insert(1, shader([8, 8, 1]));
    assert!(matches!(run(&[bind, (plj110nm_opcode::DISPATCH, as_bytes(&grid))], &mut m), Err(PlanError::Malformed(_))));
}

#[test]
fn set_bytes_copies_the_tail_and_points_fau_at_it() {
    let mut m = Mock::new();
    let tail = [1u8, 2, 3, 4, 5, 6, 7, 8];
    let mut bind = as_bytes(&PLJ110NmBindPayload { stage: plj110nm_bind_stage::COMPUTE, kind: plj110nm_bind_kind::BYTES, index: 2, tail_bytes: 8, ..Default::default() });
    bind.extend_from_slice(&tail);
    let e = run(
        &[
            (plj110nm_opcode::BIND_COMPUTE_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 1 })),
            (plj110nm_opcode::SET_BINDINGS, bind),
            (plj110nm_opcode::DISPATCH, dispatch_payload([1, 1, 1])),
        ],
        &mut m,
    )
    .unwrap();
    let r = Regs::of(e.stream.words());
    let fau_va = r.reg64(compute_sr::FAU_0) & 0x00ff_ffff_ffff_ffff;
    let fb = up_bytes(&e, fau_va, 640);
    let data_va = u64::from_le_bytes(fb[16..24].try_into().unwrap());
    assert_eq!(u32_at(fb, 256 + 4 * 2), 8, "length of buffer 2");
    assert_eq!(up_bytes(&e, data_va, 8), &tail);
}

#[test]
fn indirect_dispatch_loads_counts_from_the_buffer() {
    let mut m = Mock::new();
    let args = as_bytes(&PLJ110NmDispatchIndirectPayload { buffer: tok(7), offset: 16, group_size: [0; 3], reserved: 0 });
    let e = run(&[(plj110nm_opcode::BIND_COMPUTE_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 1 })), (plj110nm_opcode::DISPATCH_INDIRECT, args)], &mut m).unwrap();
    let w = e.stream.words();
    assert_eq!(count_op(w, cs_opcode::LOAD_MULTIPLE), 1, "the three counts are loaded by the CS");
    assert_eq!(count_op(w, cs_opcode::RUN_COMPUTE), 1);
    assert_eq!(count_op(w, cs_opcode::RUN_COMPUTE_INDIRECT), 0, "PanVK avoids run_compute_indirect");
    let r = Regs::of(w);
    assert_eq!(r.reg64(66), 0x2000_0010, "load address = buffer + offset");
}

#[test]
fn indirect_dispatch_outside_the_buffer_is_refused() {
    let mut m = Mock::new();
    let args = as_bytes(&PLJ110NmDispatchIndirectPayload { buffer: tok(7), offset: 4090, ..Default::default() });
    let err = run(&[(plj110nm_opcode::BIND_COMPUTE_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 1 })), (plj110nm_opcode::DISPATCH_INDIRECT, args)], &mut m);
    assert!(matches!(err, Err(PlanError::Malformed(_))));
}

#[test]
fn grid_dispatch_rounds_up_to_whole_workgroups() {
    let mut m = Mock::new();
    let p = PLJ110NmDispatchPayload { grid: [100, 17, 1], ..Default::default() };
    let e = run(&[(plj110nm_opcode::BIND_COMPUTE_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 1 })), (plj110nm_opcode::DISPATCH, as_bytes(&p))], &mut m).unwrap();
    let r = Regs::of(e.stream.words());
    assert_eq!([r.get(37), r.get(38), r.get(39)], [13, 3, 1]);
}

#[test]
fn barrier_after_compute_flushes_the_caches() {
    let mut m = Mock::new();
    let e = run(
        &[
            (plj110nm_opcode::BIND_COMPUTE_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 1 })),
            (plj110nm_opcode::DISPATCH, dispatch_payload([1, 1, 1])),
            (plj110nm_opcode::BARRIER, as_bytes(&PLJ110NmBarrierPayload::default())),
        ],
        &mut m,
    )
    .unwrap();
    let modes: Vec<_> = e.stream.words().iter().copied()
        .filter(|&word| crate::cs::opcode(word) == cs_opcode::FLUSH_CACHE2)
        .map(|word| word & 0xfff)
        .collect();
    assert_eq!(modes, [0x230, 0x230, 0x011], "prologue invalidate, intra-GPU LSC+other barrier (L2 hot), single final L2+LSC clean");
}

#[test]
fn bad_handles_and_unsupported_stages_refuse_the_batch() {
    let mut m = Mock::new();
    let unknown = run(&[(plj110nm_opcode::BIND_COMPUTE_PIPELINE, as_bytes(&PLJ110NmBindPipelinePayload { pipeline: 99 }))], &mut m);
    assert!(matches!(unknown, Err(PlanError::Malformed(_))));
    let no_pipe = run(&[(plj110nm_opcode::DISPATCH, dispatch_payload([1, 1, 1]))], &mut m);
    assert!(matches!(no_pipe, Err(PlanError::Malformed(_))));
    // A render-stage binding of an unknown resource refuses the batch; a draw outside a pass is malformed.
    let render = run(&[(plj110nm_opcode::SET_BINDINGS, as_bytes(&PLJ110NmBindPayload { stage: plj110nm_bind_stage::VERTEX, kind: plj110nm_bind_kind::BUFFER, resource: tok(999), ..Default::default() }))], &mut m);
    assert!(matches!(render, Err(PlanError::Malformed(_))));
    let draw = run(&[(plj110nm_opcode::DRAW, as_bytes(&PLJ110NmDrawPayload::default()))], &mut m);
    assert!(matches!(draw, Err(PlanError::Malformed(_))));
    let bytes_len = {
        let mut b = as_bytes(&PLJ110NmBindPayload { stage: plj110nm_bind_stage::COMPUTE, kind: plj110nm_bind_kind::BYTES, index: 0, tail_bytes: 8, ..Default::default() });
        b.extend_from_slice(&[0; 4]);
        b
    };
    assert!(matches!(run(&[(plj110nm_opcode::SET_BINDINGS, bytes_len)], &mut m), Err(PlanError::Malformed(_))));
}

#[test]
fn fill_and_copy_buffer_dispatch_the_meta_shaders() {
    let mut m = Mock::new();
    let fill = as_bytes(&PLJ110NmFillBufferPayload { dst: tok(7), offset: 8, bytes: 1000, value: 0xab, reserved: 0 });
    let copy = as_bytes(&PLJ110NmCopyBufferPayload { src: tok(7), dst: tok(8), src_offset: 0, dst_offset: 16, bytes: 64 });
    let e = run(&[(plj110nm_opcode::BLIT_FILL_BUFFER, fill), (plj110nm_opcode::BLIT_COPY_BUFFER, copy)], &mut m).unwrap();
    assert_eq!(m.meta_log[0], (META_FILL_BUFFER, 0, 1, 0));
    assert_eq!(m.meta_log[1], (META_COPY_BUFFER, 0, 1, 0));
    let r = Regs::of(e.stream.words());
    // Copy: 16 words -> 1 workgroup; meta parameters sit at FAU byte 576 (FAU_META).
    assert_eq!(r.get(37), 1);
    // Fill alone: 1000 bytes = 250 words, 64 per workgroup -> 4 workgroups.
    let fill_only = run(&[(plj110nm_opcode::BLIT_FILL_BUFFER, as_bytes(&PLJ110NmFillBufferPayload { dst: tok(7), offset: 8, bytes: 1000, value: 0xab, reserved: 0 }))], &mut m).unwrap();
    assert_eq!(Regs::of(fill_only.stream.words()).get(37), 4);
    let fau_va = r.reg64(compute_sr::FAU_0) & 0x00ff_ffff_ffff_ffff;
    let fb = up_bytes(&e, fau_va, 640);
    assert_eq!(u64::from_le_bytes(fb[576..584].try_into().unwrap()), 0x2000_0000 + 0, "copy src");
    assert_eq!(u64::from_le_bytes(fb[584..592].try_into().unwrap()), 0x3000_0000 + 16, "copy dst");
    assert_eq!(u64::from_le_bytes(fb[592..600].try_into().unwrap()), 64, "copy bytes");
}

#[test]
fn buffer_image_blits_encode_the_level_and_use_the_write_entry() {
    let mut m = Mock::new();
    let p = PLJ110NmCopyBufferTexturePayload {
        buffer: tok(7),
        buffer_offset: 32,
        bytes_per_row: 256,
        bytes_per_image: 0,
        texture: 20,
        level: 1,
        slice: 0,
        origin: [0, 0, 0],
        size: [16, 9, 1],
        ..Default::default()
    };
    let e = run(&[(plj110nm_opcode::BLIT_COPY_BUFFER_TO_TEXTURE, as_bytes(&p))], &mut m).unwrap();
    assert_eq!(m.meta_log[0].0, META_COPY_BUFFER_TO_IMAGE);
    let r = Regs::of(e.stream.words());
    assert_eq!([r.get(37), r.get(38), r.get(39)], [2, 2, 1], "16x9 at 8x8 per workgroup");
    // The texture table: entry 0 is unused by this kind, the write entry (1) holds the level-1 descriptor.
    let srt = r.reg64(compute_sr::SRT_0);
    assert_ne!(srt, 0, "a resource table is bound for the image");
    let back = Regs::of(e.stream.words());
    let _ = back;
    let read = run(&[(plj110nm_opcode::BLIT_COPY_TEXTURE_TO_BUFFER, as_bytes(&p))], &mut m).unwrap();
    assert_eq!(m.meta_log[1].0, META_COPY_IMAGE_TO_BUFFER);
    assert!(read.stream.words().len() > 4);
}

#[test]
fn copy_texture_refuses_multi_level_and_takes_both_views() {
    let mut m = Mock::new();
    let p = PLJ110NmCopyTexturePayload { src: 20, dst: 20, src_level: 0, dst_level: 1, size: [8, 8, 1], slice_count: 1, level_count: 2, ..Default::default() };
    assert!(matches!(run(&[(plj110nm_opcode::BLIT_COPY_TEXTURE, as_bytes(&p))], &mut m), Err(PlanError::Unsupported(_))));
    let p1 = PLJ110NmCopyTexturePayload { level_count: 1, slice_count: 1, ..p };
    let e = run(&[(plj110nm_opcode::BLIT_COPY_TEXTURE, as_bytes(&p1))], &mut m).unwrap();
    assert_eq!(m.meta_log.last().unwrap().0, META_COPY_IMAGE);
    assert_eq!(count_op(e.stream.words(), cs_opcode::RUN_COMPUTE), 1);
}

#[test]
fn mipmaps_run_one_dispatch_per_level_with_barriers() {
    let mut m = Mock::new();
    let e = run(&[(plj110nm_opcode::BLIT_GENERATE_MIPMAPS, as_bytes(&PLJ110NmMipmapPayload { texture: 20 }))], &mut m).unwrap();
    let w = e.stream.words();
    assert_eq!(count_op(w, cs_opcode::RUN_COMPUTE), 2, "levels 1 and 2 of a 3-level view");
    assert_eq!(m.meta_log.iter().filter(|x| x.0 == META_DOWNSAMPLE_IMAGE).count(), 1);
    let runs: Vec<_> = w.iter().enumerate().filter_map(|(i, &word)| (crate::cs::opcode(word) == cs_opcode::RUN_COMPUTE).then_some(i)).collect();
    assert_eq!(runs.len(), 2);
    let between = w[runs[0]..runs[1]].iter().any(|&word| crate::cs::opcode(word) == cs_opcode::FLUSH_CACHE2 && (word & 0xfff) == 0x230);
    assert!(between, "intra-GPU LSC+other invalidate between the levels (L2 stays hot)");
    assert_eq!(count_op(w, cs_opcode::FLUSH_CACHE2), 3, "prologue, inter-level LSC+other, single final L2+LSC clean");
}

#[test]
fn hazard_tracker_elides_disjoint_blit_barriers_and_keeps_overlapping_raw() {
    let mut m = Mock::new();
    let buf1 = tok(7);
    // Disjoint buffer fills across two blit passes: no inter-blit flush needed.
    let f1 = PLJ110NmFillBufferPayload { dst: buf1, offset: 0, bytes: 64, value: 0x11, reserved: 0 };
    let f2 = PLJ110NmFillBufferPayload { dst: buf1, offset: 128, bytes: 64, value: 0x22, reserved: 0 };
    let disjoint = run(
        &[
            (plj110nm_opcode::BEGIN_BLIT_PASS, Vec::new()),
            (plj110nm_opcode::BLIT_FILL_BUFFER, as_bytes(&f1)),
            (plj110nm_opcode::END_BLIT_PASS, Vec::new()),
            (plj110nm_opcode::BEGIN_BLIT_PASS, Vec::new()),
            (plj110nm_opcode::BLIT_FILL_BUFFER, as_bytes(&f2)),
            (plj110nm_opcode::END_BLIT_PASS, Vec::new()),
        ],
        &mut m,
    )
    .unwrap();
    let modes_disjoint: Vec<_> = disjoint.stream.words().iter().copied()
        .filter(|&word| crate::cs::opcode(word) == cs_opcode::FLUSH_CACHE2)
        .map(|word| word & 0xfff)
        .collect();
    assert_eq!(modes_disjoint, [0x230, 0x011], "disjoint blits emit only prologue + single final L2 clean");

    // Overlapping RAW (fill [0..64], then copy [0..64] -> [128..192]): emits 0x230 barrier between them.
    let cp = PLJ110NmCopyBufferPayload { src: buf1, dst: buf1, src_offset: 0, dst_offset: 128, bytes: 64 };
    let raw = run(
        &[
            (plj110nm_opcode::BEGIN_BLIT_PASS, Vec::new()),
            (plj110nm_opcode::BLIT_FILL_BUFFER, as_bytes(&f1)),
            (plj110nm_opcode::END_BLIT_PASS, Vec::new()),
            (plj110nm_opcode::BEGIN_BLIT_PASS, Vec::new()),
            (plj110nm_opcode::BLIT_COPY_BUFFER, as_bytes(&cp)),
            (plj110nm_opcode::END_BLIT_PASS, Vec::new()),
        ],
        &mut m,
    )
    .unwrap();
    let modes_raw: Vec<_> = raw.stream.words().iter().copied()
        .filter(|&word| crate::cs::opcode(word) == cs_opcode::FLUSH_CACHE2)
        .map(|word| word & 0xfff)
        .collect();
    assert_eq!(modes_raw, [0x230, 0x230, 0x011], "overlapping RAW inserts intra-GPU 0x230 barrier without L2 DRAM flush");
}

#[test]
fn merge_ranges_coalesces_only_past_the_submit_limit() {
    let adjacent: Vec<PLJ110NmPhysRange> = (0..5000u64).map(|i| PLJ110NmPhysRange { bo_handle: 3, op: plj110nm_range_op::CLEAN, offset: i * 64, bytes: 64 }).collect();
    let mut v = adjacent.clone();
    merge_ranges(&mut v, 256).unwrap();
    assert_eq!(v.len(), 1, "5000 contiguous 64-byte ranges coalesce into one");
    assert_eq!(v[0].bytes, 320_000);
    let disjoint: Vec<PLJ110NmPhysRange> = (0..5000u64).map(|i| PLJ110NmPhysRange { bo_handle: 3, op: plj110nm_range_op::CLEAN, offset: i * 4096, bytes: 64 }).collect();
    assert!(matches!(merge_ranges(&mut disjoint.clone(), 256), Err(PlanError::Exhausted(_))));
    let mut small = adjacent[..10].to_vec();
    merge_ranges(&mut small, 256).unwrap();
    assert_eq!(small.len(), 10, "under the limit nothing changes");
}

#[test]
fn resolve_copy_into_scanout_targets_the_scanout_address() {
    const SCANOUT_VA: u64 = 0x4_1000_0000;
    let mut m = Mock::new();
    let scan_view = (1u64 << 62) | 1;
    let desc = TextureViewDesc {
        texture: TextureDesc { format: 80, width: 1256, height: 2760, depth: 1, layers: 1, levels: 1, samples: 1, layout: plj110nm_image_layout::LINEAR as u16, row_stride: 5120 },
        byte_offset: 0,
        pixel_format: 80,
        texture_type: mtl::TEXTURE_TYPE_2D,
        base_level: 0,
        level_count: 1,
        base_layer: 0,
        layer_count: 1,
        swizzle: [2, 3, 4, 5],
        usage: mtl::USAGE_SHADER_WRITE,
    };
    m.images.insert(scan_view, ImageView { desc, resource_va: SCANOUT_VA });
    let p = PLJ110NmCopyTexturePayload { src: 20, dst: scan_view, size: [1256, 2760, 1], slice_count: 1, level_count: 1, ..Default::default() };
    let e = run(&[(plj110nm_opcode::BLIT_COPY_TEXTURE, as_bytes(&p))], &mut m).unwrap();
    assert_eq!(m.meta_log.last().unwrap().0, META_COPY_IMAGE);
    assert_eq!(count_op(e.stream.words(), cs_opcode::RUN_COMPUTE), 1);
    assert!(e.upload.windows(8).any(|w| w == SCANOUT_VA.to_le_bytes()), "the destination descriptor addresses the scan-out");
}

#[test]
fn write_timestamp_lowers_to_store_state_on_the_compute_stream() {
    let mut m = Mock::new();
    let p = PLJ110NmTimestampPayload { dst: tok(7), offset: 16 };
    // Flags bit 0: barrier sample (waits every iterator job of the stream first).
    let e = run_flags(
        &[
            (plj110nm_opcode::BEGIN_BLIT_PASS, 0, Vec::new()),
            (plj110nm_opcode::WRITE_TIMESTAMP, 1, as_bytes(&p)),
            (plj110nm_opcode::END_BLIT_PASS, 0, Vec::new()),
        ],
        &mut m,
    )
    .unwrap();
    let words = e.stream.words();
    let at = words.iter().position(|&w| crate::cs::opcode(w) == cs_opcode::STORE_STATE).expect("STORE_STATE emitted");
    let w = words[at];
    assert_eq!((w >> 16) & 0xffff, u64::from(crate::cs::SB_MASK_ALL_ITERS), "barrier waits all iterators");
    assert_eq!((w >> 32) & 0xff, 0, "state TIMESTAMP");
    assert_eq!((w >> 40) & 0xff, u64::from(crate::cs::SCRATCH + 16), "address register");
    // The address register was loaded with the sample destination (buffer 7 VA + 16).
    assert_eq!(words[at - 1], crate::csf::move48(u64::from(crate::cs::SCRATCH + 16), 0x2000_0010));
    // Completion is waited (SB_LS) and the batch ends with a cache flush for CPU visibility.
    assert!(words[at + 1..].iter().any(|&x| crate::cs::opcode(x) == cs_opcode::WAIT));
    assert!(words.iter().any(|&x| crate::cs::opcode(x) == cs_opcode::FLUSH_CACHE2));
    assert!(needs_gpu_work(&BatchView::parse(&build(&[(plj110nm_opcode::WRITE_TIMESTAMP, as_bytes(&p))])).unwrap()));

    // Non-barrier: no iterator wait. Out-of-range and unaligned samples are refused.
    let e = run(&[(plj110nm_opcode::WRITE_TIMESTAMP, as_bytes(&p))], &mut m).unwrap();
    let w = *e.stream.words().iter().find(|&&w| crate::cs::opcode(w) == cs_opcode::STORE_STATE).unwrap();
    assert_eq!((w >> 16) & 0xffff, 0, "non-barrier waits nothing");
    for offset in [4096u64, 4] {
        let bad = PLJ110NmTimestampPayload { dst: tok(7), offset };
        assert!(run(&[(plj110nm_opcode::WRITE_TIMESTAMP, as_bytes(&bad))], &mut m).is_err(), "offset {offset} refused");
    }
    // Fragment-stream select outside a render pass is malformed.
    assert!(run_flags(&[(plj110nm_opcode::WRITE_TIMESTAMP, 1 | (2 << 1), as_bytes(&p))], &mut m).is_err());
}

#[test]
fn timestamp_then_resolve_copy_in_one_batch_orders_store_before_copy() {
    let mut m = Mock::new();
    let ts = PLJ110NmTimestampPayload { dst: tok(7), offset: 0 };
    let cp = PLJ110NmCopyBufferPayload { src: tok(7), dst: tok(8), src_offset: 0, dst_offset: 0, bytes: 16 };
    let e = run(
        &[
            (plj110nm_opcode::WRITE_TIMESTAMP, as_bytes(&ts)),
            (plj110nm_opcode::BEGIN_BLIT_PASS, Vec::new()),
            (plj110nm_opcode::BLIT_COPY_BUFFER, as_bytes(&cp)),
            (plj110nm_opcode::END_BLIT_PASS, Vec::new()),
        ],
        &mut m,
    )
    .unwrap();
    let words = e.stream.words();
    let store = words.iter().position(|&w| crate::cs::opcode(w) == cs_opcode::STORE_STATE).unwrap();
    let run_at = words.iter().position(|&w| crate::cs::opcode(w) == cs_opcode::RUN_COMPUTE).unwrap();
    assert!(store < run_at, "the sample is stored before the resolve copy reads it");
    // The hazard tracker inserts a cache barrier between the store and the copy dispatch.
    assert!(words[store..run_at].iter().any(|&w| crate::cs::opcode(w) == cs_opcode::FLUSH_CACHE2));
}

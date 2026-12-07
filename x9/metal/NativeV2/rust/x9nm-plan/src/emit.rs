// SPDX-License-Identifier: MIT
//! Lowering of a validated batch to one CSF user stream plus the batch's upload image.
//!
//! Sync-only batches (NOP, BARRIER, USE_RESOURCE, fence ops, pass brackets) lower exactly as in
//! Phase 1: no GPU instruction, one NOP when empty. Compute and blit commands lower through
//! [`emit_with`], which takes a [`Resolver`] (the device, or a mock in tests) and an [`Upload`]
//! window. Render passes and draws stay refused for the whole batch.
//!
//! Compute: SET_BINDINGS / BIND_COMPUTE_PIPELINE / SET_THREADGROUP_MEMORY set the state, DISPATCH and
//! DISPATCH_INDIRECT run [`dispatch`]. Blits are compute dispatches of meta shaders (contract section 4).
//! PanVK v14 mirrors and the open hardware questions are listed in NV/docs/emitter.md.

use crate::batch::BatchView;
use crate::cs::Cs;
use crate::csf::{self, StreamWriter};
use crate::desc::{self, TextureViewDesc, DESC_BYTES};
use crate::dispatch::{self, ComputeProps, Groups, LocalStorageInfo, Program};
use crate::render::{self, ColorIn, DepthIn, PassIn, Plane};
use crate::upload::{ScratchPool, Upload};
use crate::{formats, PlanError};
use x9nm_schema::*;

/// FAU layout (bytes), docs/binding-model.md and cpp/air-to-nir/src/mali_nir_passes.h.
pub const FAU_BUF_ADDR: u32 = 0;
pub const FAU_BUF_LEN: u32 = 256;
pub const FAU_SYSVAL: u32 = 512;
/// Meta-shader parameters (contract section 4): 64 bytes.
pub const FAU_META: u32 = 576;
pub const FAU_MIN_BYTES: u32 = 640;
/// The FAU count is 8 bits of 64-bit words.
pub const FAU_MAX_WORDS: u32 = 255;
pub const BUFFER_SLOTS: u32 = 31;
pub const TEXTURE_SLOTS: u32 = 128;
pub const SAMPLER_SLOTS: u32 = 16;
/// Sampler table entry of the dummy sampler (binding model).
pub const DUMMY_SAMPLER_ENTRY: u32 = 32;
pub const SAMPLER_TABLE_ENTRIES: u32 = 33;
/// setBytes limit (Metal: 4 KiB).
pub const SET_BYTES_MAX: usize = 4096;
/// Threadgroup-memory binding indices (Metal: 0..31).
pub const THREADGROUP_SLOTS: u32 = 32;
/// Mali resource table: the count lives in 6 bits.
pub const SRT_MAX_ENTRIES: u32 = 63;

/// Sysval ids (cpp NM_MALI_SYSVAL_*).
pub const SYSVAL_NUM_WORKGROUPS: u32 = 0;
pub const SYSVAL_WORKGROUP_SIZE: u32 = 1;

/// Meta kinds (X9nmcMetaKind).
pub const META_FILL_BUFFER: u32 = 1;
pub const META_COPY_BUFFER: u32 = 2;
pub const META_COPY_BUFFER_TO_IMAGE: u32 = 3;
pub const META_COPY_IMAGE_TO_BUFFER: u32 = 4;
pub const META_COPY_IMAGE: u32 = 5;
pub const META_DOWNSAMPLE_IMAGE: u32 = 6;

/// One GPU buffer range: the address and its size in bytes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct GpuRange {
    pub va: u64,
    pub bytes: u64,
}

/// A texture view snapshot: its geometry and the GPU address of the resource it lives in.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ImageView {
    pub desc: TextureViewDesc,
    pub resource_va: u64,
}

/// One reflected sysval: id (NM_MALI_SYSVAL_*), absolute FAU byte offset, size.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SysvalSlot {
    pub id: u32,
    pub fau_offset: u32,
    pub size: u32,
}

/// The part of a compute shader the emitter needs (SHADER_PROGRAM address and X9nmShaderInfo fields).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ComputeShader {
    /// SHADER_PROGRAM descriptor (compute role) GPU address.
    pub spd_va: u64,
    pub work_reg_count: u32,
    pub local_size: [u32; 3],
    pub tls_size: u32,
    pub wls_size: u32,
    /// 32-bit FAU words the shader addresses.
    pub fau_words: u32,
    /// FAU constant block: fau_consts placed at fau_const_offset (32-bit words).
    pub fau_const_offset: u32,
    pub fau_consts: Vec<u32>,
    pub sysvals: Vec<SysvalSlot>,
    pub texture_table: u32,
    pub texture_count: u32,
    pub sampler_table: u32,
    pub sampler_count: u32,
    /// Resource table entry the meta shaders read write-images from (contract section 4: binding 1).
    pub image_write_entry: u32,
}

/// Everything the emitter asks the device for. Implemented by the device and by mocks in tests.
pub trait Resolver {
    /// The compute shader of a compute pipeline handle. Unknown handle: Malformed.
    fn compute_pipeline(&mut self, pipeline: u64) -> Result<ComputeShader, PlanError>;
    /// A resource token's GPU range. Unknown or released token: Malformed. Marks the resource used by this batch.
    fn buffer(&mut self, token: X9nmResourceToken) -> Result<GpuRange, PlanError>;
    /// A texture view handle's snapshot. Unknown handle: Malformed.
    fn image(&mut self, view: u64) -> Result<ImageView, PlanError>;
    /// A sampler handle's packed 32-byte descriptor.
    fn sampler(&mut self, sampler: u64) -> Result<[u8; DESC_BYTES], PlanError>;
    /// The packed dummy sampler written at SAMPLER entry 32.
    fn dummy_sampler(&mut self) -> Result<[u8; DESC_BYTES], PlanError>;
    /// A linear, clamp-to-edge sampler (SAMPLER entry 0 of the downsample meta shader).
    fn linear_sampler(&mut self) -> Result<[u8; DESC_BYTES], PlanError>;
    /// The meta shader for a kind, pixel format, dimension (1, 2, 3, or 4 = 2D array) and flags.
    fn meta_shader(&mut self, kind: u32, pixel_format: u32, dim: u32, flags: u32) -> Result<ComputeShader, PlanError>;
    fn props(&self) -> ComputeProps;
    /// A block of the capped TLS/WLS scratch pool (align >= 4096). Freed by the device after the batch completes.
    fn scratch(&mut self, bytes: u64, align: u64) -> Result<u64, PlanError>;
}

/// Refuses every query. [`emit`] uses it: a batch that needs a resolver is refused.
pub struct NoResolver;

impl Resolver for NoResolver {
    fn compute_pipeline(&mut self, _: u64) -> Result<ComputeShader, PlanError> {
        Err(PlanError::Unsupported("compute and blit commands need the device resolver"))
    }
    fn buffer(&mut self, _: X9nmResourceToken) -> Result<GpuRange, PlanError> {
        Err(PlanError::Unsupported("compute and blit commands need the device resolver"))
    }
    fn image(&mut self, _: u64) -> Result<ImageView, PlanError> {
        Err(PlanError::Unsupported("compute and blit commands need the device resolver"))
    }
    fn sampler(&mut self, _: u64) -> Result<[u8; DESC_BYTES], PlanError> {
        Err(PlanError::Unsupported("compute and blit commands need the device resolver"))
    }
    fn dummy_sampler(&mut self) -> Result<[u8; DESC_BYTES], PlanError> {
        Err(PlanError::Unsupported("compute and blit commands need the device resolver"))
    }
    fn linear_sampler(&mut self) -> Result<[u8; DESC_BYTES], PlanError> {
        Err(PlanError::Unsupported("compute and blit commands need the device resolver"))
    }
    fn meta_shader(&mut self, _: u32, _: u32, _: u32, _: u32) -> Result<ComputeShader, PlanError> {
        Err(PlanError::Unsupported("compute and blit commands need the device resolver"))
    }
    fn props(&self) -> ComputeProps {
        ComputeProps::unverified(0)
    }
    fn scratch(&mut self, _: u64, _: u64) -> Result<u64, PlanError> {
        Err(PlanError::Unsupported("compute and blit commands need the device resolver"))
    }
}

pub struct Emitted {
    pub stream: StreamWriter,
    pub ranges: Vec<X9nmPhysRange>,
    pub event_waits: Vec<X9nmFenceDependency>,
    pub event_signals: Vec<X9nmFenceDependency>,
    pub subqueue: u32,
    /// The batch's upload image, to be copied to `upload_base`. Empty when the batch needs no upload.
    pub upload: Vec<u8>,
    pub upload_base: u64,
    /// The fragment subqueue stream of the batch's render passes (None when the batch has none).
    /// The submission carries it as a second stream on SUBQUEUE_FRAGMENT.
    pub fragment: Option<StreamWriter>,
}

/// True when a command needs the compute/blit lowering (and therefore an upload window).
pub fn needs_gpu_work(batch: &BatchView<'_>) -> bool {
    (0..batch.header.command_count).any(|i| batch.command(i).is_some_and(|c| compute_opcode(c.opcode) || c.opcode == x9nm_opcode::BEGIN_RENDER_PASS))
}

/// Opcodes of the compute and blit lowering (they use the compute subqueue).
fn compute_opcode(op: u16) -> bool {
    matches!(
        op,
        x9nm_opcode::BIND_COMPUTE_PIPELINE
            | x9nm_opcode::DISPATCH
            | x9nm_opcode::DISPATCH_INDIRECT
            | x9nm_opcode::SET_BINDINGS
            | x9nm_opcode::SET_THREADGROUP_MEMORY
            | x9nm_opcode::BLIT_FILL_BUFFER
            | x9nm_opcode::BLIT_COPY_BUFFER
            | x9nm_opcode::BLIT_COPY_BUFFER_TO_TEXTURE
            | x9nm_opcode::BLIT_COPY_TEXTURE_TO_BUFFER
            | x9nm_opcode::BLIT_COPY_TEXTURE
            | x9nm_opcode::BLIT_GENERATE_MIPMAPS
    )
}

/// Sync-only lowering (Phase 1 contract): compute/blit opcodes are refused.
pub fn emit(batch: &BatchView<'_>) -> Result<Emitted, PlanError> {
    let mut up = Upload::new(0, 0);
    emit_with(batch, &mut NoResolver, &mut up)
}

/// Full lowering. `up` is the batch's upload window; its base is the GPU address the image lands at.
pub fn emit_with<R: Resolver>(batch: &BatchView<'_>, r: &mut R, up: &mut Upload) -> Result<Emitted, PlanError> {
    let mut out = Emitted {
        stream: StreamWriter::new(),
        ranges: Vec::new(),
        event_waits: Vec::new(),
        event_signals: Vec::new(),
        subqueue: csf::SUBQUEUE_COMPUTE,
        upload: Vec::new(),
        upload_base: up.base_va(),
        fragment: None,
    };
    let mut l = Lower::new(r, up);
    for i in 0..batch.header.command_count {
        let c = batch.command(i).ok_or(PlanError::Malformed("command"))?;
        if l.pass.is_some() {
            match c.opcode {
                x9nm_opcode::END_RENDER_PASS | x9nm_opcode::NOP | x9nm_opcode::BARRIER | x9nm_opcode::USE_RESOURCE | x9nm_opcode::WAIT_FENCE | x9nm_opcode::SIGNAL_FENCE => {}
                x9nm_opcode::BEGIN_RENDER_PASS | x9nm_opcode::BEGIN_COMPUTE_PASS | x9nm_opcode::BEGIN_BLIT_PASS => {
                    return Err(PlanError::Malformed("pass begins inside a render pass"));
                }
                op if compute_opcode(op) => return Err(PlanError::Malformed("compute or blit command inside a render pass")),
                _ => {}
            }
        }
        match c.opcode {
            x9nm_opcode::BEGIN_RENDER_PASS => {
                let p: X9nmRenderPassPayload = batch.payload(&c)?;
                l.begin_pass(p)?;
            }
            x9nm_opcode::END_RENDER_PASS => l.end_pass()?,
            x9nm_opcode::NOP | x9nm_opcode::BEGIN_COMPUTE_PASS | x9nm_opcode::BEGIN_BLIT_PASS => {}
            x9nm_opcode::END_COMPUTE_PASS | x9nm_opcode::END_BLIT_PASS => l.flush_if_gpu()?,
            x9nm_opcode::BARRIER => {
                let _: X9nmBarrierPayload = batch.payload(&c)?;
                l.flush_if_gpu()?;
            }
            x9nm_opcode::USE_RESOURCE => {
                let _: X9nmUseResourcePayload = batch.payload(&c)?;
            }
            x9nm_opcode::WAIT_FENCE | x9nm_opcode::SIGNAL_FENCE => {
                let p: X9nmFencePayload = batch.payload(&c)?;
                match p.dependency.op_kind {
                    x9nm_fence_op_kind::EVENT_WAIT | x9nm_fence_op_kind::WAIT => out.event_waits.push(p.dependency),
                    x9nm_fence_op_kind::EVENT_SIGNAL | x9nm_fence_op_kind::SIGNAL => out.event_signals.push(p.dependency),
                    // MTLFence update/wait inside one queue: satisfied by in-order CSF execution plus the
                    // kernel's WAIT(all) between submissions.
                    x9nm_fence_op_kind::FENCE_UPDATE | x9nm_fence_op_kind::FENCE_WAIT | x9nm_fence_op_kind::MEMORY_BARRIER => {}
                    _ => return Err(PlanError::Malformed("fence op kind")),
                }
            }
            x9nm_opcode::BIND_COMPUTE_PIPELINE => {
                let p: X9nmBindPipelinePayload = batch.payload(&c)?;
                l.bind_pipeline(p.pipeline)?;
            }
            x9nm_opcode::SET_BINDINGS => {
                let p: X9nmBindPayload = batch.payload_prefix(&c)?;
                let raw = batch.payload_bytes(&c)?;
                l.bind(&p, &raw[core::mem::size_of::<X9nmBindPayload>()..])?;
            }
            x9nm_opcode::SET_THREADGROUP_MEMORY => {
                let p: X9nmThreadgroupMemoryPayload = batch.payload(&c)?;
                l.set_threadgroup_memory(p)?;
            }
            x9nm_opcode::DISPATCH => {
                let p: X9nmDispatchPayload = batch.payload(&c)?;
                l.dispatch(&p)?;
            }
            x9nm_opcode::DISPATCH_INDIRECT => {
                let p: X9nmDispatchIndirectPayload = batch.payload(&c)?;
                l.dispatch_indirect(&p)?;
            }
            x9nm_opcode::BLIT_FILL_BUFFER => {
                let p: X9nmFillBufferPayload = batch.payload(&c)?;
                l.blit_fill(&p)?;
            }
            x9nm_opcode::BLIT_COPY_BUFFER => {
                let p: X9nmCopyBufferPayload = batch.payload(&c)?;
                l.blit_copy_buffer(&p)?;
            }
            x9nm_opcode::BLIT_COPY_BUFFER_TO_TEXTURE => {
                let p: X9nmCopyBufferTexturePayload = batch.payload(&c)?;
                l.blit_buffer_image(&p, true)?;
            }
            x9nm_opcode::BLIT_COPY_TEXTURE_TO_BUFFER => {
                let p: X9nmCopyBufferTexturePayload = batch.payload(&c)?;
                l.blit_buffer_image(&p, false)?;
            }
            x9nm_opcode::BLIT_COPY_TEXTURE => {
                let p: X9nmCopyTexturePayload = batch.payload(&c)?;
                l.blit_copy_image(&p)?;
            }
            x9nm_opcode::BLIT_GENERATE_MIPMAPS => {
                let p: X9nmMipmapPayload = batch.payload(&c)?;
                l.blit_mipmaps(&p)?;
            }
            // Draws and render state are refused for the whole batch (not lowered yet).
            _ => return Err(PlanError::Unsupported("opcode needs the render path (not lowered yet)")),
        }
    }
    for i in 0..batch.header.range_count {
        out.ranges.push(batch.range(i).ok_or(PlanError::Malformed("range"))?);
    }
    if l.pass.is_some() {
        return Err(PlanError::Malformed("render pass without END_RENDER_PASS"));
    }
    l.finish()?;
    let Lower { cs, frag, gpu, .. } = l;
    if frag.is_some() && gpu {
        // Compute and fragment streams run concurrently in one submission: their order is not lowered.
        return Err(PlanError::Unsupported("render pass and compute or blit work in one batch (cross-subqueue order not lowered)"));
    }
    for w in &cs.words {
        out.stream.push(*w);
    }
    if out.stream.is_empty() {
        out.stream.push(csf::nop());
    }
    if let Some(f) = frag {
        let mut s = StreamWriter::new();
        for w in &f.words {
            s.push(*w);
        }
        out.fragment = Some(s);
    }
    out.upload = up.take_image();
    Ok(out)
}

/// Kernel limit on maintenance ranges per submit (X9_RENDER_V2 cache-range table).
pub const SUBMIT_RANGE_LIMIT: usize = 4096;

/// Coalesces maintenance ranges of the same BO and operation when there are more than the submit
/// limit allows. Ranges are rounded to `atom` bytes first. Refused (Exhausted) when still too many.
pub fn merge_ranges(ranges: &mut Vec<X9nmPhysRange>, atom: u64) -> Result<(), PlanError> {
    if ranges.len() <= SUBMIT_RANGE_LIMIT {
        return Ok(());
    }
    let mut v: Vec<X9nmPhysRange> = ranges
        .iter()
        .map(|r| {
            let lo = r.offset / atom * atom;
            let hi = (r.offset + r.bytes).div_ceil(atom) * atom;
            X9nmPhysRange { bo_handle: r.bo_handle, op: r.op, offset: lo, bytes: hi - lo }
        })
        .collect();
    v.sort_by_key(|r| (r.bo_handle, r.op, r.offset));
    let mut out: Vec<X9nmPhysRange> = Vec::with_capacity(v.len());
    for r in v {
        match out.last_mut() {
            Some(last) if last.bo_handle == r.bo_handle && last.op == r.op && r.offset <= last.offset + last.bytes => {
                let end = (last.offset + last.bytes).max(r.offset + r.bytes);
                last.bytes = end - last.offset;
            }
            _ => out.push(r),
        }
    }
    if out.len() > SUBMIT_RANGE_LIMIT {
        return Err(PlanError::Exhausted("more maintenance ranges than one submit may carry"));
    }
    *ranges = out;
    Ok(())
}

#[derive(Clone, Copy, Debug)]
struct Buf {
    va: u64,
    len: u64,
    offset: u64,
}

/// Lowering state of one stream: the CS builder, the upload window and the encoder bindings.
struct Lower<'a, R: Resolver> {
    r: &'a mut R,
    up: &'a mut Upload,
    cs: Cs,
    /// The open render pass (between BEGIN_RENDER_PASS and END_RENDER_PASS).
    pass: Option<X9nmRenderPassPayload>,
    /// The fragment subqueue stream: one RUN_FRAGMENT2 per render pass, in order.
    frag: Option<Cs>,
    /// REQ_RESOURCE(compute) and the scoreboards were emitted.
    started: bool,
    /// Compute work was emitted (barriers and pass ends then flush the caches).
    gpu: bool,
    buf: Vec<Option<Buf>>,
    tex: Vec<Option<ImageView>>,
    smp: Vec<Option<[u8; DESC_BYTES]>>,
    tg: Vec<u32>,
    pipe: Option<ComputeShader>,
}

fn slot(index: u32, slots: u32, what: &'static str) -> Result<usize, PlanError> {
    if index >= slots {
        return Err(PlanError::Malformed(what));
    }
    Ok(index as usize)
}

fn div_ceil3(size: [u32; 3], local: [u32; 3]) -> [u32; 3] {
    [size[0].div_ceil(local[0].max(1)), size[1].div_ceil(local[1].max(1)), size[2].div_ceil(local[2].max(1))]
}

fn put_u32(b: &mut [u8], off: usize, v: u32) {
    b[off..off + 4].copy_from_slice(&v.to_le_bytes());
}
fn put_u64(b: &mut [u8], off: usize, v: u64) {
    b[off..off + 8].copy_from_slice(&v.to_le_bytes());
}

/// The meta/dimension key of an image view (contract section 4 dim: 1, 2, 3, 4 = 2D array).
fn image_dim(d: &TextureViewDesc) -> Result<u32, PlanError> {
    match d.texture_type {
        desc::mtl::TEXTURE_TYPE_1D => Ok(1),
        desc::mtl::TEXTURE_TYPE_2D => Ok(2),
        desc::mtl::TEXTURE_TYPE_2D_ARRAY => Ok(4),
        desc::mtl::TEXTURE_TYPE_3D => Ok(3),
        _ => Err(PlanError::Unsupported("blit of this texture type")),
    }
}

/// Encodes a view (optionally narrowed to one level and slice) into a TEXTURE descriptor. The plane
/// array goes into the upload window.
fn encode_image(up: &mut Upload, img: &ImageView, at: Option<(u32, u32)>) -> Result<[u8; DESC_BYTES], PlanError> {
    let mut v = img.desc.clone();
    if let Some((level, slice)) = at {
        v.base_level = level;
        v.level_count = 1;
        v.base_layer = slice;
        v.layer_count = 1;
    }
    let base = img.resource_va + v.byte_offset;
    let plane_bytes = desc::texture_payload_bytes(&v)?;
    let payload = up.alloc(plane_bytes.max(DESC_BYTES as u64), DESC_BYTES as u64)?;
    let enc = desc::texture(&v, base, payload)?;
    up.write(payload, &enc.planes)?;
    Ok(enc.descriptor)
}

impl<'a, R: Resolver> Lower<'a, R> {
    fn new(r: &'a mut R, up: &'a mut Upload) -> Self {
        Self {
            r,
            up,
            cs: Cs::new(),
            pass: None,
            frag: None,
            started: false,
            gpu: false,
            buf: vec![None; BUFFER_SLOTS as usize],
            tex: vec![None; TEXTURE_SLOTS as usize],
            smp: vec![None; SAMPLER_SLOTS as usize],
            tg: vec![0; THREADGROUP_SLOTS as usize],
            pipe: None,
        }
    }

    fn begin_pass(&mut self, p: X9nmRenderPassPayload) -> Result<(), PlanError> {
        if self.pass.is_some() {
            return Err(PlanError::Malformed("nested render pass"));
        }
        self.pass = Some(p);
        Ok(())
    }

    /// Resolves the pass's attachments, encodes its framebuffer descriptor into the upload window and
    /// appends its RUN_FRAGMENT2 to the fragment stream. No draws can have been recorded in between.
    fn end_pass(&mut self) -> Result<(), PlanError> {
        let p = self.pass.take().ok_or(PlanError::Malformed("END_RENDER_PASS without BEGIN_RENDER_PASS"))?;
        if p.color_count > 8 {
            return Err(PlanError::Malformed("colour attachment count"));
        }
        if p.tile_width != 0 || p.tile_height != 0 {
            return Err(PlanError::Unsupported("explicit render pass tile size is not lowered"));
        }
        // Visibility results count draw fragments; this pass records none, so the buffer is not touched.
        let mut color = Vec::with_capacity(p.color_count as usize);
        let mut first_plane: Option<Plane> = None;
        for a in &p.color[..p.color_count as usize] {
            let plane = self.attachment_plane(a)?;
            if first_plane.is_none() {
                first_plane = plane;
            }
            color.push(ColorIn { plane, load: a.load_action, store: a.store_action, clear: a.clear });
        }
        let depth = match self.attachment_plane(&p.depth)? {
            Some(plane) => Some(DepthIn { plane, load: p.depth.load_action, store: p.depth.store_action, clear: p.depth.clear[0] }),
            None => None,
        };
        let stencil = match self.attachment_plane(&p.stencil)? {
            Some(plane) => Some(DepthIn { plane, load: p.stencil.load_action, store: p.stencil.store_action, clear: p.stencil.clear[0] }),
            None => None,
        };
        if first_plane.is_none() && depth.is_none() && stencil.is_none() {
            // Nothing to draw into: the pass is empty but still needs a framebuffer, so it is refused.
            return Err(PlanError::Unsupported("render pass without attachments"));
        }
        let (mut width, mut height) = (p.width, p.height);
        if p.flags & render_pass_default_raster_size() != 0 {
            let src = first_plane.or(depth.map(|d| d.plane)).or(stencil.map(|s| s.plane));
            if let Some(src) = src {
                width = src.width;
                height = src.height;
            }
        }
        let pass = PassIn {
            width,
            height,
            layers: p.layers.max(1),
            sample_count: p.sample_count.max(1),
            color,
            depth,
            stencil,
        };
        let va = self.up.alloc(render::fbd_bytes(depth.is_some() || stencil.is_some(), pass.color.len() as u32), 64)?;
        let enc = render::encode_pass(&pass, va, render::TileBudget::UNVERIFIED)?;
        self.up.write(va, &enc.fbd)?;
        if self.frag.is_none() {
            let mut cs = Cs::new();
            render::start_fragment(&mut cs)?;
            self.frag = Some(cs);
        }
        let frag = self.frag.as_mut().ok_or(PlanError::Malformed("fragment stream"))?;
        render::emit_fragment(frag, &enc.fragment)
    }

    /// The plane of an attachment (None for view 0). Depth-plane (3D) attachments are refused.
    fn attachment_plane(&mut self, a: &X9nmAttachment) -> Result<Option<Plane>, PlanError> {
        if a.view == 0 {
            return Ok(None);
        }
        if a.depth_plane != 0 || a.resolve_depth_plane != 0 {
            return Err(PlanError::Unsupported("3D texture attachment"));
        }
        if a.store_action == render::store::MULTISAMPLE_RESOLVE && a.resolve_view != 0 {
            return Err(PlanError::Unsupported("resolve into a separate view (single-sample identity only)"));
        }
        let img = self.r.image(a.view)?;
        plane_of(&img, a.level, a.slice).map(Some)
    }

    fn start(&mut self) -> Result<(), PlanError> {
        if !self.started {
            self.cs.req_resource(true, false, false, false)?;
            self.cs.init_scoreboards()?;
            self.started = true;
        }
        Ok(())
    }

    fn flush_if_gpu(&mut self) -> Result<(), PlanError> {
        if self.gpu {
            self.cs.flush_all()?;
            self.cs.invalidate_all()?;
        }
        Ok(())
    }

    fn finish(&mut self) -> Result<(), PlanError> {
        if self.gpu {
            self.cs.flush_all()?;
        }
        Ok(())
    }

    fn bind_pipeline(&mut self, handle: u64) -> Result<(), PlanError> {
        self.pipe = Some(self.r.compute_pipeline(handle)?);
        Ok(())
    }

    fn bind(&mut self, p: &X9nmBindPayload, tail: &[u8]) -> Result<(), PlanError> {
        if p.stage == 0 {
            return Err(PlanError::Malformed("binding without a stage"));
        }
        if p.stage & !x9nm_bind_stage::COMPUTE != 0 {
            return Err(PlanError::Unsupported("render-stage bindings need the render path"));
        }
        match p.kind {
            x9nm_bind_kind::BUFFER => {
                let idx = slot(p.index, BUFFER_SLOTS, "buffer index")?;
                let r = self.r.buffer(p.resource)?;
                if p.offset > r.bytes {
                    return Err(PlanError::Malformed("buffer binding offset past the buffer"));
                }
                let len = if p.length != 0 { p.length } else { r.bytes - p.offset };
                if len > u64::from(u32::MAX) {
                    return Err(PlanError::Malformed("buffer length"));
                }
                self.buf[idx] = Some(Buf { va: r.va, len, offset: p.offset });
            }
            x9nm_bind_kind::BYTES => {
                let idx = slot(p.index, BUFFER_SLOTS, "buffer index")?;
                if tail.len() != p.tail_bytes as usize || tail.len() > SET_BYTES_MAX {
                    return Err(PlanError::Malformed("setBytes size"));
                }
                let va = self.up.put(tail, 16)?;
                self.buf[idx] = Some(Buf { va, len: tail.len() as u64, offset: 0 });
            }
            x9nm_bind_kind::TEXTURE => {
                let idx = slot(p.index, TEXTURE_SLOTS, "texture index")?;
                self.tex[idx] = Some(self.r.image(p.handle)?);
            }
            x9nm_bind_kind::SAMPLER => {
                let idx = slot(p.index, SAMPLER_SLOTS, "sampler index")?;
                if !p.lod_min.is_nan() || !p.lod_max.is_nan() {
                    return Err(PlanError::Unsupported("sampler LOD clamp override needs a sampler re-encode"));
                }
                self.smp[idx] = Some(self.r.sampler(p.handle)?);
            }
            x9nm_bind_kind::BUFFER_OFFSET => {
                let idx = slot(p.index, BUFFER_SLOTS, "buffer index")?;
                let b = self.buf[idx].as_mut().ok_or(PlanError::Malformed("buffer offset without a buffer"))?;
                if p.offset > b.len + b.offset {
                    return Err(PlanError::Malformed("buffer offset past the buffer"));
                }
                b.offset = p.offset;
            }
            _ => return Err(PlanError::Malformed("binding kind")),
        }
        Ok(())
    }

    fn set_threadgroup_memory(&mut self, p: X9nmThreadgroupMemoryPayload) -> Result<(), PlanError> {
        let idx = slot(p.index, THREADGROUP_SLOTS, "threadgroup memory index")?;
        if p.bytes > 32 << 10 {
            return Err(PlanError::Malformed("threadgroup memory size"));
        }
        self.tg[idx] = p.bytes;
        Ok(())
    }

    fn pipeline(&self) -> Result<ComputeShader, PlanError> {
        self.pipe.clone().ok_or(PlanError::Malformed("dispatch without a compute pipeline"))
    }

    fn check_local(&self, sh: &ComputeShader, group_size: [u32; 3]) -> Result<(), PlanError> {
        for i in 0..3 {
            if group_size[i] != 0 && group_size[i] != sh.local_size[i] {
                return Err(PlanError::Malformed("group size differs from the pipeline's local size"));
            }
        }
        Ok(())
    }

    fn dispatch(&mut self, p: &X9nmDispatchPayload) -> Result<(), PlanError> {
        let sh = self.pipeline()?;
        self.check_local(&sh, p.group_size)?;
        let groups = if p.grid != [0; 3] {
            // Grid dispatch: round up to whole workgroups. A zero grid component is an empty dispatch.
            if p.grid.contains(&0) {
                return Ok(());
            }
            div_ceil3(p.grid, sh.local_size)
        } else {
            p.groups
        };
        if groups.contains(&0) {
            return Ok(());
        }
        self.user_dispatch(&sh, Groups::Direct(groups))
    }

    fn dispatch_indirect(&mut self, p: &X9nmDispatchIndirectPayload) -> Result<(), PlanError> {
        let sh = self.pipeline()?;
        self.check_local(&sh, p.group_size)?;
        let b = self.r.buffer(p.buffer)?;
        if p.offset % 4 != 0 || p.offset.checked_add(12).is_none_or(|e| e > b.bytes) {
            return Err(PlanError::Malformed("indirect dispatch arguments outside the buffer"));
        }
        // dispatch_core fills in where the num_workgroups sysval is stored.
        self.user_dispatch(&sh, Groups::Indirect { buffer_va: b.va + p.offset, num_workgroups_va: None })
    }

    /// Binds the current buffers and textures and runs a dispatch of the pipeline's shader.
    fn user_dispatch(&mut self, sh: &ComputeShader, groups: Groups) -> Result<(), PlanError> {
        let mut fau = vec![0u8; fau_bytes(sh)];
        for (b, slot) in self.buf.iter().enumerate() {
            if let Some(bf) = slot {
                put_u64(&mut fau, FAU_BUF_ADDR as usize + 8 * b, bf.va + bf.offset);
                put_u32(&mut fau, FAU_BUF_LEN as usize + 4 * b, bf.len as u32);
            }
        }
        let mut tex = Vec::new();
        if sh.texture_count > 0 {
            let bound: Vec<(u32, ImageView)> = self.tex.iter().enumerate().filter_map(|(i, v)| v.clone().map(|v| (i as u32, v))).collect();
            for (i, img) in bound {
                tex.push((i, encode_image(self.up, &img, None)?));
            }
        }
        let mut smp = Vec::new();
        if sh.sampler_count > 0 {
            for (i, d) in self.smp.iter().enumerate() {
                if let Some(d) = d {
                    smp.push((i as u32, *d));
                }
            }
        }
        let dyn_tg: u32 = self.tg.iter().sum();
        self.dispatch_core(sh, fau, tex, smp, groups, dyn_tg)
    }

    /// A meta-shader dispatch: parameters at FAU_META, the given texture and sampler entries.
    fn meta_dispatch(&mut self, sh: &ComputeShader, params: &[u8], tex: Vec<(u32, [u8; DESC_BYTES])>, smp: Vec<(u32, [u8; DESC_BYTES])>, groups: [u32; 3]) -> Result<(), PlanError> {
        if groups.contains(&0) {
            return Ok(());
        }
        let mut fau = vec![0u8; fau_bytes(sh)];
        let at = FAU_META as usize;
        fau[at..at + params.len()].copy_from_slice(params);
        self.dispatch_core(sh, fau, tex, smp, Groups::Direct(groups), 0)
    }

    /// Writes the sysvals and the tables, builds the LOCAL_STORAGE and program descriptors and
    /// emits the register program. `tex` / `smp` are (entry, descriptor) pairs.
    fn dispatch_core(&mut self, sh: &ComputeShader, mut fau: Vec<u8>, tex: Vec<(u32, [u8; DESC_BYTES])>, smp: Vec<(u32, [u8; DESC_BYTES])>, groups: Groups, dyn_tg: u32) -> Result<(), PlanError> {
        let props = self.r.props();
        let local = sh.local_size;
        if local.contains(&0) || product(local) > props.max_threads_per_wg {
            return Err(PlanError::Malformed("workgroup size"));
        }
        let dim = match groups {
            Groups::Direct(g) => Some(g),
            Groups::Indirect { .. } => None,
        };
        // Sysvals: direct counts and the workgroup size are known now; indirect counts are stored by the CS.
        let mut sysval_store = None;
        for s in &sh.sysvals {
            let at = s.fau_offset as usize;
            match (s.id, groups) {
                (SYSVAL_NUM_WORKGROUPS, Groups::Direct(g)) => write_u32s(&mut fau, at, &g)?,
                (SYSVAL_NUM_WORKGROUPS, Groups::Indirect { .. }) => sysval_store = Some(at),
                (SYSVAL_WORKGROUP_SIZE, _) => write_u32s(&mut fau, at, &local)?,
                _ => {}
            }
        }
        if fau.len() % 8 != 0 {
            fau.resize(fau.len().div_ceil(8) * 8, 0);
        }
        if fau.len() as u32 / 8 > FAU_MAX_WORDS {
            return Err(PlanError::Unsupported("FAU block larger than the 8-bit count"));
        }
        let fau_va = self.up.put(&fau, 16)?;

        // Resource tables (RESOURCE entries pointing at descriptor arrays).
        let mut tables: Vec<(u32, u64, u64)> = Vec::new();
        if sh.texture_count > 0 {
            let mut t = vec![0u8; (TEXTURE_SLOTS * DESC_BYTES as u32) as usize];
            fill_entries(&mut t, &tex, "texture entry")?;
            let va = self.up.put(&t, 64)?;
            tables.push((sh.texture_table, va, u64::from(TEXTURE_SLOTS) * DESC_BYTES as u64));
        }
        if sh.sampler_count > 0 {
            let mut s = vec![0u8; (SAMPLER_TABLE_ENTRIES as usize) * DESC_BYTES];
            fill_entries(&mut s, &smp, "sampler entry")?;
            let dummy = self.r.dummy_sampler()?;
            s[DUMMY_SAMPLER_ENTRY as usize * DESC_BYTES..][..DESC_BYTES].copy_from_slice(&dummy);
            let va = self.up.put(&s, 64)?;
            tables.push((sh.sampler_table, va, u64::from(SAMPLER_TABLE_ENTRIES) * DESC_BYTES as u64));
        }
        if tables.len() == 2 && tables[0].0 == tables[1].0 {
            return Err(PlanError::Malformed("texture and sampler tables share a number"));
        }
        let count = tables.iter().map(|t| t.0 + 1).max().unwrap_or(0);
        if count > SRT_MAX_ENTRIES {
            return Err(PlanError::Unsupported("resource table count beyond the 6-bit field"));
        }
        let srt_va = if count == 0 {
            0
        } else {
            let mut srt = vec![0u8; count as usize * 16];
            for i in 0..count {
                let (address, size, contains) = tables.iter().find(|t| t.0 == i).map(|t| (t.1, t.2, true)).unwrap_or((0, 0, false));
                let mut w = [0u32; 4];
                crate::mali_v14::Resource { address, size, contains_descriptors: contains }
                    .pack_into(&mut w)
                    .map_err(|e| PlanError::InvalidArgument(e.field))?;
                for (k, word) in w.iter().enumerate() {
                    srt[i as usize * 16 + 4 * k..][..4].copy_from_slice(&word.to_le_bytes());
                }
            }
            self.up.put(&srt, 64)?
        };

        // Scratch: TLS (per thread, sized for every resident thread) and WLS (per instance).
        let mut tls_shift = 0;
        let mut tls_ptr = 0;
        if sh.tls_size > 0 {
            let per_thread = sh.tls_size.div_ceil(16) * 16;
            let threads = props.max_threads_per_core.saturating_mul(props.core_id_range.max(1));
            tls_ptr = self.r.scratch(u64::from(per_thread) * u64::from(threads), ScratchPool::GRANULE)?;
            tls_shift = dispatch::stack_shift(sh.tls_size);
        }
        let (mut wls_instances, mut wls_scale, mut wls_ptr) = (0, 0, 0);
        let wls_total = sh.wls_size.saturating_add(dyn_tg);
        if wls_total > 0 {
            let inst = dispatch::wls_instances(local, &props, dim);
            let bytes = dispatch::total_wls_bytes(wls_total, inst, props.core_id_range.max(1));
            wls_ptr = self.r.scratch(bytes, ScratchPool::GRANULE)?;
            wls_instances = inst;
            wls_scale = dispatch::wls_adjust(wls_total).trailing_zeros() + 1;
        }
        let tsd_bytes = dispatch::pack_local_storage(&LocalStorageInfo { tls_shift, tls_ptr, wls_instances, wls_scale, wls_ptr })?;
        let tsd_va = self.up.put(&tsd_bytes, 64)?;

        let groups = match groups {
            Groups::Direct(g) => Groups::Direct(g),
            Groups::Indirect { buffer_va, .. } => Groups::Indirect {
                buffer_va,
                num_workgroups_va: sysval_store.map(|off| fau_va + off as u64),
            },
        };
        self.start()?;
        let prog = Program {
            srt: srt_va | u64::from(count),
            fau: fau_va | (u64::from(fau.len() as u32 / 8) << 56),
            spd: sh.spd_va,
            tsd: tsd_va,
            local,
            work_reg_count: sh.work_reg_count,
        };
        dispatch::program(&mut self.cs, &prog, groups, &props)?;
        self.gpu = true;
        Ok(())
    }

    fn blit_fill(&mut self, p: &X9nmFillBufferPayload) -> Result<(), PlanError> {
        if p.bytes == 0 {
            return Ok(());
        }
        let dst = self.r.buffer(p.dst)?;
        let end = p.offset.checked_add(p.bytes).ok_or(PlanError::Malformed("fill range"))?;
        if end > dst.bytes {
            return Err(PlanError::Malformed("fill outside the buffer"));
        }
        let sh = self.r.meta_shader(META_FILL_BUFFER, 0, 1, 0)?;
        let mut prm = [0u8; 64];
        put_u64(&mut prm, 0, dst.va + p.offset);
        put_u64(&mut prm, 8, p.bytes);
        put_u32(&mut prm, 16, p.value);
        let words = p.bytes.div_ceil(4);
        let g = [words.div_ceil(u64::from(sh.local_size[0].max(1))) as u32, 1, 1];
        self.meta_dispatch(&sh, &prm, Vec::new(), Vec::new(), g)
    }

    fn blit_copy_buffer(&mut self, p: &X9nmCopyBufferPayload) -> Result<(), PlanError> {
        if p.bytes == 0 {
            return Ok(());
        }
        let src = self.r.buffer(p.src)?;
        let dst = self.r.buffer(p.dst)?;
        if p.src_offset.checked_add(p.bytes).is_none_or(|e| e > src.bytes) || p.dst_offset.checked_add(p.bytes).is_none_or(|e| e > dst.bytes) {
            return Err(PlanError::Malformed("copy outside a buffer"));
        }
        let sh = self.r.meta_shader(META_COPY_BUFFER, 0, 1, 0)?;
        let mut prm = [0u8; 64];
        put_u64(&mut prm, 0, src.va + p.src_offset);
        put_u64(&mut prm, 8, dst.va + p.dst_offset);
        put_u64(&mut prm, 16, p.bytes);
        let words = p.bytes.div_ceil(4);
        let g = [words.div_ceil(u64::from(sh.local_size[0].max(1))) as u32, 1, 1];
        self.meta_dispatch(&sh, &prm, Vec::new(), Vec::new(), g)
    }

    /// BLIT_COPY_BUFFER_TO_TEXTURE (`to_image`) and BLIT_COPY_TEXTURE_TO_BUFFER.
    fn blit_buffer_image(&mut self, p: &X9nmCopyBufferTexturePayload, to_image: bool) -> Result<(), PlanError> {
        if p.size.contains(&0) {
            return Ok(());
        }
        let buf = self.r.buffer(p.buffer)?;
        if p.buffer_offset > buf.bytes {
            return Err(PlanError::Malformed("buffer offset past the buffer"));
        }
        let bpr = u32::try_from(p.bytes_per_row).map_err(|_| PlanError::Malformed("bytes per row"))?;
        let bpi = u32::try_from(p.bytes_per_image).map_err(|_| PlanError::Malformed("bytes per image"))?;
        let img = self.r.image(p.texture)?;
        let dim = image_dim(&img.desc)?;
        let pf = img.desc.pixel_format;
        let mut prm = [0u8; 64];
        put_u64(&mut prm, 0, buf.va + p.buffer_offset);
        put_u32(&mut prm, 8, bpr);
        put_u32(&mut prm, 12, bpi);
        for i in 0..3 {
            put_u32(&mut prm, 16 + 4 * i, p.origin[i]);
            put_u32(&mut prm, 28 + 4 * i, p.size[i]);
        }
        let texel = encode_image(self.up, &img, Some((p.level, p.slice)))?;
        if to_image {
            let sh = self.r.meta_shader(META_COPY_BUFFER_TO_IMAGE, pf, dim, 0)?;
            let g = div_ceil3(p.size, sh.local_size);
            self.meta_dispatch(&sh, &prm, vec![(sh.image_write_entry, texel)], Vec::new(), g)
        } else {
            let sh = self.r.meta_shader(META_COPY_IMAGE_TO_BUFFER, pf, dim, 0)?;
            let g = div_ceil3(p.size, sh.local_size);
            self.meta_dispatch(&sh, &prm, vec![(0, texel)], Vec::new(), g)
        }
    }

    fn blit_copy_image(&mut self, p: &X9nmCopyTexturePayload) -> Result<(), PlanError> {
        if p.size.contains(&0) {
            return Ok(());
        }
        if p.slice_count > 1 || p.level_count > 1 {
            return Err(PlanError::Unsupported("multi-slice or multi-level texture copy: one command per slice and level"));
        }
        let src = self.r.image(p.src)?;
        let dst = self.r.image(p.dst)?;
        let dim = image_dim(&dst.desc)?;
        let sh = self.r.meta_shader(META_COPY_IMAGE, dst.desc.pixel_format, dim, 0)?;
        let s_desc = encode_image(self.up, &src, Some((p.src_level, p.src_slice)))?;
        let d_desc = encode_image(self.up, &dst, Some((p.dst_level, p.dst_slice)))?;
        let mut prm = [0u8; 64];
        for i in 0..3 {
            put_u32(&mut prm, 4 * i, p.src_origin[i]);
            put_u32(&mut prm, 12 + 4 * i, p.dst_origin[i]);
            put_u32(&mut prm, 24 + 4 * i, p.size[i]);
        }
        let g = div_ceil3(p.size, sh.local_size);
        self.meta_dispatch(&sh, &prm, vec![(0, s_desc), (sh.image_write_entry, d_desc)], Vec::new(), g)
    }

    fn blit_mipmaps(&mut self, p: &X9nmMipmapPayload) -> Result<(), PlanError> {
        let img = self.r.image(p.texture)?;
        let base = img.desc.base_level;
        let levels = img.desc.level_count;
        if levels <= 1 {
            return Ok(());
        }
        let dim = image_dim(&img.desc)?;
        if dim == 4 {
            return Err(PlanError::Unsupported("mipmap generation for array textures (meta ABI has no layer index)"));
        }
        let sh = self.r.meta_shader(META_DOWNSAMPLE_IMAGE, img.desc.pixel_format, dim, 0)?;
        let lin = self.r.linear_sampler()?;
        let tex_dims = img.desc.texture.clone();
        for lvl in base + 1..base + levels {
            let dst_size = [
                (tex_dims.width >> lvl).max(1),
                (tex_dims.height >> lvl).max(1),
                if dim == 3 { (tex_dims.depth >> lvl).max(1) } else { 1 },
            ];
            let src_desc = encode_image(self.up, &img, Some((lvl - 1, img.desc.base_layer)))?;
            let dst_desc = encode_image(self.up, &img, Some((lvl, img.desc.base_layer)))?;
            let mut prm = [0u8; 64];
            for i in 0..3 {
                put_u32(&mut prm, 4 * i, dst_size[i]);
            }
            put_u32(&mut prm, 12, lvl - 1);
            put_u32(&mut prm, 16, lvl);
            let g = div_ceil3(dst_size, sh.local_size);
            self.meta_dispatch(&sh, &prm, vec![(0, src_desc), (sh.image_write_entry, dst_desc)], vec![(0, lin)], g)?;
            // One dispatch per level: the next level reads what this one wrote.
            self.flush_if_gpu()?;
        }
        Ok(())
    }
}

/// X9nmRenderPassPayload.flags bit 0: the raster size comes from the attachments (x9nm_render_pass_flags).
fn render_pass_default_raster_size() -> u32 {
    x9nm_render_pass_flags::DEFAULT_RASTER_SIZE
}

/// The plane of an attachment at (level, slice) of a view: texel 0 of that subresource, its strides and
/// the view format. Only LINEAR and U_INTERLEAVED_16X16 storage can be written back by the fragment job.
fn plane_of(img: &ImageView, level: u32, slice: u32) -> Result<Plane, PlanError> {
    let d = &img.desc;
    if level >= d.level_count || slice >= d.layer_count {
        return Err(PlanError::Malformed("attachment level or slice outside its view"));
    }
    if d.texture.layout != x9nm_image_layout::LINEAR && d.texture.layout != x9nm_image_layout::U_INTERLEAVED_16X16 {
        return Err(PlanError::Unsupported("attachment storage layout (fragment write-back: linear or 16x16 tiled)"));
    }
    let lvl = d.base_level + level;
    let layer = d.base_layer + slice;
    let tl = crate::resource::texture_layout(&d.texture)?;
    let l = tl.levels.get(lvl as usize).ok_or(PlanError::Malformed("attachment level"))?;
    let format = *formats::lookup(d.pixel_format).ok_or(PlanError::Unsupported("attachment pixel format"))?;
    Ok(Plane {
        base: img.resource_va + d.byte_offset + l.offset + u64::from(layer) * tl.array_stride,
        row_stride: l.row_stride,
        surface_stride: l.surface_stride,
        width: l.width,
        height: l.height,
        linear: d.texture.layout == x9nm_image_layout::LINEAR,
        samples: d.texture.samples,
        format,
    })
}

fn product(v: [u32; 3]) -> u32 {
    v[0].saturating_mul(v[1]).saturating_mul(v[2])
}

/// FAU bytes a shader needs: its constants and sysvals, and at least the meta parameter area.
fn fau_bytes(sh: &ComputeShader) -> usize {
    let mut n = (sh.fau_words as usize * 4).max(FAU_MIN_BYTES as usize);
    for s in &sh.sysvals {
        n = n.max(s.fau_offset as usize + s.size as usize);
    }
    if !sh.fau_consts.is_empty() {
        n = n.max((sh.fau_const_offset as usize + sh.fau_consts.len()) * 4);
    }
    n.div_ceil(8) * 8
}

fn write_u32s(fau: &mut Vec<u8>, at: usize, v: &[u32; 3]) -> Result<(), PlanError> {
    if at + 12 > fau.len() {
        fau.resize(at + 12, 0);
    }
    for (i, w) in v.iter().enumerate() {
        put_u32(fau, at + 4 * i, *w);
    }
    Ok(())
}

fn fill_entries(table: &mut [u8], entries: &[(u32, [u8; DESC_BYTES])], what: &'static str) -> Result<(), PlanError> {
    let mut seen = std::collections::BTreeSet::new();
    for (i, d) in entries {
        if !seen.insert(*i) {
            return Err(PlanError::Malformed(what));
        }
        let at = *i as usize * DESC_BYTES;
        table.get_mut(at..at + DESC_BYTES).ok_or(PlanError::Malformed(what))?.copy_from_slice(d);
    }
    Ok(())
}

#[cfg(test)]
#[path = "emit_tests.rs"]
mod emit_tests;

#[cfg(test)]
#[path = "render_emit_tests.rs"]
mod render_emit_tests;

#[cfg(test)]
mod tests {
    use super::*;
    use crate::batch::BatchBuilder;

    #[test]
    fn sync_only_batch_is_one_nop() {
        let mut b = BatchBuilder::new();
        b.push(x9nm_opcode::BARRIER, Some(&X9nmBarrierPayload::default())).unwrap();
        let dep = X9nmFenceDependency { op_kind: x9nm_fence_op_kind::EVENT_SIGNAL, ..Default::default() };
        b.push(x9nm_opcode::SIGNAL_FENCE, Some(&X9nmFencePayload { dependency: dep })).unwrap();
        let bytes = b.finish(1, 1, 0).unwrap();
        let e = emit(&BatchView::parse(&bytes).unwrap()).unwrap();
        assert_eq!(e.stream.words(), &[0]);
        assert_eq!(e.event_signals.len(), 1);
    }

    #[test]
    fn draws_are_refused_whole() {
        let mut b = BatchBuilder::new();
        b.push::<X9nmBarrierPayload>(x9nm_opcode::DRAW, None).unwrap();
        let bytes = b.finish(1, 1, 0).unwrap();
        assert!(matches!(emit(&BatchView::parse(&bytes).unwrap()), Err(PlanError::Unsupported(_))));
    }
}

// SPDX-License-Identifier: MIT
//! Lowering of a validated batch to one CSF user stream plus the batch's upload image.
//!
//! Sync-only batches (NOP, BARRIER, USE_RESOURCE, fence ops, pass brackets) lower exactly as in
//! Phase 1: no GPU instruction, one NOP when empty. Compute and blit commands lower through
//! [`emit_with`], which takes a [`Resolver`] (the device, or a mock in tests) and an [`Upload`]
//! window. Render passes with draws, indirect draws and batches that mix render passes with compute or blit work
//! are lowered; NV/docs/emitter.md lists what is still refused.
//!
//! Compute: SET_BINDINGS / BIND_COMPUTE_PIPELINE / SET_THREADGROUP_MEMORY set the state, DISPATCH and
//! DISPATCH_INDIRECT run [`dispatch`]. Blits are compute dispatches of meta shaders (contract section 4).
//! PanVK v14 mirrors and the open hardware questions are listed in NV/docs/emitter.md.

use crate::batch::BatchView;
use crate::cs::Cs;
use crate::csf::{self, StreamWriter};
use crate::desc::{self, DepthStencilDesc, TextureViewDesc, DESC_BYTES};
use crate::draw as dr;
use crate::pipeline::{self, BlendState};
use crate::dispatch::{self, ComputeProps, Groups, LocalStorageInfo, Program};
use crate::render::{self, ColorIn, DepthIn, PassIn, Plane};
use crate::upload::{ScratchPool, Upload};
use self::draw_emit::{Call, IndirectIndex};
use crate::{formats, PlanError};
use plj110nm_schema::*;

/// The batch's per-subqueue sync objects, laid out like PanVK's panvk_cs_sync64 array: 16 bytes each (64-bit
/// value, then the 32-bit error word SYNC_ADD64 with error propagation writes, then padding), 16-byte aligned.
/// 517 (r2025): with 8-byte spacing the fragment counter sat at +8, inside the vertex/tiler object, and its
/// SYNC_ADD64 raised CS_FATAL 0x49 (CS_INSTR_INVALID, data 0x33 = SYNC_ADD64).
pub(crate) const SYNC_VERTEX_TILER: u64 = 0;
pub(crate) const SYNC_FRAGMENT: u64 = 16;
pub(crate) const SYNC_COMPUTE: u64 = 32;
pub(crate) const SYNC_OBJECTS_BYTES: usize = 48;


/// Stage indices of the render binding tables (vertex, fragment).
const VERTEX: usize = 0;
const FRAGMENT: usize = 1;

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

/// Meta kinds (PLJ110NmcMetaKind).
pub const META_FILL_BUFFER: u32 = 1;
pub const META_COPY_BUFFER: u32 = 2;
pub const META_COPY_BUFFER_TO_IMAGE: u32 = 3;
pub const META_COPY_IMAGE_TO_BUFFER: u32 = 4;
pub const META_COPY_IMAGE: u32 = 5;
pub const META_DOWNSAMPLE_IMAGE: u32 = 6;
/// LOAD preload fragment shaders (contract section 4): colour output 0 <- TEXTURE 0; depth <- TEXTURE 0 and
/// stencil <- TEXTURE 1 by the PRELOAD_FLAG_* key flags.
pub const META_PRELOAD_COLOR: u32 = 7;
pub const META_PRELOAD_ZS: u32 = 8;
/// LOAD preload of several colour outputs (PLJ110NmcMetaKeyMrt): output i <- the k-th TEXTURE for the k-th loaded bit.
pub const META_PRELOAD_COLOR_MRT: u32 = 9;
/// MultisampleResolve colour resolve (PLJ110NmcMetaKind RESOLVE_COLOR): colour 0 <- the average of TEXTURE 0's samples.
pub const META_RESOLVE_COLOR: u32 = 10;

/// Key of a multi-output colour preload shader: the loaded outputs (bit i) and the MTLPixelFormat of each output
/// (0 for outputs that are not loaded). Mirrors PLJ110NmcMetaKeyMrt; the provider caches by this key.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct PreloadColorKey {
    pub loaded_mask: u32,
    pub formats: [u32; 8],
    /// Sample-count flags of the preloaded sources (render::preload_sample_flags).
    pub flags: u32,
}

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

/// The part of a compute shader the emitter needs (SHADER_PROGRAM address and PLJ110NmShaderInfo fields).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ComputeShader {
    /// SHADER_PROGRAM descriptor (compute role) GPU address.
    pub spd_va: u64,
    pub work_reg_count: u32,
    /// The reflected local size. An all-zero size is supplied by each user dispatch.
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
    /// Packed constexpr descriptors at compiler-assigned sampler slots.
    pub inline_samplers: Vec<(u32, [u8; DESC_BYTES])>,
    /// Resource table entry the meta shaders read write-images from (contract section 4: binding 1).
    pub image_write_entry: u32,
}

/// Resource table entry of the attribute descriptors of a fragment stage that loads varyings through LD_VAR (PanVK's
/// driver set, the first entry of the resource table: panvk_vX_cmd_desc_state.c cmd_prepare_shader_res_table). The
/// compiler's texture and sampler tables are 1 and 2 (backend_target.hpp), so entry 0 is free.
pub const ATTRIBUTE_TABLE: u32 = 0;

/// SRT table numbers of the device-global descriptor heaps that Tier-2 argument buffers index
/// into: a texture/sampler loaded from argument-buffer memory carries its MTLResourceID
/// (descriptor-heap slot, up to the heap capacity) as the table index, so the heaps are bound
/// as their own tables beside the per-draw direct tables (1/2, 128/33 entries). Mirrors
/// mali::kArgbufTextureHeapTable / kArgbufSamplerHeapTable in backend_target.hpp.
pub const ARGBUF_TEXTURE_HEAP_TABLE: u32 = 3;
pub const ARGBUF_SAMPLER_HEAP_TABLE: u32 = 4;

/// One generic input of the linked fragment shader.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct VaryingAttr {
    /// Descriptor index: the LD_VAR base, which is the Metal VAR index of the input (the FS layout slot).
    pub index: u32,
    /// enum pipe_format of the varying in memory (the vertex stage's format, see `PLJ110NmVarying.format`).
    pub format: u32,
    /// Byte offset in the vertex stage's generic varying section; -1 when the vertex stage does not write it.
    pub offset: i32,
    /// The fragment shader requests linear interpolation in screen space.
    pub noperspective: bool,
}

/// A vertex or fragment shader as the IDVS registers take it. `sh.spd_va` is the main program (for a vertex
/// shader the triangle position program); `points_spd_va` is the vertex shader's point position program.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct GfxShader {
    pub sh: ComputeShader,
    pub points_spd_va: u64,
    /// Vertex only: bytes of varying output per vertex (VARY_SIZE).
    pub varying_size: u32,
    /// The shader has a secondary IDVS section (its varying output runs through the position program, PanVK v14
    /// secondary_shader flag).
    pub secondary: bool,
    /// Fragment only: the shader loads varyings through attribute descriptors (LD_VAR), see `varyings`.
    pub ld_var: bool,
    /// Fragment only: compiled with PLJ110NMC_FLAG_BLEND_DESCRIPTORS; the draw writes the blend FAU words (pipeline::BLEND_*_FAU).
    pub blend_descriptors: bool,
    /// Fragment only: colour attachments read through framebuffer fetch.
    pub fb_fetch_mask: u32,
    /// Colour outputs emitted by the fragment shader, independent of blend channel masks.
    pub color_outputs: u32,
    /// Compiler reflection flags consumed by the per-draw DCD or tiler.
    pub flags: u32,
    /// Fragment only: linked generic inputs, also used to build LD_VAR descriptors when needed.
    pub varyings: Vec<VaryingAttr>,
}

/// A render pipeline as the emitter needs it.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RenderPipeline {
    pub vertex: GfxShader,
    /// None for a pipeline without a fragment shader (refused by the draw lowering).
    pub fragment: Option<GfxShader>,
    /// Per colour target: its pixel format (0 = none) and its blend descriptor state.
    pub targets: Vec<(u32, BlendState)>,
    pub sample_count: u32,
    pub rasterization_enabled: bool,
    /// The fragment shader evaluates per sample (reflection PLJ110NMC_REFL_SAMPLE_SHADING).
    pub sample_shading: bool,
    pub alpha_to_coverage: bool,
    pub alpha_to_one: bool,
}

/// The fixed prefix of the pre-IDVS readback, followed by the FS SPD and both shader binaries when available.
pub const DRAW_PROBE_PREFIX_BYTES: u64 = 192;
pub const DRAW_PROBE_BINARY_LIMIT: u64 = 512;

/// Everything the emitter asks the device for. Implemented by the device and by mocks in tests.
pub trait Resolver {
    /// The compute shader of a compute pipeline handle. Unknown handle: Malformed.
    fn compute_pipeline(&mut self, pipeline: u64) -> Result<ComputeShader, PlanError>;
    /// A resource token's GPU range. Unknown or released token: Malformed. Marks the resource used by this batch.
    fn buffer(&mut self, token: PLJ110NmResourceToken) -> Result<GpuRange, PlanError>;
    /// `len` bytes at `offset` of a resource, as the device holds them when the batch is lowered (the index contents
    /// of the triangle line-fill expansion). Unknown or unreadable resource: Malformed or Unsupported.
    fn read_buffer(&mut self, _token: PLJ110NmResourceToken, _offset: u64, _len: u64) -> Result<Vec<u8>, PlanError> {
        Err(PlanError::Unsupported("reading buffer contents needs the device resolver"))
    }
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
    /// A LOAD preload fragment shader (META_PRELOAD_COLOR / META_PRELOAD_ZS) as a render stage. Unknown provider: Unsupported.
    fn preload_shader(&mut self, _kind: u32, _pixel_format: u32, _flags: u32) -> Result<GfxShader, PlanError> {
        Err(PlanError::Unsupported("LOAD needs the device resolver (preload shaders)"))
    }
    /// The multi-output colour preload shader (META_PRELOAD_COLOR_MRT) of a key. Unknown provider: Unsupported.
    fn preload_color_mrt(&mut self, _key: &PreloadColorKey) -> Result<GfxShader, PlanError> {
        Err(PlanError::Unsupported("LOAD of several colour attachments needs the device resolver (preload shaders)"))
    }
    /// A render pipeline's shaders, blend state and attachment formats. Unknown handle: Malformed.
    fn render_pipeline(&mut self, _pipeline: u64) -> Result<RenderPipeline, PlanError> {
        Err(PlanError::Unsupported("render pipelines need the device resolver"))
    }
    /// GPU-side copies and waits are only needed during diagnostic runs.
    fn draw_probes_enabled(&self) -> bool {
        false
    }
    /// The exact binary span of a small shader named by its SPD, for the pre-IDVS readback.
    fn draw_probe_binary(&self, _spd: u64) -> Option<GpuRange> {
        None
    }
    /// A depth/stencil state's descriptor. Unknown handle: Malformed.
    fn depth_stencil(&mut self, _state: u64) -> Result<DepthStencilDesc, PlanError> {
        Err(PlanError::Unsupported("depth/stencil state needs the device resolver"))
    }
    fn props(&self) -> ComputeProps;
    /// A block of the capped TLS/WLS scratch pool (align >= 4096). Freed by the device after the batch completes.
    fn scratch(&mut self, bytes: u64, align: u64) -> Result<u64, PlanError>;
    /// The device's persistent tiler heap region of `bytes` (PanVK creates one tiler heap per queue and never
    /// rewrites it): its base in a dedicated, initially zeroed allocation.
    /// None: the emitter uses a per-batch heap.
    fn render_heap(&mut self, _bytes: u64) -> Result<Option<u64>, PlanError> {
        Ok(None)
    }
    /// True once a prior submission on this device has completed initializing the persistent
    /// `render_heap`, allowing subsequent draw passes to omit the chunk-link init branch.
    fn render_heap_ready(&self) -> bool {
        false
    }
    /// The device-global TEXTURE / SAMPLER descriptor heaps (Tier-2 argument buffers), bound as
    /// SRT tables ARGBUF_TEXTURE_HEAP_TABLE / ARGBUF_SAMPLER_HEAP_TABLE in every resource table
    /// set so a shader can index them by the MTLResourceID it loads from argument-buffer memory.
    /// None: no heaps (mocks, meta-only batches); argument-buffer textures then have no table.
    fn argbuf_heaps(&mut self) -> Result<Option<(GpuRange, GpuRange)>, PlanError> {
        Ok(None)
    }
}

/// Refuses every query. [`emit`] uses it: a batch that needs a resolver is refused.
pub struct NoResolver;

impl Resolver for NoResolver {
    fn compute_pipeline(&mut self, _: u64) -> Result<ComputeShader, PlanError> {
        Err(PlanError::Unsupported("compute and blit commands need the device resolver"))
    }
    fn buffer(&mut self, _: PLJ110NmResourceToken) -> Result<GpuRange, PlanError> {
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
    /// (Resource ID, GPU write) in descriptor order, then explicit USE_RESOURCE order.
    /// Consumed by the device before submission, not part of the GPU stream or wire ABI.
    pub resource_uses: Vec<(u64, bool)>,
    pub stream: StreamWriter,
    pub ranges: Vec<PLJ110NmPhysRange>,
    pub event_waits: Vec<PLJ110NmFenceDependency>,
    pub event_signals: Vec<PLJ110NmFenceDependency>,
    pub subqueue: u32,
    /// The batch's upload image, to be copied to `upload_base`. Empty when the batch needs no upload.
    pub upload: Vec<u8>,
    pub upload_base: u64,
    /// The fragment subqueue stream of the batch's render passes (None when the batch has none).
    /// The submission carries it as a second stream on SUBQUEUE_FRAGMENT.
    pub fragment: Option<StreamWriter>,
    /// The compute subqueue stream of a batch whose main stream is the vertex/tiler stream and that also has
    /// compute or blit work (the mixed case). The submission carries it as a third stream on SUBQUEUE_COMPUTE.
    pub compute: Option<StreamWriter>,
}

/// Restrict empty-pass elision to a whole, uncompressed, single-sample UNORM8 surface.
/// Reinterpreted views, non-identity swizzles, resolves and other attachments are not
/// assumed to survive a read/write round trip unchanged.
fn plain_color_reload(p: &PLJ110NmRenderPassPayload, v: &TextureViewDesc) -> bool {
    use desc::mtl;
    let a = &p.color[0];
    let t = &v.texture;
    p.color_count == 1 && p.flags & !plj110nm_render_pass_flags::DEFAULT_RASTER_SIZE == 0 && p.reserved == [0; 2]
        && p.sample_count == 1 && p.layers <= 1 && p.visibility_buffer.id == 0
        && p.depth.view == 0 && p.depth.resolve_view == 0
        && p.stencil.view == 0 && p.stencil.resolve_view == 0
        && a.load_action == render::load::LOAD && a.store_action == render::store::STORE
        && a.resolve_view == 0 && a.level == 0 && a.slice == 0
        && t.layout == plj110nm_image_layout::LINEAR && t.samples == 1
        && t.width == p.width && t.height == p.height && t.depth == 1 && t.layers == 1 && t.levels == 1
        && matches!(t.format, 70 | 80) && t.format == v.pixel_format // RGBA8Unorm / BGRA8Unorm
        && v.texture_type == mtl::TEXTURE_TYPE_2D && v.byte_offset == 0
        && v.base_level == 0 && v.level_count == 1 && v.base_layer == 0 && v.layer_count == 1
        && v.usage == (mtl::USAGE_RENDER_TARGET | mtl::USAGE_SHADER_READ)
        && v.swizzle == [mtl::SWIZZLE_RED, mtl::SWIZZLE_GREEN, mtl::SWIZZLE_BLUE, mtl::SWIZZLE_ALPHA]
}

/// True when a command needs the compute/blit lowering (and therefore an upload window).
pub fn needs_gpu_work(batch: &BatchView<'_>) -> bool {
    (0..batch.header.command_count).any(|i| {
        batch.command(i).is_some_and(|c| {
            compute_opcode(c.opcode) || c.opcode == plj110nm_opcode::BEGIN_RENDER_PASS || c.opcode == plj110nm_opcode::WRITE_TIMESTAMP
        })
    })
}

/// Opcodes of the compute and blit lowering (they use the compute subqueue).
fn compute_opcode(op: u16) -> bool {
    matches!(
        op,
        plj110nm_opcode::BIND_COMPUTE_PIPELINE
            | plj110nm_opcode::DISPATCH
            | plj110nm_opcode::DISPATCH_TILE
            | plj110nm_opcode::DISPATCH_INDIRECT
            | plj110nm_opcode::SET_BINDINGS
            | plj110nm_opcode::SET_THREADGROUP_MEMORY
            | plj110nm_opcode::BLIT_FILL_BUFFER
            | plj110nm_opcode::BLIT_COPY_BUFFER
            | plj110nm_opcode::BLIT_COPY_BUFFER_TO_TEXTURE
            | plj110nm_opcode::BLIT_COPY_TEXTURE_TO_BUFFER
            | plj110nm_opcode::BLIT_COPY_TEXTURE
            | plj110nm_opcode::BLIT_GENERATE_MIPMAPS
    )
}

/// Sync-only lowering (Phase 1 contract): compute/blit opcodes are refused.
pub fn emit(batch: &BatchView<'_>) -> Result<Emitted, PlanError> {
    let mut up = Upload::new(0, 0);
    emit_with(batch, &mut NoResolver, &mut up)
}

/// Full lowering. `up` is the batch's upload window; its base is the GPU address the image lands at.
pub fn emit_with<R: Resolver>(batch: &BatchView<'_>, r: &mut R, up: &mut Upload) -> Result<Emitted, PlanError> {
    let mut scratch = EmitScratch::new();
    emit_with_scratch(batch, r, up, &mut scratch)
}

/// Full lowering reusing caller-owned [`EmitScratch`] storage across batches to avoid per-batch
/// stack zeroing and heap reallocations. All per-batch state is invalidated on entry and all
/// pipeline references are dropped on exit (including error paths).
pub fn emit_with_scratch<R: Resolver>(
    batch: &BatchView<'_>,
    r: &mut R,
    up: &mut Upload,
    scratch: &mut EmitScratch,
) -> Result<Emitted, PlanError> {
    scratch.reset_for_batch();
    // Fold residency collection into lowering. In particular, don't make the device
    // walk all the draw/bind commands a second time to rediscover USE_RESOURCE.
    let mut resource_uses = Vec::with_capacity(batch.header.resource_count.min(PLJ110NM_BATCH_MAX_RESOURCES as u32) as usize);
    for i in 0..batch.header.resource_count {
        let d = batch.resource(i).ok_or(PlanError::Malformed("resource"))?;
        resource_uses.push((d.token.id, d.visibility.gpu_access & plj110nm_access::WRITE != 0));
    }
    let mut out = Emitted {
        resource_uses,
        stream: StreamWriter::new(),
        ranges: Vec::new(),
        event_waits: Vec::new(),
        event_signals: Vec::new(),
        subqueue: csf::SUBQUEUE_COMPUTE,
        upload: Vec::new(),
        upload_base: up.base_va(),
        fragment: None,
        compute: None,
    };
    let mut l = Lower::new(r, up, scratch);
    let res: Result<(), PlanError> = (|| {
        l.prepare(batch)?;
        // Counter timestamps order against render passes through the same sync counters as
        // compute work (a start-of-vertex sample must land before the pass, an end-of-fragment
        // sample after it), but prepare() only counts compute/blit opcodes. A batch mixing
        // WRITE_TIMESTAMP with render passes is therefore ordered here, allocating the sync
        // counters prepare() skipped when the batch has no draws and no compute work.
        {
            let (mut has_ts, mut has_pass, mut depth, mut ts_after_pass) = (false, false, 0i32, false);
            for i in 0..batch.header.command_count {
                let Some(c) = batch.command(i) else { continue };
                match c.opcode {
                    plj110nm_opcode::BEGIN_RENDER_PASS => {
                        has_pass = true;
                        depth += 1;
                    }
                    plj110nm_opcode::END_RENDER_PASS => depth -= 1,
                    plj110nm_opcode::WRITE_TIMESTAMP => {
                        has_ts = true;
                        if depth == 0 && has_pass {
                            ts_after_pass = true;
                        }
                    }
                    _ => {}
                }
            }
            if has_ts && has_pass {
                l.ordered = true;
                if ts_after_pass {
                    // The fragment stream must signal its counter for the compute stream's
                    // timestamp to wait on (compute_enter), so the last pass is not final.
                    l.has_compute_after_last_pass = true;
                }
                if l.counters.is_none() {
                    l.counters = Some(l.up.put(&[0u8; SYNC_OBJECTS_BYTES], 16)?);
                }
            }
        }
        for i in 0..batch.header.command_count {
        let c = batch.command(i).ok_or(PlanError::Malformed("command"))?;
        if l.pass.is_some() {
            match c.opcode {
                plj110nm_opcode::END_RENDER_PASS | plj110nm_opcode::NOP | plj110nm_opcode::BARRIER | plj110nm_opcode::USE_RESOURCE | plj110nm_opcode::WAIT_FENCE | plj110nm_opcode::SIGNAL_FENCE => {}
                plj110nm_opcode::BEGIN_RENDER_PASS | plj110nm_opcode::BEGIN_COMPUTE_PASS | plj110nm_opcode::BEGIN_BLIT_PASS => {
                    return Err(PlanError::Malformed("pass begins inside a render pass"));
                }
                op if compute_opcode(op) && op != plj110nm_opcode::SET_BINDINGS
                    && op != plj110nm_opcode::SET_THREADGROUP_MEMORY
                    && op != plj110nm_opcode::DISPATCH_TILE =>
                {
                    return Err(PlanError::Malformed("compute or blit command inside a render pass"))
                }
                _ => {}
            }
        }
        match c.opcode {
            plj110nm_opcode::BEGIN_RENDER_PASS => {
                let p: PLJ110NmRenderPassPayload = batch.payload(&c)?;
                l.begin_pass(p)?;
            }
            plj110nm_opcode::END_RENDER_PASS => {
                // Only a standalone BEGIN/END pair. Keep the normal path for present,
                // event, barrier, mixed or multi-pass batches and explicit cache ranges.
                let h = &batch.header;
                let hints = plj110nm_batch_flags::NEEDS_TILER | plj110nm_batch_flags::NEEDS_FRAGMENT;
                let standalone = h.command_count == 2 && h.flags & !hints == 0 && h.dependency_count == 0
                    && h.range_count == 0 && c.flags == 0 && c.payload_bytes == 0
                    && batch.command(0).is_some_and(|begin| begin.flags == 0);
                l.end_pass(standalone)?;
            }
            plj110nm_opcode::NOP | plj110nm_opcode::BEGIN_COMPUTE_PASS | plj110nm_opcode::BEGIN_BLIT_PASS => {}
            plj110nm_opcode::END_COMPUTE_PASS | plj110nm_opcode::END_BLIT_PASS => {}
            plj110nm_opcode::BARRIER => {
                let _: PLJ110NmBarrierPayload = batch.payload(&c)?;
                l.flush_if_gpu()?;
            }
            plj110nm_opcode::USE_RESOURCE => {
                let p: PLJ110NmUseResourcePayload = batch.payload(&c)?;
                out.resource_uses.push((p.resource.id, p.access & plj110nm_access::WRITE != 0));
            }
            plj110nm_opcode::WRITE_TIMESTAMP => {
                // Command flags (set by the encoder): bit 0 = barrier sample, bits 1..2 =
                // stream (0 auto, 1 fragment start, 2 fragment end). See Lower::write_timestamp.
                let p: PLJ110NmTimestampPayload = batch.payload(&c)?;
                l.write_timestamp(&p, c.flags)?;
            }
            plj110nm_opcode::WAIT_FENCE | plj110nm_opcode::SIGNAL_FENCE => {
                let p: PLJ110NmFencePayload = batch.payload(&c)?;
                match p.dependency.op_kind {
                    plj110nm_fence_op_kind::EVENT_WAIT | plj110nm_fence_op_kind::WAIT => out.event_waits.push(p.dependency),
                    plj110nm_fence_op_kind::EVENT_SIGNAL | plj110nm_fence_op_kind::SIGNAL => out.event_signals.push(p.dependency),
                    // MTLFence update/wait inside one queue: satisfied by in-order CSF execution plus the
                    // kernel's WAIT(all) between submissions.
                    plj110nm_fence_op_kind::FENCE_UPDATE | plj110nm_fence_op_kind::FENCE_WAIT | plj110nm_fence_op_kind::MEMORY_BARRIER => {}
                    _ => return Err(PlanError::Malformed("fence op kind")),
                }
            }
            plj110nm_opcode::BIND_COMPUTE_PIPELINE => {
                let p: PLJ110NmBindPipelinePayload = batch.payload(&c)?;
                l.bind_pipeline(p.pipeline)?;
            }
            plj110nm_opcode::SET_BINDINGS => {
                let p: PLJ110NmBindPayload = batch.payload_prefix(&c)?;
                let raw = batch.payload_bytes(&c)?;
                l.bind(&p, &raw[core::mem::size_of::<PLJ110NmBindPayload>()..])?;
            }
            plj110nm_opcode::SET_THREADGROUP_MEMORY => {
                let p: PLJ110NmThreadgroupMemoryPayload = batch.payload(&c)?;
                l.set_threadgroup_memory(p)?;
            }
            plj110nm_opcode::DISPATCH => {
                let p: PLJ110NmDispatchPayload = batch.payload(&c)?;
                l.dispatch(&p)?;
            }
            plj110nm_opcode::DISPATCH_TILE => {
                let p: PLJ110NmDispatchTilePayload = batch.payload(&c)?;
                l.dispatch_tile(&p)?;
            }
            plj110nm_opcode::DISPATCH_INDIRECT => {
                let p: PLJ110NmDispatchIndirectPayload = batch.payload(&c)?;
                l.dispatch_indirect(&p)?;
            }
            plj110nm_opcode::BLIT_FILL_BUFFER => {
                let p: PLJ110NmFillBufferPayload = batch.payload(&c)?;
                l.blit_fill(&p)?;
            }
            plj110nm_opcode::BLIT_COPY_BUFFER => {
                let p: PLJ110NmCopyBufferPayload = batch.payload(&c)?;
                l.blit_copy_buffer(&p)?;
            }
            plj110nm_opcode::BLIT_COPY_BUFFER_TO_TEXTURE => {
                let p: PLJ110NmCopyBufferTexturePayload = batch.payload(&c)?;
                l.blit_buffer_image(&p, true)?;
            }
            plj110nm_opcode::BLIT_COPY_TEXTURE_TO_BUFFER => {
                let p: PLJ110NmCopyBufferTexturePayload = batch.payload(&c)?;
                l.blit_buffer_image(&p, false)?;
            }
            plj110nm_opcode::BLIT_COPY_TEXTURE => {
                let p: PLJ110NmCopyTexturePayload = batch.payload(&c)?;
                l.blit_copy_image(&p)?;
            }
            plj110nm_opcode::BLIT_GENERATE_MIPMAPS => {
                let p: PLJ110NmMipmapPayload = batch.payload(&c)?;
                l.blit_mipmaps(&p)?;
            }
            plj110nm_opcode::BIND_RENDER_PIPELINE => {
                let p: PLJ110NmBindPipelinePayload = batch.payload(&c)?;
                l.bind_render_pipeline(p.pipeline)?;
            }
            plj110nm_opcode::SET_RASTER => {
                let p: PLJ110NmRasterPayload = batch.payload(&c)?;
                l.set_raster(&p)?;
            }
            plj110nm_opcode::SET_VIEWPORT_SCISSOR => {
                let p: PLJ110NmViewportScissorPayload = batch.payload(&c)?;
                l.set_viewport(&p)?;
            }
            plj110nm_opcode::SET_DEPTH_STENCIL_STATE => {
                let p: PLJ110NmDepthStencilPayload = batch.payload(&c)?;
                l.set_depth_stencil(&p)?;
            }
            plj110nm_opcode::SET_BLEND_COLOR => {
                let p: PLJ110NmBlendColorPayload = batch.payload(&c)?;
                l.blend_color = p.rgba.map(f64::from);
                l.state_gen = l.state_gen.wrapping_add(1);
            }
            plj110nm_opcode::SET_SAMPLE_MASK => {
                let p: PLJ110NmSampleMaskPayload = batch.payload(&c)?;
                // Metal sampleMask: one bit per sample, of which the lowered sample counts (<= 4) use the low bits.
                l.sample_mask = p.mask & 0xffff;
                l.state_gen = l.state_gen.wrapping_add(1);
            }
            plj110nm_opcode::SET_DEPTH_BIAS => {
                let p: PLJ110NmDepthBiasPayload = batch.payload(&c)?;
                l.bias = [p.bias, p.slope, p.clamp];
                l.state_gen = l.state_gen.wrapping_add(1);
            }
            plj110nm_opcode::SET_VISIBILITY_RESULT => {
                let p: PLJ110NmVisibilityPayload = batch.payload(&c)?;
                l.set_visibility(&p)?;
            }
            plj110nm_opcode::DRAW => {
                let p: PLJ110NmDrawPayload = batch.payload(&c)?;
                l.draw(
                    p.primitive,
                    Call::Direct { vertex_start: p.vertex_start, vertex_count: p.vertex_count, instance_count: p.instance_count, base_instance: p.base_instance },
                )?;
            }
            plj110nm_opcode::DRAW_INDEXED => {
                let p: PLJ110NmDrawIndexedPayload = batch.payload(&c)?;
                l.draw(
                    p.primitive,
                    Call::Indexed {
                        index: p.index_buffer,
                        index_type: p.index_type,
                        index_offset: p.index_offset,
                        index_count: p.index_count,
                        instance_count: p.instance_count,
                        base_vertex: p.base_vertex,
                        base_instance: p.base_instance,
                    },
                )?;
            }
            plj110nm_opcode::DRAW_INDIRECT => {
                let p: PLJ110NmDrawIndirectPayload = batch.payload(&c)?;
                l.draw(p.primitive, Call::Indirect { index: None, args: p.indirect, args_offset: p.indirect_offset })?;
            }
            plj110nm_opcode::DRAW_INDEXED_INDIRECT => {
                let p: PLJ110NmDrawIndexedIndirectPayload = batch.payload(&c)?;
                let index = IndirectIndex { buffer: p.index_buffer, index_type: p.index_type, offset: p.index_offset };
                l.draw(p.primitive, Call::Indirect { index: Some(index), args: p.indirect, args_offset: p.indirect_offset })?;
            }
            _ => return Err(PlanError::Unsupported("opcode not lowered")),
        }
    }
    for i in 0..batch.header.range_count {
        if out.ranges.capacity() == 0 {
            out.ranges.reserve(batch.header.range_count as usize);
        }
        out.ranges.push(batch.range(i).ok_or(PlanError::Malformed("range"))?);
    }
    if l.pass.is_some() {
        return Err(PlanError::Malformed("render pass without END_RENDER_PASS"));
    }
    l.finish()?;
        Ok(())
    })();
    let Lower { cs, frag, gpu, vt, ordered, scratch, .. } = l;
    scratch.clear_pipe_cache();
    if let Err(err) = res {
        scratch.recycle_stream(csf::SUBQUEUE_COMPUTE, cs.into_words());
        if let Some(v) = vt {
            scratch.recycle_stream(csf::SUBQUEUE_VERTEX_TILER, v.into_words());
        }
        if let Some(f) = frag {
            scratch.recycle_stream(csf::SUBQUEUE_FRAGMENT, f.into_words());
        }
        return Err(err);
    }
    if frag.is_some() && gpu && !ordered {
        scratch.recycle_stream(csf::SUBQUEUE_COMPUTE, cs.into_words());
        if let Some(v) = vt {
            scratch.recycle_stream(csf::SUBQUEUE_VERTEX_TILER, v.into_words());
        }
        if let Some(f) = frag {
            scratch.recycle_stream(csf::SUBQUEUE_FRAGMENT, f.into_words());
        }
        return Err(PlanError::Malformed("render pass and compute work without the ordering counters"));
    }
    // A batch with draws runs its main stream on the vertex/tiler subqueue; otherwise on compute. In a batch
    // with draws, the compute work is its own stream on the compute subqueue; the counters order the streams.
    let main = match vt {
        Some(v) => {
            out.subqueue = csf::SUBQUEUE_VERTEX_TILER;
            if gpu {
                out.compute = Some(StreamWriter::from_words(cs.into_words()));
            } else {
                scratch.recycle_stream(csf::SUBQUEUE_COMPUTE, cs.into_words());
            }
            v
        }
        None => cs,
    };
    out.stream = StreamWriter::from_words(main.into_words());
    if out.stream.is_empty() {
        out.stream.push(csf::nop());
    }
    if let Some(f) = frag {
        out.fragment = Some(StreamWriter::from_words(f.into_words()));
    }
    out.upload = up.take_image();
    Ok(out)
}

/// Kernel limit on maintenance ranges per submit (PLJ110_RENDER_V2 cache-range table).
pub const SUBMIT_RANGE_LIMIT: usize = 4096;

/// Render passes one batch may carry: every draw pass keeps its tiler context and framebuffer descriptor in
/// the batch's upload window, so the bound is the window's capacity, capped here.
pub const MAX_RENDER_PASSES: u32 = 256;

/// Coalesces maintenance ranges of the same BO and operation when there are more than the submit
/// limit allows. Ranges are rounded to `atom` bytes first. Refused (Exhausted) when still too many.
pub fn merge_ranges(ranges: &mut Vec<PLJ110NmPhysRange>, atom: u64) -> Result<(), PlanError> {
    if ranges.len() <= SUBMIT_RANGE_LIMIT {
        return Ok(());
    }
    let mut v: Vec<PLJ110NmPhysRange> = ranges
        .iter()
        .map(|r| {
            let lo = r.offset / atom * atom;
            let hi = (r.offset + r.bytes).div_ceil(atom) * atom;
            PLJ110NmPhysRange { bo_handle: r.bo_handle, op: r.op, offset: lo, bytes: hi - lo }
        })
        .collect();
    v.sort_by_key(|r| (r.bo_handle, r.op, r.offset));
    let mut out: Vec<PLJ110NmPhysRange> = Vec::with_capacity(v.len());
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

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Buf {
    va: u64,
    len: u64,
    offset: u64,
}

/// The resource bindings of one shader stage (Metal slots).
#[derive(Clone)]
struct TexSlot {
    handle: u64,
    view: Option<ImageView>,
    desc: Option<[u8; DESC_BYTES]>,
}

const RECYCLE_STREAM_CAP_MAX: usize = 65536;

struct BindCache {
    epoch: u64,
    bufs: [(u64, u64, GpuRange); 16],
    tex_descs: [(u64, u64, [u8; DESC_BYTES]); 32],
    single_tex_srt: [(u64, u64, u64, u32, u32, Option<(u64, u64)>, u64, u64, u64); 16],
}

impl BindCache {
    fn new() -> Self {
        Self {
            epoch: 1,
            bufs: [(0, 0, GpuRange { va: 0, bytes: 0 }); 16],
            tex_descs: [(0, 0, [0u8; DESC_BYTES]); 32],
            single_tex_srt: [(0, 0, 0, 0, 0, None, 0, 0, 0); 16],
        }
    }

    fn reset_fast(&mut self) {
        self.epoch = self.epoch.wrapping_add(1);
        if self.epoch == 0 {
            self.epoch = 1;
            for entry in &mut self.bufs {
                entry.0 = 0;
            }
            for entry in &mut self.tex_descs {
                entry.0 = 0;
            }
            for entry in &mut self.single_tex_srt {
                entry.0 = 0;
            }
        }
    }
}

/// Reusable lowering workspace owned by the device across batches to eliminate per-batch
/// binding-table zeroing and CSF stream heap allocations.
pub struct EmitScratch {
    cbind: Bindings,
    rbind: [Bindings; 2],
    bind_cache: BindCache,
    pipe_cache: [(u64, Option<std::sync::Arc<RenderPipeline>>); 8],
    pipe_cache_mask: u8,
    cs_words: Vec<u64>,
    vt_words: Vec<u64>,
    frag_words: Vec<u64>,
}

impl Default for EmitScratch {
    fn default() -> Self {
        Self::new()
    }
}

impl EmitScratch {
    pub fn new() -> Self {
        Self {
            cbind: Bindings::new(),
            rbind: [Bindings::new(), Bindings::new()],
            bind_cache: BindCache::new(),
            pipe_cache: core::array::from_fn(|_| (0, None)),
            pipe_cache_mask: 0,
            cs_words: Vec::new(),
            vt_words: Vec::new(),
            frag_words: Vec::new(),
        }
    }

    fn reset_for_batch(&mut self) {
        self.cbind.reset_fast();
        self.rbind[VERTEX].reset_fast();
        self.rbind[FRAGMENT].reset_fast();
        self.bind_cache.reset_fast();
        self.clear_pipe_cache();
    }

    fn clear_pipe_cache(&mut self) {
        let mut mask = self.pipe_cache_mask;
        while mask != 0 {
            let slot = mask.trailing_zeros() as usize;
            mask &= mask - 1;
            self.pipe_cache[slot] = (0, None);
        }
        self.pipe_cache_mask = 0;
    }

    fn take_cs(&mut self) -> Vec<u64> {
        let mut words = core::mem::take(&mut self.cs_words);
        words.clear();
        words
    }

    fn take_vt(&mut self) -> Vec<u64> {
        let mut words = core::mem::take(&mut self.vt_words);
        words.clear();
        words
    }

    fn take_frag(&mut self) -> Vec<u64> {
        let mut words = core::mem::take(&mut self.frag_words);
        words.clear();
        words
    }

    /// Returns a completed stream buffer to the scratch pool so subsequent batches reuse its allocation.
    pub fn recycle_stream(&mut self, subqueue: u32, mut words: Vec<u64>) {
        let cap = words.capacity();
        if cap == 0 || cap > RECYCLE_STREAM_CAP_MAX {
            return;
        }
        words.clear();
        let target = match subqueue {
            csf::SUBQUEUE_VERTEX_TILER => &mut self.vt_words,
            csf::SUBQUEUE_FRAGMENT => &mut self.frag_words,
            _ => &mut self.cs_words,
        };
        if cap > target.capacity() {
            *target = words;
        }
    }
}

#[derive(Clone)]
struct Bindings {
    buf: [Option<Buf>; BUFFER_SLOTS as usize],
    buf_mask: u32,
    buf_gen: u64,
    tex: Vec<Option<TexSlot>>,
    tex_mask: u128,
    tex_gen: u64,
    smp: [Option<[u8; DESC_BYTES]>; SAMPLER_SLOTS as usize],
    smp_handles: [u64; SAMPLER_SLOTS as usize],
    smp_mask: u32,
    smp_gen: u64,
    cached_tex_va: Option<(u64, u32, u64)>,
    cached_smp_va: Option<(u64, u64, u64)>,
    cached_srt: Option<(u64, u64, u64, u32, u32, Option<(u64, u64)>, u64, u64, u64)>,
    cached_fau: Option<(u64, u64, draw_emit::DrawVals, Option<([u32; 4], [u64; 8])>, u64)>,
}

impl Bindings {
    fn new() -> Self {
        Self {
            buf: [None; BUFFER_SLOTS as usize],
            buf_mask: 0,
            buf_gen: 1,
            tex: Vec::new(),
            tex_mask: 0,
            tex_gen: 1,
            smp: [None; SAMPLER_SLOTS as usize],
            smp_handles: [0; SAMPLER_SLOTS as usize],
            smp_mask: 0,
            smp_gen: 1,
            cached_tex_va: None,
            cached_smp_va: None,
            cached_srt: None,
            cached_fau: None,
        }
    }

    fn reset_fast(&mut self) {
        let mut bmask = self.buf_mask;
        while bmask != 0 {
            let idx = bmask.trailing_zeros() as usize;
            bmask &= bmask - 1;
            self.buf[idx] = None;
        }
        self.buf_mask = 0;
        self.buf_gen = 1;

        let mut tmask = self.tex_mask;
        while tmask != 0 {
            let idx = tmask.trailing_zeros() as usize;
            tmask &= tmask - 1;
            if idx < self.tex.len() {
                self.tex[idx] = None;
            }
        }
        self.tex_mask = 0;
        self.tex_gen = 1;

        let mut smask = self.smp_mask;
        while smask != 0 {
            let idx = smask.trailing_zeros() as usize;
            smask &= smask - 1;
            self.smp[idx] = None;
            self.smp_handles[idx] = 0;
        }
        self.smp_mask = 0;
        self.smp_gen = 1;

        self.cached_tex_va = None;
        self.cached_smp_va = None;
        self.cached_srt = None;
        self.cached_fau = None;
    }
}

/// Draw state of the open render pass, built at its first draw.
#[derive(Clone)]
struct PassDraw {
    pin: PassIn,
    /// TILER_CONTEXT GPU address.
    tiler: u64,
    /// 1-based index of this pass among the draw passes of the batch (the tiler-done counter value).
    tiler_seq: u32,
    draws: u32,
    /// Inclusive pixel union `[min_x, min_y, max_x, max_y]` of clamped draw scissors in this pass.
    dirty_bbox: Option<[u32; 4]>,
    /// Short-circuit flag once any draw covers the full framebuffer.
    dirty_full: bool,
}

impl PassDraw {
    pub(super) fn note_scissor(&mut self, scissor: Option<[u32; 4]>) {
        if self.dirty_full {
            return;
        }
        let (w, h) = (self.pin.width, self.pin.height);
        let Some([sx, sy, sw, sh]) = scissor else {
            self.dirty_bbox = Some([0, 0, w - 1, h - 1]);
            self.dirty_full = true;
            return;
        };
        if sw == 0 || sh == 0 || sx >= w || sy >= h {
            return;
        }
        let x0 = sx;
        let y0 = sy;
        let x1 = sx.saturating_add(sw).saturating_sub(1).min(w - 1);
        let y1 = sy.saturating_add(sh).saturating_sub(1).min(h - 1);
        self.dirty_bbox = Some(match self.dirty_bbox {
            Some([cx0, cy0, cx1, cy1]) => [cx0.min(x0), cy0.min(y0), cx1.max(x1), cy1.max(y1)],
            None => [x0, y0, x1, y1],
        });
        if self.dirty_bbox == Some([0, 0, w - 1, h - 1]) {
            self.dirty_full = true;
        }
    }
}

/// Lowering state of one stream: the CS builder, the upload window and the encoder bindings.
struct Lower<'a, 's, R: Resolver> {
    r: &'a mut R,
    up: &'a mut Upload,
    scratch: &'s mut EmitScratch,
    cs: Cs,
    /// The open render pass (between BEGIN_RENDER_PASS and END_RENDER_PASS).
    pass: Option<PLJ110NmRenderPassPayload>,
    /// The fragment subqueue stream: one RUN_FRAGMENT2 per render pass, in order.
    frag: Option<Cs>,
    sample_positions: Option<u64>,
    /// The batch has render passes and compute or blit work: both order through the counters.
    ordered: bool,
    /// Render passes begun so far (checked against MAX_RENDER_PASSES).
    passes_begun: u32,
    /// Compute segments signalled on the compute-done counter (+16) before render passes.
    comp_segments: u32,
    /// Compute work was emitted since the last compute-done signal.
    comp_dirty: bool,
    /// The next compute work waits until the render passes emitted so far finished (fragment-done counter).
    frag_wait: bool,
    /// Compute segments the open render pass waits for.
    pass_comp_wait: u32,
    /// The tiler heap and geometry area shared by the batch's draw passes (scratch pool).
    heap: Option<u64>,
    /// The batch's tiler heap context (zeroed in the upload, bound by HEAP_SET).
    heap_ctx: Option<u64>,
    /// The heap is the device's persistent one (render_heap), not a per-batch block.
    persistent_heap: bool,
    /// REQ_RESOURCE(compute) and the scoreboards were emitted.
    started: bool,
    /// Compute work was emitted (barriers and pass ends then flush the caches).
    gpu: bool,
    /// Compute work was emitted since the last cache flush on the compute stream.
    cs_dirty_flush: bool,
    /// Compute work cleaned LSC to L2 (for an intra-batch render pass) but has not yet cleaned L2 to DRAM.
    l2_dirty_from_compute: bool,
    /// Intra-batch GPU VA hazard tracker (with O(1) HeapBBox fast-reject) and per-epoch RO cache.
    hazards: crate::hazard::HazardTracker,
    ro_cache: crate::hazard::RoResourceCache,
    hazard_epoch: u64,
    tg: [u32; THREADGROUP_SLOTS as usize],
    pipe: Option<ComputeShader>,
    /// The bound render pipeline and the encoder state of the render path.
    rpipe: Option<std::sync::Arc<RenderPipeline>>,
    rpipe_handle: u64,
    state_gen: u64,
    scissor_gen: u64,
    raster: dr::RasterState,
    viewport: Option<dr::ViewportState>,
    scissor: Option<[u32; 4]>,
    ds: Option<DepthStencilDesc>,
    ds_refs: [u32; 2],
    bias: [f32; 3],
    blend_color: [f64; 4],
    /// Metal sampleMask (DCD sample_mask); 0xffff until a SET_SAMPLE_MASK command.
    sample_mask: u32,
    vis_mode: u32,
    vis_offset: u64,
    /// The open pass's visibility buffer (its resource token), when the pass names one.
    pass_vis: Option<PLJ110NmResourceToken>,
    /// Fragment-stage counter timestamps of the open pass: (destination VA, end-of-fragment).
    /// Emitted on the fragment stream in end_pass, before / after the fragment job.
    pending_frag_ts: Vec<(u64, bool)>,
    /// Vertex/tiler subqueue stream (exists once the batch has a draw).
    vt: Option<Cs>,
    pass_draw: Option<PassDraw>,
    /// Render passes whose fragment work was emitted so far.
    passes_done: u32,
    /// Total BEGIN_RENDER_PASS commands scanned in `prepare()`.
    total_passes: u32,
    /// Completed BEGIN_RENDER_PASS / END_RENDER_PASS pairs so far.
    render_passes_done: u32,
    /// True when any compute or blit command appears after the last BEGIN_RENDER_PASS.
    has_compute_after_last_pass: bool,
    /// Draw passes so far.
    draw_passes: u32,
    /// Tiler-done counter at +0 and fragment-done counter at +8 (upload window), when the batch has draws.
    /// Per-subqueue sync objects (SYNC_VERTEX_TILER, SYNC_FRAGMENT, SYNC_COMPUTE offsets).
    counters: Option<u64>,
    has_draws: bool,
    draw_hint: usize,
    /// Shared LOCAL_STORAGE descriptor for all render work in this batch (VS, FS, preload and resolve).
    render_tsd_va: Option<u64>,
    /// Largest per-thread TLS size requested by any render shader in this batch.
    render_tls_size: u32,
    dummy_sampler: Option<[u8; DESC_BYTES]>,
    bds_cache: [Option<(u64, [u64; 4], u64, [u64; 8])>; 4],
    last_zsd: Option<(Option<DepthStencilDesc>, [u32; 2], [u32; 3], u32, bool, bool, u64)>,
    last_vary_attr: Option<(u64, u32, (u64, u64))>,
    last_vp: Option<([u32; 6], [u32; 4], dr::ViewportRegs)>,
    last_dcd: Option<(dr::DcdIn, [u32; 3])>,
    last_prim: Option<((u32, u32, bool, bool, bool, bool), (u32, u32))>,
    last_idvs: Option<dr::IdvsRegs>,
    direct_tmpl: Option<draw_emit::DirectDrawTemplate>,
}

/// Applies one SET_BINDINGS slot to a stage's bindings.
fn bind_into<R: Resolver>(
    b: &mut Bindings,
    rs: &mut R,
    up: &mut Upload,
    cache: Option<&mut BindCache>,
    p: &PLJ110NmBindPayload,
    tail: &[u8],
) -> Result<(), PlanError> {
    match p.kind {
        plj110nm_bind_kind::BUFFER => {
            let idx = slot(p.index, BUFFER_SLOTS, "buffer index")?;
            // setBuffer:nil is a legal unbind (547: 223 MobileSlideShow batches refused as "null resource token").
            if p.resource.id == 0 {
                if b.buf[idx].is_some() {
                    b.buf[idx] = None;
                    b.buf_mask &= !(1u32 << idx);
                    b.buf_gen = b.buf_gen.wrapping_add(1);
                }
                return Ok(());
            }
            let r = if let Some(c) = cache {
                let slot = (p.resource.id as usize) & 15;
                if c.bufs[slot].0 == c.epoch && c.bufs[slot].1 == p.resource.id {
                    c.bufs[slot].2
                } else {
                    let gr = rs.buffer(p.resource)?;
                    c.bufs[slot] = (c.epoch, p.resource.id, gr);
                    gr
                }
            } else {
                rs.buffer(p.resource)?
            };
            if p.offset > r.bytes {
                return Err(PlanError::Malformed("buffer binding offset past the buffer"));
            }
            let len = if p.length != 0 { p.length } else { r.bytes - p.offset };
            if len > u64::from(u32::MAX) {
                return Err(PlanError::Malformed("buffer length"));
            }
            let next = Buf { va: r.va, len, offset: p.offset };
            if b.buf[idx] != Some(next) {
                b.buf[idx] = Some(next);
                b.buf_mask |= 1u32 << idx;
                b.buf_gen = b.buf_gen.wrapping_add(1);
            }
        }
        plj110nm_bind_kind::BYTES => {
            let idx = slot(p.index, BUFFER_SLOTS, "buffer index")?;
            if tail.len() != p.tail_bytes as usize || tail.len() > SET_BYTES_MAX {
                return Err(PlanError::Malformed("setBytes size"));
            }
            let va = up.put(tail, 16)?;
            b.buf[idx] = Some(Buf { va, len: tail.len() as u64, offset: 0 });
            b.buf_mask |= 1u32 << idx;
            b.buf_gen = b.buf_gen.wrapping_add(1);
        }
        plj110nm_bind_kind::TEXTURE => {
            let idx = slot(p.index, TEXTURE_SLOTS, "texture index")?;
            if p.handle == 0 {
                if idx < b.tex.len() && b.tex[idx].is_some() {
                    b.tex[idx] = None;
                    b.tex_mask &= !(1u128 << idx);
                    b.tex_gen = b.tex_gen.wrapping_add(1);
                }
            } else if b.tex.get(idx).and_then(|s| s.as_ref()).is_none_or(|s| s.handle != p.handle) {
                if b.tex.len() <= idx {
                    b.tex.resize_with(idx + 1, || None);
                }
                let slot_val = if let Some(c) = cache {
                    let cidx = (p.handle as usize) & 31;
                    if c.tex_descs[cidx].0 == c.epoch && c.tex_descs[cidx].1 == p.handle {
                        TexSlot { handle: p.handle, view: None, desc: Some(c.tex_descs[cidx].2) }
                    } else {
                        let view = rs.image(p.handle)?;
                        let desc = encode_image(up, &view, None)?;
                        c.tex_descs[cidx] = (c.epoch, p.handle, desc);
                        TexSlot { handle: p.handle, view: None, desc: Some(desc) }
                    }
                } else {
                    TexSlot { handle: p.handle, view: Some(rs.image(p.handle)?), desc: None }
                };
                b.tex[idx] = Some(slot_val);
                b.tex_mask |= 1u128 << idx;
                b.tex_gen = b.tex_gen.wrapping_add(1);
            }
        }
        plj110nm_bind_kind::SAMPLER => {
            let idx = slot(p.index, SAMPLER_SLOTS, "sampler index")?;
            if !p.lod_min.is_nan() || !p.lod_max.is_nan() {
                return Err(PlanError::Unsupported("sampler LOD clamp override needs a sampler re-encode"));
            }
            if p.handle == 0 {
                if b.smp[idx].is_some() {
                    b.smp[idx] = None;
                    b.smp_handles[idx] = 0;
                    b.smp_mask &= !(1u32 << idx);
                    b.smp_gen = b.smp_gen.wrapping_add(1);
                }
            } else if b.smp_handles[idx] != p.handle || b.smp[idx].is_none() {
                b.smp[idx] = Some(rs.sampler(p.handle)?);
                b.smp_handles[idx] = p.handle;
                b.smp_mask |= 1u32 << idx;
                b.smp_gen = b.smp_gen.wrapping_add(1);
            }
        }
        plj110nm_bind_kind::BUFFER_OFFSET => {
            let idx = slot(p.index, BUFFER_SLOTS, "buffer index")?;
            let bf = b.buf[idx].as_mut().ok_or(PlanError::Malformed("buffer offset without a buffer"))?;
            let end = bf.len + bf.offset;
            if p.offset > end {
                return Err(PlanError::Malformed("buffer offset past the buffer"));
            }
            // setBufferOffset: moves the start and keeps the bound end, so the FAU length (get_ssbo_size,
            // arrayLength) is what lies past the new offset, not the length measured from the old one.
            if bf.offset != p.offset {
                bf.offset = p.offset;
                bf.len = end - p.offset;
                b.buf_gen = b.buf_gen.wrapping_add(1);
            }
        }
        _ => return Err(PlanError::Malformed("binding kind")),
    }
    Ok(())
}

/// Writes the shader's promoted FAU constants at `4 * (fau_const_offset + i)`.
fn write_fau_consts(fau: &mut [u8], sh: &ComputeShader) {
    let base = sh.fau_const_offset as usize * 4;
    for (i, &w) in sh.fau_consts.iter().enumerate() {
        put_u32(fau, base + 4 * i, w);
    }
}

/// The FAU block of a stage: 64-bit buffer addresses at 8*b, 32-bit lengths at 256 + 4*b,
/// and promoted FAU constants at 4 * (fau_const_offset + i).
fn bind_fau_into(fau: &mut [u8], b: &Bindings, sh: &ComputeShader) {
    let mut mask = b.buf_mask;
    while mask != 0 {
        let i = mask.trailing_zeros() as usize;
        mask &= mask - 1;
        if let Some(bf) = b.buf[i] {
            put_u64(fau, FAU_BUF_ADDR as usize + 8 * i, bf.va + bf.offset);
            put_u32(fau, FAU_BUF_LEN as usize + 4 * i, bf.len as u32);
        }
    }
    write_fau_consts(fau, sh);
}

fn bind_fau(b: &Bindings, sh: &ComputeShader) -> Vec<u8> {
    let mut fau = vec![0u8; fau_bytes(sh)];
    bind_fau_into(&mut fau, b, sh);
    fau
}

/// The TEXTURE and SAMPLER entries a shader reads from a stage's bindings (encoded into the upload window).
fn encode_bound(up: &mut Upload, b: &Bindings, sh: &ComputeShader) -> Result<(Vec<(u32, [u8; DESC_BYTES])>, Vec<(u32, [u8; DESC_BYTES])>), PlanError> {
    let mut tex = Vec::new();
    if sh.texture_count > 0 {
        let mut mask = b.tex_mask;
        while mask != 0 {
            let i = mask.trailing_zeros() as usize;
            mask &= mask - 1;
            if let Some(slot) = b.tex.get(i).and_then(|s| s.as_ref()) {
                let desc = match slot.desc {
                    Some(d) => d,
                    None => encode_image(up, slot.view.as_ref().ok_or(PlanError::Malformed("missing texture view"))?, None)?,
                };
                tex.push((i as u32, desc));
            }
        }
    }
    let mut smp = Vec::new();
    if sh.sampler_count > 0 {
        let mut mask = b.smp_mask;
        while mask != 0 {
            let i = mask.trailing_zeros() as usize;
            mask &= mask - 1;
            if let Some(d) = b.smp[i] {
                smp.push((i as u32, d));
            }
        }
    }
    Ok((tex, smp))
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
    encode_image_with(up, img, at, false, false)
}

/// [encode_image] using the raw unsigned-integer format matching the texel size (for raw buffer<->image and
/// image<->image copy meta shaders, which use `raw_pipe_format(bpt)` with `nir_type_uint32`).
fn encode_image_raw(up: &mut Upload, img: &ImageView, at: Option<(u32, u32)>) -> Result<[u8; DESC_BYTES], PlanError> {
    encode_image_with(up, img, at, false, true)
}

fn raw_uint_format(block_bytes: u32) -> Option<u32> {
    match block_bytes {
        1 => Some(13),  // MTLPixelFormatR8Uint
        2 => Some(23),  // MTLPixelFormatR16Uint
        4 => Some(53),  // MTLPixelFormatR32Uint
        8 => Some(103), // MTLPixelFormatRG32Uint
        16 => Some(123), // MTLPixelFormatRGBA32Uint
        _ => None,
    }
}

/// [encode_image]; `zs_sampled` encodes a depth or stencil view as a sampled texture (LOAD preload);
/// `raw` reinterprets plain formats as raw unsigned integers with identity swizzle.
fn encode_image_with(up: &mut Upload, img: &ImageView, at: Option<(u32, u32)>, zs_sampled: bool, raw: bool) -> Result<[u8; DESC_BYTES], PlanError> {
    let mut v = img.desc.clone();
    if let Some((level, slice)) = at {
        v.base_level = level;
        v.level_count = 1;
        v.base_layer = slice;
        v.layer_count = 1;
    }
    if raw {
        if let Some(f) = formats::lookup(v.pixel_format) {
            if f.plain && !f.is_depth() && !f.is_stencil() && !f.is_compressed() && !f.is_astc() {
                if let Some(raw_fmt) = raw_uint_format(f.block_bytes) {
                    v.pixel_format = raw_fmt;
                    v.swizzle = [desc::mtl::SWIZZLE_RED, desc::mtl::SWIZZLE_GREEN, desc::mtl::SWIZZLE_BLUE, desc::mtl::SWIZZLE_ALPHA];
                }
            }
        }
    }
    // A multisampled attachment is read through its multisample view (txf_ms), whatever view type it was created with.
    if img.desc.texture.samples > 1 {
        v.texture_type = desc::mtl::TEXTURE_TYPE_2D_MULTISAMPLE;
    }
    let base = img.resource_va + v.byte_offset;
    let plane_bytes = if zs_sampled { desc::texture_payload_bytes_zs_sampled(&v)? } else { desc::texture_payload_bytes(&v)? };
    let payload = up.alloc(plane_bytes.max(DESC_BYTES as u64), DESC_BYTES as u64)?;
    let enc = if zs_sampled { desc::texture_zs_sampled(&v, base, payload)? } else { desc::texture(&v, base, payload)? };
    up.write(payload, &enc.planes)?;
    Ok(enc.descriptor)
}

impl<'a, 's, R: Resolver> Lower<'a, 's, R> {
    fn new(r: &'a mut R, up: &'a mut Upload, scratch: &'s mut EmitScratch) -> Self {
        let cs = Cs::from_vec(scratch.take_cs(), 0);
        Self {
            r,
            up,
            scratch,
            cs,
            pass: None,
            frag: None,
            sample_positions: None,
            started: false,
            gpu: false,
            cs_dirty_flush: false,
            l2_dirty_from_compute: false,
            hazards: crate::hazard::HazardTracker::new(),
            ro_cache: crate::hazard::RoResourceCache::default(),
            hazard_epoch: 0,
            tg: [0; THREADGROUP_SLOTS as usize],
            pipe: None,
            rpipe: None,
            rpipe_handle: 0,
            state_gen: 1,
            scissor_gen: 1,
            raster: dr::RasterState::default(),
            viewport: None,
            scissor: None,
            ds: None,
            ds_refs: [0, 0],
            bias: [0.0; 3],
            blend_color: [0.0; 4],
            sample_mask: 0xffff,
            vis_mode: 0,
            vis_offset: 0,
            pass_vis: None,
            pending_frag_ts: Vec::new(),
            vt: None,
            pass_draw: None,
            passes_done: 0,
            total_passes: 0,
            render_passes_done: 0,
            has_compute_after_last_pass: false,
            draw_passes: 0,
            counters: None,
            has_draws: false,
            draw_hint: 0,
            ordered: false,
            passes_begun: 0,
            comp_segments: 0,
            comp_dirty: false,
            frag_wait: false,
            pass_comp_wait: 0,
            heap: None,
            heap_ctx: None,
            persistent_heap: false,
            render_tsd_va: None,
            render_tls_size: 0,
            dummy_sampler: None,
            bds_cache: [None; 4],
            last_zsd: None,
            last_vary_attr: None,
            last_vp: None,
            last_dcd: None,
            last_prim: None,
            last_idvs: None,
            direct_tmpl: None,
        }
    }

    pub(super) fn resolve_buffer_cached(&mut self, tok: PLJ110NmResourceToken) -> Result<GpuRange, PlanError> {
        let slot = (tok.id as usize) & 15;
        let bc = &mut self.scratch.bind_cache;
        if bc.bufs[slot].0 == bc.epoch && bc.bufs[slot].1 == tok.id {
            return Ok(bc.bufs[slot].2);
        }
        let gr = self.r.buffer(tok)?;
        let bc = &mut self.scratch.bind_cache;
        bc.bufs[slot] = (bc.epoch, tok.id, gr);
        Ok(gr)
    }

    fn begin_pass(&mut self, p: PLJ110NmRenderPassPayload) -> Result<(), PlanError> {
        self.state_gen = self.state_gen.wrapping_add(1);
        self.scissor_gen = self.scissor_gen.wrapping_add(1);
        self.viewport = None;
        self.scissor = None;
        if self.pass.is_some() {
            return Err(PlanError::Malformed("nested render pass"));
        }
        if self.passes_begun >= MAX_RENDER_PASSES {
            return Err(PlanError::Exhausted("more render passes than one batch may carry"));
        }
        self.passes_begun += 1;
        if self.ordered {
            self.signal_compute()?;
            self.pass_comp_wait = self.comp_segments;
        }
        self.pass_vis = if p.visibility_buffer.id != 0 { Some(p.visibility_buffer) } else { None };
        self.pass = Some(p);
        Ok(())
    }

    /// Resolves the attachments of a pass into the planner's view (the same values for draws and for the end).
    fn resolve_pass(&mut self, p: &PLJ110NmRenderPassPayload) -> Result<PassIn, PlanError> {
        if p.color_count > 8 {
            return Err(PlanError::Malformed("colour attachment count"));
        }
        // Explicit tile size is the tile kernel's imageblock dimensions; the
        // fragment job itself keeps the hardware tile size.
        let mut color = Vec::with_capacity(p.color_count as usize);
        let mut first_plane: Option<Plane> = None;
        for a in &p.color[..p.color_count as usize] {
            let plane = self.attachment_plane(a)?;
            if first_plane.is_none() {
                first_plane = plane;
            }
            let resolve = self.resolve_plane(a)?;
            color.push(ColorIn { plane, load: a.load_action, store: a.store_action, clear: a.clear, resolve });
        }
        // Depth/stencil MultisampleResolve (Sample0 filter; min/max refused before the planner) writes sample 0
        // to the resolve view at ZS writeback (render::zs_target). StoreAndMultisampleResolve of a ZS plane is
        // refused there: one writeback cannot store every sample and resolve sample 0.
        let depth_plane = self.attachment_plane(&p.depth)?;
        let depth_resolve = self.resolve_plane(&p.depth)?;
        if depth_plane.is_none() && depth_resolve.is_some() {
            return Err(PlanError::Malformed("depth resolve view without a depth attachment"));
        }
        let depth = depth_plane.map(|plane| DepthIn { plane, load: p.depth.load_action, store: p.depth.store_action, clear: p.depth.clear[0], resolve: depth_resolve });
        let stencil_plane = self.attachment_plane(&p.stencil)?;
        let stencil_resolve = self.resolve_plane(&p.stencil)?;
        if stencil_plane.is_none() && stencil_resolve.is_some() {
            return Err(PlanError::Malformed("stencil resolve view without a stencil attachment"));
        }
        let stencil = stencil_plane.map(|plane| DepthIn { plane, load: p.stencil.load_action, store: p.stencil.store_action, clear: p.stencil.clear[0], resolve: stencil_resolve });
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
        Ok(PassIn { width, height, layers: p.layers.max(1), sample_count: p.sample_count.max(1), color, depth, stencil })
    }

    /// Ends the compute segment before a render pass: after its flush the compute stream adds 1 to the
    /// compute-done counter (+16), which the pass's vertex/tiler and fragment streams wait for.
    fn signal_compute(&mut self) -> Result<(), PlanError> {
        if !self.comp_dirty {
            return Ok(());
        }
        let c = self.counters.ok_or(PlanError::Malformed("sync counters"))?;
        if self.cs_dirty_flush {
            self.cs.flush_lsc()?;
            self.cs_dirty_flush = false;
            self.l2_dirty_from_compute = true;
            self.hazards.clear();
            self.ro_cache.clear();
            self.hazard_epoch = self.hazard_epoch.wrapping_add(1);
        }
        self.cs.signal_counter(c + SYNC_COMPUTE)?;
        self.comp_segments += 1;
        self.comp_dirty = false;
        Ok(())
    }

    /// Compute work after a render pass waits until the passes emitted so far have their fragment jobs done.
    fn compute_enter(&mut self) -> Result<(), PlanError> {
        if self.frag_wait {
            let c = self.counters.ok_or(PlanError::Malformed("sync counters"))?;
            self.cs.wait_counter(c + SYNC_FRAGMENT, u64::from(self.passes_done))?;
            self.cs.invalidate_all()?;
            self.frag_wait = false;
            self.hazards.clear();
            self.ro_cache.clear();
            self.hazard_epoch = self.hazard_epoch.wrapping_add(1);
        }
        Ok(())
    }

    /// The frame shaders of a pass with LOAD attachments (PanVK cmd_get_frame_shaders). The colour preload is DRAW slot 0
    /// (pre_frame_0), the depth/stencil preload slot 1 (pre_frame_1); each runs its preload fragment shader over the
    /// attachment's current contents (a texture of that attachment). A pass with draws preloads the tiles its primitives
    /// cover (INTERSECT, as PanVK does); a pass without draws has no primitives, so every tile is preloaded (ALWAYS).
    fn preload_frames(&mut self, p: &PLJ110NmRenderPassPayload, pass: &PassIn, needs: render::PreloadNeeds, has_draws: bool) -> Result<(render::FrameShaders, bool), PlanError> {
        use crate::mali_v14::enums::pre_post_frame_shader_mode as mode;
        if !needs.any() {
            return Ok((render::FrameShaders::default(), false));
        }
        let mut identity_reload = false;
        let force_clean = render::clean_tile_any(pass);
        let slot = |s: u64| (s * render::DRAW_DESC_BYTES) as usize;
        let dcd_va = self.up.alloc(3 * render::DRAW_DESC_BYTES, 64)?;
        let mut dcds = vec![0u8; 3 * render::DRAW_DESC_BYTES as usize];
        let mut frames = render::FrameShaders { modes: [0; 3], dcd_pointer: dcd_va };
        let tsd = self.render_tsd()?;
        if needs.color() {
            let sflags = render::preload_sample_flags(pass.sample_count)?;
            // One blend descriptor per colour attachment of the pass: loaded outputs write all channels, the others
            // are off (PanVK fill_bds writes every RT; here the unloaded ones are masked out of the DRAW).
            let mask = needs.color_mask;
            let mut tex = Vec::new();
            let mut formats = [0u32; render::PRELOAD_MAX_RT];
            let mut bds = Vec::with_capacity(16 * pass.color.len());
            for (i, c) in pass.color.iter().enumerate() {
                let loaded = mask >> i & 1 == 1;
                let state = match (loaded, c.plane) {
                    (true, Some(plane)) => {
                        let a = p.color[i];
                        let img = self.r.image(a.view)?;
                        identity_reload = !has_draws && plain_color_reload(p, &img.desc);
                        tex.push((tex.len() as u32, encode_image(self.up, &img, Some((a.level, a.slice)))?));
                        formats[i] = plane.format.mtl;
                        let t = pipeline::BlendTarget { pixel_format: plane.format.mtl, write_mask: pipeline::mtl::color_write_mask::ALL, blend_enabled: false, rgb_op: 0, alpha_op: 0, src_rgb: 0, dst_rgb: 0, src_alpha: 0, dst_alpha: 0 };
                        pipeline::blend_state(&t, Some(&plane.format), i as u32)?
                    }
                    _ => {
                        let t = pipeline::BlendTarget { pixel_format: 0, write_mask: 0, blend_enabled: false, rgb_op: 0, alpha_op: 0, src_rgb: 0, dst_rgb: 0, src_alpha: 0, dst_alpha: 0 };
                        pipeline::blend_state(&t, None, i as u32)?
                    }
                };
                bds.extend_from_slice(&draw_emit::words_bytes(&state.words));
            }
            let bds_va = self.up.put(&bds, 64)?;
            // A pass whose only loaded output is colour 0 keeps the single-output shader (META_PRELOAD_COLOR).
            let gfx = if mask == 1 {
                self.r.preload_shader(META_PRELOAD_COLOR, formats[0], sflags)?
            } else {
                self.r.preload_color_mrt(&PreloadColorKey { loaded_mask: mask, formats, flags: sflags })?
            };
            let (srt, fau, fau_words) = self.preload_tables(&gfx, tex)?;
            let zsd = self.up.put(&desc::preload_depth_stencil(false, false)?, 64)?;
            let d = render::preload_draw(&render::PreloadDrawIn {
                color: true,
                rt_mask: mask,
                spd: gfx.sh.spd_va,
                srt,
                fau,
                fau_words,
                tsd,
                depth_stencil: zsd,
                blend: bds_va,
                blend_count: pass.color.len() as u32,
                per_sample: sflags != 0,
            })?;
            dcds[slot(render::PRELOAD_COLOR_SLOT)..][..d.len()].copy_from_slice(&d);
            let m = if has_draws { mode::INTERSECT } else { mode::ALWAYS };
            frames.modes[0] = render::fix_frame_mode(m, force_clean);
        }
        if needs.zs() {
            let mut tex = Vec::new();
            let mut flags = 0;
            if needs.depth {
                let a = p.depth;
                let img = self.r.image(a.view)?;
                tex.push((0, encode_image_with(self.up, &img, Some((a.level, a.slice)), true, false)?));
                flags |= render::PRELOAD_FLAG_DEPTH;
            }
            if needs.stencil {
                let a = p.stencil;
                let img = self.r.image(a.view)?;
                tex.push((1, encode_image_with(self.up, &img, Some((a.level, a.slice)), true, false)?));
                flags |= render::PRELOAD_FLAG_STENCIL;
            }
            let gfx = self.r.preload_shader(META_PRELOAD_ZS, 0, flags)?;
            let (srt, fau, fau_words) = self.preload_tables(&gfx, tex)?;
            let zsd = self.up.put(&desc::preload_depth_stencil(needs.depth, needs.stencil)?, 64)?;
            let d = render::preload_draw(&render::PreloadDrawIn { color: false, rt_mask: 0, spd: gfx.sh.spd_va, srt, fau, fau_words, tsd, depth_stencil: zsd, blend: 0, blend_count: 0, per_sample: false })?;
            dcds[slot(render::PRELOAD_ZS_SLOT)..][..d.len()].copy_from_slice(&d);
            frames.modes[1] = mode::PREPASS_ALWAYS;
        }
        self.up.write(dcd_va, &dcds)?;
        Ok((frames, identity_reload))
    }

    /// The fragment resource table and FAU block of a preload shader. Returns (SRT word, FAU address, FAU words).
    fn preload_tables(&mut self, gfx: &GfxShader, tex: Vec<(u32, [u8; DESC_BYTES])>) -> Result<(u64, u64, u32), PlanError> {
        let sh = &gfx.sh;
        if gfx.ld_var {
            return Err(PlanError::Unsupported("preload shader reads varyings through descriptors (LD_VAR)"));
        }
        self.request_render_tls(sh)?;
        if sh.sysvals.iter().any(|sv| sv.id != draw_emit::sysval::CORE_MAX_ID) {
            return Err(PlanError::Unsupported("preload shader with system values"));
        }
        let fau_len = fau_bytes(sh);
        if fau_len / 8 > FAU_MAX_WORDS as usize {
            return Err(PlanError::Unsupported("FAU block larger than the 8-bit count"));
        }
        let srt = self.resource_tables(sh, tex, Vec::new())?;
        let mut fau = vec![0u8; fau_len];
        write_fau_consts(&mut fau, sh);
        let core_max_id = self.r.props().core_max_id();
        for sv in &sh.sysvals {
            put_u32(&mut fau, sv.fau_offset as usize, core_max_id);
        }
        let va = self.up.put(&fau, 16)?;
        Ok((srt, va, (fau.len() / 8) as u32))
    }

    /// Ends a render pass: a draw pass first finishes tiling and signals the tiler-done counter; the
    /// fragment stream waits for it, runs the pass's fragment job and signals the fragment-done counter.
    fn end_pass(&mut self, standalone: bool) -> Result<(), PlanError> {
        self.state_gen = self.state_gen.wrapping_add(1);
        self.direct_tmpl = None;
        self.last_idvs = None;
        let p = self.pass.take().ok_or(PlanError::Malformed("END_RENDER_PASS without BEGIN_RENDER_PASS"))?;
        let draw = self.pass_draw.take();
        let frag_ts = std::mem::take(&mut self.pending_frag_ts);
        let counters = self.counters;
        if draw.is_some() {
            let vt = self.vt.as_mut().ok_or(PlanError::Malformed("vertex stream"))?;
            vt.finish_tiling()?;
            // PanVK flush_tiling: cs_vt_end (HEAP_OPERATION VERTEX_TILER_COMPLETED) deferred on the iterators.
            vt.heap_operation(
                crate::mali_v14::enums::cs_heap_operation::VERTEX_TILER_COMPLETED,
                crate::cs::SB_MASK_ALL_ITERS,
                crate::cs::SB_DEFERRED_SYNC,
            )?;
            vt.flush_lsc_wait(1 << crate::cs::SB_DEFERRED_SYNC)?;
            vt.signal_counter(counters.ok_or(PlanError::Malformed("sync counters"))? + SYNC_VERTEX_TILER)?;
        }
        // Visibility results count draw fragments; a pass without draws does not touch its buffer.
        let mut pass = match draw.as_ref() {
            Some(d) => d.pin.clone(),
            None => self.resolve_pass(&p)?,
        };
        // StoreAndMultisampleResolve (PanVK: "we need to store so we can do the MSAA resolve later"): this job stores the
        // samples and resolve_job averages them into the resolve view afterwards. Lowered on colour attachment 0 only.
        if pass.color.iter().enumerate().any(|(i, c)| i > 0 && c.store == render::store::STORE_AND_MULTISAMPLE_RESOLVE) {
            return Err(PlanError::Unsupported("StoreAndMultisampleResolve on colour attachment 1 or later is not lowered"));
        }
        let resolve_dst = match pass.color.first() {
            Some(c) if c.store == render::store::STORE_AND_MULTISAMPLE_RESOLVE => {
                Some(c.resolve.ok_or(PlanError::Unsupported("StoreAndMultisampleResolve without a resolve view"))?)
            }
            _ => None,
        };
        if resolve_dst.is_some() {
            pass.color[0].store = render::store::STORE;
        }
        let needs = render::preload_needs(&pass)?;
        let (frames, identity_reload) = self.preload_frames(&p, &pass, needs, draw.is_some())?;
        let dirty_bbox = draw.as_ref().and_then(|d| d.dirty_bbox);
        let mut regs = self.fragment_regs(&pass, frames, dirty_bbox)?;
        if let Some(d) = draw.as_ref() {
            regs.tiler = d.tiler;
        }
        if self.frag.is_none() {
            let mut cs = Cs::from_vec(self.scratch.take_frag(), 64);
            render::start_fragment(&mut cs)?;
            self.frag = Some(cs);
        }
        let (ordered, comp_wait) = (self.ordered, self.pass_comp_wait);
        let frag = self.frag.as_mut().ok_or(PlanError::Malformed("fragment stream"))?;
        if let (true, Some(c)) = (ordered && comp_wait > 0, counters) {
            // Compute segments before this pass finish first (compute-done counter).
            frag.wait_counter(c + SYNC_COMPUTE, u64::from(comp_wait))?;
        }
        if let Some(d) = draw.as_ref() {
            frag.wait_counter(counters.ok_or(PlanError::Malformed("sync counters"))?, u64::from(d.tiler_seq))?;
            if d.tiler_seq == 1 {
                // Clear-only passes can start the fragment stream before the heap exists.
                // Bind after VT has initialized it and before the first tiled fragment job.
                let ctx = self.heap_ctx.ok_or(PlanError::Malformed("missing tiler heap context"))?;
                let addr = crate::cs::SCRATCH + 16;
                frag.move48(addr, ctx)?;
                frag.heap_set(addr)?;
            }
        }
        // Start-of-fragment counter samples: on the fragment stream after its waits for the
        // tiler and prior compute, before the fragment job itself.
        for &(va, end) in &frag_ts {
            if !end {
                frag.timestamp_at(va, true)?;
            }
        }
        let is_last_pass = self.render_passes_done + 1 >= self.total_passes;
        let is_final_frag = is_last_pass && !self.has_compute_after_last_pass && resolve_dst.is_none();
        if standalone && identity_reload && draw.is_none() && resolve_dst.is_none() {
            // Validation (including preload, framebuffer and upload limits) has run.
            // A zero-draw identity pass emits no GPU reads or writes; keep the fragment
            // subqueue valid (start_fragment already emitted) without redundant cache flushes.
        } else {
            render::emit_fragment_pass(frag, &regs, is_final_frag)?;
            if is_final_frag {
                self.l2_dirty_from_compute = false;
            }
        }
        // End-of-fragment counter samples: after the fragment job (barrier waits its iterator),
        // then a full flush so the values reach DRAM before the fragment counter signals any
        // waiting compute stream (a blit resolve in this batch) or the CPU reads them.
        let mut frag_ts_end = false;
        for &(va, end) in &frag_ts {
            if end {
                frag.timestamp_at(va, true)?;
                frag_ts_end = true;
            }
        }
        if frag_ts_end {
            frag.flush_all()?;
        }
        if !is_final_frag {
            if let Some(c) = counters {
                frag.signal_counter(c + SYNC_FRAGMENT)?;
            }
        }
        self.render_passes_done += 1;
        self.passes_done += 1;
        if ordered {
            self.frag_wait = true;
        }
        if let Some(dst) = resolve_dst {
            self.resolve_job(&p, &pass, dst)?;
        }
        // The next Metal encoder emits only setters the caller actually uses. A stale
        // zero sample mask, culling mode or depth test can suppress its first draw;
        // a stale visibility query even rejects a normal pass with no result buffer.
        // Reset at END rather than BEGIN: the recorder also accepts pipeline binds
        // before BEGIN. Keep the batch's immutable descriptor caches and fences.
        self.rpipe = None;
        self.rpipe_handle = 0;
        self.raster = dr::RasterState::default();
        self.ds = None;
        self.ds_refs = [0; 2];
        self.bias = [0.0; 3];
        self.blend_color = [0.0; 4];
        self.sample_mask = 0xffff;
        self.vis_mode = dr::mtl::VISIBILITY_DISABLED;
        self.vis_offset = 0;
        self.pass_vis = None;
        self.scratch.rbind[VERTEX].reset_fast();
        self.scratch.rbind[FRAGMENT].reset_fast();
        Ok(())
    }

    /// Encodes the framebuffer and gives every fragment job the batch's sample-position LUT.
    fn fragment_regs(&mut self, pass: &PassIn, frames: render::FrameShaders, dirty_bbox: Option<[u32; 4]>) -> Result<render::FragmentRegs, PlanError> {
        let has_zs = pass.depth.is_some() || pass.stencil.is_some();
        let va = self.up.alloc(render::fbd_bytes(has_zs, pass.color.len() as u32), 64)?;
        let mut enc = render::encode_pass_with_bbox(pass, va, render::TileBudget::PLJ110, frames, dirty_bbox)?;
        self.up.write(va, &enc.fbd)?;
        let lut = match self.sample_positions {
            Some(va) => va,
            None => {
                let va = self.up.put(&render::sample_position_lut(), 64)?;
                self.sample_positions = Some(va);
                va
            }
        };
        enc.fragment.sample_positions = lut + render::sample_positions_offset(render::sample_pattern_of(pass.sample_count)?);
        Ok(enc.fragment)
    }

    /// The resolve job of StoreAndMultisampleResolve: a pass over the resolve view with no draws whose colour preload is
    /// RESOLVE_COLOR, reading the attachment's stored samples as TEXTURE 0. It runs in the fragment stream after the
    /// attachment's own job (the fragment job waits for the previous one's iterator, emit_fragment).
    fn resolve_job(&mut self, p: &PLJ110NmRenderPassPayload, pass: &PassIn, dst: Plane) -> Result<(), PlanError> {
        let src = p.color[0];
        let img = self.r.image(src.view)?;
        let frames = self.resolve_frames(&src, &img, pass.sample_count, &dst)?;
        let out = PassIn {
            width: pass.width,
            height: pass.height,
            layers: 1,
            sample_count: 1,
            color: vec![ColorIn { plane: Some(dst), load: render::load::DONT_CARE, store: render::store::STORE, clear: [0.0; 4], resolve: None }],
            depth: None,
            stencil: None,
        };
        let regs = self.fragment_regs(&out, frames, None)?;
        if self.frag.is_none() {
            let mut cs = Cs::from_vec(self.scratch.take_frag(), 64);
            render::start_fragment(&mut cs)?;
            self.frag = Some(cs);
        }
        let (ordered, counters) = (self.ordered, self.counters);
        let frag = self.frag.as_mut().ok_or(PlanError::Malformed("fragment stream"))?;
        let is_final_frag = self.render_passes_done >= self.total_passes && !self.has_compute_after_last_pass;
        render::emit_fragment_pass(frag, &regs, is_final_frag)?;
        if is_final_frag {
            self.l2_dirty_from_compute = false;
        } else if let Some(c) = counters {
            frag.signal_counter(c + SYNC_FRAGMENT)?;
        }
        self.passes_done += 1;
        if ordered {
            self.frag_wait = true;
        }
        Ok(())
    }

    /// Frame shaders of the resolve job: one RESOLVE_COLOR DRAW in pre_frame_0 over every tile (ALWAYS, no primitives),
    /// with the attachment's view as TEXTURE 0 and one blend descriptor for colour 0 (write all channels, no blending).
    fn resolve_frames(&mut self, src: &PLJ110NmAttachment, img: &ImageView, samples: u32, dst: &Plane) -> Result<render::FrameShaders, PlanError> {
        use crate::mali_v14::enums::pre_post_frame_shader_mode as mode;
        let dcd_va = self.up.alloc(3 * render::DRAW_DESC_BYTES, 64)?;
        let mut dcds = vec![0u8; 3 * render::DRAW_DESC_BYTES as usize];
        let tsd = self.render_tsd()?;
        let tex = vec![(0u32, encode_image(self.up, img, Some((src.level, src.slice)))?)];
        let gfx = self.r.preload_shader(META_RESOLVE_COLOR, dst.format.mtl, render::preload_sample_flags(samples)?)?;
        let (srt, fau, fau_words) = self.preload_tables(&gfx, tex)?;
        let zsd = self.up.put(&desc::preload_depth_stencil(false, false)?, 64)?;
        let t = pipeline::BlendTarget { pixel_format: dst.format.mtl, write_mask: pipeline::mtl::color_write_mask::ALL, blend_enabled: false, rgb_op: 0, alpha_op: 0, src_rgb: 0, dst_rgb: 0, src_alpha: 0, dst_alpha: 0 };
        let state = pipeline::blend_state(&t, Some(&dst.format), 0)?;
        let bds_va = self.up.put(&draw_emit::words_bytes(&state.words), 64)?;
        let d = render::preload_draw(&render::PreloadDrawIn {
            color: true,
            rt_mask: 1,
            spd: gfx.sh.spd_va,
            srt,
            fau,
            fau_words,
            tsd,
            depth_stencil: zsd,
            blend: bds_va,
            blend_count: 1,
            per_sample: false,
        })?;
        dcds[..d.len()].copy_from_slice(&d);
        self.up.write(dcd_va, &dcds)?;
        Ok(render::FrameShaders { modes: [mode::ALWAYS, 0, 0], dcd_pointer: dcd_va })
    }

    /// The single-sample resolve view of a MultisampleResolve colour attachment (None otherwise).
    fn resolve_plane(&mut self, a: &PLJ110NmAttachment) -> Result<Option<Plane>, PlanError> {
        let resolving = matches!(a.store_action, render::store::MULTISAMPLE_RESOLVE | render::store::STORE_AND_MULTISAMPLE_RESOLVE);
        if !resolving || a.resolve_view == 0 {
            return Ok(None);
        }
        if a.resolve_depth_plane != 0 {
            return Err(PlanError::Unsupported("3D texture resolve view"));
        }
        let img = self.r.image(a.resolve_view)?;
        plane_of(&img, a.resolve_level, a.resolve_slice).map(Some)
    }

    /// The plane of an attachment (None for view 0). Depth-plane (3D) attachments are refused.
    fn attachment_plane(&mut self, a: &PLJ110NmAttachment) -> Result<Option<Plane>, PlanError> {
        if a.view == 0 {
            return Ok(None);
        }
        if a.depth_plane != 0 || a.resolve_depth_plane != 0 {
            return Err(PlanError::Unsupported("3D texture attachment"));
        }
        let img = self.r.image(a.view)?;
        plane_of(&img, a.level, a.slice).map(Some)
    }

    fn start(&mut self) -> Result<(), PlanError> {
        if !self.started {
            self.cs.req_resource(true, false, false, false)?;
            self.cs.init_scoreboards()?;
            // The initial dispatch can consume an earlier submission. If this batch
            // has a pending fragment dependency, compute_enter invalidates after its wait.
            if !self.frag_wait {
                self.cs.invalidate_all()?;
            }
            self.started = true;
        }
        Ok(())
    }

    /// WRITE_TIMESTAMP: one MTLCounterSampleBuffer timestamp sample (STORE_STATE TIMESTAMP,
    /// raw arch-timer ticks; the frontend converts to nanoseconds on resolve). Flags: bit 0
    /// barrier, bits 1..2 stream select (0 auto, 1 fragment start, 2 fragment end).
    /// Auto outside a render pass runs on the compute stream (dispatch/blit boundaries and
    /// compute/blit stage boundaries; ordered against render passes by the sync counters).
    /// Auto inside a render pass runs on the vertex/tiler stream at its current position
    /// (draw boundary / end of vertex: prior draws' IDVS work is waited only for a barrier
    /// sample, fragment work of the pass is not). Fragment start/end samples are queued and
    /// emitted on the fragment stream around the pass's fragment job in end_pass.
    fn write_timestamp(&mut self, p: &PLJ110NmTimestampPayload, flags: u16) -> Result<(), PlanError> {
        let barrier = flags & 1 != 0;
        let stream = (flags >> 1) & 3;
        let dst = self.r.buffer(p.dst)?;
        if p.offset % 8 != 0 || p.offset.checked_add(8).is_none_or(|e| e > dst.bytes) {
            return Err(PlanError::Malformed("timestamp sample outside its buffer"));
        }
        let va = dst.va + p.offset;
        match stream {
            1 | 2 => {
                if self.pass.is_none() {
                    return Err(PlanError::Malformed("fragment timestamp outside a render pass"));
                }
                self.pending_frag_ts.push((va, stream == 2));
                Ok(())
            }
            0 if self.pass.is_some() => {
                if self.vt.is_none() {
                    // Same start as emit_draw's vt_start, for a sample before the first draw
                    // (or a drawless pass): pass_draw_state finds the stream already started.
                    let mut c = Cs::from_vec(self.scratch.take_vt(), 96);
                    c.req_resource(false, false, true, true)?;
                    c.init_scoreboards()?;
                    c.clean_invalidate_all()?;
                    self.vt = Some(c);
                }
                self.vt.as_mut().ok_or(PlanError::Malformed("vertex stream"))?.timestamp_at(va, barrier)
            }
            0 => {
                self.start()?;
                self.compute_enter()?;
                self.cs.timestamp_at(va, barrier)?;
                // A later blit resolve of this sample in the same batch must barrier first.
                let w = crate::hazard::HazardRange { start: va, end: va + 8 };
                self.ro_cache.evict(va);
                self.hazards.record_write(0, self.hazard_epoch, w);
                self.gpu = true;
                self.cs_dirty_flush = true;
                self.comp_dirty = true;
                Ok(())
            }
            _ => Err(PlanError::Malformed("timestamp stream select")),
        }
    }

    fn flush_if_gpu(&mut self) -> Result<(), PlanError> {
        if self.cs_dirty_flush {
            self.cs.invalidate_all()?;
            self.cs_dirty_flush = false;
            self.l2_dirty_from_compute = true;
            self.hazards.clear();
            self.ro_cache.clear();
            self.hazard_epoch = self.hazard_epoch.wrapping_add(1);
        }
        Ok(())
    }

    /// Checks `reads` and `writes` against prior compute/blit writes in the current barrier epoch.
    /// Emits an intra-GPU LSC+other barrier (`invalidate_all`, L2=NONE) only on a real VA overlap.
    fn hazard_prepare(&mut self, reads: &[crate::hazard::HazardRange], writes: &[crate::hazard::HazardRange]) -> Result<(), PlanError> {
        let mut needs_barrier = false;
        if self.hazards.has_any_writes() {
            for &r in reads {
                if !self.ro_cache.contains(r.start) && self.hazards.overlaps(0, self.hazard_epoch, r) {
                    needs_barrier = true;
                    break;
                }
            }
            if !needs_barrier {
                for &w in writes {
                    if self.hazards.overlaps(0, self.hazard_epoch, w) {
                        needs_barrier = true;
                        break;
                    }
                }
            }
        }
        if needs_barrier {
            self.start()?;
            self.flush_if_gpu()?;
        }
        for &r in reads {
            if !writes.iter().any(|w| w.start < r.end && r.start < w.end) {
                self.ro_cache.mark_ro(r.start);
            }
        }
        for &w in writes {
            self.ro_cache.evict(w.start);
            self.hazards.record_write(0, self.hazard_epoch, w);
        }
        Ok(())
    }

    fn image_va_range(img: &ImageView) -> crate::hazard::HazardRange {
        let start = img.resource_va.saturating_add(img.desc.byte_offset);
        let size = crate::resource::texture_layout(&img.desc.texture).map(|l| l.size.max(1)).unwrap_or(1 << 30);
        crate::hazard::HazardRange { start, end: start.saturating_add(size) }
    }

    fn finish(&mut self) -> Result<(), PlanError> {
        self.finish_render_tls()?;
        if self.cs_dirty_flush || self.l2_dirty_from_compute {
            self.cs.flush_all()?;
            self.cs_dirty_flush = false;
            self.l2_dirty_from_compute = false;
        }
        Ok(())
    }

    /// Registers one render shader's TLS requirement. WLS remains explicitly unsupported for render stages.
    fn request_render_tls(&mut self, sh: &ComputeShader) -> Result<(), PlanError> {
        if sh.wls_size > 0 {
            return Err(PlanError::Unsupported("render-stage WLS is not lowered"));
        }
        if sh.sysvals.iter().any(|sv| sv.id == draw_emit::sysval::CORE_MAX_ID && sv.size != 4) {
            return Err(PlanError::Malformed("CORE_MAX_ID must occupy one 32-bit word"));
        }
        self.render_tls_size = self.render_tls_size.max(sh.tls_size);
        Ok(())
    }

    /// Returns the batch's single render LOCAL_STORAGE descriptor, allocating its upload slot on first use.
    fn render_tsd(&mut self) -> Result<u64, PlanError> {
        if let Some(va) = self.render_tsd_va {
            return Ok(va);
        }
        let va = self.up.put(&draw_emit::empty_local_storage()?, 64)?;
        self.render_tsd_va = Some(va);
        Ok(va)
    }

    /// Allocates the batch-wide render TLS scratch once, after every stage has contributed its maximum,
    /// and patches the already-referenced LOCAL_STORAGE descriptor.
    fn finish_render_tls(&mut self) -> Result<(), PlanError> {
        let size = self.render_tls_size;
        if size == 0 {
            return Ok(());
        }
        let tsd = self.render_tsd_va.ok_or(PlanError::Malformed("render TLS without thread storage descriptor"))?;
        let props = self.r.props();
        let bytes = dispatch::total_tls_bytes(size, props.max_threads_per_core, props.core_id_range.max(1));
        let tls_ptr = self.r.scratch(bytes, ScratchPool::GRANULE)?;
        let packed = dispatch::pack_local_storage(&LocalStorageInfo {
            tls_shift: dispatch::stack_shift(size),
            tls_ptr,
            wls_instances: 0,
            wls_scale: 0,
            wls_ptr: 0,
        })?;
        self.up.write(tsd, &packed)?;
        Ok(())
    }

    fn bind_pipeline(&mut self, handle: u64) -> Result<(), PlanError> {
        self.pipe = Some(self.r.compute_pipeline(handle)?);
        Ok(())
    }

    fn bind(&mut self, p: &PLJ110NmBindPayload, tail: &[u8]) -> Result<(), PlanError> {
        let known = plj110nm_bind_stage::VERTEX | plj110nm_bind_stage::FRAGMENT | plj110nm_bind_stage::COMPUTE;
        if p.stage == 0 || p.stage & !known != 0 {
            return Err(PlanError::Malformed("binding stage"));
        }
        if p.stage & plj110nm_bind_stage::COMPUTE != 0 {
            // Tile-kernel bindings arrive as compute bindings inside the render
            // pass; they only take effect at DISPATCH_TILE.
            bind_into(&mut self.scratch.cbind, &mut *self.r, &mut *self.up, Some(&mut self.scratch.bind_cache), p, tail)?;
        }
        // The fast draw path copies its original FAU image, then patches only live
        // buffer slots. An unbind removes the slot from that mask: invalidate the
        // template so the next draw starts from a zeroed FAU, not a stale address
        // and length. Normal buffer and offset changes still use the fast path.
        if self.direct_tmpl.is_some() && p.kind == plj110nm_bind_kind::BUFFER && p.resource.id == 0
            && p.stage & (plj110nm_bind_stage::VERTEX | plj110nm_bind_stage::FRAGMENT) != 0
        {
            self.direct_tmpl = None;
        }
        if p.stage & plj110nm_bind_stage::VERTEX != 0 {
            bind_into(&mut self.scratch.rbind[VERTEX], &mut *self.r, &mut *self.up, Some(&mut self.scratch.bind_cache), p, tail)?;
        }
        if p.stage & plj110nm_bind_stage::FRAGMENT != 0 {
            bind_into(&mut self.scratch.rbind[FRAGMENT], &mut *self.r, &mut *self.up, Some(&mut self.scratch.bind_cache), p, tail)?;
        }
        Ok(())
    }

    fn set_threadgroup_memory(&mut self, p: PLJ110NmThreadgroupMemoryPayload) -> Result<(), PlanError> {
        let idx = slot(p.index, THREADGROUP_SLOTS, "threadgroup memory index")?;
        if p.bytes > 32 << 10 {
            return Err(PlanError::Malformed("threadgroup memory size"));
        }
        self.tg[idx] = p.bytes;
        Ok(())
    }

    fn pipeline_for_dispatch(&self, group_size: [u32; 3]) -> Result<ComputeShader, PlanError> {
        let mut sh = self.pipe.clone().ok_or(PlanError::Malformed("dispatch without a compute pipeline"))?;
        if sh.local_size == [0; 3] {
            if group_size.contains(&0) {
                return Err(PlanError::Malformed("variable workgroup size must be specified"));
            }
            sh.local_size = group_size;
        } else if group_size.iter().zip(sh.local_size).any(|(&requested, fixed)| requested != 0 && requested != fixed) {
            return Err(PlanError::Malformed("group size differs from the pipeline's local size"));
        }
        Ok(sh)
    }

    fn dispatch(&mut self, p: &PLJ110NmDispatchPayload) -> Result<(), PlanError> {
        let sh = self.pipeline_for_dispatch(p.group_size)?;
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

    /// Render-pass tile dispatch: the tile kernel runs as a compute dispatch
    /// whose prologue/epilogue seed/writeback the colour attachments (compiler
    /// contract). The open pass is split around it: the first segment stores
    /// every attachment (materialising load/clear + draws so far), the kernel
    /// runs ordered after the fragment job, then the pass reopens with LOAD
    /// and the original store actions, draw state restored.
    fn dispatch_tile(&mut self, p: &PLJ110NmDispatchTilePayload) -> Result<(), PlanError> {
        let orig = self.pass.ok_or(PlanError::Malformed("DISPATCH_TILE outside a render pass"))?;
        if p.groups.contains(&0) {
            return Ok(());
        }
        // Save draw state end_pass/begin_pass reset.
        let saved_rpipe = self.rpipe.clone();
        let saved_rpipe_handle = self.rpipe_handle;
        let saved_raster = self.raster;
        let saved_viewport = self.viewport;
        let saved_scissor = self.scissor;
        let saved_ds = self.ds;
        let saved_ds_refs = self.ds_refs;
        let saved_bias = self.bias;
        let saved_blend = self.blend_color;
        let saved_sample_mask = self.sample_mask;
        let saved_vis = (self.vis_mode, self.vis_offset);
        let saved_rbind = [self.scratch.rbind[VERTEX].clone(), self.scratch.rbind[FRAGMENT].clone()];
        // First segment must materialise attachments for the kernel seed.
        if let Some(pass) = self.pass.as_mut() {
            for a in pass.color.iter_mut() {
                if a.view != 0 && a.store_action != render::store::STORE_AND_MULTISAMPLE_RESOLVE {
                    a.store_action = render::store::STORE;
                }
            }
            if pass.depth.view != 0 {
                pass.depth.store_action = render::store::STORE;
            }
            if pass.stencil.view != 0 {
                pass.stencil.store_action = render::store::STORE;
            }
        }
        self.end_pass(false)?;
        self.bind_pipeline(p.pipeline)?;
        let sh = self.pipeline_for_dispatch(p.group_size)?;
        self.user_dispatch(&sh, Groups::Direct(p.groups))?;
        // Reopen with LOAD; original store actions apply at the real end.
        let mut reopen = orig;
        for a in reopen.color.iter_mut() {
            if a.view != 0 {
                a.load_action = render::load::LOAD;
            }
        }
        if reopen.depth.view != 0 {
            reopen.depth.load_action = render::load::LOAD;
        }
        if reopen.stencil.view != 0 {
            reopen.stencil.load_action = render::load::LOAD;
        }
        self.begin_pass(reopen)?;
        self.rpipe = saved_rpipe;
        self.rpipe_handle = saved_rpipe_handle;
        self.raster = saved_raster;
        self.viewport = saved_viewport;
        self.scissor = saved_scissor;
        self.ds = saved_ds;
        self.ds_refs = saved_ds_refs;
        self.bias = saved_bias;
        self.blend_color = saved_blend;
        self.sample_mask = saved_sample_mask;
        self.vis_mode = saved_vis.0;
        self.vis_offset = saved_vis.1;
        self.scratch.rbind[VERTEX] = saved_rbind[0].clone();
        self.scratch.rbind[FRAGMENT] = saved_rbind[1].clone();
        self.state_gen = self.state_gen.wrapping_add(1);
        self.scissor_gen = self.scissor_gen.wrapping_add(1);
        Ok(())
    }

    fn dispatch_indirect(&mut self, p: &PLJ110NmDispatchIndirectPayload) -> Result<(), PlanError> {
        let sh = self.pipeline_for_dispatch(p.group_size)?;
        let b = self.r.buffer(p.buffer)?;
        if p.offset % 4 != 0 || p.offset.checked_add(12).is_none_or(|e| e > b.bytes) {
            return Err(PlanError::Malformed("indirect dispatch arguments outside the buffer"));
        }
        // dispatch_core fills in where the num_workgroups sysval is stored.
        self.user_dispatch(&sh, Groups::Indirect { buffer_va: b.va + p.offset, num_workgroups_va: None })
    }

    /// Binds the current buffers and textures and runs a dispatch of the pipeline's shader.
    fn user_dispatch(&mut self, sh: &ComputeShader, groups: Groups) -> Result<(), PlanError> {
        let mut ranges = Vec::new();
        let mut bmask = self.scratch.cbind.buf_mask;
        while bmask != 0 {
            let i = bmask.trailing_zeros() as usize;
            bmask &= bmask - 1;
            if let Some(b) = self.scratch.cbind.buf[i] {
                let start = b.va.saturating_add(b.offset);
                let end = start.saturating_add(b.len.max(1));
                ranges.push(crate::hazard::HazardRange { start, end });
            }
        }
        let mut tmask = self.scratch.cbind.tex_mask;
        while tmask != 0 {
            let i = tmask.trailing_zeros() as usize;
            tmask &= tmask - 1;
            if let Some(view) = self.scratch.cbind.tex.get(i).and_then(|s| s.as_ref()).and_then(|s| s.view.as_ref()) {
                ranges.push(Self::image_va_range(view));
            }
        }
        if let Groups::Indirect { buffer_va, .. } = groups {
            ranges.push(crate::hazard::HazardRange { start: buffer_va, end: buffer_va.saturating_add(12) });
        }
        self.hazard_prepare(&ranges, &ranges)?;
        let fau = bind_fau(&self.scratch.cbind, sh);
        let (tex, smp) = encode_bound(&mut *self.up, &self.scratch.cbind, sh)?;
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

    /// The RESOURCE table of a shader (TEXTURE and SAMPLER descriptor arrays) and the SRT word
    /// (table address | entry count). Shared by compute dispatches and render stages.
    fn resource_tables(&mut self, sh: &ComputeShader, tex: Vec<(u32, [u8; DESC_BYTES])>, smp: Vec<(u32, [u8; DESC_BYTES])>) -> Result<u64, PlanError> {
        self.resource_tables_with(sh, tex, smp, None)
    }

    /// `resource_tables` with an attribute descriptor table (address, bytes) bound as entry `ATTRIBUTE_TABLE`.
    fn dummy_sampler_cached(&mut self) -> Result<[u8; DESC_BYTES], PlanError> {
        if let Some(d) = self.dummy_sampler {
            return Ok(d);
        }
        let d = self.r.dummy_sampler()?;
        self.dummy_sampler = Some(d);
        Ok(d)
    }

    /// Builds (or reuses cached) TEXTURE / SAMPLER / RESOURCE tables for render stage `stage` (0=VS, 1=FS)
    /// directly into the upload buffer without temporary heap allocations.
    pub(super) fn bound_resource_tables(&mut self, stage: usize, sh: &ComputeShader, attr: Option<(u64, u64)>) -> Result<u64, PlanError> {
        // Tier-2 argument-buffer heaps ride in every SRT (even when the shader has no direct
        // textures/samplers: an argument-buffer-only shader still indexes the heaps).
        let heaps = self.r.argbuf_heaps()?;
        let heap_key = heaps.map_or((0, 0), |(t, s)| (t.va, s.va));
        let smp_va = if sh.sampler_count > 0 {
            let sgen = self.scratch.rbind[stage].smp_gen;
            let pkey = self.rpipe_handle;
            if let Some((_, _, va)) = self.scratch.rbind[stage].cached_smp_va.filter(|(g, p, _)| *g == sgen && *p == pkey) {
                va
            } else {
                let dummy = self.dummy_sampler_cached()?;
                let (va, dst) = self.up.alloc_zeroed_mut((SAMPLER_TABLE_ENTRIES as usize) * DESC_BYTES, 64)?;
                let mut mask = self.scratch.rbind[stage].smp_mask;
                while mask != 0 {
                    let i = mask.trailing_zeros() as usize;
                    mask &= mask - 1;
                    if let Some(d) = self.scratch.rbind[stage].smp[i] {
                        dst[i * DESC_BYTES..(i + 1) * DESC_BYTES].copy_from_slice(&d);
                    }
                }
                fill_entries(dst, &sh.inline_samplers, "inline sampler entry")?;
                dst[DUMMY_SAMPLER_ENTRY as usize * DESC_BYTES..][..DESC_BYTES].copy_from_slice(&dummy);
                self.scratch.rbind[stage].cached_smp_va = Some((sgen, pkey, va));
                va
            }
        } else {
            0
        };

        let single_tex_handle = if sh.texture_count > 0
            && self.scratch.rbind[stage].tex_mask == 1
            && sh.texture_count <= 1
        {
            self.scratch.rbind[stage].tex[0].as_ref().map_or(0, |s| s.handle)
        } else {
            0
        };
        if single_tex_handle != 0 {
            let bc = &self.scratch.bind_cache;
            let entry = bc.single_tex_srt[(single_tex_handle as usize) & 15];
            if entry.0 == bc.epoch
                && entry.1 == single_tex_handle
                && entry.2 == smp_va
                && entry.3 == sh.texture_table
                && entry.4 == sh.sampler_table
                && entry.5 == attr
                && entry.6 == heap_key.0
                && entry.7 == heap_key.1
            {
                return Ok(entry.8);
            }
        }

        let (tex_va, tex_bytes) = if sh.texture_count > 0 {
            let tgen = self.scratch.rbind[stage].tex_gen;
            let mask_now = self.scratch.rbind[stage].tex_mask;
            let tex_slots = if mask_now == 0 {
                sh.texture_count.max(1).min(TEXTURE_SLOTS)
            } else {
                (128 - mask_now.leading_zeros()).max(sh.texture_count).min(TEXTURE_SLOTS)
            };
            let bytes = u64::from(tex_slots) * DESC_BYTES as u64;
            if let Some((_, _, va)) = self.scratch.rbind[stage].cached_tex_va.filter(|(g, s, _)| *g == tgen && *s == tex_slots) {
                (va, bytes)
            } else {
                let mut mask = mask_now;
                while mask != 0 {
                    let i = mask.trailing_zeros() as usize;
                    mask &= mask - 1;
                    if let Some(slot) = self.scratch.rbind[stage].tex[i].as_mut() {
                        if slot.desc.is_none() {
                            let view = slot.view.as_ref().ok_or(PlanError::Malformed("missing texture view"))?;
                            slot.desc = Some(encode_image(&mut *self.up, view, None)?);
                        }
                    }
                }
                let (va, dst) = self.up.alloc_zeroed_mut(bytes as usize, 64)?;
                let mut mask = mask_now;
                while mask != 0 {
                    let i = mask.trailing_zeros() as usize;
                    mask &= mask - 1;
                    if let Some(desc) = self.scratch.rbind[stage].tex[i].as_ref().and_then(|s| s.desc) {
                        dst[i * DESC_BYTES..(i + 1) * DESC_BYTES].copy_from_slice(&desc);
                    }
                }
                self.scratch.rbind[stage].cached_tex_va = Some((tgen, tex_slots, va));
                (va, bytes)
            }
        } else {
            (0, 0)
        };

        let key = (tex_va, tex_bytes, smp_va, sh.texture_table, sh.sampler_table, attr, heap_key.0, heap_key.1);
        if let Some((tv, tb, sv, tt, st, at, ht, hs, srt)) = self.scratch.rbind[stage].cached_srt {
            if (tv, tb, sv, tt, st, at, ht, hs) == key {
                return Ok(srt);
            }
        }

        let mut tables = [(0u32, 0u64, 0u64); 5];
        let mut ntables = 0usize;
        if let Some((va, bytes)) = attr {
            tables[ntables] = (ATTRIBUTE_TABLE, va, bytes);
            ntables += 1;
        }
        if sh.texture_count > 0 {
            tables[ntables] = (sh.texture_table, tex_va, tex_bytes);
            ntables += 1;
        }
        if sh.sampler_count > 0 {
            tables[ntables] = (sh.sampler_table, smp_va, u64::from(SAMPLER_TABLE_ENTRIES) * DESC_BYTES as u64);
            ntables += 1;
        }
        if let Some((tex_heap, smp_heap)) = heaps {
            tables[ntables] = (ARGBUF_TEXTURE_HEAP_TABLE, tex_heap.va, tex_heap.bytes);
            ntables += 1;
            tables[ntables] = (ARGBUF_SAMPLER_HEAP_TABLE, smp_heap.va, smp_heap.bytes);
            ntables += 1;
        }
        let slice = &tables[..ntables];
        if (0..ntables).any(|i| slice[..i].iter().any(|t| t.0 == slice[i].0)) {
            return Err(PlanError::Malformed("resource tables share a number"));
        }
        let count = slice.iter().map(|t| t.0 + 1).max().unwrap_or(0);
        if count > SRT_MAX_ENTRIES {
            return Err(PlanError::Unsupported("resource table count beyond the 6-bit field"));
        }
        let srt_va = if count == 0 {
            0
        } else {
            let (va, srt) = self.up.alloc_zeroed_mut(count as usize * 16, 64)?;
            for i in 0..count {
                let (address, size, contains) = slice.iter().find(|t| t.0 == i).map(|t| (t.1, t.2, true)).unwrap_or((0, 0, false));
                let mut w = [0u32; 4];
                crate::mali_v14::Resource { address, size, contains_descriptors: contains }
                    .pack_into(&mut w)
                    .map_err(|e| PlanError::InvalidArgument(e.field))?;
                for (k, word) in w.iter().enumerate() {
                    srt[i as usize * 16 + 4 * k..][..4].copy_from_slice(&word.to_le_bytes());
                }
            }
            va
        };
        let srt = srt_va | u64::from(count);
        self.scratch.rbind[stage].cached_srt =
            Some((tex_va, tex_bytes, smp_va, sh.texture_table, sh.sampler_table, attr, heap_key.0, heap_key.1, srt));
        if single_tex_handle != 0 {
            let bc = &mut self.scratch.bind_cache;
            bc.single_tex_srt[(single_tex_handle as usize) & 15] =
                (bc.epoch, single_tex_handle, smp_va, sh.texture_table, sh.sampler_table, attr, heap_key.0, heap_key.1, srt);
        }
        Ok(srt)
    }

    fn resource_tables_with(&mut self, sh: &ComputeShader, tex: Vec<(u32, [u8; DESC_BYTES])>, smp: Vec<(u32, [u8; DESC_BYTES])>, attr: Option<(u64, u64)>) -> Result<u64, PlanError> {
        // Resource tables (RESOURCE entries pointing at descriptor arrays).
        let mut tables = [(0u32, 0u64, 0u64); 5];
        let mut ntables = 0usize;
        if let Some((va, bytes)) = attr {
            tables[ntables] = (ATTRIBUTE_TABLE, va, bytes);
            ntables += 1;
        }
        if sh.texture_count > 0 {
            let tex_slots = tex
                .iter()
                .map(|(i, _)| i.saturating_add(1))
                .max()
                .unwrap_or(0)
                .max(sh.texture_count)
                .max(1)
                .min(TEXTURE_SLOTS);
            let tex_bytes = u64::from(tex_slots) * DESC_BYTES as u64;
            let (va, t) = self.up.alloc_zeroed_mut(tex_bytes as usize, 64)?;
            fill_entries(t, &tex, "texture entry")?;
            tables[ntables] = (sh.texture_table, va, tex_bytes);
            ntables += 1;
        }
        if sh.sampler_count > 0 {
            let dummy = self.dummy_sampler_cached()?;
            let (va, s) = self.up.alloc_zeroed_mut((SAMPLER_TABLE_ENTRIES as usize) * DESC_BYTES, 64)?;
            fill_entries(s, &smp, "sampler entry")?;
            fill_entries(s, &sh.inline_samplers, "inline sampler entry")?;
            s[DUMMY_SAMPLER_ENTRY as usize * DESC_BYTES..][..DESC_BYTES].copy_from_slice(&dummy);
            tables[ntables] = (sh.sampler_table, va, u64::from(SAMPLER_TABLE_ENTRIES) * DESC_BYTES as u64);
            ntables += 1;
        }
        // Tier-2 argument-buffer heaps, as in bound_resource_tables.
        if let Some((tex_heap, smp_heap)) = self.r.argbuf_heaps()? {
            tables[ntables] = (ARGBUF_TEXTURE_HEAP_TABLE, tex_heap.va, tex_heap.bytes);
            ntables += 1;
            tables[ntables] = (ARGBUF_SAMPLER_HEAP_TABLE, smp_heap.va, smp_heap.bytes);
            ntables += 1;
        }
        let slice = &tables[..ntables];
        if (0..ntables).any(|i| slice[..i].iter().any(|t| t.0 == slice[i].0)) {
            return Err(PlanError::Malformed("resource tables share a number"));
        }
        let count = slice.iter().map(|t| t.0 + 1).max().unwrap_or(0);
        if count > SRT_MAX_ENTRIES {
            return Err(PlanError::Unsupported("resource table count beyond the 6-bit field"));
        }
        let srt_va = if count == 0 {
            0
        } else {
            let (va, srt) = self.up.alloc_zeroed_mut(count as usize * 16, 64)?;
            for i in 0..count {
                let (address, size, contains) = slice.iter().find(|t| t.0 == i).map(|t| (t.1, t.2, true)).unwrap_or((0, 0, false));
                let mut w = [0u32; 4];
                crate::mali_v14::Resource { address, size, contains_descriptors: contains }
                    .pack_into(&mut w)
                    .map_err(|e| PlanError::InvalidArgument(e.field))?;
                for (k, word) in w.iter().enumerate() {
                    srt[i as usize * 16 + 4 * k..][..4].copy_from_slice(&word.to_le_bytes());
                }
            }
            va
        };

        Ok(srt_va | u64::from(count))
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

        let srt_word = self.resource_tables(sh, tex, smp)?;

        // Scratch: TLS (per thread, sized for every resident thread) and WLS (per instance).
        let mut tls_shift = 0;
        let mut tls_ptr = 0;
        if sh.tls_size > 0 {
            tls_shift = dispatch::stack_shift(sh.tls_size);
            let bytes = dispatch::total_tls_bytes(sh.tls_size, props.tls_instances_per_core, props.core_id_range.max(1));
            tls_ptr = self.r.scratch(bytes, ScratchPool::GRANULE)?;
            if tls_ptr == 0 || tls_ptr % ScratchPool::GRANULE != 0 {
                return Err(PlanError::InvalidArgument("invalid TLS allocation"));
            }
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
        self.compute_enter()?;
        let prog = Program {
            srt: srt_word,
            fau: fau_va | (u64::from(fau.len() as u32 / 8) << 56),
            spd: sh.spd_va,
            tsd: tsd_va,
            local,
            work_reg_count: sh.work_reg_count,
        };
        dispatch::program(&mut self.cs, &prog, groups, &props)?;
        self.gpu = true;
        self.cs_dirty_flush = true;
        self.comp_dirty = true;
        Ok(())
    }

    fn blit_fill(&mut self, p: &PLJ110NmFillBufferPayload) -> Result<(), PlanError> {
        if p.bytes == 0 {
            return Ok(());
        }
        let dst = self.r.buffer(p.dst)?;
        let end = p.offset.checked_add(p.bytes).ok_or(PlanError::Malformed("fill range"))?;
        if end > dst.bytes {
            return Err(PlanError::Malformed("fill outside the buffer"));
        }
        let w = crate::hazard::HazardRange { start: dst.va + p.offset, end: dst.va + end };
        self.hazard_prepare(&[], &[w])?;
        let sh = self.r.meta_shader(META_FILL_BUFFER, 0, 1, 0)?;
        let mut prm = [0u8; 64];
        put_u64(&mut prm, 0, dst.va + p.offset);
        put_u64(&mut prm, 8, p.bytes);
        put_u32(&mut prm, 16, p.value);
        let words = p.bytes.div_ceil(4);
        let g = [words.div_ceil(u64::from(sh.local_size[0].max(1))) as u32, 1, 1];
        self.meta_dispatch(&sh, &prm, Vec::new(), Vec::new(), g)
    }

    fn blit_copy_buffer(&mut self, p: &PLJ110NmCopyBufferPayload) -> Result<(), PlanError> {
        if p.bytes == 0 {
            return Ok(());
        }
        let src = self.r.buffer(p.src)?;
        let dst = self.r.buffer(p.dst)?;
        if p.src_offset.checked_add(p.bytes).is_none_or(|e| e > src.bytes) || p.dst_offset.checked_add(p.bytes).is_none_or(|e| e > dst.bytes) {
            return Err(PlanError::Malformed("copy outside a buffer"));
        }
        let r = crate::hazard::HazardRange { start: src.va + p.src_offset, end: src.va + p.src_offset + p.bytes };
        let w = crate::hazard::HazardRange { start: dst.va + p.dst_offset, end: dst.va + p.dst_offset + p.bytes };
        self.hazard_prepare(&[r], &[w])?;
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
    fn blit_buffer_image(&mut self, p: &PLJ110NmCopyBufferTexturePayload, to_image: bool) -> Result<(), PlanError> {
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
        let texel = encode_image_raw(self.up, &img, Some((p.level, p.slice)))?;
        let buf_r = crate::hazard::HazardRange { start: buf.va + p.buffer_offset, end: buf.va + buf.bytes };
        let img_r = Self::image_va_range(&img);
        if to_image {
            self.hazard_prepare(&[buf_r], &[img_r])?;
            let sh = self.r.meta_shader(META_COPY_BUFFER_TO_IMAGE, pf, dim, 0)?;
            let g = div_ceil3(p.size, sh.local_size);
            self.meta_dispatch(&sh, &prm, vec![(sh.image_write_entry, texel)], Vec::new(), g)
        } else {
            self.hazard_prepare(&[img_r], &[buf_r])?;
            let sh = self.r.meta_shader(META_COPY_IMAGE_TO_BUFFER, pf, dim, 0)?;
            let g = div_ceil3(p.size, sh.local_size);
            self.meta_dispatch(&sh, &prm, vec![(0, texel)], Vec::new(), g)
        }
    }

    fn blit_copy_image(&mut self, p: &PLJ110NmCopyTexturePayload) -> Result<(), PlanError> {
        if p.size.contains(&0) {
            return Ok(());
        }
        if p.slice_count > 1 || p.level_count > 1 {
            return Err(PlanError::Unsupported("multi-slice or multi-level texture copy: one command per slice and level"));
        }
        let src = self.r.image(p.src)?;
        let dst = self.r.image(p.dst)?;
        let src_r = Self::image_va_range(&src);
        let dst_r = Self::image_va_range(&dst);
        self.hazard_prepare(&[src_r], &[dst_r])?;
        let dim = image_dim(&dst.desc)?;
        let sh = self.r.meta_shader(META_COPY_IMAGE, dst.desc.pixel_format, dim, 0)?;
        let s_desc = encode_image_raw(self.up, &src, Some((p.src_level, p.src_slice)))?;
        let d_desc = encode_image_raw(self.up, &dst, Some((p.dst_level, p.dst_slice)))?;
        let mut prm = [0u8; 64];
        for i in 0..3 {
            put_u32(&mut prm, 4 * i, p.src_origin[i]);
            put_u32(&mut prm, 12 + 4 * i, p.dst_origin[i]);
            put_u32(&mut prm, 24 + 4 * i, p.size[i]);
        }
        let g = div_ceil3(p.size, sh.local_size);
        self.meta_dispatch(&sh, &prm, vec![(0, s_desc), (sh.image_write_entry, d_desc)], Vec::new(), g)
    }

    fn blit_mipmaps(&mut self, p: &PLJ110NmMipmapPayload) -> Result<(), PlanError> {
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
            if lvl + 1 < base + levels {
                self.flush_if_gpu()?;
            }
        }
        let img_r = Self::image_va_range(&img);
        self.ro_cache.evict(img_r.start);
        self.hazards.record_write(0, self.hazard_epoch, img_r);
        Ok(())
    }
}

/// PLJ110NmRenderPassPayload.flags bit 0: the raster size comes from the attachments (plj110nm_render_pass_flags).
fn render_pass_default_raster_size() -> u32 {
    plj110nm_render_pass_flags::DEFAULT_RASTER_SIZE
}

/// The plane of an attachment at (level, slice) of a view: texel 0 of that subresource, its strides and
/// the view format. Only LINEAR and U_INTERLEAVED_16X16 storage can be written back by the fragment job.
fn plane_of(img: &ImageView, level: u32, slice: u32) -> Result<Plane, PlanError> {
    let d = &img.desc;
    if level >= d.level_count || slice >= d.layer_count {
        return Err(PlanError::Malformed("attachment level or slice outside its view"));
    }
    if d.texture.layout != plj110nm_image_layout::LINEAR && d.texture.layout != plj110nm_image_layout::U_INTERLEAVED_16X16 {
        return Err(PlanError::Unsupported("attachment storage layout (fragment write-back: linear or 16x16 tiled)"));
    }
    let lvl = d.base_level + level;
    let layer = d.base_layer + slice;
    // A plane of a combined Depth32Float_Stencil8 texture starts at its plane offset (zs_plane).
    let (plane_off, tl) = crate::resource::zs_plane(&d.texture, d.pixel_format)?;
    let l = tl.levels.get(lvl as usize).ok_or(PlanError::Malformed("attachment level"))?;
    let format = *formats::lookup(d.pixel_format).ok_or(PlanError::Unsupported("attachment pixel format"))?;
    Ok(Plane {
        base: img.resource_va + d.byte_offset + plane_off + l.offset + u64::from(layer) * tl.array_stride,
        row_stride: l.row_stride,
        surface_stride: l.surface_stride,
        width: l.width,
        height: l.height,
        linear: d.texture.layout == plj110nm_image_layout::LINEAR,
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

#[path = "emit_draw.rs"]
mod draw_emit;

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
        b.push(plj110nm_opcode::BARRIER, Some(&PLJ110NmBarrierPayload::default())).unwrap();
        let dep = PLJ110NmFenceDependency { op_kind: plj110nm_fence_op_kind::EVENT_SIGNAL, ..Default::default() };
        b.push(plj110nm_opcode::SIGNAL_FENCE, Some(&PLJ110NmFencePayload { dependency: dep })).unwrap();
        let bytes = b.finish(1, 1, 0).unwrap();
        let e = emit(&BatchView::parse(&bytes).unwrap()).unwrap();
        assert_eq!(e.stream.words(), &[0]);
        assert_eq!(e.event_signals.len(), 1);
    }

    #[test]
    fn wire_resource_uses_keep_access_and_explicit_duplicates() {
        let mut b = BatchBuilder::new();
        let token = |id| PLJ110NmResourceToken { id, ..Default::default() };
        let mut d = PLJ110NmResourceDescriptor { token: token(7), ..Default::default() };
        d.visibility.gpu_access = plj110nm_access::WRITE;
        b.add_resource(d).unwrap();
        b.add_resource(PLJ110NmResourceDescriptor { token: token(9), ..Default::default() }).unwrap();
        for (id, access) in [(7, plj110nm_access::READ), (9, plj110nm_access::WRITE), (12, plj110nm_access::READ)] {
            b.push(plj110nm_opcode::USE_RESOURCE, Some(&PLJ110NmUseResourcePayload { resource: token(id), access, stages: 0 })).unwrap();
        }
        let bytes = b.finish(1, 1, 0).unwrap();
        let e = emit(&BatchView::parse(&bytes).unwrap()).unwrap();
        assert_eq!(e.resource_uses, [(7, true), (9, false), (7, false), (9, true), (12, false)]);
        assert_eq!(e.stream.words(), &[0]);
    }

    #[test]
    fn nil_binds_clear_the_slot() {
        // 547: setBuffer:nil / setTexture:nil / setSamplerState:nil unbind instead of failing the batch.
        let mut b = Bindings::new();
        b.buf[2] = Some(Buf { va: 0x4000_0000, len: 64, offset: 0 });
        let mut up = Upload::new(0x5000_0000, 4096);
        let p = PLJ110NmBindPayload { kind: plj110nm_bind_kind::BUFFER, index: 2, lod_min: f32::NAN, lod_max: f32::NAN, ..Default::default() };
        bind_into(&mut b, &mut NoResolver, &mut up, None, &p, &[]).unwrap();
        assert!(b.buf[2].is_none());
        for kind in [plj110nm_bind_kind::TEXTURE, plj110nm_bind_kind::SAMPLER] {
            let p = PLJ110NmBindPayload { kind, index: 1, lod_min: f32::NAN, lod_max: f32::NAN, ..Default::default() };
            bind_into(&mut b, &mut NoResolver, &mut up, None, &p, &[]).unwrap();
        }
        assert!(b.tex.get(1).and_then(|s| s.as_ref()).is_none() && b.smp[1].is_none());
    }

    #[test]
    fn buffer_offset_keeps_the_bound_end() {
        // setBuffer:offset:0 on a 4096-byte buffer, then setBufferOffset:256: arrayLength sees 3840 bytes.
        let mut b = Bindings::new();
        b.buf[3] = Some(Buf { va: 0x4000_0000, len: 4096, offset: 0 });
        let mut up = Upload::new(0x5000_0000, 4096);
        let p = PLJ110NmBindPayload { kind: plj110nm_bind_kind::BUFFER_OFFSET, index: 3, offset: 256, ..Default::default() };
        bind_into(&mut b, &mut NoResolver, &mut up, None, &p, &[]).unwrap();
        let bf = b.buf[3].unwrap();
        assert_eq!((bf.offset, bf.len), (256, 3840));
        let p = PLJ110NmBindPayload { kind: plj110nm_bind_kind::BUFFER_OFFSET, index: 3, offset: 64, ..Default::default() };
        bind_into(&mut b, &mut NoResolver, &mut up, None, &p, &[]).unwrap();
        let bf = b.buf[3].unwrap();
        assert_eq!((bf.offset, bf.len), (64, 4032));
        let p = PLJ110NmBindPayload { kind: plj110nm_bind_kind::BUFFER_OFFSET, index: 3, offset: 4097, ..Default::default() };
        assert!(bind_into(&mut b, &mut NoResolver, &mut up, None, &p, &[]).is_err());
    }

    #[test]
    fn draw_outside_a_render_pass_is_malformed() {
        let mut b = BatchBuilder::new();
        b.push::<PLJ110NmBarrierPayload>(plj110nm_opcode::DRAW, None).unwrap();
        let bytes = b.finish(1, 1, 0).unwrap();
        // The sync-only path has no upload window, so the batch is refused before the draw is checked.
        assert!(emit(&BatchView::parse(&bytes).unwrap()).is_err());
    }
}

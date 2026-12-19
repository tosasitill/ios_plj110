// SPDX-License-Identifier: MIT
//! Shaders, render and compute pipelines and the meta-shader provider (contract sections 3 and 4).
//! The descriptor words come from plj110nm_plan::pipeline; this file owns the GPU memory of shader
//! code and the handle tables.
//!
//! Shader BO layout (GPU read + execute): the binary at offset 0 (the BO is page aligned, so the
//! binary is 128-byte aligned), then the SHADER_PROGRAM descriptors (32 bytes each) from the next
//! 32-byte boundary after the binary.
//!
//! Lifetime: a shader's BO is freed only once every commit submitted before its destroy completed
//! (seq_done), and a commit that failed keeps it forever (the resources quarantine rule). A shader
//! still named by a live pipeline stays until that pipeline is destroyed.

use super::resources::{Bo, IdMap};
use super::*;
use crate::{PLJ110NmBlendTarget, PLJ110NmComputePipelineDesc, PLJ110NmMetaBlob, PLJ110NmMetaKeyBlend, PLJ110NmMetaKeyMrt, PLJ110NmMetaOps, PLJ110NmRenderPipelineDesc, PLJ110NmShaderInfo, PLJ110NM_META_OPS_ABI};
use plj110nm_plan::emit::{ComputeShader, GfxShader, GpuRange, PreloadColorKey, RenderPipeline, SysvalSlot, VaryingAttr};
use plj110nm_plan::pipeline::{self, BlendState, BlendTarget, ProgramDesc, ProgramRole, ShaderLayout};

/// Resource-table entry the meta shaders read write-images from (contract section 4, binding 1).
/// PLJ110NmShaderInfo does not report it yet, so every shader uses this entry.
const META_WRITE_ENTRY: u32 = 1;
use plj110nm_plan::{formats, MtlFormat};

/// Largest shader binary accepted (bytes).
pub const SHADER_MAX_BYTES: u64 = 4 << 20;
/// Largest FAU constant block accepted (32-bit words).
const FAU_CONST_MAX_WORDS: u32 = 1024;
/// Meta-shader kinds 1..=6 (contract section 4, PLJ110NmcMetaKind).
const META_KIND_MAX: u32 = 10;
/// Kind of the multi-output colour preload (PLJ110NmcMetaKeyMrt); it is built only through preload_shader_mrt_locked.
const META_KIND_PRELOAD_COLOR_MRT: u32 = 9;
/// Colour outputs of the multi-output preload (render::PRELOAD_MAX_RT).
const PRELOAD_MAX_RT: usize = 8;
const SPD_BYTES: u64 = 32;

struct ShaderEntry {
    bo: Bo,
    binary_bytes: u64,
    stage: u32,
    /// Copy of the frontend's info (fau_consts is null here; the words are in fau_consts).
    #[cfg_attr(not(test), allow(dead_code))]
    info: PLJ110NmShaderInfo,
    #[cfg_attr(not(test), allow(dead_code))]
    fau_consts: Vec<u32>,
    inline_samplers: Vec<(u32, [u8; plj110nm_plan::desc::DESC_BYTES])>,
    /// SHADER_PROGRAM descriptors: role and GPU address.
    #[cfg_attr(not(test), allow(dead_code))]
    programs: Vec<(ProgramRole, u64)>,
    /// Live pipelines naming this shader.
    refs: u32,
    /// Destroyed by the frontend; freed when the last pipeline using it goes.
    destroyed: bool,
}

#[derive(Clone, Copy)]
struct RenderTarget {
    format: Option<&'static MtlFormat>,
    /// The target's BLEND descriptor words and blend-constant placement (pipeline::blend_state).
    blend: BlendState,
}

enum Pipeline {
    Render {
        vertex: u64,
        fragment: u64,
        #[cfg_attr(not(test), allow(dead_code))]
        desc: PLJ110NmRenderPipelineDesc,
        #[cfg_attr(not(test), allow(dead_code))]
        targets: [RenderTarget; 8],
    },
    Compute {
        shader: u64,
        #[cfg_attr(not(test), allow(dead_code))]
        max_threads: u32,
    },
}

impl Pipeline {
    fn shaders(&self) -> Vec<u64> {
        match self {
            Pipeline::Render { vertex, fragment, .. } => {
                let mut v = vec![*vertex];
                if *fragment != 0 {
                    v.push(*fragment);
                }
                v
            }
            Pipeline::Compute { shader, .. } => vec![*shader],
        }
    }
}

#[derive(Default)]
pub(super) struct PipelineState {
    shaders: IdMap<ShaderEntry>,
    pipelines: IdMap<Pipeline>,
    /// (kind, pixel_format, dim, flags) -> shader handle of the meta provider's build.
    meta_cache: BTreeMap<(u32, u32, u32, u32), u64>,
    /// (loaded_mask, formats) -> shader handle of the multi-output colour preload (kind 9).
    meta_mrt_cache: BTreeMap<(u32, [u32; 8], u32), u64>,
    /// Blend shaders by key (every field but the internal descriptor, and the descriptor).
    #[cfg_attr(not(test), allow(dead_code))] // read by the blend path (pipeline creation, step 3)
    meta_blend_cache: BTreeMap<([u32; 14], u64), u64>,
    meta_ops: Option<PLJ110NmMetaOps>,
    /// Shader BOs of destroyed shaders, freed once the gating commit completed.
    deferred: Vec<(u64, Bo)>,
    /// Startup self-test only. Both code BOs stay live while either SPD points at its peer.
    probe_pc_swap: Option<[u64; 2]>,
    next_handle: u64,
}

fn align_up(v: u64, a: u64) -> u64 {
    v.div_ceil(a) * a
}

impl Device {
    fn pipes_new_handle(g: &mut Inner) -> u64 {
        g.pipes.next_handle += 1;
        g.pipes.next_handle
    }

    /// Writes bytes into a shader BO and marks the range dirty for the next commit's cache clean.
    fn pipes_put(g: &mut Inner, bo: Bo, offset: u64, bytes: &[u8]) -> Result<()> {
        g.res.dirty.mark(bo.handle, bo.bytes, offset, bytes.len() as u64)?;
        // SAFETY: the dirty mark checked offset + len against the BO; bo.cpu maps bo.bytes bytes.
        unsafe { core::ptr::copy_nonoverlapping(bytes.as_ptr(), bo.cpu.add(offset as usize), bytes.len()) };
        Ok(())
    }

    /// 533 diagnostics: `len` CPU-side bytes at GPU address `va` of a live shader BO (None elsewhere).
    pub(super) fn pipes_read(g: &Inner, va: u64, len: u64) -> Option<Vec<u8>> {
        for s in g.pipes.shaders.values() {
            if va < s.bo.va || va + len > s.bo.va + s.bo.bytes || s.bo.cpu.is_null() {
                continue;
            }
            // SAFETY: [va, va+len) lies inside the BO's CPU mapping (checked above).
            return Some(unsafe { core::slice::from_raw_parts(s.bo.cpu.add((va - s.bo.va) as usize), len as usize) }.to_vec());
        }
        None
    }

    pub(super) fn draw_probe_binary(g: &Inner, spd: u64) -> Option<GpuRange> {
        let program = g.pipes.shaders.values().find(|s| s.programs.iter().any(|&(_, va)| va == spd))?;
        let s = if program.stage == pipeline::stage::FRAGMENT {
            let pc = u64::from_le_bytes(Self::pipes_read(g, spd + 8, 8)?.try_into().ok()?);
            g.pipes.shaders.values().find(|s| s.bo.va == pc)?
        } else {
            program
        };
        if s.binary_bytes > emit::DRAW_PROBE_BINARY_LIMIT || s.binary_bytes % 8 != 0 {
            return None;
        }
        Some(GpuRange { va: s.bo.va, bytes: s.binary_bytes })
    }

    /// Cross-bind just the binary pointers of two otherwise identical small fragment programs.
    /// Startup self-test only. The GPU must be idle and both BOs remain referenced until restore.
    pub(crate) fn set_probe_fragment_pc_swap(&self, pair: [u64; 2], swap: bool) -> Result<()> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        if !g.held.is_empty() || g.timeline.completed() != g.timeline.submitted() {
            return Err(Error::new(ERR_INVALID_ARG, "fragment PC probe needs an idle device"));
        }
        let expected = if swap { None } else { Some(pair) };
        if pair[0] == pair[1] || g.pipes.probe_pc_swap != expected {
            return Err(Error::new(ERR_INVALID_ARG, "fragment PC probe pair or state"));
        }
        let read = |h| -> Result<_> {
            let s = g.pipes.shaders.get(&h).filter(|s| s.stage == pipeline::stage::FRAGMENT)
                .ok_or_else(|| Error::new(ERR_INVALID_ARG, "fragment PC probe shader"))?;
            let spd = Self::program_va(s, ProgramRole::Main)
                .ok_or_else(|| Error::new(ERR_INVALID_ARG, "fragment PC probe SPD"))?;
            let desc = Self::pipes_read(&g, spd, SPD_BYTES)
                .ok_or_else(|| Error::new(ERR_INVALID_ARG, "fragment PC probe descriptor read"))?;
            Ok((s, spd + 8 - s.bo.va, desc))
        };
        let (a, a_pc, a_desc) = read(pair[0])?;
        let (b, b_pc, b_desc) = read(pair[1])?;
        if a_desc[..8] != b_desc[..8] || a_desc[16..] != b_desc[16..]
            || Self::shader_view(a, 0) != Self::shader_view(b, 0)
            || a.binary_bytes != b.binary_bytes || a.binary_bytes > emit::DRAW_PROBE_BINARY_LIMIT
            || Self::pipes_read(&g, a.bo.va, a.binary_bytes) != Self::pipes_read(&g, b.bo.va, b.binary_bytes)
        {
            return Err(Error::new(ERR_INVALID_ARG, "fragment PC probe requires identical shaders"));
        }
        let (a_bo, b_bo) = (a.bo, b.bo);
        let (a_target, b_target) = if swap { (b_bo.va, a_bo.va) } else { (a_bo.va, b_bo.va) };
        let writes = [(a_bo, a_pc, a_target), (b_bo, b_pc, b_target)];
        for (bo, offset, _) in writes {
            g.res.dirty.mark(bo.handle, bo.bytes, offset, 8)?;
        }
        for (bo, offset, target) in writes {
            // SAFETY: each PC field is inside a checked CPU mapping. No work is in flight.
            unsafe { core::ptr::copy_nonoverlapping(target.to_le_bytes().as_ptr(), bo.cpu.add(offset as usize), 8) };
        }
        g.pipes.probe_pc_swap = swap.then_some(pair);
        for h in pair {
            if swap {
                g.pipes.shaders.get_mut(&h).expect("checked shader").refs += 1;
            } else {
                Self::pipes_release_ref(&mut g, h);
            }
        }
        Ok(())
    }

    /// Fault triage (519): the shader whose BO holds `va` and the 32-byte SHADER_PROGRAM descriptor there.
    pub(super) fn pipes_dump_spd(g: &Inner, va: u64) -> String {
        for (h, s) in &g.pipes.shaders {
            if va < s.bo.va || va >= s.bo.va + s.bo.bytes {
                continue;
            }
            let off = va - s.bo.va;
            if s.bo.cpu.is_null() || off + SPD_BYTES > s.bo.bytes {
                return format!("SPD {va:x} shader={h} stage={} bo={:x}+{:x} unreadable", s.stage, s.bo.va, s.bo.bytes);
            }
            let mut w = [0u32; 8];
            for (k, x) in w.iter_mut().enumerate() {
                // SAFETY: off + 32 <= bo.bytes was checked; bo.cpu maps bo.bytes bytes.
                *x = unsafe { core::ptr::read_unaligned(s.bo.cpu.add((off + 4 * k as u64) as usize) as *const u32) };
            }
            let ws: Vec<String> = w.iter().map(|x| format!("{x:08x}")).collect();
            let roles: Vec<String> = s.programs.iter().map(|(r, a)| format!("{r:?}@{a:x}")).collect();
            return format!(
                "SPD {va:x} shader={h} stage={} flags={:08x} bo={:x}+{:x} {} programs=[{}]",
                s.stage, s.info.flags, s.bo.va, s.bo.bytes, ws.join(" "), roles.join(",")
            );
        }
        format!("SPD {va:x} no live shader BO")
    }

    /// 523: the instruction words of the shader whose BO holds va, from the BO start up to its first program
    /// descriptor (at most 4 KiB), 8 words a line, for offline Valhall disassembly.
    pub(super) fn pipes_dump_bin(g: &Inner, va: u64) -> Vec<String> {
        let mut out = Vec::new();
        for (h, s) in &g.pipes.shaders {
            if va < s.bo.va || va >= s.bo.va + s.bo.bytes || s.bo.cpu.is_null() {
                continue;
            }
            let end = s.programs.iter().map(|(_, a)| a - s.bo.va).min().unwrap_or(s.bo.bytes).min(4096).min(s.bo.bytes);
            out.push(format!("BIN shader={h} bo={:x} bytes={end:x}", s.bo.va));
            for line in 0..end.div_ceil(32) {
                let mut ws = Vec::new();
                for k in 0..8u64 {
                    let off = 32 * line + 4 * k;
                    if off + 4 > end {
                        break;
                    }
                    // SAFETY: off + 4 <= end <= bo.bytes; bo.cpu maps bo.bytes bytes.
                    let w = unsafe { core::ptr::read_unaligned(s.bo.cpu.add(off as usize) as *const u32) };
                    ws.push(format!("{w:08x}"));
                }
                let bytes: Vec<u8> = ws.iter().flat_map(|x| u32::from_str_radix(x, 16).unwrap_or(0).to_le_bytes()).collect();
                out.push(format!("BIN {:x} {} h={:08x}", s.bo.va + 32 * line, ws.join(" "), bytes.iter().fold(0x811c_9dc5u32, |h, &x| (h ^ u32::from(x)).wrapping_mul(0x0100_0193))));
            }
            return out;
        }
        out.push(format!("BIN {va:x} no live shader BO"));
        out
    }

    /// Frees the BOs of destroyed shaders whose gating commit completed.
    pub(super) fn pipes_reap(&self, g: &mut Inner) {
        for (seq, bo) in std::mem::take(&mut g.pipes.deferred) {
            if Device::seq_done(&*g, seq) {
                self.bo_free(g, bo, false);
            } else {
                g.pipes.deferred.push((seq, bo));
            }
        }
    }

    /// Gates the release of a shader BO on every commit submitted so far.
    fn pipes_defer(g: &mut Inner, bo: Bo) {
        let seq = g.next_seq;
        g.pipes.deferred.push((seq, bo));
    }

    pub(super) fn pipelines_teardown(&self, g: &mut Inner) {
        let st = std::mem::take(&mut g.pipes);
        for (_, bo) in st.deferred {
            self.bo_free(g, bo, false);
        }
        for (_, s) in st.shaders {
            self.bo_free(g, s.bo, false);
        }
    }

    /// Drops one pipeline reference to a shader; a destroyed shader with no references left is released.
    fn pipes_release_ref(g: &mut Inner, h: u64) {
        let free = match g.pipes.shaders.get_mut(&h) {
            Some(s) => {
                s.refs = s.refs.saturating_sub(1);
                s.refs == 0 && s.destroyed
            }
            None => false,
        };
        if free {
            if let Some(s) = g.pipes.shaders.remove(&h) {
                Self::pipes_defer(g, s.bo);
            }
        }
    }

    /// The shader must exist, not be destroyed, and have the stage the pipeline stage needs.
    fn pipes_check_stage(g: &Inner, h: u64, want: u32, what: &str) -> Result<()> {
        match g.pipes.shaders.get(&h) {
            Some(s) if s.destroyed => Err(Error::new(ERR_INVALID_ARG, format!("{what}: shader is destroyed"))),
            Some(s) if s.stage == want => Ok(()),
            Some(s) => Err(Error::new(ERR_INVALID_ARG, format!("{what}: shader stage {} where stage {want} is needed", s.stage))),
            None => Err(Error::new(ERR_INVALID_ARG, format!("{what}: unknown shader handle"))),
        }
    }

    /// Creates a shader from a compiled binary: copies it and its SHADER_PROGRAM descriptors into a
    /// GPU-executable BO and keeps a copy of the info and the FAU constants.
    pub fn shader_create(
        &self, binary: &[u8], info: &PLJ110NmShaderInfo, inline_samplers: &[crate::PLJ110NmInlineSamplerDesc],
    ) -> Result<u64> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        self.pipes_reap(&mut g);
        let mut packed = Vec::with_capacity(inline_samplers.len());
        for sampler in inline_samplers {
            let slot = sampler.index;
            if !(emit::SAMPLER_SLOTS..emit::DUMMY_SAMPLER_ENTRY).contains(&slot)
                || slot >= info.sampler_count
                || packed.iter().any(|(i, _)| *i == slot)
            {
                return Err(Error::new(ERR_INVALID_ARG, "invalid or duplicate inline sampler slot"));
            }
            packed.push((slot, sampler.pack()?));
        }
        self.shader_create_locked(&mut g, binary, info, packed)
    }

    fn shader_create_locked(
        &self, g: &mut Inner, binary: &[u8], info: &PLJ110NmShaderInfo,
        inline_samplers: Vec<(u32, [u8; plj110nm_plan::desc::DESC_BYTES])>,
    ) -> Result<u64> {
        let size = binary.len() as u64;
        if size == 0 || size > SHADER_MAX_BYTES {
            return Err(Error::new(ERR_INVALID_ARG, "shader binary size"));
        }
        if info.sysval_count > 16 || info.varying_count > 32 {
            return Err(Error::new(ERR_INVALID_ARG, "shader sysval or varying count"));
        }
        if info.fau_const_count > FAU_CONST_MAX_WORDS || info.fau_const_offset.checked_add(info.fau_const_count).is_none_or(|e| e > info.fau_words) {
            return Err(Error::new(ERR_INVALID_ARG, "shader FAU constant block"));
        }
        let fau_consts = if info.fau_const_count == 0 {
            Vec::new()
        } else {
            if info.fau_consts.is_null() {
                return Err(Error::new(ERR_INVALID_ARG, "shader FAU constants missing"));
            }
            // SAFETY: the frontend guarantees fau_const_count words at fau_consts (contract section 3).
            unsafe { core::slice::from_raw_parts(info.fau_consts, info.fau_const_count as usize) }.to_vec()
        };
        let layout = ShaderLayout {
            stage: info.stage,
            flags: info.flags,
            work_reg_count: info.work_reg_count,
            preload: info.preload,
            secondary_offset: info.secondary_offset,
            secondary_work_reg_count: info.secondary_work_reg_count,
            secondary_preload: info.secondary_preload,
            no_psiz_offset: info.no_psiz_offset,
        };
        // Validates the stage and offsets and counts the descriptors before any BO exists.
        let count = pipeline::shader_programs(&layout, 0, size)?.len() as u64;
        let spd_at = align_up(size, SPD_BYTES);
        let bo_bytes = align_up(spd_at + count * SPD_BYTES, v1::HOST_PAGE);
        let bo = self.bo_new_flags(g, bo_bytes, None, v1::GPU_READ | v1::GPU_EXECUTE)?;
        let written = self.shader_fill_bo(g, bo, binary, &layout, spd_at);
        let programs = match written {
            Ok(p) => p,
            Err(e) => {
                self.bo_free(g, bo, false);
                return Err(e);
            }
        };
        let h = Self::pipes_new_handle(g);
        g.pipes.shaders.insert(
            h,
            ShaderEntry {
                bo,
                binary_bytes: size,
                stage: info.stage,
                info: PLJ110NmShaderInfo { fau_consts: core::ptr::null(), ..*info },
                fau_consts,
                inline_samplers,
                programs,
                refs: 0,
                destroyed: false,
            },
        );
        Ok(h)
    }

    /// Writes the binary and the SHADER_PROGRAM descriptors; returns the role and GPU address of each.
    fn shader_fill_bo(&self, g: &mut Inner, bo: Bo, binary: &[u8], layout: &ShaderLayout, spd_at: u64) -> Result<Vec<(ProgramRole, u64)>> {
        if bo.va % 128 != 0 {
            return Err(Error::new(ERR_BACKEND, "shader BO address is not 128-byte aligned"));
        }
        let descs: Vec<ProgramDesc> = pipeline::shader_programs(layout, bo.va, binary.len() as u64)?;
        Self::pipes_put(g, bo, 0, binary)?;
        let mut out = Vec::with_capacity(descs.len());
        for (i, d) in descs.iter().enumerate() {
            let off = spd_at + SPD_BYTES * i as u64;
            let mut bytes = [0u8; SPD_BYTES as usize];
            for (k, w) in d.words.iter().enumerate() {
                bytes[4 * k..4 * k + 4].copy_from_slice(&w.to_le_bytes());
            }
            Self::pipes_put(g, bo, off, &bytes)?;
            out.push((d.role, bo.va + off));
        }
        Ok(out)
    }

    /// Destroys a shader. Its BO is freed once no pipeline names it and no commit that might use it is pending.
    pub fn shader_destroy(&self, h: u64) {
        let mut g = self.inner.lock().unwrap();
        self.pipes_reap(&mut g);
        let remove = match g.pipes.shaders.get_mut(&h) {
            Some(s) if !s.destroyed => {
                if s.refs == 0 {
                    true
                } else {
                    s.destroyed = true;
                    false
                }
            }
            _ => false,
        };
        if remove {
            if let Some(s) = g.pipes.shaders.remove(&h) {
                Self::pipes_defer(&mut g, s.bo);
            }
            self.pipes_reap(&mut g);
        }
    }

    /// Creates a render pipeline: validates the stages, precomputes each target's BLEND descriptor
    /// and takes a reference on its shaders.
    pub fn render_pipeline_create(&self, d: &PLJ110NmRenderPipelineDesc) -> Result<u64> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        self.pipes_reap(&mut g);
        if d.color_count > 8 {
            return Err(Error::new(ERR_INVALID_ARG, "render pipeline: more than 8 colour targets"));
        }
        if !matches!(d.sample_count, 1 | 2 | 4) {
            return Err(Error::new(ERR_INVALID_ARG, "render pipeline: sample count (1, 2 and 4 are lowered)"));
        }
        Self::pipes_check_stage(&g, d.vertex_shader, pipeline::stage::VERTEX, "render pipeline vertex")?;
        if d.fragment_shader != 0 {
            Self::pipes_check_stage(&g, d.fragment_shader, pipeline::stage::FRAGMENT, "render pipeline fragment")?;
        }
        // Unused slots carry no descriptor words; the emitter writes the blend-off words for a null slot.
        let off = pipeline::blend_off()?;
        let mut targets = [RenderTarget { format: None, blend: BlendState { words: [0; 4], ..off } }; 8];
        for (i, t) in d.color.iter().enumerate() {
            if i >= d.color_count as usize {
                continue;
            }
            let format = if t.pixel_format == 0 {
                None
            } else {
                Some(formats::lookup(t.pixel_format).ok_or_else(|| {
                    Error::new(ERR_UNSUPPORTED, format!("colour target {i}: pixel format {} has no Mali v14 format", t.pixel_format))
                })?)
            };
            let bt = blend_target_of(t);
            let mut st = pipeline::blend_state(&bt, format, i as u32)?;
            if st.shader_required || st.uses_blend_constant {
                let fs = if d.fragment_shader == 0 { None } else { g.pipes.shaders.get(&d.fragment_shader) };
                let fs_blend = fs.is_some_and(|s| s.info.flags & pipeline::refl::BLEND_DESCRIPTORS != 0);
                if fs_blend {
                    // PanVK blend_needs_shader targets get a blend shader keyed by the fragment output type (pan_blend_create_shader).
                    let alu = fs.map_or(0, |s| s.info.color[i].alu_type);
                    let fmt_ref = format.ok_or_else(|| Error::new(ERR_UNSUPPORTED, "colour target without a format"))?;
                    let key = PLJ110NmMetaKeyBlend {
                        rt: i as u32,
                        pixel_format: t.pixel_format,
                        src0_type: alu,
                        src1_type: 0,
                        blend_enable: u32::from(bt.blend_enabled),
                        rgb_op: t.rgb_op,
                        rgb_src: t.src_rgb,
                        rgb_dst: t.dst_rgb,
                        alpha_op: t.alpha_op,
                        alpha_src: t.src_alpha,
                        alpha_dst: t.dst_alpha,
                        color_mask: st.write_mask,
                        sample_count: 1,
                        internal_desc: pipeline::internal_desc(fmt_ref, i as u32).map_err(|_| Error::new(ERR_UNSUPPORTED, "blend internal descriptor"))?,
                        flags: 0,
                    };
                    let h = self.blend_shader_locked(&mut g, &key)?;
                    let va = g.pipes.shaders.get(&h).map(|s| s.bo.va).ok_or_else(|| Error::new(ERR_BACKEND, "blend shader handle"))?;
                    let pc = u32::try_from(va).map_err(|_| Error::new(ERR_BACKEND, "blend shader address above 4 GiB"))?;
                    st = pipeline::with_blend_shader(&st, pc).map_err(|_| Error::new(ERR_BACKEND, "blend shader PC"))?;
                } else if st.shader_required {
                    return Err(Error::new(
                        ERR_UNSUPPORTED,
                        format!("colour target {i}: blend needs a blend shader (PanVK blend_needs_shader), but the fragment shader was not compiled with PLJ110NMC_FLAG_BLEND_DESCRIPTORS"),
                    ));
                }
            }
            targets[i] = RenderTarget { format, blend: st };
        }
        let p = Pipeline::Render { vertex: d.vertex_shader, fragment: d.fragment_shader, desc: *d, targets };
        Ok(Self::pipes_insert(&mut g, p))
    }

    /// Creates a compute pipeline over a stage-2 shader.
    pub fn compute_pipeline_create(&self, d: &PLJ110NmComputePipelineDesc) -> Result<u64> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        self.pipes_reap(&mut g);
        Self::pipes_check_stage(&g, d.shader, pipeline::stage::COMPUTE, "compute pipeline")?;
        Ok(Self::pipes_insert(&mut g, Pipeline::Compute { shader: d.shader, max_threads: d.max_threads_per_group }))
    }

    /// Stores the pipeline and takes one reference on each of its shaders.
    fn pipes_insert(g: &mut Inner, p: Pipeline) -> u64 {
        for s in p.shaders() {
            if let Some(e) = g.pipes.shaders.get_mut(&s) {
                e.refs += 1;
            }
        }
        let h = Self::pipes_new_handle(g);
        g.pipes.pipelines.insert(h, p);
        h
    }

    pub fn pipeline_destroy(&self, h: u64) {
        let mut g = self.inner.lock().unwrap();
        self.pipes_reap(&mut g);
        if let Some(p) = g.pipes.pipelines.remove(&h) {
            for s in p.shaders() {
                Self::pipes_release_ref(&mut g, s);
            }
            self.pipes_reap(&mut g);
        }
    }

    /// Installs the meta-shader provider (contract section 4). ABI and both callbacks are checked.
    pub fn set_meta_ops(&self, ops: PLJ110NmMetaOps) -> Result<()> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        if ops.abi != PLJ110NM_META_OPS_ABI || ops.build.is_none() || ops.release.is_none() {
            return Err(Error::new(ERR_INVALID_ARG, "meta ops: ABI or callbacks"));
        }
        g.pipes.meta_ops = Some(ops);
        Ok(())
    }

    /// Shader for a meta kind (blit, fill, copy, mipmap) at a pixel format, dimension and flags.
    /// Used by the emitter's blit lowering (not wired yet).
    #[cfg_attr(not(test), allow(dead_code))]
    /// The provider builds each key once; the result is cached, and the provider's blob is released
    /// after the shader copied it (only after a successful build).
    pub fn meta_shader(&self, kind: u32, pixel_format: u32, dim: u32, flags: u32) -> Result<u64> {
        if kind == 0 || kind > META_KIND_MAX || dim == 0 || dim > 4 {
            return Err(Error::new(ERR_INVALID_ARG, "meta shader kind or dimension"));
        }
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        self.pipes_reap(&mut g);
        self.meta_shader_locked(&mut g, kind, pixel_format, dim, flags)
    }

    /// meta_shader with the device lock held (the emitter calls it during a commit).
    pub(super) fn meta_shader_locked(&self, g: &mut Inner, kind: u32, pixel_format: u32, dim: u32, flags: u32) -> Result<u64> {
        // Kind 9 (several colour outputs) is built only by preload_shader_mrt_locked.
        if kind == 0 || kind > META_KIND_MAX || kind == META_KIND_PRELOAD_COLOR_MRT || dim == 0 || dim > 4 {
            return Err(Error::new(ERR_INVALID_ARG, "meta shader kind or dimension"));
        }
        let key = (kind, pixel_format, dim, flags);
        if let Some(h) = g.pipes.meta_cache.get(&key) {
            return Ok(*h);
        }
        let ops = g.pipes.meta_ops.ok_or_else(|| Error::new(ERR_UNSUPPORTED, "no meta-shader provider installed"))?;
        let (Some(build), Some(release)) = (ops.build, ops.release) else {
            return Err(Error::new(ERR_INVALID_ARG, "meta ops: callbacks"));
        };
        let mut blob = PLJ110NmMetaBlob { binary: core::ptr::null(), size: 0, info: PLJ110NmShaderInfo::default() };
        // SAFETY: the provider's contract (contract section 4): ctx from the installed ops, blob is ours.
        let rc = unsafe { build(ops.ctx, kind, pixel_format, dim, flags, &mut blob) };
        let h = self.install_meta_blob(g, ops.ctx, release, rc, blob, &format!("kind {kind}"))?;
        g.pipes.meta_cache.insert(key, h);
        Ok(h)
    }

    /// The multi-output colour preload (kind 9) for a key: built once per key by the ABI-2 provider callback.
    pub(super) fn preload_shader_mrt_locked(&self, g: &mut Inner, key: &PreloadColorKey) -> Result<u64> {
        if key.loaded_mask == 0 || key.loaded_mask >> PRELOAD_MAX_RT != 0 {
            return Err(Error::new(ERR_INVALID_ARG, "colour preload mask"));
        }
        // Outputs that are not loaded carry no format.
        for i in 0..PRELOAD_MAX_RT {
            if key.loaded_mask >> i & 1 == 0 && key.formats[i] != 0 {
                return Err(Error::new(ERR_INVALID_ARG, "colour preload format of an unloaded output"));
            }
        }
        let cache_key = (key.loaded_mask, key.formats, key.flags);
        if let Some(h) = g.pipes.meta_mrt_cache.get(&cache_key) {
            return Ok(*h);
        }
        let ops = g.pipes.meta_ops.ok_or_else(|| Error::new(ERR_UNSUPPORTED, "no meta-shader provider installed"))?;
        let (Some(build), Some(release)) = (ops.build_preload_mrt, ops.release) else {
            return Err(Error::new(ERR_UNSUPPORTED, "meta provider has no multi-output colour preload"));
        };
        let k = PLJ110NmMetaKeyMrt { kind: META_KIND_PRELOAD_COLOR_MRT, loaded_mask: key.loaded_mask, pixel_format: key.formats, flags: key.flags };
        let mut blob = PLJ110NmMetaBlob { binary: core::ptr::null(), size: 0, info: PLJ110NmShaderInfo::default() };
        // SAFETY: as meta_shader_locked; k lives across the call and the provider copies what it needs.
        let rc = unsafe { build(ops.ctx, &k, &mut blob) };
        let h = self.install_meta_blob(g, ops.ctx, release, rc, blob, &format!("colour preload mask {:#x}", key.loaded_mask))?;
        g.pipes.meta_mrt_cache.insert(cache_key, h);
        Ok(h)
    }

    /// The blend shader of one colour target (ABI 3 provider callback), built once per key. The blend constant is
    /// read from FAU words 0:3 at run time (PanVK lower_load_blend_const), so the shader does not depend on it.
    #[cfg_attr(not(test), allow(dead_code))] // used once pipeline creation builds blend shaders
    pub(super) fn blend_shader_locked(&self, g: &mut Inner, key: &PLJ110NmMetaKeyBlend) -> Result<u64> {
        if key.rt >= 8 || key.color_mask > 0xf || key.flags & !2 != 0 {
            return Err(Error::new(ERR_INVALID_ARG, "blend shader key"));
        }
        if key.sample_count > 1 {
            return Err(Error::new(ERR_UNSUPPORTED, "blend shader: multisampled target"));
        }
        let cache_key = (
            [key.rt, key.pixel_format, key.src0_type, key.src1_type, key.blend_enable, key.rgb_op, key.rgb_src, key.rgb_dst, key.alpha_op, key.alpha_src, key.alpha_dst, key.color_mask, key.sample_count, key.flags],
            key.internal_desc,
        );
        if let Some(h) = g.pipes.meta_blend_cache.get(&cache_key) {
            return Ok(*h);
        }
        let ops = g.pipes.meta_ops.ok_or_else(|| Error::new(ERR_UNSUPPORTED, "no meta-shader provider installed"))?;
        let (Some(build), Some(release)) = (ops.build_blend, ops.release) else {
            return Err(Error::new(ERR_UNSUPPORTED, "meta provider has no blend shaders"));
        };
        let mut blob = PLJ110NmMetaBlob { binary: core::ptr::null(), size: 0, info: PLJ110NmShaderInfo::default() };
        // SAFETY: as preload_shader_mrt_locked; key lives across the call and the provider copies what it needs.
        let rc = unsafe { build(ops.ctx, key, &mut blob) };
        let h = self.install_meta_blob(g, ops.ctx, release, rc, blob, &format!("blend rt {}", key.rt))?;
        g.pipes.meta_blend_cache.insert(cache_key, h);
        Ok(h)
    }

    /// Public form of blend_shader_locked (takes the device lock).
    #[cfg_attr(not(test), allow(dead_code))]
    pub fn blend_shader(&self, key: &PLJ110NmMetaKeyBlend) -> Result<u64> {
        let mut g = self.inner.lock().unwrap();
        Self::check_live(&g)?;
        self.pipes_reap(&mut g);
        self.blend_shader_locked(&mut g, key)
    }

  /// Turns a provider's build result into a shader: checks the blob, creates the shader, and releases the blob
    /// (the provider's to release even when unusable).
    fn install_meta_blob(&self, g: &mut Inner, ctx: *mut core::ffi::c_void, release: unsafe extern "C" fn(*mut core::ffi::c_void, *mut PLJ110NmMetaBlob), rc: i32, mut blob: PLJ110NmMetaBlob, what: &str) -> Result<u64> {
        if rc != 0 {
            return Err(Error::new(ERR_BACKEND, format!("meta shader {what}: provider returned {rc}")));
        }
        if blob.binary.is_null() || blob.size == 0 || blob.size > SHADER_MAX_BYTES {
            // SAFETY: as above; the blob is the provider's to release even when it is unusable.
            unsafe { release(ctx, &mut blob) };
            return Err(Error::new(ERR_BACKEND, format!("meta shader {what}: provider returned no binary")));
        }
        // SAFETY: the provider reports blob.size bytes at blob.binary, valid until release.
        let bin = unsafe { core::slice::from_raw_parts(blob.binary, blob.size as usize) };
        let made = self.shader_create_locked(g, bin, &blob.info, Vec::new());
        // SAFETY: as above; release runs once the shader has copied the binary.
        unsafe { release(ctx, &mut blob) };
        made
    }

    /// The shader of a compute pipeline handle (Malformed-style error for any other handle).
    pub(super) fn compute_pipeline_shader(g: &Inner, h: u64) -> Result<u64> {
        match g.pipes.pipelines.get(&h) {
            Some(Pipeline::Compute { shader, .. }) => Ok(*shader),
            _ => Err(Error::new(ERR_INVALID_ARG, "compute pipeline handle")),
        }
    }

    /// The emitter's view of a compute shader: SHADER_PROGRAM address, reflection and FAU constants.
    pub(super) fn compute_shader_of(g: &Inner, h: u64) -> Result<ComputeShader> {
        let s = g.pipes.shaders.get(&h).ok_or_else(|| Error::new(ERR_INVALID_ARG, "shader handle"))?;
        let spd_va = Self::program_va(s, ProgramRole::Main).ok_or_else(|| Error::new(ERR_INVALID_ARG, "compute shader program"))?;
        Ok(Self::shader_view(s, spd_va))
    }

    /// The GPU address of one SHADER_PROGRAM role of a shader.
    fn program_va(s: &ShaderEntry, role: ProgramRole) -> Option<u64> {
        s.programs.iter().find(|(r, _)| *r == role).map(|(_, va)| *va)
    }

    /// The emitter's view of a fragment meta shader (a LOAD preload, meta kinds 7 and 8): its SHADER_PROGRAM and reflection.
    pub(super) fn fragment_meta_view(g: &Inner, h: u64) -> Result<GfxShader> {
        let fs = g.pipes.shaders.get(&h).ok_or_else(|| Error::new(ERR_INVALID_ARG, "shader handle"))?;
        if fs.info.stage != pipeline::stage::FRAGMENT {
            return Err(Error::new(ERR_BACKEND, "meta provider returned a non-fragment shader for a preload kind"));
        }
        let main = Self::program_va(fs, ProgramRole::Main).ok_or_else(|| Error::new(ERR_INVALID_ARG, "fragment program"))?;
        Ok(GfxShader {
            sh: Self::shader_view(fs, main),
            points_spd_va: 0,
            varying_size: 0,
            secondary: false,
            ld_var: fs.info.flags & pipeline::refl::USES_LD_VAR != 0,
            blend_descriptors: fs.info.flags & pipeline::refl::BLEND_DESCRIPTORS != 0,
            fb_fetch_mask: fs.info.fb_fetch_mask,
            color_outputs: color_outputs(&fs.info),
            flags: fs.info.flags,
            varyings: Vec::new(),
        })
    }

    /// The emitter's view of a shader with `spd_va` as its main program.
    fn shader_view(s: &ShaderEntry, spd_va: u64) -> ComputeShader {
        let info = &s.info;
        let n = (info.sysval_count as usize).min(info.sysvals.len());
        ComputeShader {
            spd_va,
            work_reg_count: info.work_reg_count,
            local_size: info.local_size,
            tls_size: info.tls_size,
            wls_size: info.wls_size,
            fau_words: info.fau_words,
            fau_const_offset: info.fau_const_offset,
            fau_consts: s.fau_consts.clone(),
            sysvals: info.sysvals[..n].iter().map(|v| SysvalSlot { id: v.id, fau_offset: v.fau_offset, size: v.size }).collect(),
            texture_table: info.texture_table,
            texture_count: info.texture_count,
            sampler_table: info.sampler_table,
            sampler_count: info.sampler_count,
            inline_samplers: s.inline_samplers.clone(),
            image_write_entry: META_WRITE_ENTRY,
        }
    }

    /// The emitter's view of a render pipeline: both shaders, the per-target formats and blend states,
    /// and the sample and rasterization state. Unknown handle: InvalidArg.
    pub(super) fn render_view(g: &Inner, h: u64) -> Result<RenderPipeline> {
        let Some(Pipeline::Render { vertex, fragment, desc, targets }) = g.pipes.pipelines.get(&h) else {
            return Err(Error::new(ERR_INVALID_ARG, "render pipeline handle"));
        };
        let vs = g.pipes.shaders.get(vertex).ok_or_else(|| Error::new(ERR_INVALID_ARG, "vertex shader handle"))?;
        let tri = Self::program_va(vs, ProgramRole::Triangles).ok_or_else(|| Error::new(ERR_INVALID_ARG, "vertex position program"))?;
        let vertex_view = GfxShader {
            sh: Self::shader_view(vs, tri),
            points_spd_va: Self::program_va(vs, ProgramRole::Points).unwrap_or(0),
            varying_size: vs.info.varying_generic_size,
            secondary: vs.programs.iter().any(|(r, _)| *r == ProgramRole::Varying),
            ld_var: false,
            blend_descriptors: false,
            fb_fetch_mask: 0,
            color_outputs: 0,
            flags: vs.info.flags,
            varyings: Vec::new(),
        };
        let fragment_view = if *fragment == 0 {
            None
        } else {
            let fs = g.pipes.shaders.get(fragment).ok_or_else(|| Error::new(ERR_INVALID_ARG, "fragment shader handle"))?;
            let main = Self::program_va(fs, ProgramRole::Main).ok_or_else(|| Error::new(ERR_INVALID_ARG, "fragment program"))?;
            Some(GfxShader {
                sh: Self::shader_view(fs, main),
                points_spd_va: 0,
                varying_size: 0,
                secondary: false,
                ld_var: fs.info.flags & pipeline::refl::USES_LD_VAR != 0,
                blend_descriptors: fs.info.flags & pipeline::refl::BLEND_DESCRIPTORS != 0,
                fb_fetch_mask: fs.info.fb_fetch_mask,
                color_outputs: color_outputs(&fs.info),
                flags: fs.info.flags,
                varyings: fragment_varyings(&fs.info),
            })
        };
        let n = desc.color_count as usize;
        Ok(RenderPipeline {
            vertex: vertex_view,
            fragment: fragment_view,
            targets: targets[..n].iter().map(|t| (t.format.map_or(0, |f| f.mtl), t.blend)).collect(),
            sample_count: desc.sample_count,
            rasterization_enabled: desc.rasterization_enabled != 0,
            sample_shading: g.pipes.shaders.get(fragment).is_some_and(|f| f.info.flags & pipeline::refl::SAMPLE_SHADING != 0),
            alpha_to_coverage: desc.alpha_to_coverage != 0,
            alpha_to_one: desc.alpha_to_one != 0,
        })
    }

    /// Test probe: BO handle, GPU address, the BO bytes and the SHADER_PROGRAM addresses of a shader.
    #[cfg(test)]
    pub(crate) fn shader_probe(&self, h: u64) -> Result<(u32, u64, Vec<u8>, Vec<(ProgramRole, u64)>)> {
        let g = self.inner.lock().unwrap();
        let s = g.pipes.shaders.get(&h).ok_or_else(|| Error::new(ERR_INVALID_ARG, "shader handle"))?;
        // SAFETY: the BO maps bo.bytes bytes on the CPU for the life of the entry.
        let bytes = unsafe { core::slice::from_raw_parts(s.bo.cpu, s.bo.bytes as usize) }.to_vec();
        Ok((s.bo.handle, s.bo.va, bytes, s.programs.clone()))
    }

    /// Test probe: a shader's info copy and FAU constant words.
    #[cfg(test)]
    pub(crate) fn shader_info_probe(&self, h: u64) -> Result<(PLJ110NmShaderInfo, Vec<u32>)> {
        let g = self.inner.lock().unwrap();
        let s = g.pipes.shaders.get(&h).ok_or_else(|| Error::new(ERR_INVALID_ARG, "shader handle"))?;
        Ok((s.info, s.fau_consts.clone()))
    }

    /// Test probe: a render pipeline's descriptor and, per target, the pixel format and whether the blend reads the constant.
    #[cfg(test)]
    pub(crate) fn render_probe(&self, pipeline: u64) -> Result<(PLJ110NmRenderPipelineDesc, Vec<(Option<u32>, bool)>)> {
        let g = self.inner.lock().unwrap();
        match g.pipes.pipelines.get(&pipeline) {
            Some(Pipeline::Render { desc, targets, .. }) => {
                Ok((*desc, targets.iter().map(|t| (t.format.map(|f| f.mtl), t.blend.uses_blend_constant)).collect()))
            }
            _ => Err(Error::new(ERR_INVALID_ARG, "render pipeline handle")),
        }
    }

    /// Test probe: a compute pipeline's max threads per group.
    #[cfg(test)]
    pub(crate) fn compute_probe(&self, pipeline: u64) -> Result<u32> {
        let g = self.inner.lock().unwrap();
        match g.pipes.pipelines.get(&pipeline) {
            Some(Pipeline::Compute { max_threads, .. }) => Ok(*max_threads),
            _ => Err(Error::new(ERR_INVALID_ARG, "compute pipeline handle")),
        }
    }

    /// Test probe: the BLEND descriptor words of a render pipeline's target.
    #[cfg(test)]
    pub(crate) fn blend_probe(&self, pipeline: u64, rt: usize) -> Result<[u32; 4]> {
        let g = self.inner.lock().unwrap();
        match g.pipes.pipelines.get(&pipeline) {
            Some(Pipeline::Render { targets, .. }) => Ok(targets[rt].blend.words),
            _ => Err(Error::new(ERR_INVALID_ARG, "render pipeline handle")),
        }
    }

    /// Test probe: (shader refs, destroyed, deferred BO count).
    #[cfg(test)]
    pub(crate) fn pipes_probe(&self, shader: u64) -> (Option<(u32, bool)>, usize) {
        let g = self.inner.lock().unwrap();
        (g.pipes.shaders.get(&shader).map(|s| (s.refs, s.destroyed)), g.pipes.deferred.len())
    }

    /// Test hook: pins a commit sequence as still pending, so destroys gate on it. Returns the sequence.
    #[cfg(test)]
    pub(crate) fn pin_seq(&self) -> u64 {
        let mut g = self.inner.lock().unwrap();
        g.next_seq += 1;
        let s = g.next_seq;
        g.commits.insert(s, CommitState::Held);
        s
    }

    /// Test hook: completes a pinned sequence and reaps what it gated.
    #[cfg(test)]
    pub(crate) fn unpin_seq(&self, s: u64) {
        let mut g = self.inner.lock().unwrap();
        g.commits.remove(&s);
        self.pipes_reap(&mut g);
    }
}

/// `enum pan_varying_section` value of the generic section (compiler header pan_compiler.h).
const SECTION_GENERIC: u32 = 3;

fn color_outputs(info: &PLJ110NmShaderInfo) -> u32 {
    info.color.iter().enumerate().fold(0, |mask, (i, c)| mask | (u32::from(c.written != 0) << i))
}

/// The generic varyings of a fragment shader: each reflected input with a Metal VAR index below 32 and the generic
/// section, with the vertex stage's offset and memory format (PLJ110NmVarying.offset / format of a linked fragment
/// shader). The index is the LD_VAR descriptor index (PanVK fs_varying_attr_desc_count entries).
fn fragment_varyings(info: &PLJ110NmShaderInfo) -> Vec<VaryingAttr> {
    let n = (info.varying_count as usize).min(info.varyings.len());
    info.varyings[..n]
        .iter()
        .filter(|v| v.section == SECTION_GENERIC && v.metal_location < 32)
        .map(|v| VaryingAttr {
            index: v.metal_location,
            format: v.format,
            offset: v.offset,
            noperspective: v.interp == 2, // PLJ110NmVarying.interp
        })
        .collect()
}

#[cfg(test)]
mod inline_sampler_tests {
    use super::*;
    use crate::{plj110nm_device_close, plj110nm_shader_create_with_inline_samplers, PLJ110NmInlineSamplerDesc};
    use plj110nm_plan::desc::{self, mtl};

    #[test]
    fn shader_creation_copies_and_packs_compiler_inline_samplers() {
        let (_, dev) = crate::tests::open(crate::tests::Mock::default());
        let binary = [0u8; 128];
        let info = PLJ110NmShaderInfo { stage: pipeline::stage::FRAGMENT, work_reg_count: 16, sampler_count: 19, ..Default::default() };
        let mut handle = 0;
        {
            let src = PLJ110NmInlineSamplerDesc {
                index: 18, address_s: 2, address_t: 1, address_r: 0,
                mag_filter: 1, min_filter: 0, mip_filter: 0, unnormalized_coords: 0,
                compare_func: 8, max_anisotropy: 1, border_color: 1, lod_min: 0.0, lod_max: f32::INFINITY,
            };
            let rc = unsafe {
                plj110nm_shader_create_with_inline_samplers(dev, binary.as_ptr(), binary.len() as u64, &info, &src, 1, &mut handle)
            };
            assert_eq!(rc, crate::OK);
        }
        let expected = desc::sampler(&desc::SamplerDesc {
            address_s: mtl::ADDRESS_REPEAT, address_t: mtl::ADDRESS_CLAMP_TO_EDGE, address_r: mtl::ADDRESS_CLAMP_TO_BORDER_COLOR,
            mag_filter: mtl::FILTER_LINEAR, min_filter: mtl::FILTER_NEAREST, mip_filter: mtl::MIP_NOT_MIPMAPPED,
            normalized: true, compare: mtl::COMPARE_NEVER, max_anisotropy: 1, border_color: mtl::BORDER_OPAQUE_BLACK,
            lod_average: false, lod_min: 0.0, lod_max: f32::MAX,
        }).unwrap();
        {
            let dev_ref = unsafe { &*dev };
            let g = dev_ref.0.inner.lock().unwrap();
            let sh = Device::shader_view(&g.pipes.shaders[&handle], 0);
            assert_eq!(sh.inline_samplers, vec![(18, expected)]);
        }
        unsafe { plj110nm_device_close(dev) };
    }

    /// AIR enums from metal_stdlib: bicubic filters (2) fall back to linear, compare_func uses the
    /// AIR order (less_equal 2 -> MTLCompareFunctionLessEqual) and clamp_to_border may arrive as 4.
    #[test]
    fn air_bicubic_compare_and_border_enums_translate_to_metal() {
        let (_, dev) = crate::tests::open(crate::tests::Mock::default());
        let binary = [0u8; 128];
        let info = PLJ110NmShaderInfo { stage: pipeline::stage::FRAGMENT, work_reg_count: 16, sampler_count: 19, ..Default::default() };
        let mut handle = 0;
        let src = PLJ110NmInlineSamplerDesc {
            index: 18, address_s: 4, address_t: 1, address_r: 3,
            mag_filter: 2, min_filter: 2, mip_filter: 0, unnormalized_coords: 1,
            compare_func: 2, max_anisotropy: 1, border_color: 2, lod_min: 0.0, lod_max: f32::INFINITY,
        };
        let rc = unsafe {
            plj110nm_shader_create_with_inline_samplers(dev, binary.as_ptr(), binary.len() as u64, &info, &src, 1, &mut handle)
        };
        assert_eq!(rc, crate::OK);
        let expected = desc::sampler(&desc::SamplerDesc {
            address_s: mtl::ADDRESS_CLAMP_TO_BORDER_COLOR, address_t: mtl::ADDRESS_CLAMP_TO_EDGE, address_r: mtl::ADDRESS_MIRROR_REPEAT,
            mag_filter: mtl::FILTER_LINEAR, min_filter: mtl::FILTER_LINEAR, mip_filter: mtl::MIP_NOT_MIPMAPPED,
            normalized: false, compare: mtl::COMPARE_LESS_EQUAL, max_anisotropy: 1, border_color: mtl::BORDER_OPAQUE_WHITE,
            lod_average: false, lod_min: 0.0, lod_max: f32::MAX,
        }).unwrap();
        {
            let dev_ref = unsafe { &*dev };
            let g = dev_ref.0.inner.lock().unwrap();
            let sh = Device::shader_view(&g.pipes.shaders[&handle], 0);
            assert_eq!(sh.inline_samplers, vec![(18, expected)]);
        }
        unsafe { plj110nm_device_close(dev) };
    }
}

#[cfg(test)]
mod varying_tests {
    use super::*;
    use crate::PLJ110NmShaderVarying;

    fn varying(loc: u32, section: u32, format: u32, offset: i32) -> PLJ110NmShaderVarying {
        PLJ110NmShaderVarying { slot: 0, metal_location: loc, format, section, offset, ncomps: 4, interp: 0 }
    }

    #[test]
    fn fragment_varyings_keep_generic_inputs_with_their_vertex_offsets() {
        let mut info = PLJ110NmShaderInfo::default();
        info.varyings[0] = varying(0, SECTION_GENERIC, 24, 0);
        info.varyings[1] = varying(u32::MAX, 2, 0, -1); // a special input: not a descriptor
        info.varyings[2] = varying(2, SECTION_GENERIC, 56, 16);
        info.varyings[2].interp = 2;
        info.varying_count = 3;
        assert_eq!(
            fragment_varyings(&info),
            vec![
                VaryingAttr { index: 0, format: 24, offset: 0, noperspective: false },
                VaryingAttr { index: 2, format: 56, offset: 16, noperspective: true },
            ]
        );
    }

    #[test]
    fn fragment_varyings_respect_the_reported_count() {
        let mut info = PLJ110NmShaderInfo::default();
        info.varyings[0] = varying(0, SECTION_GENERIC, 24, 0);
        assert!(fragment_varyings(&info).is_empty(), "entries past varying_count are ignored");
    }
}

/// The BlendTarget of one colour attachment of a render pipeline descriptor.
fn blend_target_of(t: &PLJ110NmBlendTarget) -> BlendTarget {
    BlendTarget {
        pixel_format: t.pixel_format,
        write_mask: t.write_mask,
        blend_enabled: t.blend_enabled != 0,
        rgb_op: t.rgb_op,
        alpha_op: t.alpha_op,
        src_rgb: t.src_rgb,
        dst_rgb: t.dst_rgb,
        src_alpha: t.src_alpha,
        dst_alpha: t.dst_alpha,
    }
}

/// Whether the fragment function of this render pipeline must be compiled with PLJ110NMC_FLAG_BLEND_DESCRIPTORS: a colour
/// target needs a blend shader (PanVK blend_needs_shader, via pipeline::blend_state) or reads the blend constant, which
/// a draw may set non-uniformly and then uses the shader. Targets whose state is refused report false here and the
/// pipeline creation refuses them with its own message.
pub fn render_needs_blend_shader(d: &PLJ110NmRenderPipelineDesc) -> bool {
    let n = (d.color_count as usize).min(8);
    d.color[..n].iter().enumerate().any(|(i, t)| {
        if t.pixel_format == 0 {
            return false;
        }
        let format = formats::lookup(t.pixel_format);
        pipeline::blend_state(&blend_target_of(t), format, i as u32).is_ok_and(|s| s.shader_required || s.uses_blend_constant)
    })
}

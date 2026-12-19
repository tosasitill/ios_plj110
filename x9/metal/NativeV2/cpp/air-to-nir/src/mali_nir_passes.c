/* SPDX-License-Identifier: MIT */
/* Mali v14 NIR lowering passes for the NativeMetal V2 AIR -> NIR -> Panfrost pipeline. */
#include "mali_nir_passes.h"

#include <stdio.h>
#include <string.h>

#include "compiler/nir/nir_format_convert.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/compiler/pan_nir.h"
#include "panfrost/compiler/bifrost/bifrost_compile.h"

/* ------------------------------------------------------------------------- */
/* FAU helpers                                                               */
/* ------------------------------------------------------------------------- */

static const struct {
   uint32_t rel_offset, size;
   const char *name;
} nm_sysval_info[NM_MALI_SYSVAL_COUNT] = {
   [NM_MALI_SYSVAL_NUM_WORKGROUPS] = {0, 12, "num_workgroups"},
   [NM_MALI_SYSVAL_WORKGROUP_SIZE] = {16, 12, "workgroup_size"},
   [NM_MALI_SYSVAL_BASE_WORKGROUP_ID] = {32, 12, "base_workgroup_id"},
   [NM_MALI_SYSVAL_FIRST_VERTEX] = {48, 4, "first_vertex"},
   [NM_MALI_SYSVAL_BASE_VERTEX] = {52, 4, "base_vertex"},
   [NM_MALI_SYSVAL_BASE_INSTANCE] = {56, 4, "base_instance"},
   [NM_MALI_SYSVAL_IS_INDEXED_DRAW] = {60, 4, "is_indexed_draw"},
   [NM_MALI_SYSVAL_VIEWPORT_SCALE] = {64, 12, "viewport_scale"},
   [NM_MALI_SYSVAL_VIEWPORT_OFFSET] = {80, 12, "viewport_offset"},
   [NM_MALI_SYSVAL_NOPERSPECTIVE_MASK] = {96, 4, "noperspective_varyings"},
   [NM_MALI_SYSVAL_CORE_MAX_ID] = {100, 4, "core_max_id"},
   [NM_MALI_SYSVAL_RT_CONVERSION] = {112, 32, "rt_conversion"},
   [NM_MALI_SYSVAL_VERTEX_LIMIT] = {144, 4, "vertex_limit"},
};

uint32_t
nm_mali_sysval_offset(enum nm_mali_sysval sv)
{
   return NM_MALI_FAU_SYSVAL_BASE + nm_sysval_info[sv].rel_offset;
}

uint32_t
nm_mali_sysval_size(enum nm_mali_sysval sv)
{
   return nm_sysval_info[sv].size;
}

const char *
nm_mali_sysval_name(enum nm_mali_sysval sv)
{
   return nm_sysval_info[sv].name;
}

nir_def *
nm_mali_load_fau(nir_builder *b, unsigned num_components, unsigned bit_size, uint32_t byte_offset)
{
   return nir_load_push_constant(b, num_components, bit_size, nir_imm_int(b, byte_offset),
                                 .base = 0, .range = 0, .align_mul = 4, .align_offset = 0);
}

/* Match the PLJ110 PanVK pad guard. Guard the whole entry point so synthetic
 * lanes cannot read missing attributes or perform shader side effects. */
bool
nm_mali_guard_padded_vertices(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_intrinsic_instr *position = NULL;
   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         if (intr->intrinsic == nir_intrinsic_store_output &&
             nir_intrinsic_io_semantics(intr).location == VARYING_SLOT_POS) {
            position = intr;
            break;
         }
      }
      if (position)
         break;
   }
   if (!position)
      return false;

   const unsigned base = nir_intrinsic_base(position);
   const nir_alu_type type = nir_intrinsic_src_type(position);
   const nir_io_semantics semantics = nir_intrinsic_io_semantics(position);
   nir_cf_list body;
   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *limit = nm_mali_load_fau(&b, 1, 32, nm_mali_sysval_offset(NM_MALI_SYSVAL_VERTEX_LIMIT));
   nir_def *real_vertex = nir_ult(&b, nir_load_vertex_id(&b), limit);
   nir_if *guard = nir_push_if(&b, nir_ior(&b, nir_ieq_imm(&b, limit, 0), real_vertex));
   nir_cf_reinsert(&body, b.cursor);
   nir_push_else(&b, guard);
   nir_store_output(&b, nir_imm_zero(&b, 4, nir_alu_type_get_type_size(type)), nir_imm_int(&b, 0),
                    .base = base, .component = 0, .write_mask = 0xf,
                    .src_type = type, .io_semantics = semantics);
   nir_pop_if(&b, guard);
   return nir_progress(true, impl, nir_metadata_none);
}

static bool
lower_blend_desc(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   if (intr->intrinsic != nir_intrinsic_load_blend_descriptor_pan)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *desc = nm_mali_load_fau(b, 1, 64, NM_MALI_FAU_BLEND_DESC_BASE + 8u * nir_intrinsic_base(intr));
   nir_def_replace(&intr->def, desc);
   return true;
}

bool
nm_mali_lower_blend_descriptors(nir_shader *nir)
{
   bool progress = pan_nir_lower_fs_outputs(nir, false, 0);
   progress |= nir_shader_intrinsics_pass(nir, lower_blend_desc, nir_metadata_control_flow, NULL);
   if (progress)
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   return progress;
}

nir_def *
nm_mali_build_fb_fetch(nir_builder *b, unsigned rt, unsigned bit_size, nir_alu_type type, nir_def *sample)
{
   const gl_frag_result loc = (gl_frag_result)(FRAG_RESULT_DATA0 + rt);
   nir_io_semantics sem = {0};
   sem.location = loc;
   sem.num_slots = 1;
   sem.fb_fetch_output = 1;
   nir_def *conv = nir_load_rt_conversion_pan(b, .base = rt, .src_type = type);
   return nir_load_tile_pan(b, 4, bit_size, pan_nir_tile_location_sample(b, loc, sample),
                            pan_nir_tile_default_coverage(b), conv, .dest_type = type,
                            .io_semantics = sem);
}

nir_def *
nm_mali_build_imageblock_read(nir_builder *b, unsigned rt, unsigned bit_size,
                              nir_alu_type type, nir_def *sample)
{
   nir_def *texel = nm_mali_build_fb_fetch(b, rt, bit_size, type, sample);
   b->shader->info.outputs_read |= BITFIELD64_BIT(FRAG_RESULT_DATA0 + rt);
   b->shader->info.fs.uses_fbfetch_output = true;
   return texel;
}

void
nm_mali_build_imageblock_write(nir_builder *b, unsigned rt, nir_def *value,
                               nir_alu_type type, nir_def *sample)
{
   const gl_frag_result loc = (gl_frag_result)(FRAG_RESULT_DATA0 + rt);
   nir_io_semantics sem = {0};
   sem.location = loc;
   sem.num_slots = 1;
   sem.fb_fetch_output = 1;
   nir_def *conv = nir_load_rt_conversion_pan(b, .base = rt, .src_type = type);
   /* src order per Mesa bi_emit_st_tile: value, position, coverage, conversion. */
   nir_store_tile_pan(b, value, pan_nir_tile_location_sample(b, loc, sample),
                      pan_nir_tile_default_coverage(b), conv,
                      .src_type = type, .io_semantics = sem);
   b->shader->info.outputs_written |= BITFIELD64_BIT(loc);
}

/* ------------------------------------------------------------------------- */
/* Buffers -> global memory                                                   */
/* ------------------------------------------------------------------------- */

struct buf_state {
   struct nm_mali_buffer_usage *usage;
   char *err;
   size_t err_len;
   bool failed;
};

static bool
buf_index(nir_intrinsic_instr *intr, nir_src *src, struct buf_state *st, uint32_t *out)
{
   if (!nir_src_is_const(*src)) {
      if (!st->failed)
         snprintf(st->err, st->err_len,
                  "%s with a non-constant buffer index cannot be mapped to a Mali FAU buffer address",
                  nir_intrinsic_infos[intr->intrinsic].name);
      st->failed = true;
      return false;
   }
   uint32_t idx = nir_src_as_uint(*src);
   if (idx >= NM_MALI_MAX_BUFFERS) {
      if (!st->failed)
         snprintf(st->err, st->err_len, "%s buffer index %u exceeds [[buffer(0..30)]]",
                  nir_intrinsic_infos[intr->intrinsic].name, idx);
      st->failed = true;
      return false;
   }
   *out = idx;
   return true;
}

static nir_def *
buf_addr(nir_builder *b, struct buf_state *st, uint32_t idx, nir_def *offset)
{
   st->usage->addr_mask |= 1u << idx;
   nir_def *base = nm_mali_load_fau(b, 1, 64, NM_MALI_FAU_BUF_ADDR_BASE + 8u * idx);
   return nir_iadd(b, base, nir_u2u64(b, offset));
}

static bool
lower_buffer_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct buf_state *st = data;
   uint32_t idx = 0;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_load_ubo: {
      if (!buf_index(intr, &intr->src[0], st, &idx))
         return false;
      enum gl_access_qualifier access = nir_intrinsic_access(intr);
      if (intr->intrinsic == nir_intrinsic_load_ubo)
         access |= ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER;
      nir_def *addr = buf_addr(b, st, idx, intr->src[1].ssa);
      nir_def *v = nir_load_global(b, intr->def.num_components, intr->def.bit_size, addr,
                                   .access = access, .align_mul = nir_intrinsic_align_mul(intr),
                                   .align_offset = nir_intrinsic_align_offset(intr));
      nir_def_replace(&intr->def, v);
      return true;
   }
   case nir_intrinsic_store_ssbo: {
      if (!buf_index(intr, &intr->src[1], st, &idx))
         return false;
      nir_def *addr = buf_addr(b, st, idx, intr->src[2].ssa);
      nir_store_global(b, intr->src[0].ssa, addr, .write_mask = nir_intrinsic_write_mask(intr),
                       .access = nir_intrinsic_access(intr), .align_mul = nir_intrinsic_align_mul(intr),
                       .align_offset = nir_intrinsic_align_offset(intr));
      nir_instr_remove(&intr->instr);
      return true;
   }
   case nir_intrinsic_ssbo_atomic: {
      if (!buf_index(intr, &intr->src[0], st, &idx))
         return false;
      nir_def *addr = buf_addr(b, st, idx, intr->src[1].ssa);
      nir_def *v = nir_global_atomic(b, intr->def.bit_size, addr, intr->src[2].ssa,
                                     .atomic_op = nir_intrinsic_atomic_op(intr),
                                     .access = nir_intrinsic_access(intr));
      nir_def_replace(&intr->def, v);
      return true;
   }
   case nir_intrinsic_ssbo_atomic_swap: {
      if (!buf_index(intr, &intr->src[0], st, &idx))
         return false;
      nir_def *addr = buf_addr(b, st, idx, intr->src[1].ssa);
      nir_def *v = nir_global_atomic_swap(b, intr->def.bit_size, addr, intr->src[2].ssa, intr->src[3].ssa,
                                          .atomic_op = nir_intrinsic_atomic_op(intr),
                                          .access = nir_intrinsic_access(intr));
      nir_def_replace(&intr->def, v);
      return true;
   }
   case nir_intrinsic_get_ssbo_size:
   case nir_intrinsic_get_ubo_size: {
      if (!buf_index(intr, &intr->src[0], st, &idx))
         return false;
      st->usage->len_mask |= 1u << idx;
      nir_def *v = nm_mali_load_fau(b, 1, 32, NM_MALI_FAU_BUF_LEN_BASE + 4u * idx);
      if (intr->def.bit_size != 32)
         v = nir_u2uN(b, v, intr->def.bit_size);
      nir_def_replace(&intr->def, v);
      return true;
   }
   default:
      return false;
   }
}

bool
nm_mali_lower_buffers_to_global(nir_shader *nir, struct nm_mali_buffer_usage *usage, char *err, size_t err_len)
{
   struct buf_state st = {.usage = usage, .err = err, .err_len = err_len, .failed = false};
   if (err_len)
      err[0] = 0;
   nir_shader_intrinsics_pass(nir, lower_buffer_intr, nir_metadata_control_flow, &st);
   return !st.failed;
}

/* ------------------------------------------------------------------------- */
/* bindless_image_* -> image_*                                                */
/* ------------------------------------------------------------------------- */

static nir_intrinsic_op
unbindless_image_op(nir_intrinsic_op op)
{
   switch (op) {
#define CASE(x) case nir_intrinsic_bindless_image_##x: return nir_intrinsic_image_##x;
   CASE(load)
   CASE(sparse_load)
   CASE(store)
   CASE(atomic)
   CASE(atomic_swap)
   CASE(size)
   CASE(samples)
   CASE(levels)
   CASE(texel_address)
#undef CASE
   default:
      return nir_num_intrinsics;
   }
}

static bool
lower_bindless_image_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   (void)data;
   nir_intrinsic_op nop = unbindless_image_op(intr->intrinsic);
   if (nop == nir_num_intrinsics)
      return false;

   b->cursor = nir_before_instr(&intr->instr);
   nir_intrinsic_instr *n = nir_intrinsic_instr_create(b->shader, nop);
   const nir_intrinsic_info *info = &nir_intrinsic_infos[intr->intrinsic];
   for (unsigned i = 0; i < info->num_srcs; i++)
      n->src[i] = nir_src_for_ssa(intr->src[i].ssa);
   n->num_components = intr->num_components;

   /* Copy every index the two opcodes share. */
   for (unsigned idx = 0; idx < NIR_INTRINSIC_NUM_INDEX_FLAGS; idx++) {
      if (nir_intrinsic_infos[nop].index_map[idx] && info->index_map[idx])
         n->const_index[nir_intrinsic_infos[nop].index_map[idx] - 1] =
            intr->const_index[info->index_map[idx] - 1];
   }

   if (info->has_dest) {
      nir_def_init(&n->instr, &n->def, intr->def.num_components, intr->def.bit_size);
      nir_builder_instr_insert(b, &n->instr);
      nir_def_replace(&intr->def, &n->def);
   } else {
      nir_builder_instr_insert(b, &n->instr);
      nir_instr_remove(&intr->instr);
   }
   return true;
}

bool
nm_mali_lower_bindless_images(nir_shader *nir)
{
   return nir_shader_intrinsics_pass(nir, lower_bindless_image_intr, nir_metadata_control_flow, NULL);
}

/* ------------------------------------------------------------------------- */
/* Texture ops without a sampler (txf, txs, levels, samples, ...)             */
/* ------------------------------------------------------------------------- */

/* Valhall TEX instructions always name a sampler descriptor (pan_nir_lower_tex asserts a
 * sampler handle for arch >= 9).  Metal read()/get_width()/... have none, so they get the
 * driver-provided dummy sampler at SAMPLER table entry NM_MALI_DUMMY_SAMPLER (as PanVK does). */
static bool
add_dummy_sampler_instr(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if (nir_tex_instr_src_index(tex, nir_tex_src_sampler_handle) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_sampler_offset) >= 0)
      return false;
   if (nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) < 0)
      return false;
   b->cursor = nir_before_instr(instr);
   nir_tex_instr_add_src(tex, nir_tex_src_sampler_handle,
                         nir_imm_int(b, (int)pan_res_handle(*(unsigned *)data, NM_MALI_DUMMY_SAMPLER)));
   tex->sampler_index = 0;
   return true;
}

bool
nm_mali_add_dummy_samplers(nir_shader *nir, unsigned sampler_table)
{
   return nir_shader_instructions_pass(nir, add_dummy_sampler_instr, nir_metadata_control_flow, &sampler_table);
}

/* ------------------------------------------------------------------------- */
/* num_subgroups with variable workgroup size                                 */
/* ------------------------------------------------------------------------- */

static bool
lower_num_subgroups_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_num_subgroups)
      return false;
   if (!b->shader->info.workgroup_size_variable)
      return false;
   unsigned sg = *(unsigned *)data;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *wgs = nir_load_workgroup_size(b);
   nir_def *n = nir_imul(b, nir_imul(b, nir_channel(b, wgs, 0), nir_channel(b, wgs, 1)), nir_channel(b, wgs, 2));
   nir_def *v = nir_udiv_imm(b, nir_iadd_imm(b, n, sg - 1), sg);
   nir_def_replace(&intr->def, v);
   return true;
}

bool
nm_mali_lower_num_subgroups(nir_shader *nir, unsigned subgroup_size)
{
   return nir_shader_intrinsics_pass(nir, lower_num_subgroups_intr, nir_metadata_control_flow, &subgroup_size);
}

/* ------------------------------------------------------------------------- */
/* Vertex pulling                                                             */
/* ------------------------------------------------------------------------- */

enum vf_kind { VF_FLOAT, VF_HALF, VF_UNORM, VF_SNORM, VF_UINT, VF_SINT, VF_1010102_SNORM, VF_1010102_UNORM,
               VF_BGRA8_UNORM, VF_RG11B10F, VF_RGB9E5 };

struct vf_info {
   enum vf_kind kind;
   uint8_t comp_bytes; /* bytes per component (packed formats: total bytes) */
   uint8_t ncomp;
};

/* MTLVertexFormat numeric values (Apple MTLVertexDescriptor.h). */
static bool
vf_lookup(uint32_t f, struct vf_info *o)
{
   static const struct { uint32_t f; enum vf_kind k; uint8_t cb, n; } tbl[] = {
      {1, VF_UINT, 1, 2}, {2, VF_UINT, 1, 3}, {3, VF_UINT, 1, 4},          /* UChar2..4 */
      {4, VF_SINT, 1, 2}, {5, VF_SINT, 1, 3}, {6, VF_SINT, 1, 4},          /* Char2..4 */
      {7, VF_UNORM, 1, 2}, {8, VF_UNORM, 1, 3}, {9, VF_UNORM, 1, 4},       /* UChar2..4Normalized */
      {10, VF_SNORM, 1, 2}, {11, VF_SNORM, 1, 3}, {12, VF_SNORM, 1, 4},    /* Char2..4Normalized */
      {13, VF_UINT, 2, 2}, {14, VF_UINT, 2, 3}, {15, VF_UINT, 2, 4},       /* UShort2..4 */
      {16, VF_SINT, 2, 2}, {17, VF_SINT, 2, 3}, {18, VF_SINT, 2, 4},       /* Short2..4 */
      {19, VF_UNORM, 2, 2}, {20, VF_UNORM, 2, 3}, {21, VF_UNORM, 2, 4},    /* UShort2..4Normalized */
      {22, VF_SNORM, 2, 2}, {23, VF_SNORM, 2, 3}, {24, VF_SNORM, 2, 4},    /* Short2..4Normalized */
      {25, VF_HALF, 2, 2}, {26, VF_HALF, 2, 3}, {27, VF_HALF, 2, 4},       /* Half2..4 */
      {28, VF_FLOAT, 4, 1}, {29, VF_FLOAT, 4, 2}, {30, VF_FLOAT, 4, 3}, {31, VF_FLOAT, 4, 4},
      {32, VF_SINT, 4, 1}, {33, VF_SINT, 4, 2}, {34, VF_SINT, 4, 3}, {35, VF_SINT, 4, 4},
      {36, VF_UINT, 4, 1}, {37, VF_UINT, 4, 2}, {38, VF_UINT, 4, 3}, {39, VF_UINT, 4, 4},
      {40, VF_1010102_SNORM, 4, 4}, {41, VF_1010102_UNORM, 4, 4},
      {42, VF_BGRA8_UNORM, 1, 4},
      {45, VF_UINT, 1, 1}, {46, VF_SINT, 1, 1}, {47, VF_UNORM, 1, 1}, {48, VF_SNORM, 1, 1},
      {49, VF_UINT, 2, 1}, {50, VF_SINT, 2, 1}, {51, VF_UNORM, 2, 1}, {52, VF_SNORM, 2, 1},
      {53, VF_HALF, 2, 1},
      {54, VF_RG11B10F, 4, 3}, {55, VF_RGB9E5, 4, 3},
   };
   for (unsigned i = 0; i < ARRAY_SIZE(tbl); i++) {
      if (tbl[i].f == f) {
         o->kind = tbl[i].k;
         o->comp_bytes = tbl[i].cb;
         o->ncomp = tbl[i].n;
         return true;
      }
   }
   return false;
}

bool
nm_mali_vertex_format_supported(uint32_t f)
{
   struct vf_info vi;
   return vf_lookup(f, &vi);
}

struct vp_state {
   const struct nm_mali_vertex_desc *vd;
   uint32_t *attribs_used, *buffers_used;
   char *err;
   size_t err_len;
   bool failed;
};

static unsigned
gcd_u(unsigned a, unsigned b)
{
   while (b) {
      unsigned t = a % b;
      a = b;
      b = t;
   }
   return a;
}

static bool
lower_vertex_input_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct vp_state *st = data;
   if (intr->intrinsic != nir_intrinsic_load_input)
      return false;
   const nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
   if (sem.location < VERT_ATTRIB_GENERIC0)
      return false;
   const unsigned a = sem.location - VERT_ATTRIB_GENERIC0;
   const unsigned comp0 = nir_intrinsic_component(intr);
   const nir_alu_type dest_type = nir_intrinsic_dest_type(intr);

   if (!st->vd) {
      if (!st->failed)
         snprintf(st->err, st->err_len,
                  "vertex shader reads [[stage_in]] attribute %u but the compile request has no vertex descriptor", a);
      st->failed = true;
      return false;
   }
   if (a >= NM_MALI_MAX_VERTEX_ATTRIBS || !(st->vd->attrib_mask & (1u << a))) {
      if (!st->failed)
         snprintf(st->err, st->err_len, "vertex attribute %u is not described by the vertex descriptor", a);
      st->failed = true;
      return false;
   }
   const struct nm_mali_vertex_attrib *at = &st->vd->attribs[a];
   struct vf_info vi;
   if (!vf_lookup(at->format, &vi)) {
      if (!st->failed)
         snprintf(st->err, st->err_len, "vertex attribute %u: unsupported MTLVertexFormat %u", a, at->format);
      st->failed = true;
      return false;
   }
   if (at->buffer_index >= NM_MALI_MAX_VERTEX_LAYOUTS || !(st->vd->layout_mask & (1u << at->buffer_index))) {
      if (!st->failed)
         snprintf(st->err, st->err_len, "vertex attribute %u: buffer layout %u missing from vertex descriptor", a,
                  at->buffer_index);
      st->failed = true;
      return false;
   }
   const struct nm_mali_vertex_layout *lay = &st->vd->layouts[at->buffer_index];
   if (lay->step_function > 2) {
      if (!st->failed)
         snprintf(st->err, st->err_len,
                  "vertex buffer %u: step function %u (per-patch / tessellation) is unsupported on this line",
                  at->buffer_index, lay->step_function);
      st->failed = true;
      return false;
   }
   *st->attribs_used |= 1u << a;
   *st->buffers_used |= 1u << at->buffer_index;

   b->cursor = nir_before_instr(&intr->instr);

   /* Element index. */
   nir_def *index;
   if (lay->step_function == 0) {
      index = nir_imm_int(b, 0);
   } else if (lay->step_function == 2) {
      nir_def *iid = nir_load_instance_id(b);
      if (lay->step_rate > 1)
         iid = nir_udiv_imm(b, iid, lay->step_rate);
      else if (lay->step_rate == 0)
         iid = nir_imm_int(b, 0);
      index = nir_iadd(b, nir_load_base_instance(b), iid);
   } else {
      index = nir_load_vertex_id(b);
   }

   nir_def *base = nm_mali_load_fau(b, 1, 64, NM_MALI_FAU_BUF_ADDR_BASE + 8u * at->buffer_index);
   nir_def *elem_off = nir_imul_imm(b, nir_u2u64(b, index), lay->stride);
   nir_def *addr = nir_iadd(b, nir_iadd_imm(b, base, at->offset), elem_off);

   /* Alignment the hardware may assume: buffer base is assumed >= 4-byte aligned. */
   unsigned align = gcd_u(gcd_u(at->offset, lay->stride ? lay->stride : 4096u), 4u);
   if (align == 0)
      align = 4;

   nir_def *raw[4] = {NULL, NULL, NULL, NULL};
   nir_def *val[4];
   const bool packed32 = vi.kind == VF_1010102_SNORM || vi.kind == VF_1010102_UNORM || vi.kind == VF_RG11B10F ||
                         vi.kind == VF_RGB9E5;
   if (packed32) {
      nir_def *w;
      if (align >= 4) {
         w = nir_load_global(b, 1, 32, addr, .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER, .align_mul = 4);
      } else {
         nir_def *lo = nir_load_global(b, 1, 16, addr, .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER, .align_mul = 2);
         nir_def *hi = nir_load_global(b, 1, 16, nir_iadd_imm(b, addr, 2),
                                       .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER, .align_mul = 2);
         w = nir_pack_32_2x16_split(b, lo, hi);
      }
      switch (vi.kind) {
      case VF_1010102_UNORM:
      case VF_1010102_SNORM: {
         static const unsigned bits[4] = {10, 10, 10, 2};
         nir_def *f;
         if (vi.kind == VF_1010102_UNORM)
            f = nir_format_unorm_to_float(b, nir_format_unpack_uint(b, w, bits, 4), bits);
         else
            f = nir_format_snorm_to_float(b, nir_format_unpack_sint(b, w, bits, 4), bits);
         for (unsigned c = 0; c < 4; c++)
            val[c] = nir_channel(b, f, c);
         break;
      }
      case VF_RG11B10F: {
         nir_def *f = nir_format_unpack_11f11f10f(b, w);
         for (unsigned c = 0; c < 3; c++)
            val[c] = nir_channel(b, f, c);
         val[3] = nir_imm_float(b, 1.0f);
         break;
      }
      default: { /* RGB9E5 */
         nir_def *f = nir_format_unpack_r9g9b9e5(b, w);
         for (unsigned c = 0; c < 3; c++)
            val[c] = nir_channel(b, f, c);
         val[3] = nir_imm_float(b, 1.0f);
         break;
      }
      }
   } else {
      const unsigned cb = vi.comp_bytes;
      for (unsigned c = 0; c < vi.ncomp; c++) {
         const unsigned calign = MIN2(gcd_u(align, cb) ? gcd_u(align, cb) : 1, cb);
         nir_def *caddr = c ? nir_iadd_imm(b, addr, c * cb) : addr;
         if (calign >= cb) {
            raw[c] = nir_load_global(b, 1, cb * 8, caddr, .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER,
                                     .align_mul = cb);
         } else {
            /* Byte-wise assemble an under-aligned component. */
            nir_def *acc = NULL;
            for (unsigned k = 0; k < cb; k++) {
               nir_def *by = nir_u2u32(b, nir_load_global(b, 1, 8, nir_iadd_imm(b, caddr, k),
                                                           .access = ACCESS_NON_WRITEABLE | ACCESS_CAN_REORDER,
                                                           .align_mul = 1));
               by = nir_ishl_imm(b, by, 8 * k);
               acc = acc ? nir_ior(b, acc, by) : by;
            }
            raw[c] = nir_u2uN(b, acc, cb * 8);
         }
      }
      for (unsigned c = 0; c < vi.ncomp; c++) {
         nir_def *r = raw[c];
         switch (vi.kind) {
         case VF_FLOAT: val[c] = r; break;
         case VF_HALF: val[c] = nir_f2f32(b, r); break;
         case VF_UNORM:
         case VF_BGRA8_UNORM:
            val[c] = nir_fmul_imm(b, nir_u2f32(b, r), 1.0 / (double)((1u << (cb * 8)) - 1u));
            break;
         case VF_SNORM:
            val[c] = nir_fmax(b, nir_fmul_imm(b, nir_i2f32(b, r), 1.0 / (double)((1u << (cb * 8 - 1)) - 1u)),
                              nir_imm_float(b, -1.0f));
            break;
         case VF_UINT: val[c] = nir_u2u32(b, r); break;
         case VF_SINT: val[c] = nir_i2i32(b, r); break;
         default: val[c] = r; break;
         }
      }
      if (vi.kind == VF_BGRA8_UNORM) {
         nir_def *t = val[0];
         val[0] = val[2];
         val[2] = t;
      }
      const bool is_int = vi.kind == VF_UINT || vi.kind == VF_SINT;
      for (unsigned c = vi.ncomp; c < 4; c++) {
         if (is_int)
            val[c] = nir_imm_int(b, c == 3 ? 1 : 0);
         else
            val[c] = nir_imm_float(b, c == 3 ? 1.0f : 0.0f);
      }
   }

   /* Convert to what the shader declared. */
   const bool fmt_int = vi.kind == VF_UINT || vi.kind == VF_SINT;
   const nir_alu_type base_t = nir_alu_type_get_base_type(dest_type);
   const unsigned dbits = intr->def.bit_size;
   nir_def *outc[4];
   for (unsigned c = 0; c < intr->def.num_components; c++) {
      unsigned src_c = comp0 + c;
      nir_def *v = src_c < 4 ? val[src_c] : (fmt_int ? nir_imm_int(b, 0) : nir_imm_float(b, 0.0f));
      if (base_t == nir_type_float) {
         if (fmt_int)
            v = vi.kind == VF_SINT ? nir_i2f32(b, v) : nir_u2f32(b, v);
         v = dbits == 32 ? v : nir_f2fN(b, v, dbits);
      } else {
         if (!fmt_int)
            v = base_t == nir_type_int ? nir_f2i32(b, v) : nir_f2u32(b, v);
         v = dbits == 32 ? v : (base_t == nir_type_int ? nir_i2iN(b, v, dbits) : nir_u2uN(b, v, dbits));
      }
      outc[c] = v;
   }
   nir_def_replace(&intr->def, nir_vec(b, outc, intr->def.num_components));
   return true;
}

bool
nm_mali_lower_vertex_pulling(nir_shader *nir, const struct nm_mali_vertex_desc *vd, uint32_t *attribs_used,
                             uint32_t *buffers_used, char *err, size_t err_len)
{
   if (nir->info.stage != MESA_SHADER_VERTEX)
      return true;
   struct vp_state st = {
      .vd = vd, .attribs_used = attribs_used, .buffers_used = buffers_used,
      .err = err, .err_len = err_len, .failed = false,
   };
   if (err_len)
      err[0] = 0;
   nir_shader_intrinsics_pass(nir, lower_vertex_input_intr, nir_metadata_control_flow, &st);
   nir->info.inputs_read &= ~BITFIELD64_RANGE(VERT_ATTRIB_GENERIC0, 16);
   nir->num_inputs = 0;
   return !st.failed;
}

/* ------------------------------------------------------------------------- */
/* Sysvals                                                                    */
/* ------------------------------------------------------------------------- */

static bool
lower_sysval_intr(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   uint32_t *used = data;
   enum nm_mali_sysval sv;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_num_workgroups: sv = NM_MALI_SYSVAL_NUM_WORKGROUPS; break;
   case nir_intrinsic_load_workgroup_size: sv = NM_MALI_SYSVAL_WORKGROUP_SIZE; break;
   case nir_intrinsic_load_base_workgroup_id: sv = NM_MALI_SYSVAL_BASE_WORKGROUP_ID; break;
   case nir_intrinsic_load_first_vertex: sv = NM_MALI_SYSVAL_FIRST_VERTEX; break;
   case nir_intrinsic_load_base_vertex: sv = NM_MALI_SYSVAL_BASE_VERTEX; break;
   case nir_intrinsic_load_base_instance: sv = NM_MALI_SYSVAL_BASE_INSTANCE; break;
   case nir_intrinsic_load_is_indexed_draw: sv = NM_MALI_SYSVAL_IS_INDEXED_DRAW; break;
   case nir_intrinsic_load_viewport_scale: sv = NM_MALI_SYSVAL_VIEWPORT_SCALE; break;
   case nir_intrinsic_load_viewport_offset: sv = NM_MALI_SYSVAL_VIEWPORT_OFFSET; break;
   case nir_intrinsic_load_noperspective_varyings_pan: sv = NM_MALI_SYSVAL_NOPERSPECTIVE_MASK; break;
   case nir_intrinsic_load_core_max_id_arm: sv = NM_MALI_SYSVAL_CORE_MAX_ID; break;
   case nir_intrinsic_load_rt_conversion_pan: {
      const unsigned rt = nir_intrinsic_base(intr) & 7u;
      *used |= 1u << NM_MALI_SYSVAL_RT_CONVERSION;
      b->cursor = nir_before_instr(&intr->instr);
      nir_def_replace(&intr->def, nm_mali_load_fau(b, 1, 32, nm_mali_sysval_offset(NM_MALI_SYSVAL_RT_CONVERSION) + 4u * rt));
      return true;
   }
   default:
      return false;
   }
   *used |= 1u << sv;
   b->cursor = nir_before_instr(&intr->instr);
   const unsigned nc = intr->def.num_components;
   nir_def *v = nm_mali_load_fau(b, nc, 32, nm_mali_sysval_offset(sv));
   if (intr->def.bit_size != 32)
      v = nir_u2uN(b, v, intr->def.bit_size);
   nir_def_replace(&intr->def, v);
   return true;
}

bool
nm_mali_lower_sysvals(nir_shader *nir, uint32_t *used_mask)
{
   return nir_shader_intrinsics_pass(nir, lower_sysval_intr, nir_metadata_control_flow, used_mask);
}

/* ------------------------------------------------------------------------- */
/* Honest-unsupported scan                                                    */
/* ------------------------------------------------------------------------- */

const char *
nm_mali_find_unsupported(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            switch (intr->intrinsic) {
            case nir_intrinsic_bindless_resource_ir3:
            case nir_intrinsic_load_ssbo:
            case nir_intrinsic_store_ssbo:
            case nir_intrinsic_ssbo_atomic:
            case nir_intrinsic_ssbo_atomic_swap:
            case nir_intrinsic_load_ubo:
            case nir_intrinsic_printf:
               return nir_intrinsic_infos[intr->intrinsic].name;
            case nir_intrinsic_global_atomic:
            case nir_intrinsic_global_atomic_swap:
            case nir_intrinsic_shared_atomic:
            case nir_intrinsic_shared_atomic_swap:
            case nir_intrinsic_image_atomic:
            case nir_intrinsic_bindless_image_atomic: {
               /* Valhall has no float atomics (bi_atom_opc_for_nir asserts): refuse honestly. */
               const nir_atomic_op op = nir_intrinsic_atomic_op(intr);
               if (op == nir_atomic_op_fadd || op == nir_atomic_op_fmin || op == nir_atomic_op_fmax ||
                   op == nir_atomic_op_fcmpxchg)
                  return "float atomic (no Valhall ATOM opcode)";
               break;
            }
            default:
               break;
            }
         }
      }
   }
   return NULL;
}

bool
nm_mali_prepare_merge_workgroups(nir_shader *nir, unsigned arch)
{
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
   if (nir->info.workgroup_size_variable || !valhall_can_merge_workgroups(nir))
      return false;
   nir->options = pan_get_nir_shader_compiler_options(arch, MESA_SHADER_COMPUTE, true);
   nir_foreach_function_impl(impl, nir)
      nir_progress(true, impl, ~nir_metadata_divergence);
   return true;
}

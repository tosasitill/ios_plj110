/* SPDX-License-Identifier: MIT */
/* NativeMetal V2 meta compute shaders (blit / fill / copy / mipmap) built directly with
 * nir_builder; no AIR involved.  ABI: include/x9nm_compiler.h "meta shaders" and
 * docs/p4-p6-contract.md section 4.  Compiled through the same Mali backend as AIR shaders
 * (compile_nir_mali), so FAU / resource-table conventions are identical. */
#include "mali_meta.h"

#include <string.h>

#include "compiler/glsl_types.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_format_convert.h"
#include "panfrost/compiler/pan_compiler.h"
#include "util/format/u_formats.h"

/* ------------------------------------------------------------------ pixel formats ---- */

bool
nm_meta_pixel_format_info(uint32_t f, struct nm_meta_format *o)
{
   memset(o, 0, sizeof(*o));
   static const struct { uint32_t f; uint8_t bpt, cls, comps, block; } tbl[] = {
      /* cls: 0 float/unorm/snorm, 1 sint, 2 uint, 3 sRGB, 4 compressed block, 5 depth/stencil */
      {1, 1, 0, 1, 1},
      {10, 1, 0, 1, 1}, {11, 1, 3, 1, 1}, {12, 1, 0, 1, 1}, {13, 1, 2, 1, 1}, {14, 1, 1, 1, 1},
      {20, 2, 0, 1, 1}, {22, 2, 0, 1, 1}, {23, 2, 2, 1, 1}, {24, 2, 1, 1, 1}, {25, 2, 0, 1, 1},
      {30, 2, 0, 2, 1}, {31, 2, 3, 2, 1}, {32, 2, 0, 2, 1}, {33, 2, 2, 2, 1}, {34, 2, 1, 2, 1},
      {40, 2, 0, 3, 1}, {41, 2, 0, 4, 1}, {42, 2, 0, 4, 1}, {43, 2, 0, 4, 1},
      {53, 4, 2, 1, 1}, {54, 4, 1, 1, 1}, {55, 4, 0, 1, 1},
      {60, 4, 0, 2, 1}, {62, 4, 0, 2, 1}, {63, 4, 2, 2, 1}, {64, 4, 1, 2, 1}, {65, 4, 0, 2, 1},
      {70, 4, 0, 4, 1}, {71, 4, 3, 4, 1}, {72, 4, 0, 4, 1}, {73, 4, 2, 4, 1}, {74, 4, 1, 4, 1},
      {80, 4, 0, 4, 1}, {81, 4, 3, 4, 1},
      {90, 4, 0, 4, 1}, {91, 4, 2, 4, 1}, {92, 4, 0, 3, 1}, {93, 4, 0, 3, 1}, {94, 4, 0, 4, 1},
      {103, 8, 2, 2, 1}, {104, 8, 1, 2, 1}, {105, 8, 0, 2, 1},
      {110, 8, 0, 4, 1}, {112, 8, 0, 4, 1}, {113, 8, 2, 4, 1}, {114, 8, 1, 4, 1}, {115, 8, 0, 4, 1},
      {123, 16, 2, 4, 1}, {124, 16, 1, 4, 1}, {125, 16, 0, 4, 1},
      /* BC */
      {130, 8, 4, 4, 4}, {131, 8, 4, 4, 4}, {132, 16, 4, 4, 4}, {133, 16, 4, 4, 4},
      {134, 16, 4, 4, 4}, {135, 16, 4, 4, 4}, {140, 8, 4, 1, 4}, {141, 8, 4, 1, 4},
      {142, 16, 4, 2, 4}, {143, 16, 4, 2, 4}, {150, 16, 4, 3, 4}, {151, 16, 4, 3, 4},
      {152, 16, 4, 4, 4}, {153, 16, 4, 4, 4},
      /* EAC / ETC2 */
      {170, 8, 4, 1, 4}, {172, 8, 4, 1, 4}, {174, 16, 4, 2, 4}, {176, 16, 4, 2, 4},
      {178, 16, 4, 4, 4}, {179, 16, 4, 4, 4}, {180, 8, 4, 3, 4}, {181, 8, 4, 3, 4},
      {182, 8, 4, 4, 4}, {183, 8, 4, 4, 4},
      /* depth / stencil */
      {250, 2, 5, 1, 1}, {252, 4, 5, 1, 1}, {253, 1, 5, 1, 1}, {255, 4, 5, 2, 1}, {260, 8, 5, 2, 1},
      {261, 8, 5, 2, 1}, {262, 4, 5, 2, 1},
      /* extended range */
      {552, 8, 0, 4, 1}, {553, 8, 3, 4, 1}, {554, 4, 0, 3, 1}, {555, 4, 3, 3, 1},
   };
   for (unsigned i = 0; i < ARRAY_SIZE(tbl); i++) {
      if (tbl[i].f == f) {
         o->bytes_per_texel = tbl[i].bpt;
         o->cls = tbl[i].cls;
         o->comps = tbl[i].comps;
         o->block = tbl[i].block;
         return true;
      }
   }
   /* ASTC LDR / sRGB (186..217) and HDR (222..235): 16-byte blocks. */
   if ((f >= 186 && f <= 217) || (f >= 222 && f <= 235)) {
      o->bytes_per_texel = 16;
      o->cls = NM_META_CLS_BLOCK;
      o->comps = 4;
      o->block = 4; /* block footprint varies; copies work in block units */
      return true;
   }
   return false;
}

/* Raw uint view format of a given texel size. */
static enum pipe_format
raw_pipe_format(unsigned bpt)
{
   switch (bpt) {
   case 1: return PIPE_FORMAT_R8_UINT;
   case 2: return PIPE_FORMAT_R16_UINT;
   case 4: return PIPE_FORMAT_R32_UINT;
   case 8: return PIPE_FORMAT_R32G32_UINT;
   default: return PIPE_FORMAT_R32G32B32A32_UINT;
   }
}

uint32_t
nm_meta_raw_mtl_format(unsigned bpt)
{
   switch (bpt) {
   case 1: return 13;  /* R8Uint */
   case 2: return 23;  /* R16Uint */
   case 4: return 53;  /* R32Uint */
   case 8: return 103; /* RG32Uint */
   default: return 123; /* RGBA32Uint */
   }
}

/* ------------------------------------------------------------------------ helpers ---- */

static nir_def *
fau32(nir_builder *b, unsigned rel)
{
   return nir_load_push_constant(b, 1, 32, nir_imm_int(b, NM_META_FAU_BASE + rel), .base = 0, .range = 0,
                                 .align_mul = 4, .align_offset = 0);
}

static nir_def *
fau64(nir_builder *b, unsigned rel)
{
   return nir_load_push_constant(b, 1, 64, nir_imm_int(b, NM_META_FAU_BASE + rel), .base = 0, .range = 0,
                                 .align_mul = 4, .align_offset = 0);
}

static nir_def *
fau_u3(nir_builder *b, unsigned rel)
{
   return nir_vec3(b, fau32(b, rel), fau32(b, rel + 4), fau32(b, rel + 8));
}

static nir_shader *
begin_cs(nir_builder *b, const nir_shader_compiler_options *opts, const char *name, unsigned x, unsigned y)
{
   *b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, opts, "%s", name);
   nir_shader *s = b->shader;
   s->info.workgroup_size[0] = x;
   s->info.workgroup_size[1] = y;
   s->info.workgroup_size[2] = 1;
   s->info.workgroup_size_variable = false;
   s->info.internal = true;
   return s;
}

static nir_def *
gid3(nir_builder *b)
{
   return nir_load_global_invocation_id(b, 32);
}

static enum glsl_sampler_dim
glsl_dim(unsigned dim)
{
   switch (dim) {
   case 1: return GLSL_SAMPLER_DIM_1D;
   case 3: return GLSL_SAMPLER_DIM_3D;
   default: return GLSL_SAMPLER_DIM_2D;
   }
}

static unsigned
dim_coords(unsigned dim)
{
   return dim == 1 ? 1 : (dim == 2 ? 2 : 3);
}

static nir_def *
coords_for(nir_builder *b, nir_def *v3, unsigned dim)
{
   switch (dim_coords(dim)) {
   case 1: return nir_channel(b, v3, 0);
   case 2: return nir_trim_vector(b, v3, 2);
   default: return v3;
   }
}

/* true when gid < size on every axis */
static nir_def *
in_bounds(nir_builder *b, nir_def *gid, nir_def *size)
{
   nir_def *c = nir_ult(b, gid, size);
   return nir_iand(b, nir_iand(b, nir_channel(b, c, 0), nir_channel(b, c, 1)), nir_channel(b, c, 2));
}

static nir_def *
tex_handle(nir_builder *b, unsigned index)
{
   return nir_imm_int(b, (int)pan_res_handle(NM_META_TEXTURE_TABLE, index));
}

static nir_def *
smp_handle(nir_builder *b, unsigned index)
{
   return nir_imm_int(b, (int)pan_res_handle(NM_META_SAMPLER_TABLE, index));
}

/* texelFetch(TEXTURE[index], coord, lod) -> 4 x 32-bit */
static nir_def *
txf(nir_builder *b, unsigned index, nir_def *coord, unsigned dim, nir_def *lod, nir_alu_type type)
{
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, 3);
   tex->op = nir_texop_txf;
   tex->sampler_dim = glsl_dim(dim);
   tex->is_array = dim == 4;
   tex->dest_type = type;
   tex->coord_components = (uint8_t)coord->num_components;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, tex_handle(b, index));
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
   tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(b, &tex->instr);
   return &tex->def;
}

/* textureLod(TEXTURE[t], SAMPLER[s], coord, lod) -> vec4 */
static nir_def *
txl(nir_builder *b, unsigned t, unsigned s, nir_def *coord, unsigned dim, nir_def *lod)
{
   nir_tex_instr *tex = nir_tex_instr_create(b->shader, 4);
   tex->op = nir_texop_txl;
   tex->sampler_dim = glsl_dim(dim);
   tex->is_array = dim == 4;
   tex->dest_type = nir_type_float32;
   tex->coord_components = (uint8_t)coord->num_components;
   tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, tex_handle(b, t));
   tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_sampler_handle, smp_handle(b, s));
   tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
   tex->src[3] = nir_tex_src_for_ssa(nir_tex_src_lod, lod);
   nir_def_init(&tex->instr, &tex->def, 4, 32);
   nir_builder_instr_insert(b, &tex->instr);
   return &tex->def;
}

/* imageStore(TEXTURE[index], coord, data) */
static void
image_store(nir_builder *b, unsigned index, nir_def *v3, unsigned dim, nir_def *data, enum pipe_format fmt,
            nir_alu_type type)
{
   nir_def *c4 = nir_vec4(b, nir_channel(b, v3, 0), nir_channel(b, v3, 1), nir_channel(b, v3, 2), nir_imm_int(b, 0));
   if (dim == 1)
      c4 = nir_vec4(b, nir_channel(b, v3, 0), nir_imm_int(b, 0), nir_imm_int(b, 0), nir_imm_int(b, 0));
   else if (dim == 2)
      c4 = nir_vec4(b, nir_channel(b, v3, 0), nir_channel(b, v3, 1), nir_imm_int(b, 0), nir_imm_int(b, 0));
   nir_bindless_image_store(b, tex_handle(b, index), c4, nir_imm_int(b, 0), data, nir_imm_int(b, 0),
                            .image_dim = glsl_dim(dim), .image_array = dim == 4, .format = fmt,
                            .src_type = type, .access = ACCESS_NON_READABLE);
}

/* ---------------------------------------------------------------- buffer kernels ---- */

/* 4 bytes per invocation: aligned word fast path, byte-wise for misalignment and the tail. */
static void
build_fill_buffer(nir_builder *b)
{
   nir_def *dst = fau64(b, 0);
   nir_def *bytes = fau64(b, 8);
   nir_def *pattern = fau32(b, 16);
   nir_def *i = nir_u2u64(b, nir_channel(b, gid3(b), 0));
   nir_def *off = nir_imul_imm(b, i, 4);
   nir_push_if(b, nir_ult(b, off, bytes));
   {
      nir_def *addr = nir_iadd(b, dst, off);
      nir_def *full = nir_uge(b, nir_isub(b, bytes, off), nir_imm_int64(b, 4));
      nir_def *aligned = nir_ieq_imm(b, nir_iand_imm(b, dst, 3), 0);
      nir_push_if(b, nir_iand(b, full, aligned));
      {
         nir_store_global(b, pattern, addr, .align_mul = 4, .write_mask = 0x1);
      }
      nir_push_else(b, NULL);
      {
         for (unsigned k = 0; k < 4; k++) {
            nir_def *o = nir_iadd_imm(b, off, k);
            nir_push_if(b, nir_ult(b, o, bytes));
            nir_def *sh = nir_imul_imm(b, nir_u2u32(b, nir_iand_imm(b, o, 3)), 8);
            nir_def *byte = nir_u2u8(b, nir_ushr(b, pattern, sh));
            nir_store_global(b, byte, nir_iadd(b, dst, o), .align_mul = 1, .write_mask = 0x1);
            nir_pop_if(b, NULL);
         }
      }
      nir_pop_if(b, NULL);
   }
   nir_pop_if(b, NULL);
}

static void
build_copy_buffer(nir_builder *b)
{
   nir_def *src = fau64(b, 0);
   nir_def *dst = fau64(b, 8);
   nir_def *bytes = fau64(b, 16);
   nir_def *i = nir_u2u64(b, nir_channel(b, gid3(b), 0));
   nir_def *off = nir_imul_imm(b, i, 4);
   nir_push_if(b, nir_ult(b, off, bytes));
   {
      nir_def *full = nir_uge(b, nir_isub(b, bytes, off), nir_imm_int64(b, 4));
      nir_def *aligned = nir_ieq_imm(b, nir_iand_imm(b, nir_ior(b, src, dst), 3), 0);
      nir_push_if(b, nir_iand(b, full, aligned));
      {
         nir_def *v = nir_load_global(b, 1, 32, nir_iadd(b, src, off), .align_mul = 4);
         nir_store_global(b, v, nir_iadd(b, dst, off), .align_mul = 4, .write_mask = 0x1);
      }
      nir_push_else(b, NULL);
      {
         for (unsigned k = 0; k < 4; k++) {
            nir_def *o = nir_iadd_imm(b, off, k);
            nir_push_if(b, nir_ult(b, o, bytes));
            nir_def *v = nir_load_global(b, 1, 8, nir_iadd(b, src, o), .align_mul = 1);
            nir_store_global(b, v, nir_iadd(b, dst, o), .align_mul = 1, .write_mask = 0x1);
            nir_pop_if(b, NULL);
         }
      }
      nir_pop_if(b, NULL);
   }
   nir_pop_if(b, NULL);
}

/* ----------------------------------------------------------------- image kernels ---- */

/* Load one raw texel (bpt bytes) from buffer address addr into a uvec4 (unused comps 0). */
static nir_def *
load_raw_texel(nir_builder *b, nir_def *addr, unsigned bpt)
{
   nir_def *z = nir_imm_int(b, 0);
   switch (bpt) {
   case 1: return nir_vec4(b, nir_u2u32(b, nir_load_global(b, 1, 8, addr, .align_mul = 1)), z, z, z);
   case 2: return nir_vec4(b, nir_u2u32(b, nir_load_global(b, 1, 16, addr, .align_mul = 2)), z, z, z);
   case 4: return nir_vec4(b, nir_load_global(b, 1, 32, addr, .align_mul = 4), z, z, z);
   case 8: {
      nir_def *v = nir_load_global(b, 2, 32, addr, .align_mul = 4);
      return nir_vec4(b, nir_channel(b, v, 0), nir_channel(b, v, 1), z, z);
   }
   default: return nir_load_global(b, 4, 32, addr, .align_mul = 4);
   }
}

static void
store_raw_texel(nir_builder *b, nir_def *addr, nir_def *v, unsigned bpt)
{
   switch (bpt) {
   case 1: nir_store_global(b, nir_u2u8(b, nir_channel(b, v, 0)), addr, .align_mul = 1, .write_mask = 0x1); break;
   case 2: nir_store_global(b, nir_u2u16(b, nir_channel(b, v, 0)), addr, .align_mul = 2, .write_mask = 0x1); break;
   case 4: nir_store_global(b, nir_channel(b, v, 0), addr, .align_mul = 4, .write_mask = 0x1); break;
   case 8: nir_store_global(b, nir_trim_vector(b, v, 2), addr, .align_mul = 4, .write_mask = 0x3); break;
   default: nir_store_global(b, v, addr, .align_mul = 4, .write_mask = 0xf); break;
   }
}

/* params: u64 buffer_va @0; u32 bytes_per_row @8; u32 bytes_per_image @12; u32 origin[3] @16; u32 size[3] @28 */
static void
build_buffer_image(nir_builder *b, unsigned dim, unsigned bpt, bool to_image)
{
   nir_def *va = fau64(b, 0);
   nir_def *bpr = fau32(b, 8);
   nir_def *bpi = fau32(b, 12);
   nir_def *origin = fau_u3(b, 16);
   nir_def *size = fau_u3(b, 28);
   nir_def *gid = gid3(b);
   nir_push_if(b, in_bounds(b, gid, size));
   {
      nir_def *x = nir_channel(b, gid, 0), *y = nir_channel(b, gid, 1), *z = nir_channel(b, gid, 2);
      nir_def *off = nir_iadd(b, nir_iadd(b, nir_imul(b, nir_u2u64(b, z), nir_u2u64(b, bpi)),
                                          nir_imul(b, nir_u2u64(b, y), nir_u2u64(b, bpr))),
                              nir_imul_imm(b, nir_u2u64(b, x), bpt));
      nir_def *addr = nir_iadd(b, va, off);
      nir_def *ic = nir_iadd(b, gid, origin);
      if (to_image) {
         image_store(b, 1, ic, dim, load_raw_texel(b, addr, bpt), raw_pipe_format(bpt), nir_type_uint32);
      } else {
         nir_def *t = txf(b, 0, coords_for(b, ic, dim == 4 ? 3 : dim), dim, nir_imm_int(b, 0), nir_type_uint32);
         store_raw_texel(b, addr, t, bpt);
      }
   }
   nir_pop_if(b, NULL);
}

/* params: u32 src_origin[3] @0; u32 dst_origin[3] @12; u32 size[3] @24 */
static void
build_copy_image(nir_builder *b, unsigned dim, unsigned bpt)
{
   nir_def *so = fau_u3(b, 0);
   nir_def *dO = fau_u3(b, 12);
   nir_def *size = fau_u3(b, 24);
   nir_def *gid = gid3(b);
   nir_push_if(b, in_bounds(b, gid, size));
   {
      nir_def *sc = nir_iadd(b, gid, so);
      nir_def *t = txf(b, 0, coords_for(b, sc, dim == 4 ? 3 : dim), dim, nir_imm_int(b, 0), nir_type_uint32);
      image_store(b, 1, nir_iadd(b, gid, dO), dim, t, raw_pipe_format(bpt), nir_type_uint32);
   }
   nir_pop_if(b, NULL);
}

/* params: u32 dst_size[3] @0; u32 src_level @12; u32 dst_level @16 */
static void
build_downsample(nir_builder *b, unsigned dim, const struct nm_meta_format *fmt, enum pipe_format store_fmt)
{
   nir_def *dsize = fau_u3(b, 0);
   nir_def *src_level = fau32(b, 12);
   nir_def *gid = gid3(b);
   nir_push_if(b, in_bounds(b, gid, dsize));
   {
      nir_def *out;
      if (fmt->cls == NM_META_CLS_SINT || fmt->cls == NM_META_CLS_UINT) {
         /* 2x2 (2x2x2 for 3D) box with clamping at odd edges. */
         const nir_alu_type t = fmt->cls == NM_META_CLS_SINT ? nir_type_int32 : nir_type_uint32;
         nir_tex_instr *qs = nir_tex_instr_create(b->shader, 2);
         qs->op = nir_texop_txs;
         qs->sampler_dim = glsl_dim(dim);
         qs->is_array = dim == 4;
         qs->dest_type = nir_type_uint32;
         qs->src[0] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, tex_handle(b, 0));
         qs->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, src_level);
         const unsigned qn = nir_tex_instr_dest_size(qs);
         nir_def_init(&qs->instr, &qs->def, qn, 32);
         nir_builder_instr_insert(b, &qs->instr);
         nir_def *ssz = nir_pad_vector_imm_int(b, &qs->def, 1, 3);
         nir_def *smax = nir_isub(b, nir_umax(b, ssz, nir_imm_ivec3(b, 1, 1, 1)), nir_imm_ivec3(b, 1, 1, 1));
         const unsigned nz = dim == 3 ? 2 : 1;
         const unsigned ny = dim == 1 ? 1 : 2;
         nir_def *acc = NULL;
         for (unsigned dz = 0; dz < nz; dz++)
            for (unsigned dy = 0; dy < ny; dy++)
               for (unsigned dx = 0; dx < 2; dx++) {
                  nir_def *c = nir_iadd(b, nir_imul_imm(b, gid, 2), nir_imm_ivec3(b, dx, dy, dz));
                  if (dim == 4) /* layer is not scaled */
                     c = nir_vec3(b, nir_channel(b, c, 0), nir_channel(b, c, 1), nir_channel(b, gid, 2));
                  c = nir_umin(b, c, smax);
                  nir_def *v = txf(b, 0, coords_for(b, c, dim == 4 ? 3 : dim), dim, src_level, t);
                  if (t == nir_type_int32)
                     v = nir_i2i64(b, v);
                  else
                     v = nir_u2u64(b, v);
                  acc = acc ? nir_iadd(b, acc, v) : v;
               }
         const unsigned n = 2 * ny * nz;
         out = t == nir_type_int32 ? nir_i2i32(b, nir_idiv(b, acc, nir_imm_int64(b, n)))
                                   : nir_u2u32(b, nir_udiv_imm(b, acc, n));
         image_store(b, 1, gid, dim, out, store_fmt, t);
      } else {
         /* Bilinear (trilinear for 3D) sample at the centre of the 2x2 footprint of src_level. */
         nir_def *fs = nir_u2f32(b, dsize);
         nir_def *uv = nir_fdiv(b, nir_fadd_imm(b, nir_u2f32(b, gid), 0.5), fs);
         nir_def *coord;
         if (dim == 1)
            coord = nir_channel(b, uv, 0);
         else if (dim == 2)
            coord = nir_trim_vector(b, uv, 2);
         else if (dim == 4)
            coord = nir_vec3(b, nir_channel(b, uv, 0), nir_channel(b, uv, 1), nir_u2f32(b, nir_channel(b, gid, 2)));
         else
            coord = uv;
         out = txl(b, 0, 0, coord, dim, nir_u2f32(b, src_level));
         if (fmt->cls == NM_META_CLS_SRGB) {
            /* the destination is the linear alias of an sRGB format: encode by hand */
            nir_def *rgb = nir_format_linear_to_srgb(b, nir_trim_vector(b, out, 3));
            out = nir_vec4(b, nir_channel(b, rgb, 0), nir_channel(b, rgb, 1), nir_channel(b, rgb, 2),
                           nir_channel(b, out, 3));
         }
         image_store(b, 1, gid, dim, out, store_fmt, nir_type_float32);
      }
   }
   nir_pop_if(b, NULL);
}

/* --------------------------------------------------------------------- entry point ---- */

/* ------------------------------------------------------------ preload shaders ---- */

static void set_err(char *err, size_t n, const char *msg, uint32_t v);

static nir_shader *
begin_fs(nir_builder *b, const nir_shader_compiler_options *opts, const char *name)
{
   *b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, opts, "%s", name);
   b->shader->info.internal = true;
   return b->shader;
}

/* frag_coord.xy as integer texel coordinates (pixel centres truncate to the pixel). */
static nir_def *
frag_texel_coord(nir_builder *b)
{
   return nir_f2i32(b, nir_trim_vector(b, nir_load_frag_coord(b), 2));
}

/* Colour / depth / stencil output of a fragment shader with the dense base the backend expects. */
static void
frag_store(nir_builder *b, nir_def *v, unsigned base, gl_frag_result loc, unsigned mask, nir_alu_type t)
{
   nir_io_semantics sem = {0};
   sem.location = loc;
   sem.num_slots = 1;
   nir_store_output(b, v, nir_imm_int(b, 0), .base = base, .write_mask = mask, .src_type = t, .io_semantics = sem);
   b->shader->info.outputs_written |= 1ull << loc;
   b->shader->num_outputs = b->shader->num_outputs > base + 1 ? b->shader->num_outputs : base + 1;
}

/* PRELOAD_COLOR_MRT: every loaded colour output i <- TEXTURE k, where k counts the loaded outputs below i. Each output
 * is a texel fetch at the fragment's pixel, written back unchanged (PanVK preloads all bound RTs with one shader). */
static nir_shader *
build_preload_mrt(const struct nm_meta_request *rq, const nir_shader_compiler_options *opts, struct nm_meta_layout *out,
                  char *err, size_t err_len)
{
   if (rq->rt_mask == 0 || (rq->rt_mask >> NM_META_MAX_RT) != 0 || rq->flags != 0) {
      set_err(err, err_len, "colour preload mask 0x%x (need 1..255, no flags)", rq->rt_mask);
      return NULL;
   }
   /* Validate every loaded format before any builder state exists. */
   for (unsigned i = 0; i < NM_META_MAX_RT; i++) {
      if (!(rq->rt_mask & (1u << i)))
         continue;
      struct nm_meta_format fmt;
      if (!nm_meta_pixel_format_info(rq->rt_formats[i], &fmt) || fmt.cls == NM_META_CLS_BLOCK ||
          fmt.cls == NM_META_CLS_DEPTH) {
         set_err(err, err_len, "MTLPixelFormat %u has no colour preload path", rq->rt_formats[i]);
         return NULL;
      }
   }
   nir_builder b;
   nir_shader *s = begin_fs(&b, opts, "x9nm_meta_preload_color_mrt");
   nir_def *coord = frag_texel_coord(&b);
   unsigned tex = 0;
   for (unsigned i = 0; i < NM_META_MAX_RT; i++) {
      if (!(rq->rt_mask & (1u << i)))
         continue;
      struct nm_meta_format fmt;
      nm_meta_pixel_format_info(rq->rt_formats[i], &fmt);
      const nir_alu_type t = fmt.cls == NM_META_CLS_SINT   ? nir_type_int32
                             : fmt.cls == NM_META_CLS_UINT ? nir_type_uint32
                                                           : nir_type_float32;
      nir_def *texel = txf(&b, tex, coord, 2, nir_imm_int(&b, 0), t);
      frag_store(&b, texel, i, FRAG_RESULT_DATA0 + i, 0xf, t);
      out->rt_bytes[i] = fmt.bytes_per_texel;
      tex++;
   }
   out->rt_mask = rq->rt_mask;
   out->fragment = true;
   nir_validate_shader(s, "x9nm meta preload mrt");
   return s;
}

/* Preload (LOAD) fragment shaders: the attachment's current contents are texel-fetched at the
 * fragment's pixel and written back unchanged (PanVK preload shader, panvk_vX_cmd_frame_shaders.c). */
static nir_shader *
build_preload(const struct nm_meta_request *rq, const nir_shader_compiler_options *opts, struct nm_meta_layout *out,
              char *err, size_t err_len)
{
   nir_builder b;
   nir_shader *s;
   if (rq->kind == NM_META_PRELOAD_COLOR) {
      struct nm_meta_format fmt;
      if (rq->flags != 0) {
         set_err(err, err_len, "unknown meta flags 0x%x", rq->flags);
         return NULL;
      }
      if (!nm_meta_pixel_format_info(rq->pixel_format, &fmt) || fmt.cls == NM_META_CLS_BLOCK ||
          fmt.cls == NM_META_CLS_DEPTH) {
         set_err(err, err_len, "MTLPixelFormat %u has no colour preload path", rq->pixel_format);
         return NULL;
      }
      const nir_alu_type t = fmt.cls == NM_META_CLS_SINT   ? nir_type_int32
                             : fmt.cls == NM_META_CLS_UINT ? nir_type_uint32
                                                           : nir_type_float32;
      s = begin_fs(&b, opts, "x9nm_meta_preload_color");
      nir_def *texel = txf(&b, 0, frag_texel_coord(&b), 2, nir_imm_int(&b, 0), t);
      frag_store(&b, texel, 0, FRAG_RESULT_DATA0, 0xf, t);
      out->src_texture = true;
      out->bytes_per_texel = fmt.bytes_per_texel;
   } else {
      const unsigned all = NM_META_PRELOAD_DEPTH | NM_META_PRELOAD_STENCIL;
      if ((rq->flags & ~all) != 0 || (rq->flags & all) == 0) {
         set_err(err, err_len, "preload depth/stencil flags 0x%x (need depth and/or stencil)", rq->flags);
         return NULL;
      }
      s = begin_fs(&b, opts, "x9nm_meta_preload_zs");
      nir_def *c = frag_texel_coord(&b);
      unsigned base = 0;
      if (rq->flags & NM_META_PRELOAD_DEPTH) {
         nir_def *d = txf(&b, 0, c, 2, nir_imm_int(&b, 0), nir_type_float32);
         frag_store(&b, nir_channel(&b, d, 0), base++, FRAG_RESULT_DEPTH, 0x1, nir_type_float32);
         out->src_texture = true;
         out->bytes_per_texel = 4;
      }
      if (rq->flags & NM_META_PRELOAD_STENCIL) {
         nir_def *st = txf(&b, 1, c, 2, nir_imm_int(&b, 0), nir_type_uint32);
         frag_store(&b, nir_channel(&b, st, 0), base++, FRAG_RESULT_STENCIL, 0x1, nir_type_uint32);
         out->src_stencil = true;
         if (!out->bytes_per_texel)
            out->bytes_per_texel = 1;
      }
   }
   out->fragment = true;
   nir_validate_shader(s, "x9nm meta preload");
   return s;
}

static void
set_err(char *err, size_t n, const char *msg, uint32_t v)
{
   if (n)
      snprintf(err, n, msg, v);
}

nir_shader *
nm_meta_build(const struct nm_meta_request *rq, const nir_shader_compiler_options *opts, struct nm_meta_layout *out,
              char *err, size_t err_len)
{
   memset(out, 0, sizeof(*out));
   if (rq->kind == NM_META_PRELOAD_COLOR_MRT)
      return build_preload_mrt(rq, opts, out, err, err_len);
   if (rq->kind == NM_META_PRELOAD_COLOR || rq->kind == NM_META_PRELOAD_ZS)
      return build_preload(rq, opts, out, err, err_len);
   const bool buffer_kind = rq->kind == NM_META_FILL_BUFFER || rq->kind == NM_META_COPY_BUFFER;
   struct nm_meta_format fmt;
   memset(&fmt, 0, sizeof(fmt));
   unsigned dim = rq->dim;
   if (!buffer_kind) {
      if (rq->kind < NM_META_FILL_BUFFER || rq->kind > NM_META_DOWNSAMPLE_IMAGE) {
         set_err(err, err_len, "unknown meta kind %u", rq->kind);
         return NULL;
      }
      if (dim < 1 || dim > 4) {
         set_err(err, err_len, "meta image dim %u (expected 1, 2, 3 or 4 = 2D array)", dim);
         return NULL;
      }
      if (!nm_meta_pixel_format_info(rq->pixel_format, &fmt)) {
         set_err(err, err_len, "MTLPixelFormat %u has no Mali v14 meta path (PVRTC / 4:2:2 / unknown)",
                 rq->pixel_format);
         return NULL;
      }
      if (rq->kind == NM_META_DOWNSAMPLE_IMAGE && (fmt.cls == NM_META_CLS_BLOCK || fmt.cls == NM_META_CLS_DEPTH)) {
         set_err(err, err_len, "mipmap generation is not defined for compressed / depth MTLPixelFormat %u",
                 rq->pixel_format);
         return NULL;
      }
   } else if (rq->kind != NM_META_FILL_BUFFER && rq->kind != NM_META_COPY_BUFFER) {
      set_err(err, err_len, "unknown meta kind %u", rq->kind);
      return NULL;
   }
   if (rq->flags != 0) {
      set_err(err, err_len, "unknown meta flags 0x%x", rq->flags);
      return NULL;
   }

   nir_builder b;
   static const char *names[] = {"", "x9nm_meta_fill_buffer", "x9nm_meta_copy_buffer",
                                 "x9nm_meta_copy_buffer_to_image", "x9nm_meta_copy_image_to_buffer",
                                 "x9nm_meta_copy_image", "x9nm_meta_downsample_image"};
   const unsigned wx = buffer_kind ? 64 : 8, wy = buffer_kind ? 1 : 8;
   nir_shader *s = begin_cs(&b, opts, names[rq->kind], wx, wy);
   out->local_size[0] = wx;
   out->local_size[1] = wy;
   out->local_size[2] = 1;
   out->bytes_per_texel = fmt.bytes_per_texel;
   out->raw_view_format = buffer_kind ? 0 : nm_meta_raw_mtl_format(fmt.bytes_per_texel);

   switch (rq->kind) {
   case NM_META_FILL_BUFFER: build_fill_buffer(&b); out->param_bytes = 24; break;
   case NM_META_COPY_BUFFER: build_copy_buffer(&b); out->param_bytes = 24; break;
   case NM_META_COPY_BUFFER_TO_IMAGE:
      build_buffer_image(&b, dim, fmt.bytes_per_texel, true);
      out->param_bytes = 40;
      out->dst_image = true;
      break;
   case NM_META_COPY_IMAGE_TO_BUFFER:
      build_buffer_image(&b, dim, fmt.bytes_per_texel, false);
      out->param_bytes = 40;
      out->src_texture = true;
      break;
   case NM_META_COPY_IMAGE:
      build_copy_image(&b, dim, fmt.bytes_per_texel);
      out->param_bytes = 36;
      out->src_texture = true;
      out->dst_image = true;
      break;
   case NM_META_DOWNSAMPLE_IMAGE: {
      enum pipe_format store_fmt = PIPE_FORMAT_NONE; /* typed store: conversion from the descriptor */
      build_downsample(&b, dim, &fmt, store_fmt);
      out->param_bytes = 20;
      out->src_texture = true;
      out->src_sampler = fmt.cls != NM_META_CLS_SINT && fmt.cls != NM_META_CLS_UINT;
      out->dst_image = true;
      out->raw_view_format = 0; /* typed views (sRGB -> its linear alias for the destination) */
      break;
   }
   default: break;
   }
   nir_validate_shader(s, "x9nm meta");
   return s;
}

/* SPDX-License-Identifier: MIT */
/* NIR builders for the NativeMetal V2 meta compute shaders (see plj110nm_compiler.h). */
#ifndef NM_MALI_META_H
#define NM_MALI_META_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "compiler/nir/nir.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NM_META_FAU_BASE      576u /* == PLJ110NMC_META_FAU_BASE */
#define NM_META_PARAM_BYTES   64u
#define NM_META_TEXTURE_TABLE 1u   /* == mali::kTextureTable */
#define NM_META_SAMPLER_TABLE 2u   /* == mali::kSamplerTable */

enum nm_meta_kind {
   NM_META_FILL_BUFFER = 1,
   NM_META_COPY_BUFFER = 2,
   NM_META_COPY_BUFFER_TO_IMAGE = 3,
   NM_META_COPY_IMAGE_TO_BUFFER = 4,
   NM_META_COPY_IMAGE = 5,
   NM_META_DOWNSAMPLE_IMAGE = 6,
   NM_META_PRELOAD_COLOR = 7, /* fragment: colour output 0 <- TEXTURE 0 texel fetch */
   NM_META_PRELOAD_ZS = 8,    /* fragment: depth <- TEXTURE 0, stencil <- TEXTURE 1 (flags) */
   NM_META_PRELOAD_COLOR_MRT = 9, /* fragment: loaded outputs <- TEXTURE k (k-th loaded output, ascending) */
   NM_META_RESOLVE_COLOR = 10,    /* fragment: colour 0 <- average (sample 0 for integers) of TEXTURE 0's samples */
};

#define NM_META_MAX_RT 8 /* == PLJ110NMC_META_MAX_RT */

#define NM_META_PRELOAD_DEPTH 1u   /* == PLJ110NMC_META_FLAG_PRELOAD_DEPTH */
#define NM_META_PRELOAD_STENCIL 2u /* == PLJ110NMC_META_FLAG_PRELOAD_STENCIL */
#define NM_META_FLAG_SAMPLES_2 4u  /* == PLJ110NMC_META_FLAG_SAMPLES_2 */
#define NM_META_FLAG_SAMPLES_4 8u  /* == PLJ110NMC_META_FLAG_SAMPLES_4 */
#define NM_META_FLAG_SAMPLES_MASK 12u

enum nm_meta_cls {
   NM_META_CLS_FLOAT = 0,
   NM_META_CLS_SINT = 1,
   NM_META_CLS_UINT = 2,
   NM_META_CLS_SRGB = 3,
   NM_META_CLS_BLOCK = 4,
   NM_META_CLS_DEPTH = 5,
};

struct nm_meta_format {
   uint32_t bytes_per_texel; /* bytes per block for compressed formats */
   uint32_t cls;             /* enum nm_meta_cls */
   uint32_t comps;
   uint32_t block;           /* 1 or block width */
};

struct nm_meta_request {
   uint32_t kind, pixel_format, dim, flags;
   uint32_t rt_mask;                     /* PRELOAD_COLOR_MRT: loaded colour outputs */
   uint32_t rt_formats[NM_META_MAX_RT];  /* PRELOAD_COLOR_MRT: MTLPixelFormat of each loaded output */
};

struct nm_meta_layout {
   uint32_t local_size[3];
   uint32_t param_bytes;
   uint32_t bytes_per_texel;
   uint32_t raw_view_format; /* MTLPixelFormat the planner must use for raw copy views, 0 = typed */
   bool src_texture, src_sampler, dst_image;
   bool src_stencil;  /* PRELOAD_ZS stencil source: TEXTURE 1 */
   uint32_t rt_mask;  /* PRELOAD_COLOR_MRT: loaded outputs (TEXTURE k = k-th set bit) */
   uint32_t rt_bytes[NM_META_MAX_RT]; /* PRELOAD_COLOR_MRT: bytes per texel of each loaded output */
   bool fragment;     /* fragment stage (PRELOAD_*), else compute */
};

bool nm_meta_pixel_format_info(uint32_t mtl_pixel_format, struct nm_meta_format *out);

/* Blend shader request (plj110nm_compile_blend): the Metal blend state of one colour target. */
struct nm_blend_request {
   uint32_t rt, pixel_format, src0_type, src1_type, blend_enable;
   uint32_t rgb_op, rgb_src, rgb_dst, alpha_op, alpha_src, alpha_dst;
   uint32_t color_mask;
   uint64_t internal_desc;
};

/* Returns a fragment shader (ralloc'ed, caller frees) or NULL with err filled. */
nir_shader *nm_blend_build(const struct nm_blend_request *rq, const nir_shader_compiler_options *opts,
                           struct nm_meta_layout *out, char *err, size_t err_len);
uint32_t nm_meta_raw_mtl_format(unsigned bytes_per_texel);

/* Returns a compute shader (ralloc'ed, caller frees) or NULL with err filled. */
nir_shader *nm_meta_build(const struct nm_meta_request *rq, const nir_shader_compiler_options *opts,
                          struct nm_meta_layout *out, char *err, size_t err_len);

#ifdef __cplusplus
}
#endif

#endif

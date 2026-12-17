/* SPDX-License-Identifier: MIT */
/* Mali v14 NIR lowering passes used by the NativeMetal V2 AIR -> NIR -> Panfrost pipeline.
 * Written in C because Mesa's nir_builder named-index macros are C99-only. */
#ifndef NM_MALI_NIR_PASSES_H
#define NM_MALI_NIR_PASSES_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

#ifdef __cplusplus
extern "C" {
#endif

/* FAU layout (bytes), see docs/binding-model.md. */
#define NM_MALI_FAU_BUF_ADDR_BASE   0u
#define NM_MALI_FAU_BUF_LEN_BASE    256u
#define NM_MALI_FAU_SYSVAL_BASE     512u
#define NM_MALI_MAX_BUFFERS         31u
/* Blend FAU words (bytes), above the buffer and sysval areas (sysvals of the fragment stage are refused, and the
 * RT_CONVERSION sysval ends at 656).  PanVK keeps the blend constants at FAU 0:3 (panvk_vX_shader.c:750-760); our
 * FAU 0..255 are buffer addresses, so they sit here instead:
 *   NM_MALI_FAU_BLEND_CONST_BASE: 4 x float32, the Metal blend constant (read by blend shaders).
 *   NM_MALI_FAU_BLEND_DESC_BASE + 8*rt: the 64-bit words 2..3 of colour target rt's BLEND descriptor, read by
 *   fragment shaders lowered with blend descriptors (PanVK fs.blend_descs[], panvk_vX_blend.c:439-442). */
#define NM_MALI_FAU_BLEND_CONST_BASE 768u
#define NM_MALI_FAU_BLEND_DESC_BASE  784u

/* Driver-supplied sysvals, byte offsets relative to NM_MALI_FAU_SYSVAL_BASE. */
enum nm_mali_sysval {
   NM_MALI_SYSVAL_NUM_WORKGROUPS = 0,   /* uvec3 @ +0  */
   NM_MALI_SYSVAL_WORKGROUP_SIZE,       /* uvec3 @ +16 */
   NM_MALI_SYSVAL_BASE_WORKGROUP_ID,    /* uvec3 @ +32 */
   NM_MALI_SYSVAL_FIRST_VERTEX,         /* uint  @ +48 */
   NM_MALI_SYSVAL_BASE_VERTEX,          /* int   @ +52 */
   NM_MALI_SYSVAL_BASE_INSTANCE,        /* uint  @ +56 */
   NM_MALI_SYSVAL_IS_INDEXED_DRAW,      /* uint  @ +60 (0 / ~0) */
   NM_MALI_SYSVAL_VIEWPORT_SCALE,       /* vec3  @ +64 */
   NM_MALI_SYSVAL_VIEWPORT_OFFSET,      /* vec3  @ +80 */
   NM_MALI_SYSVAL_NOPERSPECTIVE_MASK,   /* uint  @ +96 */
   NM_MALI_SYSVAL_CORE_MAX_ID,          /* uint  @ +100 (highest shader core id, for TLS) */
   NM_MALI_SYSVAL_RT_CONVERSION,        /* uint[8] @ +112: Mali INTERNAL_CONVERSION word of colour
                                           target i (memory_format of the attachment, as PanVK packs it)
                                           for tile-buffer reads (framebuffer fetch / blend shaders) */
   NM_MALI_SYSVAL_VERTEX_LIMIT,         /* uint @ +144: exclusive absolute vertex ID, 0 disables */
   NM_MALI_SYSVAL_COUNT
};

uint32_t nm_mali_sysval_offset(enum nm_mali_sysval sv); /* absolute FAU byte offset */
uint32_t nm_mali_sysval_size(enum nm_mali_sysval sv);   /* bytes */
const char *nm_mali_sysval_name(enum nm_mali_sysval sv);

/* Fragment outputs through blend descriptors (PanVK panvk_vX_shader.c:1554-1557): pan_nir_lower_fs_outputs turns the
 * colour stores into blend_pan, and load_blend_descriptor_pan reads NM_MALI_FAU_BLEND_DESC_BASE + 8*rt. Returns progress. */
bool nm_mali_lower_blend_descriptors(nir_shader *nir);

/* Push-uniform (FAU) load at an absolute byte offset. */
nir_def *nm_mali_load_fau(nir_builder *b, unsigned num_components, unsigned bit_size, uint32_t byte_offset);
bool nm_mali_guard_padded_vertices(nir_shader *nir);

/* [[color(rt)]] framebuffer fetch as a Mali tile-buffer read (LD_TILE). Returns a vec4. */
nir_def *nm_mali_build_fb_fetch(nir_builder *b, unsigned rt, unsigned bit_size, nir_alu_type type,
                                nir_def *sample);

/* Metal imageblock, colour-layout own-pixel case (fragment [[color(rt)]] fields):
 * read = LD_TILE (same as fb fetch), write = ST_TILE of the same tile-buffer slot.
 * This is the ONLY imageblock form Mali Valhall tile memory can express directly:
 * LD_TILE/ST_TILE address the invoking fragment sample of one render target, with
 * format conversion from the RT descriptor.  Arbitrary imageblock coordinates,
 * neighbour access, non-colour layout fields and compute tile shaders have no
 * tile-buffer equivalent and must go through threadgroup shared memory (compute)
 * or a planner-owned scratch attachment (fragment), never a silent stub. */
nir_def *nm_mali_build_imageblock_read(nir_builder *b, unsigned rt, unsigned bit_size,
                                       nir_alu_type type, nir_def *sample);
void nm_mali_build_imageblock_write(nir_builder *b, unsigned rt, nir_def *value,
                                    nir_alu_type type, nir_def *sample);

struct nm_mali_buffer_usage {
   uint32_t addr_mask; /* [[buffer(b)]] addresses read from FAU */
   uint32_t len_mask;  /* buffer lengths read from FAU */
};

/* load/store_ssbo, ssbo atomics, load_ubo, get_ssbo_size/get_ubo_size with constant index b
 * -> global memory ops on the 64-bit address at FAU 8*b (lengths at 256+4*b).
 * Returns false (with err) if a non-constant or out-of-range buffer index survives. */
bool nm_mali_lower_buffers_to_global(nir_shader *nir, struct nm_mali_buffer_usage *usage,
                                     char *err, size_t err_len);

/* bindless_image_* (handle = pan_res_handle) -> image_* (Panfrost's expected form). */
bool nm_mali_lower_bindless_images(nir_shader *nir);

/* SAMPLER table entry of the driver-provided dummy sampler used by sampler-less texture ops
 * (Metal read() / get_width() / get_num_mip_levels() ...).  Any valid sampler descriptor works. */
#define NM_MALI_DUMMY_SAMPLER 32u
/* Adds the dummy sampler handle to every tex instruction that has a texture handle but no
 * sampler.  Returns true if any was added (the emitter must then fill the dummy entry). */
bool nm_mali_add_dummy_samplers(nir_shader *nir, unsigned sampler_table);

/* load_num_subgroups for variable workgroup sizes (Panfrost asserts a fixed size). */
bool nm_mali_lower_num_subgroups(nir_shader *nir, unsigned subgroup_size);

/* Vertex pulling. */
#define NM_MALI_MAX_VERTEX_ATTRIBS 31u
#define NM_MALI_MAX_VERTEX_LAYOUTS 31u
struct nm_mali_vertex_attrib {
   uint32_t format;       /* MTLVertexFormat */
   uint32_t offset;
   uint32_t buffer_index; /* [[buffer(n)]] slot holding the vertex buffer */
};
struct nm_mali_vertex_layout {
   uint32_t stride;
   uint32_t step_function; /* MTLVertexStepFunction: 0=constant 1=per-vertex 2=per-instance */
   uint32_t step_rate;
};
struct nm_mali_vertex_desc {
   uint32_t attrib_mask; /* bit a: attribs[a] valid */
   uint32_t layout_mask; /* bit n: layouts[n] valid */
   struct nm_mali_vertex_attrib attribs[NM_MALI_MAX_VERTEX_ATTRIBS];
   struct nm_mali_vertex_layout layouts[NM_MALI_MAX_VERTEX_LAYOUTS];
};
/* Replace VS load_input (stage_in attributes) with global loads + format conversion.
 * vd may be NULL: then any attribute load is a structured error. */
bool nm_mali_lower_vertex_pulling(nir_shader *nir, const struct nm_mali_vertex_desc *vd,
                                  uint32_t *attribs_used, uint32_t *buffers_used,
                                  char *err, size_t err_len);
bool nm_mali_vertex_format_supported(uint32_t mtl_vertex_format);

/* Lower driver-supplied sysvals to FAU loads at NM_MALI_FAU_SYSVAL_BASE+. used_mask gets
 * bit (1 << nm_mali_sysval). Run after pan_postprocess_nir (Panfrost's sysval slot). */
bool nm_mali_lower_sysvals(nir_shader *nir, uint32_t *used_mask);

/* Compute: if Valhall may merge workgroups, switch to the merge_wg NIR options (as PanVK does). */
bool nm_mali_prepare_merge_workgroups(nir_shader *nir, unsigned arch);

/* Find any intrinsic that Panfrost cannot compile on this line (returns its name or NULL). */
const char *nm_mali_find_unsupported(nir_shader *nir);

#ifdef __cplusplus
}
#endif

#endif

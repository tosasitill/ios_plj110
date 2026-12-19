/* SPDX-License-Identifier: MIT */
#pragma once
#include "PLJ110RenderABI.h"
#include <stddef.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
struct PLJ110RenderConnection;
/* Open requires real native caps. No compute-service or host-renderer fallback. */
struct PLJ110RenderConnection *plj110_render_open(struct PLJ110RenderCaps *caps);
void plj110_render_close(struct PLJ110RenderConnection *);
int plj110_render_call(struct PLJ110RenderConnection *,uint32_t operation,const void *input,size_t input_bytes,void *output,size_t output_bytes);
void *plj110_render_map_buffer(struct PLJ110RenderConnection *,uint32_t memory_type,uint64_t *bytes);
int plj110_render_unmap_buffer(struct PLJ110RenderConnection *,uint32_t memory_type,void *address);
const char *plj110_render_last_error(void);
/* Frontend cache scope (PLJ110RenderScope on a type-1 connection); false when unavailable. */
bool plj110_render_scope(uint32_t operation,uint64_t address,uint64_t bytes);
/* Returns0 unless this caller negotiated real synchronous cache ownership. */
uint64_t plj110_render_submission_cache_atom(void);
#ifdef __cplusplus
}
#endif

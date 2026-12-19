/* SPDX-License-Identifier: MIT */
#pragma once
#include "PLJ110RenderTransport.h"
#ifdef __cplusplus
extern "C" {
#endif
struct PLJ110RenderResources;
struct PLJ110RenderResourceView {
 uint32_t handle,flags;
 uint64_t bytes,gpu_address;
 void *cpu_address;
};
/* One manager owns its connection. Operations serialize internally. Host
 * imports must remain allocated and CPU ownership must obey GPU completion. */
struct PLJ110RenderResources *plj110_resources_open(struct PLJ110RenderCaps *);
void plj110_resources_close(struct PLJ110RenderResources *);
int plj110_resources_allocate(struct PLJ110RenderResources *,uint64_t,uint32_t,struct PLJ110RenderResourceView *);
int plj110_resources_import(struct PLJ110RenderResources *,void *,uint64_t,uint32_t,struct PLJ110RenderResourceView *);
int plj110_resources_cache(struct PLJ110RenderResources *,uint32_t,uint64_t,uint64_t,uint32_t);
int plj110_resources_release(struct PLJ110RenderResources *,uint32_t);
#ifdef __cplusplus
}
#endif

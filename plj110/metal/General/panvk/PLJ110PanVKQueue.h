/* SPDX-License-Identifier: MIT */
#pragma once
#include "PLJ110PanVKSubmitPlan.h"
/* Allocator and quarantine use the originating queue/device lifetime. Quarantine
 * must retain CPU/GPU backing on uncertain native submission. */
struct PLJ110PanVKQueueBuffers {
 void *cookie;
 int (*allocate)(void *,uint64_t,struct PLJ110PanVKCallBuffer *,void **);
 int (*clean)(void *,void *,uint64_t);
 void (*release)(void *,void *);
 void (*quarantine)(void *,void *);
};
int plj110_panvk_queue_execute(struct pan_kmod_dev *,const struct drm_panthor_group_submit *,
 uint32_t,uint32_t,const struct PLJ110PanVKQueueBuffers *,int64_t);

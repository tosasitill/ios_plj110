/* SPDX-License-Identifier: MIT */
#pragma once
#include "PLJ110PanVKSync.h"
#include "drm-uapi/panthor_drm.h"
struct PLJ110PanVKSubmitPlan;
struct PLJ110PanVKCallBuffer {void *cpu;uint64_t gpu,bytes;};
/* Accepts independent external waits, ordered commands on each subqueue and
 * terminal signals. Waits become a group-wide prerequisite; signals complete
 * after every stream. A wait on a same-batch output is rejected. */
struct PLJ110PanVKSubmitPlan *plj110_panvk_plan_create(const struct drm_panthor_group_submit *);
void plj110_panvk_plan_destroy(struct PLJ110PanVKSubmitPlan *);
uint64_t plj110_panvk_plan_stream_bytes(const struct PLJ110PanVKSubmitPlan *,unsigned);
int plj110_panvk_plan_emit(const struct PLJ110PanVKSubmitPlan *,uint32_t cs_registers,uint32_t kernel_registers,
 const struct PLJ110PanVKCallBuffer [3],struct PLJ110RenderStream [3],uint32_t *);
int plj110_panvk_plan_submit(struct pan_kmod_dev *,const struct PLJ110PanVKSubmitPlan *,
 const struct PLJ110RenderStream *,uint32_t,int64_t,struct PLJ110RenderCompletion *);

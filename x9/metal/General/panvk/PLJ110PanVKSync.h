/* SPDX-License-Identifier: MIT */
#pragma once
#include "PLJ110PanVKMemory.h"
struct util_sync_provider *plj110_sync_provider_create(void);
/* Async submission: block until the completion thread observed every queued
 * submission (device teardown, before the transport closes). */
void plj110_sync_drain(struct util_sync_provider *);
struct pan_kmod_dev *plj110_pan_kmod_create_native(const struct pan_kmod_allocator *);
struct PLJ110SyncPoint { uint32_t handle; uint64_t point; }; /* point0 = binary */
/* Waits use an absolute CLOCK_MONOTONIC deadline, matching Mesa syncobj ABI.
 * Dependencies finish before native submission. Output signals become complete
 * only after plj110_pan_kmod_submit validates actual synchronous completion. */
int plj110_pan_kmod_submit_sync(struct pan_kmod_dev *,uint32_t,
 const struct PLJ110RenderStream *,uint32_t,const struct PLJ110SyncPoint *,uint32_t,
 const struct PLJ110SyncPoint *,uint32_t,int64_t,struct PLJ110RenderCompletion *);

/* Host synchronization only, after validating prior synchronous group work.
 * Does not issue a GPU stream or fabricate a rendering completion record. */
int plj110_pan_kmod_sync_only(struct pan_kmod_dev *,uint32_t,
 const struct PLJ110SyncPoint *,uint32_t,const struct PLJ110SyncPoint *,uint32_t,int64_t);

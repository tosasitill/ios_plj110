/* SPDX-License-Identifier: MIT */
#pragma once
#include "PLJ110CSFInterfaces.h"
#include "PLJ110RenderKernel.h"
/* Accessors operate on the retained AS0 firmware allocation, including cache
 * maintenance. All calls require the single GPU owner lock. now_ns uses a
 * monotonic clock; doorbell() rings the real kernel DB, not a synthetic ACK. */
struct PLJ110CSFQueueIO {
 void *cookie;
 bool (*read32)(void *,uint32_t,uint32_t *);
 bool (*write32)(void *,uint32_t,uint32_t);
 bool (*clean)(void *,uint32_t,uint32_t);
 bool (*healthy)(void *);
 bool (*doorbell)(void *);
 uint64_t (*now_ns)(void *);
 void (*yield)(void *);
};
struct PLJ110CSFStreamBinding { uint64_t ring,user_input,user_output;uint32_t ring_bytes; };
struct PLJ110CSFRenderGroup {
 PLJ110CSFGroupInterface interface;
 PLJ110CSFStreamBinding streams[3];
 uint64_t firmware_epoch;
 uint32_t streams_touched;
 bool touched,running,suspended,started,uncertain;
};
/* reuse=true (plj110cs slot steal): the slot's previous group was SUSPENDed (CSG
 * REQ=ACK=SUSPEND, its state saved elsewhere); program it like kbase's
 * program_csg_slot does, without TERMINATE (a suspended CSG never acks it). */
IOReturn plj110_csf_group_configure(const PLJ110CSFQueueIO *,PLJ110CSFRenderGroup *,const PLJ110CSFGroupInterface *,
 const PLJ110RenderGroup *,const PLJ110CSFStreamBinding [3],uint64_t suspend_va,uint64_t epoch,bool reuse=false);
IOReturn plj110_csf_group_start(const PLJ110CSFQueueIO *,PLJ110CSFRenderGroup *,uint64_t epoch,uint64_t timeout_ns);
IOReturn plj110_csf_group_halt(const PLJ110CSFQueueIO *,PLJ110CSFRenderGroup *,uint64_t epoch,bool suspend,uint64_t timeout_ns);
/* Tiler heap OOM that cannot be grown (kbase kbase_queue_oom_event error
 * path): acknowledge CS_REQ.TILER_OOM on the streams in oom_mask without a new
 * chunk, ring their doorbells, then CSG TERMINATE (term_queue_group): no
 * per-stream STOP, which a stream blocked on the OOM never acknowledges. */
IOReturn plj110_csf_group_terminate_oom(const PLJ110CSFQueueIO *,PLJ110CSFRenderGroup *,uint64_t epoch,unsigned oom_mask,uint64_t timeout_ns);
/* A group configured but never started may be released without STOP when all
 * firmware group/stream state bits and fault/OOM bits are already clear. */
bool plj110_csf_group_quiet(const PLJ110CSFQueueIO *,const PLJ110CSFRenderGroup *,uint64_t epoch);
/* Checks firmware faults and tiler OOM, not rendering correctness or DMA idle. */
IOReturn plj110_csf_group_health(const PLJ110CSFQueueIO *,const PLJ110CSFRenderGroup *,uint64_t epoch);

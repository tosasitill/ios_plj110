/* SPDX-License-Identifier: MIT */
#pragma once
#include "PLJ110RenderABI.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
/* Shared only by the native service and CSF engine. Never copied to userspace. */
/* Kernel capacity for one client's resources and GPU mappings. The caps keep
 * reporting PLJ110_RENDER_MAX_MAPPINGS (1024): plugins up to 207 refuse a larger
 * reported value (PLJ110RenderResources.c) and size their own tables by it. With
 * 1024, backboardd's PanVK filled its table at 65 s (~900 BOs: write-combined
 * BOs, many small private ones, plus ~200 IOSurface imports) and lost the
 * device. A plugin built with a larger table can now use up to this many. */
/* 8192 since 2026-11-29 (boot 492): even with PanVK free-list trimming and
 * bounded metal2vulkan spare pools, backboardd kept ~2,400 live mappings and a
 * burst of in-flight command buffers added 1,320 CPU-mapped 64-KiB PanVK slabs
 * in 2 s, reaching the 4,096 ceiling; a refused private slab then lost the
 * device. PanVK (PLJ110_PANVK_MAX_MAPPINGS) must match. */
#define PLJ110_RENDER_KERNEL_MAPPINGS 8192u
/* Allocation/import refuses (recoverable NoMemory) before a later Map could
 * fail fatally: keep this many mapping entries and page tables free (487). */
#define PLJ110_RENDER_MAPPING_HEADROOM 128u
#define PLJ110_RENDER_TABLE_HEADROOM 64u
struct PLJ110RenderResource {
 IOMemoryDescriptor *memory;
 uint64_t bytes;
 uint32_t handle,flags;
 bool prepared;
 /* Monotonic CPU exposure: imports start exposed; returning a descriptor to
  * userspace exposes it forever, even after unmap. Retained contents pointers,
  * VM aliases and IOSurface writers need no dirty notification. Only a native
  * allocation that has NEVER been exposed may skip repeated CPU maintenance.
  * Private command/fence storage has its separate explicit sync path. */
 bool cpu_exposed,initial_cache_clean,imported;
 /* rev252cn (plj110dc): this resource's CPU-written ranges were already maintained
  * from the submission's deferred dirty list at publish time, so the fallback
  * walk skips it. Reset on every submit, set only after the deferred clean
  * for the CURRENT submission succeeded. */
 bool dirty_maintained;
 /* Read-only host import whose covering VM regions all lack VM_PROT_WRITE
  * in both protection and max_protection: cleaned once at import, never
  * dirtyable by CPU or GPU (GPU mapping is PLJ110RenderGPURead only). */
 bool ro_immutable;
 /* Rebuilt under the context + GPU owner locks from EVERY live GPU mapping,
  * not from a draw's resource list or dirty notifications. Bounding intervals
  * deliberately include holes between mappings and all indirect accesses.
  * Empty means not GPU-addressable in this submission's page table. */
 uint64_t cache_begin,cache_end,write_begin,write_end;
 /* Kernel alias retained only while this prepared import remains alive. */
 IOMemoryMap *cache_mapping;
 /* Native allocation made write-combined (UniXNU Adreno740 systemDescriptor):
  * pageable, no kernel mapping, the memory entry's cache mode applies to the
  * pages and every client view, so no CPU cache ever holds its lines and it
  * needs no CPU maintenance. Imports keep their owner's cacheable attribute. */
 bool write_combined;
 uint64_t created;   /* mach_absolute_time() at allocation/import */
 uint64_t host_address;   /* ImportHost: the caller's address (frontend cache scope key), else 0 */
 /* plj110lc: the IOSurface whose pixel mapping this import is exactly inside, else 0.
  * Such imports follow the IOSurface lock protocol: cleaned only when the
  * surface seed moved (a CPU write unlock) and invalidated lazily at the next
  * CPU acquire instead of after every job (PLJ110Surface.h). */
 uint32_t surface_id;
 /* Phase 5: LK-reservation scan-out slot (ALLOC_SCANOUT): physical, never CPU-exposed, released
  * only through RELEASE_SCANOUT, never budgeted. */
 bool scanout;
};
struct PLJ110RenderVMEntry {
 PLJ110RenderResource *resource;
 uint64_t offset,address,bytes;
 uint32_t flags;
};
struct PLJ110RenderPageTable;
struct PLJ110RenderContext {
 IOLock *lock;
 /* plj110sl: guards next_submission and the mappings registry against the
  * lock-free SubmitAsync path. Leaf lock; order c->lock -> submit_lock. */
 IOLock *submit_lock;
 task_t owner;
 PLJ110RenderResource resources[PLJ110_RENDER_KERNEL_MAPPINGS];
 PLJ110RenderVMEntry mappings[PLJ110_RENDER_KERNEL_MAPPINGS];
 uint64_t allocated_bytes,next_submission,completed_submission;
 uint32_t next_handle,mapping_count,resource_high_water;
 /* Live-resource telemetry window (PLJ110 RENDER LIVE), under the context lock. */
 uint64_t live_report_at,window_alloc_bytes,window_release_bytes;
 uint32_t window_allocs,window_releases;
 uint32_t soft_refusals;   /* staged (soft) budget refusals, cumulative */
 uint64_t pressure_at;     /* last memory-pressure note to the owner (mach abs) */
 uint32_t pressure_notes;  /* memory-pressure notes sent, cumulative */
 uint32_t headroom_refusals; /* allocations refused to keep map headroom, cumulative */
 PLJ110RenderPageTable *page_table;
 void *engine_private;
 bool exposed,disabled,engine_open;
 bool scope_only;   /* type-1 connection: PLJ110RenderScope only, no engine context */
 /* Service-owned intrusive retirement lists. Only used after IOUserClient
  * free transfers its sole context reference; no allocation can lose it. */
 PLJ110RenderContext *retire_next;
 uint64_t retire_at;
 uint32_t retire_attempts;
};
enum PLJ110RenderCloseResult {
 PLJ110RenderCloseDone,       /* all GPU state detached; backing memory may go */
 PLJ110RenderCloseRetry,      /* safe pre-transaction busy refusal; defer */
 PLJ110RenderCloseRetained    /* fault/uncertain DMA; quarantine, no reset/retry */
};
/* Frontend cache scope (PLJ110RenderService.cpp). A snapshot of one task's ranges,
 * taken once per submission; hold=true when anything pins all ranges or the
 * snapshot overflowed (then nothing may be skipped). */
struct PLJ110RenderScopeView { uint64_t begin,end; uint32_t refs,regs; };
#define PLJ110_RENDER_SCOPE_VIEW 256u
unsigned plj110_render_scope_snapshot(task_t task,PLJ110RenderScopeView *out,unsigned cap,bool *hold);
bool plj110_render_scope_enabled(void);
/* registers, refused, unregister misses, placeholders, holds, entries in use */
void plj110_render_scope_stats(uint64_t out[6]);
/* The engine installs this interface only after taking ownership of actual
 * hardware caps and resource/stream/heap support. NULL methods stay refused. */
struct PLJ110RenderEngine {
 bool (*caps)(PLJ110RenderCaps *);
 /* Failed open must unwind privately. close is called WITHOUT c->lock or
  * submit_lock; it drains first, then takes c->lock -> owner. Only Done may
  * release backing memory, after all groups/mappings/page tables detach.
  * Retry is solely a safe busy refusal, never an uncertain DMA handshake. */
 IOReturn (*context_open)(PLJ110RenderContext *);
 PLJ110RenderCloseResult (*context_close)(PLJ110RenderContext *);
 /* Map/unmap success includes hardware translation visibility. On uncertain
  * rollback the engine sets disabled/exposed and retains all backing memory. */
 IOReturn (*map)(PLJ110RenderContext *,const PLJ110RenderVMEntry *);
 IOReturn (*unmap)(PLJ110RenderContext *,const PLJ110RenderVMEntry *);
 IOReturn (*group_create)(PLJ110RenderContext *,const PLJ110RenderGroup *,PLJ110RenderGroup *);
 IOReturn (*group_destroy)(PLJ110RenderContext *,uint32_t);
 IOReturn (*submit)(PLJ110RenderContext *,const PLJ110RenderSubmission *,PLJ110RenderCompletion *);
 IOReturn (*wait)(PLJ110RenderContext *,const PLJ110RenderWaitRequest *,PLJ110RenderCompletion *);
 IOReturn (*cache)(PLJ110RenderContext *,PLJ110RenderResource *,const PLJ110RenderCacheRequest *);
 /* Deferred clean record (PLJ110RenderClean|PLJ110RenderDefer, boot-arg plj110dc). Called
  * WITHOUT c->lock, like fence_wait: the submitting thread must never block on
  * the worker's locks. Only appends to the engine's per-context list; the range
  * is validated and maintained at the next submit's publish phase. */
 IOReturn (*cache_defer)(PLJ110RenderContext *,const PLJ110RenderCacheRequest *);
 IOReturn (*timestamp)(uint64_t *);
 bool (*quiesce)(PLJ110RenderContext *);
 /* Asynchronous submission (PLJ110RenderAsyncSubmit). submit_async and drain are
  * called with c->lock held and may drop/retake it while waiting; fence_wait
  * is called WITHOUT c->lock. drain returns once no queued/running async work
  * of c remains. NULL when async submission is unavailable. */
 IOReturn (*submit_async)(PLJ110RenderContext *,const PLJ110RenderSubmission *,PLJ110RenderCompletion *);
 IOReturn (*fence_wait)(PLJ110RenderContext *,const PLJ110RenderWaitRequest *,PLJ110RenderCompletion *);
 void (*drain)(PLJ110RenderContext *);
 /* plj110sl=1: SubmitAsync without c->lock (the worker holds c->lock for a whole
  * publish->reap, so a locked enqueue waited out every running job of its
  * own context: 104.txt inflight_max=0, plj110if never paired). async_lockfree
  * says whether the path applies (async on, plj110dc off: dirty staging needs
  * c->lock). submit_async_try enqueues or answers kIOReturnNoSpace without
  * sleeping; async_wait_room sleeps until the FIFO has room. Both are called
  * WITHOUT c->lock (the service holds only submit_lock around try). */
 bool (*async_lockfree)(void);
 IOReturn (*submit_async_try)(PLJ110RenderContext *,const PLJ110RenderSubmission *);
 void (*async_wait_room)(PLJ110RenderContext *);
};
extern "C" void plj110_render_install(const PLJ110RenderEngine *);
extern "C" void plj110_render_publish(void);

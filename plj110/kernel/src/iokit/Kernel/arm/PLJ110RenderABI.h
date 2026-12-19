/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>
/* Native transport, not Linux ioctl numbers. All scalar records have explicit
 * widths. Pointer payloads always refer to the caller's own address space. */
#define PLJ110_RENDER_ABI 1u
#define PLJ110_RENDER_SERVICE "PLJ110Render"
#define PLJ110_RENDER_MAX_STREAMS 3u
#define PLJ110_RENDER_MAX_MAPPINGS 1024u
#define PLJ110_RENDER_MIN_VA 0x40000000ULL
#define PLJ110_RENDER_MAX_VA 0x400000000ULL /* 16GiB; PanVK data heap starts at 4GiB */
#define PLJ110_RENDER_BUFFER_LIMIT (384ULL<<20)
#define PLJ110_RENDER_CLIENT_LIMIT (512ULL<<20)
enum PLJ110RenderOperation {
 PLJ110RenderGetCaps=0, PLJ110RenderAllocate=1, PLJ110RenderImportHost=2,
 PLJ110RenderRelease=3, PLJ110RenderMap=4, PLJ110RenderUnmap=5,
 PLJ110RenderCache=6, PLJ110RenderCreateGroup=7, PLJ110RenderSubmit=8,
 PLJ110RenderWait=9, PLJ110RenderDestroyGroup=10, PLJ110RenderTimestamp=11,
 /* Capability PLJ110RenderAsyncSubmit only. SubmitAsync: PLJ110RenderSubmission in,
  * PLJ110RenderCompletion out (accepted: status 0, completed_id 0); the submission
  * runs later on the kernel worker in global FIFO order. FenceWait:
  * PLJ110RenderWaitRequest in (timeout_ns 0 = poll, max 10 s), PLJ110RenderCompletion
  * out once that submission completed (CPU-visible), kIOReturnTimeout before. */
 PLJ110RenderSubmitAsync=12, PLJ110RenderFenceWait=13,
 /* Frontend cache scope (rev252bx). Only on a type-1 scope connection (no GPU
  * context): PLJ110RenderScopeRequest in, nothing out. Register/Unregister mark an
  * imported host range the frontend tracks; Acquire/Release count command
  * buffers that reference it (commit .. completion); HoldAll/ReleaseAll pin
  * every range of the task (a command buffer whose surfaces are not all known).
  * With boot-arg plj110_cache_scope=1, the post phase may skip an imported BO
  * when a registered range of the same task covers it, no overlapping range
  * is acquired and nothing is held. The publish (CPU->GPU) phase never skips
  * on scope since the 2026-11-28 round3 fix; there registration only feeds
  * the covered/uncovered accounting. Anything else keeps full maintenance. */
 PLJ110RenderScope=14
};
enum PLJ110RenderScopeOperation { PLJ110ScopeRegister=1u, PLJ110ScopeUnregister=2u, PLJ110ScopeAcquire=3u, PLJ110ScopeRelease=4u,
 PLJ110ScopeHoldAll=5u, PLJ110ScopeReleaseAll=6u };
#define PLJ110_RENDER_SCOPE_CLIENT 1u
enum PLJ110RenderBufferFlags { PLJ110RenderGPURead=1u, PLJ110RenderGPUWrite=2u, PLJ110RenderGPUExecute=4u };
enum PLJ110RenderCacheOperation { PLJ110RenderClean=1u, PLJ110RenderInvalidate=2u };
/* rev252cn (plj110dc): deferred clean. The client sends operation=PLJ110RenderClean|PLJ110RenderDefer
 * through PLJ110RenderCache for the CPU->GPU flushes it would otherwise run inline; the
 * kernel records the range and maintains it in the next submission's publish phase,
 * right before the same doorbell the inline clean preceded. Only pure cleans defer:
 * an invalidate (GPU->CPU readback) must stay inline. Capability-gated so an older
 * kernel refuses the op and the client keeps its inline path. */
#define PLJ110RenderDefer 0x100u
enum PLJ110RenderCapabilities { PLJ110RenderBufferObjects=1u, PLJ110RenderHostImport=2u, PLJ110RenderCSFSubmit=4u, PLJ110RenderTiler=8u, PLJ110RenderFragment=16u, PLJ110RenderSubmissionCacheOwnership=32u, PLJ110RenderAsyncSubmit=64u, PLJ110RenderDeferredCache=128u };
#define PLJ110_RENDER_CACHE_ATOM 256u
struct PLJ110RenderCaps {
 uint32_t abi,bytes,capabilities,host_page_bytes;
 uint64_t gpu_id,gpu_features,shader_present,timestamp_frequency;
 uint32_t core_features,l2_features,tiler_features,mem_features,mmu_features;
 uint32_t max_threads,max_workgroup_threads,max_barrier_threads,thread_features,tls_alloc;
 uint32_t texture_features[4],afbc_features,cs_registers,cs_unpreserved_registers;
 uint32_t max_streams,max_mappings,reserved;
 uint64_t va_start,va_end,max_buffer_bytes,max_client_bytes;
};
struct PLJ110RenderAllocation {
 uint32_t abi,flags;
 uint64_t bytes,host_address;
};
struct PLJ110RenderBuffer {
 uint32_t abi,handle,memory_type,flags;
 uint64_t bytes;
};
struct PLJ110RenderHandle { uint32_t abi,handle; };
struct PLJ110RenderMapping {
 uint32_t abi,handle,flags,reserved;
 uint64_t buffer_offset,gpu_address,bytes;
};
struct PLJ110RenderCacheRequest {
 uint32_t abi,handle,operation,reserved;
 uint64_t offset,bytes;
};
struct PLJ110RenderGroup {
 uint32_t abi,handle,stream_count,priority;
 uint64_t compute_mask,fragment_mask,tiler_mask;
 uint32_t max_compute,max_fragment,max_tiler,reserved;
 uint64_t tiler_heap_bytes;
};
struct PLJ110RenderStream {
 uint32_t index,reserved;
 uint64_t gpu_address,bytes;
};
struct PLJ110RenderSubmission {
 uint32_t abi,group,stream_count,flags;
 uint64_t submission_id;
 struct PLJ110RenderStream streams[PLJ110_RENDER_MAX_STREAMS];
};
struct PLJ110RenderCompletion {
 uint32_t abi,status,group,reserved;
 uint64_t submission_id,completed_id;
 uint32_t fault_status,exception_type;
 uint64_t fault_address;
};
struct PLJ110RenderScopeRequest {
 uint32_t abi,operation;
 uint64_t address,bytes;
};
struct PLJ110RenderWaitRequest {
 uint32_t abi,group;
 uint64_t submission_id,timeout_ns;
};
#if defined(__cplusplus)
static_assert(sizeof(struct PLJ110RenderMapping)==40,"mapping ABI");
static_assert(sizeof(struct PLJ110RenderSubmission)==96,"submission ABI");
static_assert(sizeof(struct PLJ110RenderScopeRequest)==24,"scope ABI");
#endif

/* SPDX-License-Identifier: MIT */
/* One metadata/lifecycle registry for the buffers the Metal runtime imports or
 * allocates. It owns no memory, performs no mapping and does not maintain
 * caches: the kernel render backend remains the allocator and cache owner.
 * Every call is advisory; a metadata miss must never refuse a Metal resource. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PLJ110_BUFFER_ABI 1u
#define PLJ110_BUFFER_MAX_PLANES 3u

enum PLJ110BufferKind {
 PLJ110BufferKindUnknown=0, PLJ110BufferKindIOSurface=1, PLJ110BufferKindHostLinear=2,
 PLJ110BufferKindShadow=3, PLJ110BufferKindGPUOwned=4, PLJ110BufferKindDisplay=5
};

/* Who is responsible for the memory's lifetime. */
enum PLJ110BufferOwnership {
 PLJ110BufferOwnershipUnknown=0, PLJ110BufferOwnershipClient=1,
 PLJ110BufferOwnershipImported=2, PLJ110BufferOwnershipDriver=3,
 PLJ110BufferOwnershipDisplay=4
};

enum PLJ110BufferUsage {
 PLJ110BufferUsageSampled=1u<<0, PLJ110BufferUsageRenderTarget=1u<<1,
 PLJ110BufferUsageStorage=1u<<2, PLJ110BufferUsageVertex=1u<<3,
 PLJ110BufferUsageIndex=1u<<4, PLJ110BufferUsageIndirect=1u<<5,
 PLJ110BufferUsageDisplay=1u<<6
};

enum PLJ110BufferFormatDomain {
 PLJ110BufferFormatUnknown=0, PLJ110BufferFormatMetal=1, PLJ110BufferFormatIOSurface=2
};

enum PLJ110BufferGpuState {
 PLJ110BufferGpuIdle=0, PLJ110BufferGpuInUse=1, PLJ110BufferGpuComplete=2
};

enum PLJ110BufferDisplayState {
 PLJ110BufferDisplayIdle=0, PLJ110BufferDisplayInUse=1, PLJ110BufferDisplayReleased=2
};

struct PLJ110BufferPlane {
 uint64_t offset, stride, size;
};

struct PLJ110BufferDesc {
 uint32_t abi, kind, ownership, usage;
 uint32_t format_domain, format, plane_count, reserved;
 uint64_t width, height, bytes, surface_id;
 struct PLJ110BufferPlane planes[PLJ110_BUFFER_MAX_PLANES];
 /* Key of the buffer a texture view sits on, 0 for a root buffer. */
 uint64_t parent;
};

struct PLJ110BufferLifecycle {
 uint32_t gpu_state, display_state, retired, reserved;
 uint32_t gpu_refs, display_refs, reserved2[2];
 uint64_t gpu_uses, display_uses, created_ns;
};

/* Register a root buffer or a view. A duplicate key is refused, never merged. */
bool plj110_buffer_register(uint64_t key,const struct PLJ110BufferDesc *desc);
/* Drop the metadata. With live consumers the entry is retired and freed by the
 * last release; memory itself is released by its owner, never here. */
void plj110_buffer_unregister(uint64_t key);
bool plj110_buffer_gpu_acquire(uint64_t key);
bool plj110_buffer_gpu_release(uint64_t key);
bool plj110_buffer_display_acquire(uint64_t key);
bool plj110_buffer_display_release(uint64_t key);
bool plj110_buffer_describe(uint64_t key,struct PLJ110BufferDesc *desc,struct PLJ110BufferLifecycle *life);
uint32_t plj110_buffer_live_count(void);

#ifdef __cplusplus
}
#endif

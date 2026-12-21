/*
 * Built-in IOSurface for PLJ110 (see PLJ110Surface.cpp).
 *
 * Shared with PLJ110Framebuffer.cpp: the framebuffer looks surfaces up by
 * id when a swap names them and publishes the panel memory itself as the
 * default framebuffer surface.
 */
#ifndef _PLJ110_SURFACE_H
#define _PLJ110_SURFACE_H

#include <pexpert/arm64/board_config.h>

#if defined(PLJ110)
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSObject.h>
#include <mach/mach_types.h>

#define PLJ110_SURFACE_MAX_PLANES        20

struct plj110_surface_plane {
	uint32_t width, height, bytesPerRow, offset, size;
	uint16_t bytesPerElement;
	uint8_t  elementWidth, elementHeight;
};

class PLJ110Surface : public OSObject {
	OSDeclareDefaultStructors(PLJ110Surface);

public:
	uint32_t id;
	uint32_t width, height, bytesPerRow, offset, pixelFormat, allocSize;
	uint16_t bytesPerElement;
	uint8_t  elementWidth, elementHeight;
	uint32_t cacheMode, planeCount, parentID;
	struct plj110_surface_plane planes[PLJ110_SURFACE_MAX_PLANES];

	IOMemoryDescriptor       *memory;       /* pixels (buffer or physical) */
	IOOptionBits              mapCache;     /* cache mode for user mappings */
	IOBufferMemoryDescriptor *state;        /* shared state page, read-only for users */
	IOMemoryMap              *kernelMap;    /* lazily created for kernel copies */
	uint64_t                  scanoutPhys;  /* topaz: physically contiguous scanout slot, or 0 */
	int                       scanoutSlot;  /* pool slot, -1 when not from the pool */
	OSDictionary             *values;       /* IOSurfaceSetValue & co. */
	uint32_t                  purgeable;    /* IOSurfaceSetPurgeable state */
	uint32_t                  wrapDelta;    /* wrapped client memory: where it starts in its first page */
	bool                      wrapped;      /* memory is a prepared range of a task (IOSurfaceWrapClient*) */
	/* plj110lc GPU coherency by IOSurface lock protocol (see PLJ110Surface.cpp). */
	uint32_t                  gpuCleanSeed; /* surface seed at the last GPU-side CPU clean */
	bool                      gpuCleanValid;
	bool                      gpuDirty;     /* GPU may have written since the last CPU acquire */
	/* Global async FIFO sequence of the newest submission that may write this
	 * surface, and the newest completion/failure for it. The display samples
	 * "queued" at SwapEnd; a later submission therefore cannot retarget the
	 * already captured frame. */
	uint64_t                  gpuQueuedSeq, gpuCompletedSeq, gpuFailedSeq;
	char                      creator[17];  /* 244 budget audit: process that first published it */

	bool init() APPLE_KEXT_OVERRIDE { scanoutPhys = 0; scanoutSlot = -1; values = NULL; purgeable = 0; wrapDelta = 0; wrapped = false;
		gpuCleanSeed = 0; gpuCleanValid = false; gpuDirty = false;
		gpuQueuedSeq = gpuCompletedSeq = gpuFailedSeq = 0; return OSObject::init(); }
	void free() APPLE_KEXT_OVERRIDE;

	/* Kernel address of the pixels (mapped on first use), or 0. */
	uintptr_t kernelAddress();
};

/* Retained surface for an id, or NULL. */
PLJ110Surface *plj110_surface_copy(uint32_t id);

/*
 * plj110lc: CPU cache maintenance of GPU-imported IOSurfaces by the IOSurface lock
 * protocol instead of on every GPU job. plj110_surface_mapping_id: the surface
 * whose entire (non-wrapped, cacheable) pixel mapping in task equals [addr, addr+bytes),
 * or 0. gpu_needs_clean: whether the CPU may have written since the last GPU-side
 * clean (seed changed on a write unlock, or never cleaned); the seed to record.
 * gpu_wrote: the GPU may have written; the next CPU acquire (IOSurfaceLock or a
 * kernel read such as the framebuffer present copy) cleans+invalidates first.
 */
uint32_t plj110_surface_mapping_id(task_t task, uint64_t addr, uint64_t bytes);
bool plj110_surface_gpu_needs_clean(uint32_t id, uint32_t *seed);
void plj110_surface_gpu_cleaned(uint32_t id, uint32_t seed);
/* ABI v2 IMPORT_IOSURFACE_ROOT: the caller task's (non-wrapped, cacheable) client mapping of
 * surface id, from the plj110lc mapping table; false when the task has none. */
bool plj110_surface_task_mapping(task_t task, uint32_t id, uint64_t *base, uint64_t *length);
void plj110_surface_gpu_wrote(uint32_t id);
void plj110_surface_cpu_acquire(PLJ110Surface *s);
/* Split form for the parallel present copy: claim the pending GPU-write
 * acquire once, then invalidate disjoint ranges from several threads.
 * Claim returns false when no acquire is owed (or the mapping is not
 * usable, leaving the acquire pending exactly as cpu_acquire does). */
bool plj110_surface_cpu_acquire_claim(PLJ110Surface *s, uintptr_t *va, uint64_t *length);
void plj110_surface_cpu_invalidate_range(uintptr_t va, uint64_t length);
void plj110_surface_cpu_wrote(PLJ110Surface *s);
/* Async submission fences, keyed by the global render_async sequence. */
void plj110_surface_gpu_queued(uint32_t id, uint64_t seq);
void plj110_surface_gpu_completed(uint32_t id, uint64_t seq);
void plj110_surface_gpu_failed(uint32_t id, uint64_t seq);
uint64_t plj110_surface_gpu_queued_seq(uint32_t id);
uint64_t plj110_surface_gpu_completed_seq(uint32_t id);
uint64_t plj110_surface_gpu_failed_seq(uint32_t id);

/*
 * Publish physical memory (the panel framebuffer) as a surface. Returns a
 * retained surface that stays in the id table until released by the caller
 * and every user.
 */
PLJ110Surface *plj110_surface_create_physical(uint64_t phys, uint32_t width,
    uint32_t height, uint32_t bytesPerRow, uint32_t pixelFormat);

/*
 * topaz scanout pool: physically contiguous low memory (below 4 GiB, unused by
 * xnu, which runs in the upper DDR bank) so the MDP can fetch a surface
 * directly. The framebuffer sets the full-screen geometry it can scan out.
 */
void plj110_scanout_set_geometry(uint32_t w1, uint32_t h1, uint32_t w2, uint32_t h2);

/* Send right for the surface in task (IOSurfaceLookupFromMachPort). */
mach_port_name_t plj110_surface_port_in_task(PLJ110Surface *surface, task_t task);

/* Owned RAM surface for the opt-in PLJ110 render target; never a panel alias. */
PLJ110Surface *plj110_surface_create_buffer(uint32_t width, uint32_t height,
    uint32_t bytesPerRow, uint32_t pixelFormat);

#endif /* PLJ110 */
#endif /* _PLJ110_SURFACE_H */

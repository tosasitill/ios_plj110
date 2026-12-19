/* SPDX-License-Identifier: MIT */
/* NativeMetal V2 Phase 5: the seam between the render service (PLJ110RenderV2.inc:
 * ALLOC_SCANOUT / PRESENT_SCANOUT / RELEASE_SCANOUT / display timeline) and the display owner
 * (PLJ110Framebuffer.cpp, which keeps the one global plj110_display::ScanoutPool and flips on its
 * vsync workloop). All functions take the pool lock themselves; the render service calls them
 * with its context lock held (order: context->lock -> scan-out pool lock; the framebuffer never
 * takes a context lock, it only reads two atomics through plj110_render_context_state). */
#pragma once
#include <stdint.h>

struct PLJ110ScanoutGeometry {
	uint32_t count;      /* backing slots this boot can hand out, 0 = no native scan-out */
	uint32_t width, height, stride, format, hz;
	uint64_t bytes;      /* per buffer, a multiple of 16 KiB */
};
struct PLJ110ScanoutGrant {
	uint64_t phys, bytes;
	uint32_t slot, stride, width, height;
};
struct PLJ110ScanoutCounters {
	uint64_t queued, flipped, dropped, superseded;
	uint32_t shown_handle, reserved;
};

extern "C" {
/* PLJ110Framebuffer.cpp */
bool plj110_scanout_geometry(PLJ110ScanoutGeometry *out);
/* Add a buffer for owner (render context) under handle; takes the display lease. kIOReturnBusy:
 * another client holds the lease; kIOReturnNoResources: every slot is in use;
 * kIOReturnUnsupported: no native scan-out on this boot. */
int plj110_scanout_add(uintptr_t owner, uint32_t handle, PLJ110ScanoutGrant *out);
/* false: not a scan-out of owner, or it is on the panel while owner keeps other buffers. */
bool plj110_scanout_remove(uintptr_t owner, uint32_t handle);
void plj110_scanout_owner_gone(uintptr_t owner);
/* Queue a flip (display fence published now). target/min duration in ns of mach absolute time. */
int plj110_scanout_present(uintptr_t owner, uint32_t handle, uint64_t submission, uint64_t present_id,
    uint64_t target_ns, uint64_t min_duration_ns, uint64_t *display_fence, PLJ110ScanoutCounters *counters);
void plj110_scanout_timeline(uint64_t *shown_fence, uint64_t *gpu_timestamp);
/* PLJ110RenderService.cpp: completed submission and failed/uncertain state of a live context. */
bool plj110_render_context_state(uintptr_t owner, uint64_t *completed, bool *failed);
int plj110_render_gpu_timestamp(uint64_t *out);
}

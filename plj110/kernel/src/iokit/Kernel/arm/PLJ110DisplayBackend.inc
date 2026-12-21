/* SPDX-License-Identifier: MIT */
/*
 * Task 7 display backend boundary, included by PLJ110Framebuffer.cpp after the
 * IOKit headers. It owns display-buffer description/validation and the legacy
 * CPU copy primitives. It performs no MMIO, takes no locks, allocates nothing
 * and changes no caller order; PLJ110Framebuffer keeps swap, holds, vsync and
 * the page-flip policy.
 *
 * Validation mirrors the conditions directPresent() already applied, so a
 * surface accepted before is still accepted and a refusal reason is reported
 * separately. No new acceptance rule is introduced for IOSurfaces here.
 *
 * NativeMetal V2 Phase 5 adds the registered scan-out buffers (ScanoutPool,
 * validate_entry: a registered buffer's physical base plays the role of a
 * registered scanout_phys) and the fence-gated flip queue; see the end of the
 * namespace. Host-tested by plj110/tools/tests/plj110_render_v2_host.cpp.
 */
#ifndef PLJ110_DISPLAY_BACKEND_INC
#define PLJ110_DISPLAY_BACKEND_INC

namespace plj110_display {

enum Format { FormatBGRA, FormatRGBA, FormatARGB, FormatUnsupported };

struct Surface {
	uint64_t scanout_phys;      /* display-controller fetch base, 0 = not registered */
	uint64_t offset;
	uint64_t memory_length;
	uintptr_t kernel_address;
	uint32_t pixel_format;
	uint32_t bytes_per_element;
	uint32_t element_width;
	uint32_t element_height;
	uint32_t width;
	uint32_t height;
	uint32_t bytes_per_row;
};

struct Scanout {
	uint64_t phys;              /* first fetched byte */
	uintptr_t kernel_address;   /* same byte in the kernel's CPU mapping */
	uintptr_t cache_address;    /* window base directPresent cleaned before */
	uint32_t stride;
	uint32_t offset_x;
	uint32_t offset_y;
};

enum Reject {
	RejectNone,
	RejectNoController,
	RejectNotScanoutMemory,
	RejectElementSize,
	RejectTooSmall,
	RejectAlignment,
	RejectAddressWindow,
};

inline Format
format(uint32_t pixel_format)
{
	switch (pixel_format) {
	case 0:                 /* unset: what the copy path always assumed */
	case 0x42475241:        /* 'BGRA' */
		return FormatBGRA;
	case 0x52474241:        /* 'RGBA' */
		return FormatRGBA;
	case 0x41524742:        /* 'ARGB' */
		return FormatARGB;
	default:
		return FormatUnsupported;
	}
}

/* plj110fb_blend=0 restores the old opaque copies. Parsed once per caller. */
inline bool
blend_enabled()
{
	static int enabled = -1;
	if (enabled < 0) {
		int arg = 1;
		PE_parse_boot_argn("plj110fb_blend", &arg, sizeof(arg));
		enabled = arg != 0;
	}
	return enabled != 0;
}

/* Little-endian words: BGRA bytes read as 0xAARRGGBB. */
inline uint32_t
to_bgra(uint32_t v, Format format)
{
	if (format == FormatRGBA) {
		return (v & 0xff00ff00u) | ((v >> 16) & 0xffu) | ((v & 0xffu) << 16);
	}
	if (format == FormatARGB) {
		return __builtin_bswap32(v);
	}
	return v;
}

/* Premultiplied source-over: d = s + d * (255 - a) / 255, per channel. */
inline uint32_t
blend_pixel(uint32_t s, uint32_t d)
{
	uint32_t a = s >> 24;
	if (a == 0xff) {
		return s;
	}
	if (s == 0) {
		return d;
	}
	uint32_t inv = 255 - a;
	uint32_t rb = (d & 0x00ff00ffu) * inv + 0x00800080u;
	rb = ((rb + ((rb >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
	uint32_t ag = ((d >> 8) & 0x00ff00ffu) * inv + 0x00800080u;
	ag = (ag + ((ag >> 8) & 0x00ff00ffu)) & 0xff00ff00u;
	return s + (rb | ag);
}

inline void
row(uint8_t *dst, const uint8_t *src, uint32_t count, Format format, bool blend)
{
	if (format == FormatBGRA && !blend) {
		memcpy(dst, src, (size_t)count * 4);
		return;
	}
	for (uint32_t x = 0; x < count; x++) {
		uint32_t s, d;
		memcpy(&s, src + (uint64_t)x * 4, 4);
		s = to_bgra(s, format);
		if (blend) {
			memcpy(&d, dst + (uint64_t)x * 4, 4);
			s = blend_pixel(s, d);
		}
		memcpy(dst + (uint64_t)x * 4, &s, 4);
	}
}

inline void
rows(uint8_t *dst, uint32_t dst_stride, const uint8_t *src, uint32_t src_stride,
    uint32_t width, uint32_t height, Format format, bool blend)
{
	for (uint32_t y = 0; y < height; y++) {
		/* The source was just CIVAC-invalidated by the CPU acquire, so
		 * every row is a DRAM stream; pull rows ahead of the copy so
		 * the load latency overlaps the current row instead of
		 * serialising after the synchronous cache sweep. Prefetch is
		 * a hint only: no pixel, bound or ordering changes. */
		if (y + 4 < height) {
			const uint8_t *ahead = src + (uint64_t)(y + 4) * src_stride;
			__builtin_prefetch(ahead, 0, 0);
			__builtin_prefetch(ahead + (uint64_t)width * 2, 0, 0);
		}
		row(dst + (uint64_t)y * dst_stride, src + (uint64_t)y * src_stride, width, format, blend);
	}
}

/* One source load feeds the panel slot and, when canvas is non-null, the
 * retained canvas. The steady-state lone-fullscreen present passes a null
 * canvas: writing both copies ~28 MB per frame (copy_avg ~2.0 ms at
 * 120 Hz), while the retained canvas is only read by a later clipped or
 * blended swap, which reseeds it once from the shown panel slot. */
inline void
copy_rows_to_canvas_and_panel(uint8_t *canvas, uint8_t *panel, uint32_t stride,
    const uint8_t *src, uint32_t src_stride, uint32_t width, uint32_t height)
{
	const size_t row_bytes = (size_t)width * 4;
	for (uint32_t y = 0; y < height; y++) {
		/* Steady-state lone-fullscreen present: source rows come from
		 * DRAM (just invalidated), panel rows go to a WC/cached slot.
		 * Prefetch both streams a few rows out; hint only. */
		if (y + 4 < height) {
			const uint8_t *ahead = src + (uint64_t)(y + 4) * src_stride;
			__builtin_prefetch(ahead, 0, 0);
			__builtin_prefetch(ahead + row_bytes / 2, 0, 0);
			__builtin_prefetch(panel + (uint64_t)(y + 4) * stride, 1, 0);
		}
		uint8_t *canvas_row = canvas ? canvas + (uint64_t)y * stride : nullptr;
		uint8_t *panel_row = panel + (uint64_t)y * stride;
		const uint8_t *src_row = src + (uint64_t)y * src_stride;
		if (!canvas_row) {
			memcpy(panel_row, src_row, row_bytes);
			continue;
		}
		size_t offset = 0;
		for (; row_bytes - offset >= 32; offset += 32) {
			uint8_t pixels[32];
			memcpy(pixels, src_row + offset, sizeof pixels);
			memcpy(canvas_row + offset, pixels, sizeof pixels);
			memcpy(panel_row + offset, pixels, sizeof pixels);
		}
		if (offset < row_bytes) {
			memcpy(canvas_row + offset, src_row + offset, row_bytes - offset);
			memcpy(panel_row + offset, src_row + offset, row_bytes - offset);
		}
	}
}

/*
 * Nearest-neighbour scaled layer: source rect (sx,sy,sw,sh) onto panel rect
 * (dx,dy,dw,dh), clipped to the panel. The caller has bounds-checked the
 * whole source rect against the surface memory.
 */
inline void
scaled(uint8_t *dst, uint32_t dst_stride, uint32_t panel_w, uint32_t panel_h,
    const uint8_t *src, uint32_t src_stride, int32_t sx, int32_t sy, int32_t sw, int32_t sh,
    int32_t dx, int32_t dy, int32_t dw, int32_t dh, Format format, bool blend)
{
	int32_t x0 = dx < 0 ? 0 : dx, y0 = dy < 0 ? 0 : dy;
	int32_t x1 = dx + dw > (int32_t)panel_w ? (int32_t)panel_w : dx + dw;
	int32_t y1 = dy + dh > (int32_t)panel_h ? (int32_t)panel_h : dy + dh;
	if (x0 >= x1 || y0 >= y1) {
		return;
	}
	uint64_t xstep = ((uint64_t)sw << 16) / (uint64_t)dw;
	uint64_t ystep = ((uint64_t)sh << 16) / (uint64_t)dh;
	for (int32_t y = y0; y < y1; y++) {
		uint64_t r = ((uint64_t)(y - dy) * ystep) >> 16;
		if (r >= (uint64_t)sh) {
			r = (uint64_t)sh - 1;
		}
		const uint8_t *srow = src + (uint64_t)(sy + (int32_t)r) * src_stride + (uint64_t)sx * 4;
		uint8_t *drow = dst + (uint64_t)y * dst_stride;
		uint64_t fx = (uint64_t)(x0 - dx) * xstep;
		for (int32_t x = x0; x < x1; x++, fx += xstep) {
			uint64_t col = fx >> 16;
			if (col >= (uint64_t)sw) {
				col = (uint64_t)sw - 1;
			}
			uint32_t s, d;
			memcpy(&s, srow + col * 4, 4);
			s = to_bgra(s, format);
			if (blend) {
				memcpy(&d, drow + (uint64_t)x * 4, 4);
				s = blend_pixel(s, d);
			}
			memcpy(drow + (uint64_t)x * 4, &s, 4);
		}
	}
}

/* Fullscreen candidate's logical compositor. Validate the complete source
 * rectangle before pointer arithmetic; clip signed destination coordinates
 * without moving a partly off-screen layer to the origin. Legacy callers of
 * row/scaled and the direct-scanout validator remain unchanged. */
inline bool
draw_canvas(uint8_t *dst, uint32_t stride, uint32_t width, uint32_t height,
    const Surface &s, int32_t sx, int32_t sy, int32_t sw, int32_t sh,
    int32_t dx, int32_t dy, int32_t dw, int32_t dh, Format fmt, bool blend,
    uint8_t *panel_content = nullptr)
{
	if ((!dst && !panel_content) || !s.kernel_address || fmt == FormatUnsupported ||
	    s.bytes_per_element != 4 || s.element_width != 1 || s.element_height != 1 ||
	    !width || !height || width > 0x7fffffffu || height > 0x7fffffffu ||
	    s.width > 0x7fffffffu || s.height > 0x7fffffffu ||
	    (uint64_t)stride < (uint64_t)width * 4 ||
	    (uint64_t)s.bytes_per_row < (uint64_t)s.width * 4 ||
	    sx < 0 || sy < 0 || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 ||
	    (int64_t)sx + sw > s.width || (int64_t)sy + sh > s.height ||
	    (int64_t)dx + dw > 0x7fffffff || (int64_t)dy + dh > 0x7fffffff)
		return false;
	uint64_t needed = (uint64_t)(sy + sh - 1) * s.bytes_per_row + (uint64_t)(sx + sw) * 4;
	if (s.offset > s.memory_length || needed > s.memory_length - s.offset ||
	    s.offset > (uintptr_t)-1 - s.kernel_address ||
	    needed > (uintptr_t)-1 - s.kernel_address - s.offset)
		return false;
	int32_t x0 = dx < 0 ? 0 : dx, y0 = dy < 0 ? 0 : dy;
	int32_t x1 = (int64_t)dx + dw > width ? (int32_t)width : dx + dw;
	int32_t y1 = (int64_t)dy + dh > height ? (int32_t)height : dy + dh;
	if (x0 >= x1 || y0 >= y1) return false;
	const uint8_t *src = (const uint8_t *)(s.kernel_address + s.offset);
	if (panel_content) {
		/* The caller selects this only for a full, unblended BGRA replacement. */
		if (fmt != FormatBGRA || blend || sx || sy || dx || dy ||
		    sw != (int32_t)width || dw != sw || sh != (int32_t)height || dh != sh)
			return false;
		copy_rows_to_canvas_and_panel(dst, panel_content, stride, src, s.bytes_per_row, width, height);
	} else if (sw == dw && sh == dh) {
		rows(dst + (uint64_t)y0 * stride + (uint64_t)x0 * 4, stride,
		    src + (uint64_t)((int64_t)sy + y0 - dy) * s.bytes_per_row + (uint64_t)((int64_t)sx + x0 - dx) * 4,
		    s.bytes_per_row, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0), fmt, blend);
	} else {
		scaled(dst, stride, width, height, src, s.bytes_per_row, sx, sy, sw, sh,
		    dx, dy, dw, dh, fmt, blend);
	}
	return true;
}

/*
 * Validate one full-panel scanout candidate and compute the panel window.
 * Conditions are exactly the ones directPresent() checked before it asked for
 * the kernel mapping: a registered scanout address, 4-byte elements, a surface
 * at least panel-sized, and a 16-byte aligned fetch inside the 32-bit display
 * address window. The caller performs the kernelAddress() check afterwards in
 * the same order as before; kernelAddress() may create a mapping lazily, so it
 * must not run for candidates that fail these checks. Reject is diagnostic.
 */
inline bool
validate(const Surface &s, bool controller_present, uint32_t panel_w, uint32_t panel_h,
    uint32_t logical_w, uint32_t logical_h, int32_t off_x, int32_t off_y,
    Scanout *out, Reject *reject)
{
	if (!out) {
		if (reject) {
			*reject = RejectNotScanoutMemory;
		}
		return false;
	}
	if (!controller_present) {
		if (reject) {
			*reject = RejectNoController;
		}
		return false;
	}
	if (s.scanout_phys == 0) {
		if (reject) {
			*reject = RejectNotScanoutMemory;
		}
		return false;
	}
	if (s.bytes_per_element != 4) {
		if (reject) {
			*reject = RejectElementSize;
		}
		return false;
	}
	if (s.width < panel_w || s.height < panel_h) {
		if (reject) {
			*reject = RejectTooSmall;
		}
		return false;
	}
	/* full-screen surface: panel window at the logical offset */
	uint32_t ox = (s.width - panel_w) / 2, oy = (s.height - panel_h) / 2;
	if (s.width == logical_w && s.height == logical_h) {
		ox = (uint32_t)off_x;
		oy = (uint32_t)off_y;
	}
	uint64_t pa = s.scanout_phys + s.offset + (uint64_t)oy * s.bytes_per_row + (uint64_t)ox * 4;
	if ((pa & 0xf) != 0) {
		if (reject) {
			*reject = RejectAlignment;
		}
		return false;
	}
	if (!(pa + (uint64_t)panel_h * s.bytes_per_row < (1ull << 32))) {
		if (reject) {
			*reject = RejectAddressWindow;
		}
		return false;
	}
	out->phys = pa;
	out->kernel_address = 0;
	out->cache_address = 0;
	out->stride = s.bytes_per_row;
	out->offset_x = ox;
	out->offset_y = oy;
	if (reject) {
		*reject = RejectNone;
	}
	return true;
}

/* Fill the CPU windows once the caller has obtained a non-zero mapping. */
inline void
mapped_addresses(const Surface &s, uintptr_t base, Scanout *out)
{
	out->kernel_address = base + s.offset + (uint64_t)out->offset_y * s.bytes_per_row + (uint64_t)out->offset_x * 4;
	out->cache_address = base + s.offset + (uint64_t)out->offset_y * s.bytes_per_row;
}

/*
 * NativeMetal V2 Phase 5: registered scan-out buffers and the fence-gated flip
 * queue. Pure bookkeeping like the rest of this file: no MMIO, no locks, no
 * allocation. The owner of the single global pool (PLJ110Framebuffer.cpp,
 * plj110_scanout_*) holds its lock around every call; the render service
 * only reaches it through those functions (PLJ110ScanoutPool.h).
 *
 * A scan-out buffer is a render resource whose memory the display engine can
 * fetch directly (PLJ110: a slot of the LK framebuffer reservation). One client
 * holds the display lease at a time. A present names a buffer and the
 * submission of the owner's render context that produced it; its display
 * fence is published when queued. The flip happens only once that
 * submission completed; a failed / uncertain submission or a closed owner
 * drops the frame (counted), and a newer ready frame supersedes an older one
 * still waiting for the next flip (counted, not dropped).
 */
enum : uint32_t { kScanoutMax = 4, kFlipQueue = 8 };

struct ScanoutEntry {
	uint64_t phys;
	uint64_t bytes;
	uintptr_t owner;          /* opaque render context, 0 = free */
	uint32_t handle;          /* render resource handle in that context */
	uint32_t slot;            /* backing slot (PLJ110: LK reservation slot) */
	uint32_t stride;
	uint32_t width;
	uint32_t height;
	uint32_t format;
};

struct PendingFlip {
	uintptr_t owner;          /* 0 = free */
	uint32_t entry;
	uint32_t pad;
	uint64_t submission;      /* bound submission of the owner's context */
	uint64_t present_id;
	uint64_t display_fence;
	uint64_t not_before;      /* absolute time, 0 = asap */
	uint64_t deadline;        /* absolute time, 0 = none: drop when passed */
};

enum FlipDecision { FlipWait, FlipNow, FlipDrop };

/* completed: the owner context's completed submission (monotonic, in order);
 * failed: the context saw a failed or uncertain submission (disabled). */
inline FlipDecision
flip_decide(const PendingFlip &p, uint64_t completed, bool failed, uint64_t now)
{
	if (completed >= p.submission) {
		return (!p.not_before || now >= p.not_before) ? FlipNow : FlipWait;
	}
	if (failed) {
		return FlipDrop;
	}
	if (p.deadline && now >= p.deadline) {
		return FlipDrop;
	}
	return FlipWait;
}

struct ScanoutStats {
	uint64_t queued, flipped, superseded, dropped_failed, dropped_timeout, dropped_owner, refused;
};

struct ScanoutPool {
	ScanoutEntry entry[kScanoutMax];
	PendingFlip queue[kFlipQueue];
	uintptr_t lease;          /* client holding the display, 0 = framebuffer owns it */
	uint64_t next_fence;      /* last published display fence */
	uint64_t shown_fence;     /* display fence of the frame on the panel */
	uint64_t shown_timestamp; /* GPU timestamp sampled when that frame was ready */
	int32_t shown_entry;      /* -1 = none of ours */
	int32_t armed_entry;      /* flip programmed, waiting for the panel start */
	uint64_t armed_fence;
	uint64_t armed_timestamp;
	ScanoutStats stats;
};

inline void
pool_init(ScanoutPool *p)
{
	memset(p, 0, sizeof(*p));
	p->shown_entry = p->armed_entry = -1;
}

inline uint32_t
pool_count(const ScanoutPool &p, uintptr_t owner)
{
	uint32_t n = 0;
	for (uint32_t i = 0; i < kScanoutMax; i++) {
		n += p.entry[i].owner && (!owner || p.entry[i].owner == owner);
	}
	return n;
}

/* Slot already in use by any entry? */
inline bool
pool_slot_used(const ScanoutPool &p, uint32_t slot)
{
	for (uint32_t i = 0; i < kScanoutMax; i++) {
		if (p.entry[i].owner && p.entry[i].slot == slot) {
			return true;
		}
	}
	return false;
}

/* Returns the entry index, -1 when the lease belongs to another client or the
 * table is full. Takes the lease when it is free. */
inline int
pool_add(ScanoutPool *p, const ScanoutEntry &e)
{
	if (!e.owner || !e.handle || !e.phys || !e.bytes || (p->lease && p->lease != e.owner) || pool_slot_used(*p, e.slot)) {
		return -1;
	}
	for (uint32_t i = 0; i < kScanoutMax; i++) {
		if (!p->entry[i].owner) {
			p->entry[i] = e;
			p->lease = e.owner;
			return (int)i;
		}
	}
	return -1;
}

inline int
pool_find(const ScanoutPool &p, uintptr_t owner, uint32_t handle)
{
	for (uint32_t i = 0; i < kScanoutMax; i++) {
		if (p.entry[i].owner && p.entry[i].owner == owner && p.entry[i].handle == handle) {
			return (int)i;
		}
	}
	return -1;
}

inline void
pool_drop_entry_flips(ScanoutPool *p, uint32_t index)
{
	for (uint32_t i = 0; i < kFlipQueue; i++) {
		if (p->queue[i].owner && p->queue[i].entry == index) {
			p->queue[i].owner = 0;
			p->stats.dropped_owner++;
		}
	}
	if (p->armed_entry == (int32_t)index) {
		p->armed_entry = -1;
		p->stats.dropped_owner++;
	}
}

/* Buffer leaves the pool. The entry on the panel cannot leave while the lease
 * holds the display (the engine is fetching it): false. */
inline bool
pool_remove(ScanoutPool *p, uintptr_t owner, uint32_t handle)
{
	int i = pool_find(*p, owner, handle);
	if (i < 0 || (p->shown_entry == i && pool_count(*p, owner) > 1)) {
		return false;
	}
	pool_drop_entry_flips(p, (uint32_t)i);
	if (p->shown_entry == i) {
		p->shown_entry = -1;
	}
	memset(&p->entry[i], 0, sizeof(p->entry[i]));
	if (!pool_count(*p, owner)) {
		p->lease = 0;
	}
	return true;
}

/* Context closing: every buffer and pending flip of that owner goes; the lease
 * returns to the framebuffer. Returns true when the panel showed one of them
 * (the caller must give the panel back to the framebuffer before the memory
 * is released). */
inline bool
pool_owner_gone(ScanoutPool *p, uintptr_t owner)
{
	bool shown = false;
	for (uint32_t i = 0; i < kScanoutMax; i++) {
		if (p->entry[i].owner == owner && owner) {
			pool_drop_entry_flips(p, i);
			shown |= p->shown_entry == (int32_t)i;
			if (p->shown_entry == (int32_t)i) {
				p->shown_entry = -1;
			}
			memset(&p->entry[i], 0, sizeof(p->entry[i]));
		}
	}
	if (p->lease == owner) {
		p->lease = 0;
	}
	return shown;
}

/* Queue a present. The display fence is published here (queue time). A full
 * queue refuses (counted): the client presents faster than the panel flips
 * and must wait for its earlier frames. */
inline bool
pool_queue(ScanoutPool *p, uintptr_t owner, uint32_t handle, uint64_t submission, uint64_t present_id,
    uint64_t not_before, uint64_t deadline, uint64_t *fence)
{
	int e = pool_find(*p, owner, handle);
	if (e < 0 || p->lease != owner || !submission) {
		p->stats.refused++;
		return false;
	}
	for (uint32_t i = 0; i < kFlipQueue; i++) {
		if (!p->queue[i].owner) {
			PendingFlip f = {owner, (uint32_t)e, 0, submission, present_id, ++p->next_fence, not_before, deadline};
			p->queue[i] = f;
			p->stats.queued++;
			if (fence) {
				*fence = f.display_fence;
			}
			return true;
		}
	}
	p->stats.refused++;
	return false;
}

/*
 * Decide every pending flip. state(owner, &completed, &failed) reports the
 * owner's context. Drops are counted; of the frames ready now the newest
 * (highest display fence) wins and the older ones are superseded. Returns the
 * entry to flip (and its fence), or -1. A flip into the entry the panel is
 * fetching is still allowed: the client re-presented the same buffer.
 */
template <class State>
inline int
pool_service(ScanoutPool *p, uint64_t now, State state, uint64_t *fence_out)
{
	int best = -1;
	for (uint32_t i = 0; i < kFlipQueue; i++) {
		PendingFlip &f = p->queue[i];
		if (!f.owner) {
			continue;
		}
		uint64_t completed = 0;
		bool failed = false;
		if (!state(f.owner, &completed, &failed)) {
			f.owner = 0;
			p->stats.dropped_owner++;
			continue;
		}
		switch (flip_decide(f, completed, failed, now)) {
		case FlipWait:
			break;
		case FlipDrop:
			if (f.deadline && now >= f.deadline && !failed) {
				p->stats.dropped_timeout++;
			} else {
				p->stats.dropped_failed++;
			}
			f.owner = 0;
			break;
		case FlipNow:
			if (best < 0 || f.display_fence > p->queue[best].display_fence) {
				if (best >= 0) {
					p->queue[best].owner = 0;
					p->stats.superseded++;
				}
				best = (int)i;
			} else {
				f.owner = 0;
				p->stats.superseded++;
			}
			break;
		}
	}
	if (best < 0) {
		return -1;
	}
	PendingFlip f = p->queue[best];
	p->queue[best].owner = 0;
	if (fence_out) {
		*fence_out = f.display_fence;
	}
	return (int)f.entry;
}

/* The panel started fetching the armed entry. */
inline void
pool_shown(ScanoutPool *p, int entry, uint64_t fence, uint64_t gpu_timestamp)
{
	p->shown_entry = entry;
	if (fence > p->shown_fence) {
		p->shown_fence = fence;
	}
	p->shown_timestamp = gpu_timestamp;
	p->stats.flipped++;
}

/* Scan-out check of a registered buffer: the same rules as validate() for a
 * registered scanout_phys (the entry's physical base takes that role). */
inline bool
validate_entry(const ScanoutEntry &e, bool controller_present, uint32_t panel_w, uint32_t panel_h,
    Scanout *out, Reject *reject)
{
	Surface s = {};
	s.scanout_phys = e.phys;
	s.memory_length = e.bytes;
	s.pixel_format = 0x42475241;   /* 'BGRA' */
	s.bytes_per_element = 4;
	s.element_width = s.element_height = 1;
	s.width = e.width;
	s.height = e.height;
	s.bytes_per_row = e.stride;
	if ((uint64_t)e.stride * e.height > e.bytes || e.stride < e.width * 4) {
		if (reject) {
			*reject = RejectTooSmall;
		}
		return false;
	}
	return validate(s, controller_present, panel_w, panel_h, e.width, e.height, 0, 0, out, reject);
}

} /* namespace plj110_display */

#endif /* PLJ110_DISPLAY_BACKEND_INC */

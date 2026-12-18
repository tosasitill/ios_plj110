/* SPDX-License-Identifier: MIT */
#ifndef X9_DISPLAY_GEOMETRY_H
#define X9_DISPLAY_GEOMETRY_H

/* Keep these equal to mkadt.py. The panel is 1256x2760. 1254x2760 is exactly
 * 418x920 pt @3x, so CoreAnimation rasterises glyphs on the panel's native
 * grid instead of scaling a 1125x2436 image. The remaining two columns are
 * edge-clamped copies of the first/last canvas column; every interior pixel
 * and every row stays 1:1. MobilePhone's 2760 style has no switch arm, so the
 * UI bridge forces its D22 style 4 separately. */
#define X9_PANEL_W 1256u
#define X9_PANEL_H 2760u
#define X9_CANVAS_W 1254u
#define X9_CANVAS_H 2760u
#define X9_D22_CANVAS_W 1125u
#define X9_D22_CANVAS_H 2436u

enum {
	X9_FILL_LAYOUT_STRETCH = 0,
	X9_FILL_LAYOUT_CENTER = 1,
	X9_FILL_LAYOUT_COUNT = 2,
};

#ifdef __cplusplus
extern "C" uint32_t x9_fill_layout_get(void);
#endif

#define X9_FILL_CENTER_X ((X9_PANEL_W - X9_CANVAS_W) / 2)
#define X9_FILL_CENTER_Y ((X9_PANEL_H - X9_CANVAS_H) / 2)

/* Pixel-centre inverse of a full-axis stretch. HID uses normalized 16.16
 * coordinates: backboardd applies the logical display dimensions afterwards.
 * No extra offset or second logical/panel ratio belongs in the HID event. */
static inline int32_t
x9_fill_normalized(int32_t pixel, uint32_t extent)
{
	if (!extent) return 0;
	if (pixel < 0) pixel = 0;
	if ((uint32_t)pixel >= extent) pixel = (int32_t)extent - 1;
	return (int32_t)((((uint64_t)(uint32_t)pixel * 2 + 1) << 15) / extent);
}

/* Inverse of the native layout. Touches on the two edge-clamped panel columns
 * map to the nearest logical edge. */
static inline int32_t
x9_center_normalized(int32_t pixel, int32_t origin, uint32_t extent)
{
	if (!extent || pixel < origin) return 0;
	if ((uint32_t)(pixel - origin) >= extent) return 0xffff;
	uint32_t relative = (uint32_t)(pixel - origin);
	/* Preserve exact endpoints and use pixel centres for interior samples.
	 * This makes a full-extent axis 1:1 while keeping the displayed pixel
	 * centres within their corresponding logical pixel. */
	if (relative == 0) return 0;
	if (relative == extent - 1) return 0xffff;
	return (int32_t)((((uint64_t)relative * 2 + 1) << 15) / extent);
}

static inline void
x9_fill_columns(uint16_t columns[X9_PANEL_W])
{
	for (uint32_t x = 0; x < X9_PANEL_W; x++)
		columns[x] = (uint16_t)(((uint64_t)(2 * x + 1) * X9_CANVAS_W) / (2 * X9_PANEL_W));
}

static inline void
x9_fill_rows(uint16_t rows[X9_PANEL_H])
{
	for (uint32_t y = 0; y < X9_PANEL_H; y++)
		rows[y] = (uint16_t)(((uint64_t)(2 * y + 1) * X9_CANVAS_H) / (2 * X9_PANEL_H));
}

/* Copy one horizontally contiguous run of pixels. XNU has no NEON
 * intrinsics in C, so use constant-size memcpy: clang lowers 32-byte and
 * 16-byte copies to paired ldp/stp of q registers, which is what makes this
 * faster than one 4-byte copy per output pixel. */
static inline void
x9_fill_copy_run(uint8_t *dst, const uint8_t *src, uint32_t pixels)
{
	while (pixels >= 16) {
		memcpy(dst, src, 64);
		src += 64; dst += 64; pixels -= 16;
	}
	while (pixels >= 8) {
		memcpy(dst, src, 32);
		src += 32; dst += 32; pixels -= 8;
	}
	if (pixels >= 4) {
		memcpy(dst, src, 16);
		src += 16; dst += 16; pixels -= 4;
	}
	while (pixels--) {
		uint32_t pixel;
		memcpy(&pixel, src, 4);
		memcpy(dst, &pixel, 4);
		src += 4; dst += 4;
	}
}

#define X9_FILL_BORDER_PIXEL 0xff000000u
/* Native canvas: the panel is exactly one column wider on each side. */
#define X9_CENTER_NATIVE (X9_PANEL_W == X9_CANVAS_W + 2 && X9_PANEL_H == X9_CANVAS_H)

/* Centre layout. Native canvas: fill the two edge columns from the canvas.
 * Smaller canvas (iOS 27 D93 1206x2622): opaque black border around the
 * centred canvas, rewritten every frame so no per-slot ready state can go
 * stale. When the fused draw already wrote the logical rectangle into the
 * panel slot, only the edges/border are written. Row padding is preserved. */
static inline void
x9_center_present(uint8_t *dst, uint32_t dst_stride, const uint8_t *src,
    uint32_t src_stride, bool content_copied)
{
#if X9_CENTER_NATIVE
	for (uint32_t y = 0; y < X9_CANVAS_H; y++) {
		const uint8_t *s = src + (uint64_t)y * src_stride;
		uint8_t *d = dst + (uint64_t)y * dst_stride;
		if (!content_copied) {
			memcpy(d + X9_FILL_CENTER_X * 4, s, X9_CANVAS_W * 4);
			memcpy(d, s, 4);
			memcpy(d + (X9_PANEL_W - 1) * 4, s + (X9_CANVAS_W - 1) * 4, 4);
		} else {
			/* Fused present wrote only the panel slot; the retained canvas
			 * is stale, so clamp the edges from the content just written. */
			memcpy(d, d + X9_FILL_CENTER_X * 4, 4);
			memcpy(d + (X9_PANEL_W - 1) * 4,
			    d + (X9_FILL_CENTER_X + X9_CANVAS_W - 1) * 4, 4);
		}
	}
#else
	static_assert(X9_PANEL_W >= X9_CANVAS_W && X9_PANEL_H >= X9_CANVAS_H,
	    "centre layout needs a canvas no larger than the panel");
	for (uint32_t y = 0; y < X9_PANEL_H; y++) {
		uint32_t *row = (uint32_t *)(dst + (uint64_t)y * dst_stride);
		if (y < X9_FILL_CENTER_Y || y >= X9_FILL_CENTER_Y + X9_CANVAS_H) {
			for (uint32_t x = 0; x < X9_PANEL_W; x++)
				row[x] = X9_FILL_BORDER_PIXEL;
			continue;
		}
		for (uint32_t x = 0; x < X9_FILL_CENTER_X; x++)
			row[x] = X9_FILL_BORDER_PIXEL;
		if (!content_copied)
			memcpy(row + X9_FILL_CENTER_X,
			    src + (uint64_t)(y - X9_FILL_CENTER_Y) * src_stride, X9_CANVAS_W * 4);
		for (uint32_t x = X9_FILL_CENTER_X + X9_CANVAS_W; x < X9_PANEL_W; x++)
			row[x] = X9_FILL_BORDER_PIXEL;
	}
#endif
}

/* Expand ONLY from a separate retained logical canvas into a physical slot.
 * Do not expand in place or ever seed the canvas from an expanded panel.
 * Nearest-neighbour, pixel-centred on both axes. It must use exactly the same
 * inverse map as HID. With the native 1254x2760 canvas this mode duplicates
 * only the two remaining horizontal pixels at fixed interior positions;
 * the default centre path edge-clamps instead. Padding
 * beyond X9_PANEL_W is not fetched by the panel and is untouched.
 *
 * x9_fill_columns() is monotone with per-step increments of 0 or 1, so a row
 * is a sequence of contiguous copy runs separated by duplicated columns.
 * The D22 1125->1256 ratio creates about 131 runs, so keep enough static
 * entries to avoid taking the much slower per-pixel fallback. Scan the runs
 * once per call (never per row) and copy each run with fixed-size movers. */
#define X9_FILL_MAX_RUNS 256u

struct x9_fill_run {
	uint16_t dst_x;
	uint16_t src_x;
	uint16_t len;
};

static inline uint32_t
x9_fill_build_runs(const uint16_t columns[X9_PANEL_W],
    struct x9_fill_run runs[X9_FILL_MAX_RUNS])
{
	uint32_t nruns = 0;
	uint32_t x = 0;

	while (x < X9_PANEL_W && nruns < X9_FILL_MAX_RUNS) {
		uint32_t run = 1;
		while (x + run < X9_PANEL_W &&
		    columns[x + run] == columns[x] + run &&
		    columns[x] + run < X9_CANVAS_W)
			run++;
		runs[nruns].dst_x = (uint16_t)x;
		runs[nruns].src_x = columns[x];
		runs[nruns].len = (uint16_t)run;
		nruns++;
		x += run;
	}
	return x < X9_PANEL_W ? 0 : nruns;
}

static inline void
x9_fill_expand_runs(uint8_t *dst, uint32_t dst_stride, const uint8_t *src,
    uint32_t src_stride, const uint16_t columns[X9_PANEL_W],
    const uint16_t rows[X9_PANEL_H],
    const struct x9_fill_run *runs, uint32_t nruns)
{
	if (!nruns) {
		for (uint32_t y = 0; y < X9_PANEL_H; y++) {
			const uint8_t *s = src + (uint64_t)rows[y] * src_stride;
			uint8_t *d = dst + (uint64_t)y * dst_stride;
			for (uint32_t x = 0; x < X9_PANEL_W; x++) {
				uint32_t pixel;
				memcpy(&pixel, s + (uint64_t)columns[x] * 4, 4);
				memcpy(d + (uint64_t)x * 4, &pixel, 4);
			}
		}
		return;
	}

	for (uint32_t y = 0; y < X9_PANEL_H; y++) {
		const uint8_t *s = src + (uint64_t)rows[y] * src_stride;
		uint8_t *d = dst + (uint64_t)y * dst_stride;
		if (y + 1 < X9_PANEL_H)
			__builtin_prefetch(src + (uint64_t)rows[y + 1] * src_stride, 0, 0);
		for (uint32_t i = 0; i < nruns; i++)
			x9_fill_copy_run(d + (uint64_t)runs[i].dst_x * 4,
			    s + (uint64_t)runs[i].src_x * 4, runs[i].len);
	}
}

static inline void
x9_fill_expand(uint8_t *dst, uint32_t dst_stride, const uint8_t *src,
    uint32_t src_stride, const uint16_t columns[X9_PANEL_W],
    const uint16_t rows[X9_PANEL_H])
{
	struct x9_fill_run runs[X9_FILL_MAX_RUNS];
	uint32_t nruns = x9_fill_build_runs(columns, runs);
	x9_fill_expand_runs(dst, dst_stride, src, src_stride, columns, rows, runs, nruns);
}
#endif

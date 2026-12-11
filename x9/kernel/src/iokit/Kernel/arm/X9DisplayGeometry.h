/* SPDX-License-Identifier: MIT */
#ifndef X9_DISPLAY_GEOMETRY_H
#define X9_DISPLAY_GEOMETRY_H

/* Keep these equal to mkadt.py. D22 is an iPhone X-class device, so UIKit must
 * remain 375x812 pt @3x. The panel is 1256x2760. The compositor can either
 * stretch both axes or copy the logical canvas point-for-point into a black
 * border. Both layouts preserve the D22 size that selects MobilePhone style 4. */
#define X9_PANEL_W 1256u
#define X9_PANEL_H 2760u
#define X9_CANVAS_W 1125u
#define X9_CANVAS_H 2436u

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

/* Inverse of the point-for-point centre layout. Touches in the black border
 * clamp to the nearest logical edge, matching the old enclosed display. */
static inline int32_t
x9_center_normalized(int32_t pixel, int32_t origin, uint32_t extent)
{
	if (!extent || pixel < origin) return 0;
	if ((uint32_t)(pixel - origin) >= extent) return 0xffff;
	return (int32_t)((((uint64_t)(uint32_t)(pixel - origin) * 2 + 1) << 15) / extent);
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
	while (pixels >= 8) {
		memcpy(dst, src, 32);
		src += 32; dst += 32; pixels -= 8;
	}
	while (pixels >= 4) {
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

/* Copy exactly one logical canvas into the panel centre. The caller clears the
 * destination before the first frame after boot or a layout change; subsequent
 * frames overwrite every displayed pixel and leave the black border intact. */
static inline void
x9_center_clear_border(uint8_t *dst, uint32_t dst_stride)
{
	const uint32_t side_bytes = X9_FILL_CENTER_X * 4;
	const uint32_t right_bytes =
	    (X9_PANEL_W - X9_CANVAS_W - X9_FILL_CENTER_X) * 4;

	for (uint32_t y = 0; y < X9_FILL_CENTER_Y; y++)
		memset(dst + (uint64_t)y * dst_stride, 0, X9_PANEL_W * 4);
	for (uint32_t y = X9_FILL_CENTER_Y;
	    y < X9_FILL_CENTER_Y + X9_CANVAS_H; y++) {
		uint8_t *row = dst + (uint64_t)y * dst_stride;
		memset(row, 0, side_bytes);
		memset(row + (uint64_t)(X9_FILL_CENTER_X + X9_CANVAS_W) * 4,
		    0, right_bytes);
	}
	for (uint32_t y = X9_FILL_CENTER_Y + X9_CANVAS_H;
	    y < X9_PANEL_H; y++)
		memset(dst + (uint64_t)y * dst_stride, 0, X9_PANEL_W * 4);
}

static inline void
x9_center_copy(uint8_t *dst, uint32_t dst_stride, const uint8_t *src,
    uint32_t src_stride)
{
	dst += (uint64_t)X9_FILL_CENTER_Y * dst_stride +
	    (uint64_t)X9_FILL_CENTER_X * 4;
	for (uint32_t y = 0; y < X9_CANVAS_H; y++) {
		memcpy(dst + (uint64_t)y * dst_stride,
		    src + (uint64_t)y * src_stride, X9_CANVAS_W * 4);
	}
}

/* Expand ONLY from a separate retained logical canvas into a physical slot.
 * Do not expand in place or ever seed the canvas from an expanded panel.
 * Nearest-neighbour, pixel-centred on both axes. Both axes contain repeated
 * pixels because the native 2436-row UIKit canvas is shorter than the
 * 2760-row panel; it must use exactly the same inverse map as HID. Padding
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

static inline void
x9_fill_expand(uint8_t *dst, uint32_t dst_stride, const uint8_t *src,
    uint32_t src_stride, const uint16_t columns[X9_PANEL_W],
    const uint16_t rows[X9_PANEL_H])
{
	struct x9_fill_run runs[X9_FILL_MAX_RUNS];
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

	if (x < X9_PANEL_W) {
		for (uint32_t y = 0; y < X9_PANEL_H; y++) {
			const uint8_t *s = src + (uint64_t)rows[y] * src_stride;
			uint8_t *d = dst + (uint64_t)y * dst_stride;
			for (x = 0; x < X9_PANEL_W; x++) {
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
		for (uint32_t i = 0; i < nruns; i++)
			x9_fill_copy_run(d + (uint64_t)runs[i].dst_x * 4,
			    s + (uint64_t)runs[i].src_x * 4, runs[i].len);
	}
}
#endif

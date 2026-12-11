/* Host regression executes the SAME geometry/compositor as the kernel. */
#include <cassert>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <vector>
#include <climits>

static bool PE_parse_boot_argn(const char *, int *, size_t) { return false; }
#include "../kernel/src/iokit/Kernel/arm/X9DisplayGeometry.h"
#include "../kernel/src/iokit/Kernel/arm/X9DisplayBackend.inc"

static void mapping()
{
	uint16_t columns[X9_PANEL_W];
	uint16_t rows[X9_PANEL_H];
	x9_fill_columns(columns);
	x9_fill_rows(rows);
	unsigned seen[X9_CANVAS_W] = {};
	for (uint32_t x = 0; x < X9_PANEL_W; x++) {
		assert(columns[x] < X9_CANVAS_W);
		assert(!x || columns[x] >= columns[x - 1]);
		seen[columns[x]]++;
		// The true inverse maps the touched pixel centre into the displayed
		// logical texel. Allow only the normalized 16.16 quantization error.
		int64_t fixed = (int64_t)x9_fill_normalized(x, X9_PANEL_W) * X9_CANVAS_W;
		assert(fixed >= (int64_t)columns[x] * 65536 - X9_CANVAS_W);
		assert(fixed < (int64_t)(columns[x] + 1) * 65536);
		assert(columns[x] + columns[X9_PANEL_W - 1 - x] == X9_CANVAS_W - 1);
	}
	unsigned duplicated = 0;
	for (unsigned n : seen) { assert(n == 1 || n == 2); duplicated += n - 1; }
	assert(duplicated == X9_PANEL_W - X9_CANVAS_W);
	for (uint32_t y = 0; y < X9_PANEL_H; y++) {
		assert(rows[y] < X9_CANVAS_H);
		assert(!y || rows[y] >= rows[y - 1]);
		int64_t fixed = (int64_t)x9_fill_normalized(y, X9_PANEL_H) * X9_CANVAS_H;
		assert(fixed >= (int64_t)rows[y] * 65536 - X9_CANVAS_H);
		assert(fixed < (int64_t)(rows[y] + 1) * 65536);
	}
	assert(rows[0] == 0 && rows[X9_PANEL_H - 1] == X9_CANVAS_H - 1);
	unsigned seen_rows[X9_CANVAS_H] = {};
	for (uint32_t y = 0; y < X9_PANEL_H; y++) seen_rows[rows[y]]++;
	unsigned duplicated_rows = 0;
	for (unsigned n : seen_rows) { assert(n == 1 || n == 2); duplicated_rows += n - 1; }
	assert(duplicated_rows == X9_PANEL_H - X9_CANVAS_H);
	assert(x9_fill_normalized(-20, X9_PANEL_W) == x9_fill_normalized(0, X9_PANEL_W));
	assert(x9_fill_normalized(INT_MAX, X9_PANEL_W) == x9_fill_normalized(X9_PANEL_W - 1, X9_PANEL_W));
	assert(x9_fill_normalized(0, 0) == 0);
	// For all 4 rotations, rotate the same normalized point AFTER inverse
	// stretch; no driver-side rotation or second scale is necessary.
	for (int x = 0; x < (int)X9_PANEL_W; x++) {
		double u = x9_fill_normalized(x, X9_PANEL_W) / 65536.0;
		double actual = (x + .5) / X9_PANEL_W;
		assert(actual - u >= 0 && actual - u < 1.0 / 65536);
		assert((1 - u) - (1 - actual) < 1.0 / 65536);
	}
}

static void centre()
{
	for (int x = 0; x < (int)X9_PANEL_W; x++) {
		int source = x - (int)X9_FILL_CENTER_X;
		if (source < 0) source = 0;
		if (source >= (int)X9_CANVAS_W) source = (int)X9_CANVAS_W - 1;
		int64_t fixed = (int64_t)x9_center_normalized(x, X9_FILL_CENTER_X,
		    X9_CANVAS_W) * X9_CANVAS_W;
		assert(fixed >= (int64_t)source * 65536);
		assert(fixed < (int64_t)(source + 1) * 65536);
	}
	for (int y = 0; y < (int)X9_PANEL_H; y++) {
		int source = y - (int)X9_FILL_CENTER_Y;
		if (source < 0) source = 0;
		if (source >= (int)X9_CANVAS_H) source = (int)X9_CANVAS_H - 1;
		int64_t fixed = (int64_t)x9_center_normalized(y, X9_FILL_CENTER_Y,
		    X9_CANVAS_H) * X9_CANVAS_H;
		assert(fixed >= (int64_t)source * 65536);
		assert(fixed < (int64_t)(source + 1) * 65536);
	}
	assert(x9_center_normalized(0, X9_FILL_CENTER_X, X9_CANVAS_W) == 0);
	assert(x9_center_normalized(X9_PANEL_W - 1, X9_FILL_CENTER_X,
	    X9_CANVAS_W) == 0xffff);
	assert(x9_center_normalized(0, X9_FILL_CENTER_Y, X9_CANVAS_H) == 0);
	assert(x9_center_normalized(X9_PANEL_H - 1, X9_FILL_CENTER_Y,
	    X9_CANVAS_H) == 0xffff);

	constexpr unsigned stride = 5120, words = stride / 4;
	std::vector<uint32_t> canvas(words * X9_CANVAS_H, 0xfeedbeef);
	std::vector<uint32_t> panel(words * X9_PANEL_H, 0xdeadbeef);
	for (unsigned y = 0; y < X9_CANVAS_H; y++)
		for (unsigned x = 0; x < X9_CANVAS_W; x++)
			canvas[y * words + x] = 0xff000000 | (y << 12) | x;
	const auto baseline = canvas;
	std::fill(panel.begin(), panel.end(), 0xdeadbeef);
	x9_center_clear_border((uint8_t *)panel.data(), stride);
	for (unsigned y = 0; y < X9_PANEL_H; y++) {
		for (unsigned x = 0; x < X9_PANEL_W; x++) {
			const bool outside =
			    y < X9_FILL_CENTER_Y ||
			    y >= X9_FILL_CENTER_Y + X9_CANVAS_H ||
			    x < X9_FILL_CENTER_X ||
			    x >= X9_FILL_CENTER_X + X9_CANVAS_W;
			assert(panel[y * words + x] == (outside ? 0xff000000u : 0xdeadbeefu));
		}
		for (unsigned x = X9_PANEL_W; x < words; x++)
			assert(panel[y * words + x] == 0xdeadbeef);
	}
	x9_center_copy((uint8_t *)panel.data(), stride, (const uint8_t *)canvas.data(), stride);
	assert(canvas == baseline);
	for (unsigned y = 0; y < X9_PANEL_H; y++) {
		for (unsigned x = 0; x < X9_PANEL_W; x++) {
			uint32_t expected = 0xff000000u;
			if (x >= X9_FILL_CENTER_X && x < X9_FILL_CENTER_X + X9_CANVAS_W &&
			    y >= X9_FILL_CENTER_Y && y < X9_FILL_CENTER_Y + X9_CANVAS_H)
				expected = canvas[(y - X9_FILL_CENTER_Y) * words +
				    (x - X9_FILL_CENTER_X)];
			assert(panel[y * words + x] == expected);
		}
		for (unsigned x = X9_PANEL_W; x < words; x++)
			assert(panel[y * words + x] == 0xdeadbeef);
	}
}

static x9_display::Surface surface(std::vector<uint32_t> &pixels, unsigned w, unsigned h)
{
	x9_display::Surface s = {};
	s.kernel_address = (uintptr_t)pixels.data();
	s.memory_length = pixels.size() * 4;
	s.pixel_format = 0x42475241;
	s.bytes_per_element = 4;
	s.element_width = s.element_height = 1;
	s.width = w; s.height = h; s.bytes_per_row = w * 4;
	return s;
}

static void compositor()
{
	using namespace x9_display;
	std::vector<uint32_t> src(16), dst(16, 0x12345678);
	for (unsigned i = 0; i < 16; i++) src[i] = 0xff000000 | i;
	Surface s = surface(src, 4, 4);
	auto draw = [&](Surface q, int sx, int sy, int sw, int sh, int dx, int dy, int dw, int dh,
	                Format fmt = FormatBGRA, bool blend = false) {
		return draw_canvas((uint8_t *)dst.data(), 16, 4, 4, q, sx, sy, sw, sh, dx, dy, dw, dh, fmt, blend);
	};
	assert(draw(s, 0, 0, 4, 4, 0, 0, 4, 4));
	assert(dst == src);
	std::fill(dst.begin(), dst.end(), 0x12345678);
	assert(draw(s, 1, 1, 3, 3, -1, -1, 3, 3));
	assert(dst[0] == src[10] && dst[1] == src[11] && dst[4] == src[14]);
	assert(dst[2] == 0x12345678 && dst[8] == 0x12345678);
	// 2x2 -> 4x4 and scaled negative/off-screen clipping.
	assert(draw(s, 1, 1, 2, 2, 0, 0, 4, 4));
	assert(dst[0] == src[5] && dst[2] == src[6] && dst[8] == src[9] && dst[15] == src[10]);
	assert(draw(s, 1, 1, 2, 2, -2, -2, 4, 4));
	assert(dst[0] == src[10]);
	auto before = dst;
	assert(!draw(s, -1, 0, 4, 4, 0, 0, 4, 4));
	assert(!draw(s, 0, 0, 5, 4, 0, 0, 5, 4));
	assert(!draw(s, 0, 0, 4, 4, INT_MAX, 0, 4, 4));
	assert(!draw(s, 0, 0, 4, 4, 0, INT_MAX, 4, 4));
	assert(!draw(s, 0, 0, 4, 4, 4, 4, 4, 4));
	Surface bad = s; bad.memory_length--;
	assert(!draw(bad, 0, 0, 4, 4, 0, 0, 4, 4));
	bad = s; bad.offset = UINT64_MAX;
	assert(!draw(bad, 0, 0, 4, 4, 0, 0, 4, 4));
	bad = s; bad.bytes_per_row = 15;
	assert(!draw(bad, 0, 0, 4, 4, 0, 0, 4, 4));
	bad = s; bad.element_width = 2;
	assert(!draw(bad, 0, 0, 4, 4, 0, 0, 4, 4));
	assert(!draw(s, 0, 0, 4, 4, 0, 0, 4, 4, FormatUnsupported));
	assert(before == dst); // invalid inputs never partially mutate a frame
	// Correct nonzero IOSurface byte offset, not merely rect offsets.
	std::vector<uint32_t> prefixed(20, 0xdeadbeef);
	std::copy(src.begin(), src.end(), prefixed.begin() + 4);
	Surface shifted = surface(prefixed, 4, 4); shifted.offset = 16;
	assert(draw(shifted, 0, 0, 4, 4, 0, 0, 4, 4) && dst == src);
	std::fill(src.begin(), src.end(), 0x80000040); // premultiplied RGBA red
	std::fill(dst.begin(), dst.end(), 0xff000080);
	assert(draw(s, 0, 0, 4, 4, 0, 0, 4, 4, FormatRGBA, true));
	assert(dst[0] == blend_pixel(to_bgra(src[0], FormatRGBA), 0xff000080));
}

static void fullscreen_center_copy()
{
	using namespace x9_display;
	constexpr unsigned src_stride = 4608, dst_stride = 5120;
	constexpr unsigned src_words = src_stride / 4, dst_words = dst_stride / 4;
	constexpr uint32_t untouched = 0x78563412u;
	std::vector<uint32_t> src(src_words * X9_CANVAS_H, untouched);
	for (unsigned y = 0; y < X9_CANVAS_H; y++)
		for (unsigned x = 0; x < X9_CANVAS_W; x++)
			src[y * src_words + x] = (y << 21) ^ (y << 12) ^ x;
	Surface s = surface(src, X9_CANVAS_W, X9_CANVAS_H);
	s.bytes_per_row = src_stride;
	std::vector<uint32_t> canvas(dst_words * X9_CANVAS_H, untouched);
	std::vector<uint32_t> panel(dst_words * X9_PANEL_H, untouched);
	auto expected_canvas = canvas;
	auto expected_panel = panel;
	auto *target = (uint8_t *)panel.data();
	auto *expected = (uint8_t *)expected_panel.data();
	auto *content = target + X9_FILL_CENTER_Y * dst_stride + X9_FILL_CENTER_X * 4;
	auto draw = [&](std::vector<uint32_t> &dst, const Surface &input, unsigned height,
	                Format fmt, bool blend, uint8_t *dup = nullptr) {
		return draw_canvas((uint8_t *)dst.data(), dst_stride, X9_CANVAS_W, X9_CANVAS_H,
		    input, 0, 0, X9_CANVAS_W, height, 0, 0, X9_CANVAS_W, height, fmt, blend, dup);
	};

	assert(draw(expected_canvas, s, X9_CANVAS_H, FormatBGRA, false));
	x9_center_clear_border(expected, dst_stride);
	x9_center_copy(expected, dst_stride, (const uint8_t *)expected_canvas.data(), dst_stride);
	assert(draw(canvas, s, X9_CANVAS_H, FormatBGRA, false, content));
	x9_center_clear_border(target, dst_stride);
	assert(canvas == expected_canvas);
	assert(panel == expected_panel);

	// Invalid bounds and a partial update cannot use the fused path.
	Surface short_s = s;
	short_s.memory_length = (X9_CANVAS_H - 1) * src_stride + X9_CANVAS_W * 4 - 1;
	assert(!draw(canvas, short_s, X9_CANVAS_H, FormatBGRA, false, content));
	assert(!draw(canvas, s, 100, FormatBGRA, false, content));
	assert(canvas == expected_canvas);
	assert(panel == expected_panel);

	// A later blended layer still starts from the retained logical frame.
	std::fill(src.begin(), src.end(), 0x80654321u);
	assert(draw(canvas, s, 100, FormatBGRA, true));
	assert(draw(expected_canvas, s, 100, FormatBGRA, true));
	x9_center_copy(target, dst_stride, (const uint8_t *)canvas.data(), dst_stride);
	x9_center_copy(expected, dst_stride, (const uint8_t *)expected_canvas.data(), dst_stride);
	assert(panel == expected_panel);
}

static void fullscreen()
{
	using namespace x9_display;
	constexpr unsigned stride = 5120, words = stride / 4;
	std::vector<uint32_t> canvas(words * X9_CANVAS_H, 0xfeedbeef);
	std::vector<uint32_t> panel(words * X9_PANEL_H, 0xdeadbeef);
	for (unsigned y = 0; y < X9_CANVAS_H; y++)
		for (unsigned x = 0; x < X9_CANVAS_W; x++) canvas[y * words + x] = 0xff000000 | (y << 12) | x;
	uint16_t columns[X9_PANEL_W]; x9_fill_columns(columns);
	uint16_t rows[X9_PANEL_H]; x9_fill_rows(rows);
	auto baseline = canvas;
	for (unsigned frame = 0; frame < 8; frame++) {
		x9_fill_expand((uint8_t *)panel.data(), stride, (const uint8_t *)canvas.data(), stride, columns, rows);
		assert(canvas == baseline); // no feedback/cumulative stretching
		for (unsigned y = 0; y < X9_PANEL_H; y++) {
			for (unsigned x = 0; x < X9_PANEL_W; x++)
				assert(panel[y * words + x] == canvas[rows[y] * words + columns[x]]);
			for (unsigned x = X9_PANEL_W; x < words; x++) assert(panel[y * words + x] == 0xdeadbeef);
		}
	}
	// Keyboard-sized bottom layer + small island-shaped top overlay share the
	// logical canvas; preserved background and both physical edge pixels.
	std::vector<uint32_t> keyboard(X9_CANVAS_W * 600, 0xffaabbcc);
	Surface k = surface(keyboard, X9_CANVAS_W, 600);
	assert(draw_canvas((uint8_t *)canvas.data(), stride, X9_CANVAS_W, X9_CANVAS_H,
	    k, 0, 0, X9_CANVAS_W, 600, 0, X9_CANVAS_H - 600, X9_CANVAS_W, 600, FormatBGRA, false));
	std::vector<uint32_t> island(360 * 100, 0xff112233);
	Surface i = surface(island, 360, 100);
	assert(draw_canvas((uint8_t *)canvas.data(), stride, X9_CANVAS_W, X9_CANVAS_H,
	    i, 0, 0, 360, 100, (X9_CANVAS_W - 360) / 2, 20, 360, 100, FormatBGRA, true));
	x9_fill_expand((uint8_t *)panel.data(), stride, (const uint8_t *)canvas.data(), stride, columns, rows);
	assert(panel[(X9_PANEL_H - 1) * words] == 0xffaabbcc);
	assert(panel[X9_PANEL_H * words - (words - 1255)] == 0xffaabbcc);
	unsigned island_y = 0;
	for (; island_y < X9_PANEL_H; island_y++)
		if (rows[island_y] == 20) break;
	assert(island_y < X9_PANEL_H && island_y > 0);
	assert(panel[island_y * words + X9_PANEL_W / 2] == 0xff112233);
	assert(panel[(island_y - 1) * words + X9_PANEL_W / 2] ==
	    baseline[rows[island_y - 1] * words + columns[X9_PANEL_W / 2]]);
	assert(canvas[(X9_CANVAS_H - 601) * words] == baseline[(X9_CANVAS_H - 601) * words]);
	// Explicit removal clears logical pixels; output must not retain side strips.
	memset(canvas.data(), 0, canvas.size() * 4);
	x9_fill_expand((uint8_t *)panel.data(), stride, (const uint8_t *)canvas.data(), stride, columns, rows);
	for (unsigned y = 0; y < X9_PANEL_H; y++)
		for (unsigned x = 0; x < X9_PANEL_W; x++) assert(panel[y * words + x] == 0);
}

int main()
{
	mapping(); centre(); compositor(); fullscreen(); fullscreen_center_copy();
	puts("PASS: stretch and point maps, 131/324 duplicate stretch pixels, centred borders, clipping/bounds/offset/alpha, full panel/retention/padding/keyboard-overlay");
}

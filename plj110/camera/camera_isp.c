/* SPDX-License-Identifier: MIT
 * HakiOS 63fc2b4 userland import, PLJ110 adaptation 2026. See LICENSE.hakios.
 */
/*
 * The cameras' frames made into pictures by the processor (see camera_isp.h): one pixel per 2x2
 * cell, the nearest cell for each pixel of the picture (previews), or every pixel by bilinear
 * demosaic (stills); per pixel, in this order: the black level off, lens shading (a grid of gains per
 * colour, when there is one), the white balance's and AE's gains, the colour matrix (identity until
 * one is set), sRGB's curve. Grey-world white balance; no noise reduction yet. The colour matrix and
 * the lens shading can come from the camera's own tuning (isp_load_tuning(), isp_tune()).
 */
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "camera_isp.h"
#include "camera_profile.h"

/* RAW10 black can vary between sensors. Keep the gamma curve fixed. */
static inline int white_level(const struct hakios_camera_frame *f)
{
	return f->black < 1023 ? 1023 - (int)f->black : 1;
}
#define LUT_WHITE       3836            /* gamma table saturation index */

#define ISP_GAMMA_MAX 4096

void
isp_init(struct isp *isp)
{
	memset(isp, 0, sizeof(*isp));
	isp->wb[0] = isp->wb[1] = isp->wb[2] = 1;
	isp->digital = 1;
	isp->zoom = 1;
	for (int i = 0; i < 3; i++) {
		isp->ccm[i][i] = 1;
	}
	for (int i = 0; i < ISP_GAMMA_MAX; i++) {
		double v = i >= LUT_WHITE ? 1 : (double)i / LUT_WHITE;

		v = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1 / 2.4) - 0.055;
		isp->gamma[i] = (uint8_t)(v * 255 + 0.5);
	}
}

/* BT.709 OETF on the same linear RGB as the ordinary sRGB renderer.
 * Rec.709 and sRGB share primaries. The YCbCr matrix is selected separately. */
void
isp_fill_bt709_transfer(uint8_t gamma[ISP_GAMMA_MAX])
{
	for (int i = 0; i < ISP_GAMMA_MAX; ++i) {
		double v = i >= LUT_WHITE ? 1 : (double)i / LUT_WHITE;

		v = v < 0.018 ? 4.5 * v : 1.099 * pow(v, 0.45) - 0.099;
		gamma[i] = (uint8_t)(v * 255 + 0.5);
	}
}

/* Keep the preview look in sRGB coordinates. Convert the adjusted
 * signal back to linear light before encoding a BT.709 output. */
void
isp_fill_tuned_transfer(uint8_t gamma[ISP_GAMMA_MAX], bool bt709)
{
	for (int i = 0; i < ISP_GAMMA_MAX; ++i) {
		double v = i >= LUT_WHITE ? 1 : (double)i / LUT_WHITE;
		double s = v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1 / 2.4) - 0.055;
		s = 0.80 * s + 0.20 * s * s * (3 - 2 * s);
		if (bt709) {
			v = s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4);
			s = v < 0.018 ? 4.5 * v : 1.099 * pow(v, 0.45) - 0.099;
		}
		gamma[i] = (uint8_t)(s * 255 + 0.5);
	}
}

/* where red and blue are in a cell (0 top left, 1 top right, 2 bottom left, 3 bottom right) */
static void
cell_places(uint32_t bayer, int *r, int *b)
{
	static const int red[4] = { 0, 1, 2, 3 }, blue[4] = { 3, 2, 1, 0 };

	*r = red[bayer & 3];
	*b = blue[bayer & 3];
}

static inline int
raw10_site(const uint8_t *group, unsigned i)
{
	return group[i] << 2 | ((group[4] >> (i * 2)) & 3);
}

/* the four values of the cell at cx of the pair of lines from `top' (above black, 0 and up) */
static inline void
cell(const uint8_t *top, size_t stride, uint32_t cx, int black, int v[4])
{
	const uint8_t *g0 = top + (size_t)(cx >> 1) * 5, *g1 = g0 + stride;
	unsigned o = (cx & 1) * 2;

	v[0] = raw10_site(g0, o) - black;
	v[1] = raw10_site(g0, o + 1) - black;
	v[2] = raw10_site(g1, o) - black;
	v[3] = raw10_site(g1, o + 1) - black;
	for (int i = 0; i < 4; i++) {
		v[i] = v[i] < 0 ? 0 : v[i];
	}
}

float
isp_sharpness(const struct hakios_camera_frame *f, const uint8_t *raw, float x0, float y0, float x1, float y1, float *level)
{
	enum { BLOCK = 4, MAX_BLOCKS = 512 };
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	uint32_t cx0 = (uint32_t)(x0 * cells_w), cx1 = (uint32_t)(x1 * cells_w), cy0 = (uint32_t)(y0 * cells_h),
	    cy1 = (uint32_t)(y1 * cells_h);
	float above[MAX_BLOCKS], here[MAX_BLOCKS];
	double steps = 0, sum = 0;
	uint32_t blocks_w, rows = 0, n = 0;
	int r, b;

	cell_places(f->bayer, &r, &b);
	cx1 = cx1 > cells_w ? cells_w : cx1;
	cy1 = cy1 > cells_h ? cells_h : cy1;
	blocks_w = cx1 > cx0 ? (cx1 - cx0) / BLOCK : 0;
	blocks_w = blocks_w > MAX_BLOCKS ? MAX_BLOCKS : blocks_w;
	/*
	 * Green's mean over blocks of 4x4 cells, and the squares of the steps between neighbouring
	 * blocks: a cell's own noise is a quarter of itself in a block's mean, and the picture's edges are
	 * not -- in the dark, at 32x and more, the steps from cell to cell were the noise's alone and the
	 * focus went wherever it liked.
	 */
	for (uint32_t by = cy0; by + BLOCK <= cy1; by += BLOCK, rows++) {
		for (uint32_t bx = 0; bx < blocks_w; bx++) {
			uint32_t g = 0;

			for (uint32_t cy = by; cy < by + BLOCK; cy++) {
				const uint8_t *top = raw + (size_t)cy * 2 * f->stride;

				for (uint32_t cx = cx0 + bx * BLOCK; cx < cx0 + bx * BLOCK + BLOCK; cx++) {
					int v[4];

					cell(top, f->stride, cx, (int)f->black, v);
					for (int i = 0; i < 4; i++) {
						g += i != r && i != b ? (uint32_t)v[i] : 0;
					}
				}
			}
			here[bx] = g / (2.0f * BLOCK * BLOCK);
			sum += here[bx];
			n++;
			if (bx > 0) {
				steps += (here[bx] - here[bx - 1]) * (here[bx] - here[bx - 1]);
			}
			if (rows > 0) {
				steps += (here[bx] - above[bx]) * (here[bx] - above[bx]);
			}
		}
		memcpy(above, here, sizeof(float) * blocks_w);
	}
	double mean = n ? sum / n : 0;

	if (level != NULL) {
		*level = (float)mean;
	}
	return mean > 0 ? (float)(steps / n / (mean * mean)) : 0;
}

static inline void lsc_at(const struct isp *isp, float u, float v, float g[3]);

void
isp_measure(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, struct isp_stats *s)
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	double sum[3] = { 0, 0, 0 }, grey[2] = { 0, 0 }, neutral[2] = { 0, 0 };
	float gains[3] = { 1, 1, 1 };
	int r, b;

	memset(s, 0, sizeof(*s));
	cell_places(f->bayer, &r, &b);
	for (uint32_t cy = 0; cy < cells_h; cy += 4) {
		const uint8_t *top = raw + (size_t)cy * 2 * f->stride;
		float v_pos = cells_h > 1 ? (float)cy / (cells_h - 1) : 0;

		for (uint32_t cx = 0; cx < cells_w; cx += 4) {
			int v[4], g = 0, top_v = 0;

			cell(top, f->stride, cx, (int)f->black, v);
			for (int i = 0; i < 4; i++) {
				g += i != r && i != b ? v[i] : 0;
				top_v = v[i] > top_v ? v[i] : top_v;
			}
			g /= 2;
			sum[0] += v[r];
			sum[1] += g;
			sum[2] += v[b];
			/*
			 * The white balance leaves out a cell with a colour near white -- a lamp, a screen:
			 * green, the most sensitive, stops there first and the cell would count as magenta --
			 * and one near black, where noise cut off at the black level is all there is.
			 */
			if (top_v < white_level(f) * 9 / 10 && g >= 24) {
				float cr = (float)v[r], cg = (float)g, cb = (float)v[b];

				/*
				 * As the picture will have it: the lens shading raises the corners several times, and
				 * the light there counts for that much more than in the frame as it comes.
				 */
				if (isp != NULL && isp->lsc.on) {
					lsc_at(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, v_pos, gains);
					cr *= gains[0];
					cg *= gains[1];
					cb *= gains[2];
				}
				/*
				 * Each cell's colour, not its light: summed, a lamp or a screen in the picture -- tens of
				 * times brighter than the room it is in -- would have the white balance to itself, and
				 * the room would be left the colour of its light.
				 */
				grey[0] += cr / cg;
				grey[1] += cb / cg;
				s->grey_cells++;
				/*
				 * Grey, or within a third of it in red and blue, with the white balance as it is: what
				 * the white balance should make grey, without the coloured things around it (the
				 * colour matrix makes any mistake in it twice as plain).
				 */
				if (isp != NULL) {
					float wr = cr * isp->wb[0] / cg, wb = cb * isp->wb[2] / cg;

					if (wr > 0.75f && wr < 1.33f && wb > 0.75f && wb < 1.33f) {
						neutral[0] += cr / cg;
						neutral[1] += cb / cg;
						s->neutral_cells++;
					}
				}
			}
			s->hist[g >> 4 > 63 ? 63 : g >> 4]++;
			s->cells++;
		}
	}
	for (int c = 0; c < 3; c++) {
		s->mean[c] = s->cells ? sum[c] / s->cells : 0;
	}
	for (int c = 0; c < 2; c++) {
		s->grey[c] = s->grey_cells ? grey[c] / s->grey_cells : 0;
		s->neutral[c] = s->neutral_cells ? neutral[c] / s->neutral_cells : 0;
	}
	for (int i = 63, above = 0; i >= 0; i--) {
		above += s->hist[i];
		if (above * 100 >= (int)s->cells) {
			s->bright = i * 16 + 8;
			break;
		}
	}
}

/*
 * Green's mean towards 15 % of white, unless that would put 1 % of the picture into white. The
 * exposure, longest first: the frame's lines at the shortest frame, then gain to 16x, then frames up
 * to max_frame_lines, then gain to the most; beyond that, digital gain (up to 4x).
 */
uint32_t isp_exposure_step(uint32_t sensor)
{
	return sensor == 1 ? 2 : sensor == 4 ? 4 : 1;
}

uint32_t isp_exposure_minimum(uint32_t sensor)
{
	return sensor == 1 ? 6 : sensor == 2 ? 16 : sensor == 3 ? 4 : 8;
}

bool
isp_frame_rate(struct isp *isp, const struct hakios_camera_frame *f, double minimum, double maximum)
{
	if (!isfinite(minimum) || !isfinite(maximum) || minimum < PLJ110_CAMERA_MIN_FRAME_RATE ||
	    maximum > PLJ110_CAMERA_MAX_FRAME_RATE_HS || minimum > maximum ||
	    !f->line_ns || f->frame_lines_min <= f->margin || f->frame_lines_max < f->frame_lines_min) return false;
	/* The mode's own native rate bounds a request (main preview 30.03 -> 30,
	 * VIDEO60 60.05 -> 60): the cap is the readout, not the constant. */
	if (maximum > round(1e9 / ((double)f->frame_lines_min * f->line_ns))) return false;
	uint32_t step = isp_exposure_step(f->sensor);
	uint32_t fastest = (uint32_t)ceil(1e9 / maximum / f->line_ns);
	uint32_t longest = (uint32_t)floor(1e9 / minimum / f->line_ns);
	fastest = (fastest + step - 1) / step * step;
	if (fastest < f->frame_lines_min) fastest = f->frame_lines_min;
	/* The advertised rates are rounded figures: the main sensor's native
	 * 7546-line frame at 4415 ns/line is 30.03 fps, so a strict "30 fps"
	 * ceiling computes to 7550 lines and the exposure step rounds it to
	 * 7552 -- above the mode's own minimum. Every start and lens switch
	 * then discards its first frames as "too fast" until AE happens to
	 * lengthen the frame (log 421-diag46: first RAW at stream-on +13 ms,
	 * first delivered picture was seq=3, ~0.6 s later). When the computed
	 * ceiling exceeds the native minimum only by rate-quantization slop
	 * (<= 0.2%), the native length is the honest fastest bound: before any
	 * control lands the sensor physically cannot run shorter than its
	 * mode minimum anyway. A real client cap is far outside the slop
	 * (24 fps computes to 9438 lines on the main sensor) and is
	 * unaffected. The admission gate itself is unchanged: frames that
	 * arrive below a genuinely new rate contract are still held. */
	if (fastest > f->frame_lines_min && fastest - f->frame_lines_min <= f->frame_lines_min / 512)
		fastest = f->frame_lines_min;
	if (fastest > f->frame_lines_max) return false;
	if (longest > f->frame_lines_max) longest = f->frame_lines_max;
	longest -= longest % step;
	/* Equal requested min/max is a quantized fixed-rate mode, not a false
	 * claim that fractional sensor lines can provide precisely 30.000fps. */
	if (longest < fastest) longest = fastest;
	isp->min_frame_lines = fastest;
	isp->max_frame_lines = longest;
	return true;
}

bool
isp_ae(struct isp *isp, const struct hakios_camera_frame *f, const struct isp_stats *s, struct hakios_camera_command *c)
{
	double now = (double)f->exposure_lines * f->gain / f->gain_unity * isp->digital, ratio, want;
	double target = 0.15 * white_level(f), mean = s->mean[1] * isp->digital > 0.5 ? s->mean[1] * isp->digital : 0.5;
	double bright = s->bright * isp->digital;
	uint32_t shortest = isp->min_frame_lines > f->frame_lines_min ? isp->min_frame_lines : f->frame_lines_min;
	uint32_t fast = shortest - f->margin, longest = isp->max_frame_lines ? isp->max_frame_lines : 2 * f->frame_lines_min;
	uint32_t lines, gain, frame_lines = 0;
	double digital = 1;

	if (longest > f->frame_lines_max) longest = f->frame_lines_max;
	if (longest < shortest) return false;
	if (isp->asked && (f->exposure_lines != isp->asked_lines ||
	    f->frame_lines != isp->asked_frame_lines ||
	    abs((int)f->gain - (int)isp->asked_gain) > (int)(isp->asked_gain / 32 + 2))) {
		return false;                   /* (the last change not in the frames yet) */
	}
	isp->asked = false;
	/* (the measured levels are the sensor's: digital gain is applied to the picture only) */
	ratio = target / mean;
	if (bright * ratio > 0.9 * white_level(f) && bright > 0) {
		ratio = 0.9 * white_level(f) / bright > target / mean * 0.5 ? 0.9 * white_level(f) / bright : target / mean * 0.5;
	}
	ratio = ratio < 0.25 ? 0.25 : ratio > 4 ? 4 : ratio;
	if (ratio > 0.94 && ratio < 1.06 && f->frame_lines >= shortest && f->frame_lines <= longest) {
		return false;
	}
	want = now * pow(ratio, 0.7);
	/*
	 * Anti-banding: mains lighting flickers at 100 Hz (50 Hz mains), and a
	 * rolling shutter exposed for anything but a whole number of 10 ms
	 * shows it as dark and light bands. From one band up, keep the exposure
	 * a whole number of bands and make up the rest with gain.
	 */
	uint32_t band = (uint32_t)(1e7 / f->line_ns + 0.5);
	if (want <= fast) {
		lines = want < 16 ? 16 : (uint32_t)want;
		if (band && want >= band) {
			lines = (uint32_t)(want / band) * band;
		}
		gain = (uint32_t)(want / lines * f->gain_unity);
		gain = gain < f->gain_unity ? f->gain_unity : gain;
	} else if (want <= (double)fast * 16) {
		lines = band && fast >= band ? fast / band * band : fast;
		gain = (uint32_t)(want / lines * f->gain_unity);
	} else {
		lines = (uint32_t)(want / 16);
		lines = lines > longest - f->margin ? longest - f->margin : lines < fast ? fast : lines;
		if (band && lines >= band) {
			lines = lines / band * band;
		}
		frame_lines = lines + f->margin;
		double g = want / lines;

		if (g > (double)f->gain_max / f->gain_unity) {
			digital = g / ((double)f->gain_max / f->gain_unity);
			digital = digital > 4 ? 4 : digital;
			g = (double)f->gain_max / f->gain_unity;
		}
		gain = (uint32_t)(g * f->gain_unity);
	}
    /* Each physical profile has its own coarse-integration alignment.
     * Tele is step4/min8; UW is step1/min4, not the front min16. */
    uint32_t step = isp_exposure_step(f->sensor);
    uint32_t minimum = isp_exposure_minimum(f->sensor);
    lines = lines < minimum ? minimum : lines - lines % step;
    if (lines > longest - f->margin) lines = (longest - f->margin) / step * step;
    frame_lines = lines + f->margin;
    if (frame_lines < shortest) frame_lines = shortest;
    frame_lines = (frame_lines + step - 1) / step * step;
    if (gain > f->gain_max) gain = f->gain_max;
    isp->digital = (float)digital;
	isp->asked_lines = lines;
	isp->asked_gain = gain;
	isp->asked_frame_lines = frame_lines;
	isp->asked = true;
	memset(c, 0, sizeof(*c));
	c->command = HAKIOS_CAMERA_EXPOSURE;
	c->a = lines;
	c->b = gain;
	c->c = frame_lines;
	return true;
}

/*
 * The point of the reference lights' line nearest a light seen as red over green rg and blue over
 * green bg, on their logarithms: where along it (segment i and how far into it, 0 to 1).
 */
static void
on_reference_line(const struct isp_tuning *t, float rg, float bg, uint32_t *segment, float *along)
{
	float x = logf(rg), y = logf(bg), best = INFINITY;

	*segment = 0;
	*along = 0;
	for (uint32_t i = 0; i + 1 < t->refs; i++) {
		float x0 = logf(t->ref[i][0]), y0 = logf(t->ref[i][1]), dx = logf(t->ref[i + 1][0]) - x0,
		    dy = logf(t->ref[i + 1][1]) - y0, length = dx * dx + dy * dy;
		float u = length > 0 ? ((x - x0) * dx + (y - y0) * dy) / length : 0, d;

		u = u < 0 ? 0 : u > 1 ? 1 : u;
		d = (x0 + u * dx - x) * (x0 + u * dx - x) + (y0 + u * dy - y) * (y0 + u * dy - y);
		if (d < best) {
			best = d;
			*segment = i;
			*along = u;
		}
	}
}

float
isp_cct(const struct isp *isp)
{
	const struct isp_tuning *t = isp->tuning;
	uint32_t i;
	float u;

	if (t == NULL || t->refs < 2 || isp->wb[0] <= 0 || isp->wb[2] <= 0) {
		return 0;
	}
	on_reference_line(t, 1 / isp->wb[0], 1 / isp->wb[2], &i, &u);
	return t->ref[i][2] + u * (t->ref[i + 1][2] - t->ref[i][2]);
}

void
isp_awb(struct isp *isp, const struct isp_stats *s)
{
	/*
	 * The nearly grey cells, when there are enough of them (1 in 32); else every cell neither near
	 * white nor near black, when there are enough of those (1 in 16); else every cell's light.
	 */
	float r, b;

	if (s->neutral_cells * 32 >= s->cells && s->neutral[0] > 0.01 && s->neutral[1] > 0.01) {
		r = (float)(1 / s->neutral[0]);
		b = (float)(1 / s->neutral[1]);
	} else if (s->grey_cells * 16 >= s->cells && s->grey[0] > 0.01 && s->grey[1] > 0.01) {
		r = (float)(1 / s->grey[0]);
		b = (float)(1 / s->grey[1]);
	} else if (s->mean[0] >= 2 && s->mean[1] >= 2 && s->mean[2] >= 2) {
		r = (float)(s->mean[1] / s->mean[0]);
		b = (float)(s->mean[1] / s->mean[2]);
	} else {
		return;
	}

	/*
	 * Onto the line of the reference lights: a scene's own colours pull grey world off it -- a pink
	 * screen, a green wall -- and off it is what shows as green or magenta, while along it is a
	 * warmer or colder white. (The wide camera under a warm white LED: grey world of the room with a
	 * screen in it 15 % short in both red and blue, the light measured on a white sheet; kept to the
	 * line, 2 % off.)
	 */
	if (isp->tuning != NULL && isp->tuning->refs >= 2) {
		const struct isp_tuning *t = isp->tuning;
		uint32_t i;
		float u;

		on_reference_line(t, 1 / r, 1 / b, &i, &u);
		r = 1 / expf(logf(t->ref[i][0]) + u * (logf(t->ref[i + 1][0]) - logf(t->ref[i][0])));
		b = 1 / expf(logf(t->ref[i][1]) + u * (logf(t->ref[i + 1][1]) - logf(t->ref[i][1])));
	}
	r = r < 0.5f ? 0.5f : r > 4 ? 4 : r;
	b = b < 0.5f ? 0.5f : b > 4 ? 4 : b;
	isp->wb[0] = isp->wb[0] * 0.9f + r * 0.1f;
	isp->wb[2] = isp->wb[2] * 0.9f + b * 0.1f;
}

/* the part of the sensor's cells the picture shows: its middle, in the picture's proportions, 1/zoom of it each way */
static void
crop(const struct isp *isp, const struct hakios_camera_frame *f, uint32_t width, uint32_t height, uint32_t *x0, uint32_t *y0,
    uint32_t *cw, uint32_t *ch)
{
	uint32_t w = f->width / 2, h = f->height / 2;
	float zoom = isp->zoom < 1 ? 1 : isp->zoom;

	if ((uint64_t)width * h > (uint64_t)height * w) {
		*cw = w;
		*ch = (uint32_t)((uint64_t)w * height / width);
	} else {
		*ch = h;
		*cw = (uint32_t)((uint64_t)h * width / height);
	}
	*cw = (uint32_t)(*cw / zoom) < 2 ? 2 : (uint32_t)(*cw / zoom);
	*ch = (uint32_t)(*ch / zoom) < 2 ? 2 : (uint32_t)(*ch / zoom);
	*x0 = (w - *cw) / 2;
	*y0 = (h - *ch) / 2;
}

void
isp_set_ccm(struct isp *isp, const float m[9])
{
	for (int i = 0; i < 9; i++) {
		isp->ccm[i / 3][i % 3] = m[i];
	}
}

/*
 * The colour matrix with the white balance's and AE's gains folded in, in the gamma table's steps
 * (per 10-bit step above black): out[c] = sum over j of m[c][j] * value[j] (each value lens-shaded).
 */
struct pipe {
	float           m[3][3];
	bool            identity;
};

static void
pipe_init(const struct isp *isp, const struct hakios_camera_frame *f, struct pipe *p)
{
	p->identity = true;
	for (int c = 0; c < 3; c++) {
		for (int j = 0; j < 3; j++) {
			p->m[c][j] = isp->ccm[c][j] * isp->wb[j] * isp->digital * (LUT_WHITE / (float)white_level(f));
			p->identity = p->identity && (c == j ? isp->ccm[c][j] == 1 : isp->ccm[c][j] == 0);
		}
	}
}

static inline uint8_t
curve(const struct isp *isp, float v)
{
	int i = (int)(v + 0.5f);

	return isp->gamma[i < 0 ? 0 : i > 4095 ? 4095 : i];
}

static inline void
pixel(const struct isp *isp, const struct pipe *p, float r, float g, float b, uint8_t *rgb)
{
	if (p->identity) {
		rgb[0] = curve(isp, r * p->m[0][0]);
		rgb[1] = curve(isp, g * p->m[1][1]);
		rgb[2] = curve(isp, b * p->m[2][2]);
		return;
	}
	rgb[0] = curve(isp, p->m[0][0] * r + p->m[0][1] * g + p->m[0][2] * b);
	rgb[1] = curve(isp, p->m[1][0] * r + p->m[1][1] * g + p->m[1][2] * b);
	rgb[2] = curve(isp, p->m[2][0] * r + p->m[2][1] * g + p->m[2][2] * b);
}

/* the lens shading's gains at (u, v), 0 to 1 across the sensor */
static inline void
lsc_at(const struct isp *isp, float u, float v, float g[3])
{
	float gx = u * (LSC_W - 1), gy = v * (LSC_H - 1);
	int x = (int)gx, y = (int)gy;

	x = x < 0 ? 0 : x > LSC_W - 2 ? LSC_W - 2 : x;
	y = y < 0 ? 0 : y > LSC_H - 2 ? LSC_H - 2 : y;
	float fx = gx - x, fy = gy - y;

	for (int c = 0; c < 3; c++) {
		const float (*t)[LSC_W] = isp->lsc.gain[c];

		g[c] = (t[y][x] * (1 - fx) + t[y][x + 1] * fx) * (1 - fy) + (t[y + 1][x] * (1 - fx) + t[y + 1][x + 1] * fx) * fy;
	}
}

/* With no shading or colour mixing, each RAW10 code has one exact output
 * per strip. Green needs the sum of both black-clipped sites, not their
 * rounded mean. Never reuse this table after a gain or frame change. */
struct preview_lut {
	uint8_t red[1024], green[2047], blue[1024];
	uint16_t column[2048];
};

static const struct preview_lut *
preview_init(struct preview_lut *t, const struct isp *isp, const struct pipe *p,
    const struct hakios_camera_frame *f, uint32_t width, uint32_t height, uint32_t rows)
{
	if (!p->identity || isp->lsc.on || width * rows < 4096 || width > 2048)
		return NULL;
	uint32_t x0, y0, cw, ch;
	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	if (cw < width && ch < height)
		return NULL;  /* bilinear zoom has fractional site values */
	/* Same 16.16 crop as the generic path. RAW width <=8192, so the
	 * group offset and the red site index fit in one 16-bit value. */
	uint64_t step = ((uint64_t)cw << 16) / width, at = (uint64_t)x0 << 16;
	for (uint32_t x = 0; x < width; x++, at += step) {
		uint32_t cx = (uint32_t)(at >> 16);
		uint32_t dst = isp->turned ? width - 1 - x : x;
		t->column[dst] = (uint16_t)((cx >> 1) * 20 + (cx & 1) * 2 + (f->bayer & 1));
	}
	for (int i = 0; i < 1024; i++) {
		int v = i > (int)f->black ? i - (int)f->black : 0;
		t->red[i] = curve(isp, v * p->m[0][0]);
		t->blue[i] = curve(isp, v * p->m[2][2]);
	}
	for (int i = 0; i <= 2 * white_level(f); i++)
		t->green[i] = curve(isp, (i * 0.5f) * p->m[1][1]);
	return t;
}

/* one line of the picture as 8-bit R, G, B */
static void
render_line(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t width, uint32_t height,
    uint32_t row, uint8_t *rgb, const struct pipe *p, const struct preview_lut *lut)
{
	uint32_t x0, y0, cw, ch, cells_w = f->width / 2, cells_h = f->height / 2;
	int r, b;

	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	cell_places(f->bayer, &r, &b);
	if (isp->turned) {
		row = height - 1 - row;         /* (and each line from its end, below) */
	}
	if (cw < width && ch < height) {
		/*
		 * Magnified (the zoom): each pixel between the four cells around it. The nearest cell blown up
		 * to a square of pixels showed every cell's own colour, its noise and the colours a 2x2 cell
		 * gets wrong at an edge, as coloured dots.
		 */
		float fy = y0 + (row + 0.5f) * ch / height - 0.5f, ty, v_at;
		uint32_t cy0 = fy < 0 ? 0 : (uint32_t)fy, cy1;

		cy0 = cy0 > cells_h - 1 ? cells_h - 1 : cy0;
		cy1 = cy0 + 1 > cells_h - 1 ? cells_h - 1 : cy0 + 1;
		ty = fy < (float)cy0 ? 0 : fy - cy0;
		v_at = cells_h > 1 ? (float)cy0 / (cells_h - 1) : 0;
		const uint8_t *t0 = raw + (size_t)cy0 * 2 * f->stride, *t1 = raw + (size_t)cy1 * 2 * f->stride;
		float gains[3] = { 1, 1, 1 };

		/* In a magnified row adjacent output pixels share one or both source columns. */
		uint32_t previous = UINT32_MAX;
		int pair[2][2][4];
		for (uint32_t x = 0; x < width; x++) {
			float fx = x0 + (x + 0.5f) * cw / width - 0.5f, tx, c[3] = { 0, 0, 0 };
			uint32_t cx0 = fx < 0 ? 0 : (uint32_t)fx, cx1;

			cx0 = cx0 > cells_w - 1 ? cells_w - 1 : cx0;
			cx1 = cx0 + 1 > cells_w - 1 ? cells_w - 1 : cx0 + 1;
			tx = fx < (float)cx0 ? 0 : fx - cx0;
			if (previous != cx0) {
				for (int j = 0; j < 2; j++) {
					const uint8_t *src = j ? t1 : t0;
					if (previous != UINT32_MAX && cx0 == previous + 1)
						memcpy(pair[j][0], pair[j][1], sizeof pair[j][0]);
					else
						cell(src, f->stride, cx0, (int)f->black, pair[j][0]);
					cell(src, f->stride, cx1, (int)f->black, pair[j][1]);
				}
				previous = cx0;
			}
			for (int k = 0; k < 4; k++) {
				const int *v = pair[k >> 1][k & 1];
				float w = (k & 1 ? tx : 1 - tx) * (k & 2 ? ty : 1 - ty);

				c[0] += w * v[r];
				c[2] += w * v[b];
				for (int j = 0; j < 4; j++) {
					c[1] += j != r && j != b ? w * v[j] * 0.5f : 0;
				}
			}
			if (isp->lsc.on) {
				lsc_at(isp, cells_w > 1 ? (float)cx0 / (cells_w - 1) : 0, v_at, gains);
			}
			pixel(isp, p, c[0] * gains[0], c[1] * gains[1], c[2] * gains[2], rgb + 3 * (isp->turned ? width - 1 - x : x));
		}
		return;
	}
	uint32_t cy = y0 + (uint32_t)((uint64_t)row * ch / height);
	const uint8_t *top = raw + (size_t)cy * 2 * f->stride;
	uint64_t step = ((uint64_t)cw << 16) / width, at = (uint64_t)x0 << 16;
	float v_pos = cells_h > 1 ? (float)cy / (cells_h - 1) : 0, gains[3] = { 1, 1, 1 };

	if (lut) {
		/* Pick the rows and phase once. The blue site is always
		 * diagonally opposite the red site in the same 2x2 cell. */
		const uint8_t *tr = top + (r >> 1) * f->stride, *tb = top + (b >> 1) * f->stride;
		const int black = (int)f->black;
		for (uint32_t x = 0; x < width; x++) {
			unsigned column = lut->column[x];
			size_t off = column >> 2;
			unsigned i = column & 3;
			int g0 = raw10_site(tr + off, i ^ 1) - black;
			int g1 = raw10_site(tb + off, i) - black;
			uint8_t *out = rgb + 3 * x;
			out[0] = lut->red[raw10_site(tr + off, i)];
			out[1] = lut->green[(g0 > 0 ? g0 : 0) + (g1 > 0 ? g1 : 0)];
			out[2] = lut->blue[raw10_site(tb + off, i ^ 1)];
		}
		return;
	}
	for (uint32_t x = 0; x < width; x++, at += step) {
		uint32_t cx = (uint32_t)(at >> 16);
		int v[4];

		cell(top, f->stride, cx, (int)f->black, v);
		int g = v[r ^ 1] + v[r ^ 2];
		if (isp->lsc.on) {
			lsc_at(isp, cells_w > 1 ? (float)cx / (cells_w - 1) : 0, v_pos, gains);
		}
		pixel(isp, p, v[r] * gains[0], g * 0.5f * gains[1], v[b] * gains[2], rgb + 3 * (isp->turned ? width - 1 - x : x));
	}
}

#if defined(__ARM_NEON) && !defined(PLJ110_ISP_SCALAR)
#include <arm_neon.h>

/* Unsigned coefficients: green can exceed INT16_MAX in either range. */
static inline uint8x8_t
luma8(uint8x8x3_t pixels, const int32_t *k, int32_t bias)
{
	uint32x4_t lo = vdupq_n_u32(bias), hi = lo;
	for (int c = 0; c < 3; ++c) {
		uint16x8_t channel = vmovl_u8(pixels.val[c]);
		lo = vmlal_n_u16(lo, vget_low_u16(channel), (uint16_t)k[c]);
		hi = vmlal_n_u16(hi, vget_high_u16(channel), (uint16_t)k[c]);
	}
	return vmovn_u16(vcombine_u16(vshrn_n_u32(lo, 16), vshrn_n_u32(hi, 16)));
}

/* Each lane accumulates one 2x2 block. Preserve the scalar tie-down bias. */
static inline uint8x8_t
chroma8(uint8x8x3_t a, uint8x8x3_t b, const int32_t *k)
{
	int32x4_t cb = vdupq_n_s32((128 << 18) + (1 << 17) - 1), cr = cb;
	for (int c = 0; c < 3; ++c) {
		uint16x4_t sum = vadd_u16(vpaddl_u8(a.val[c]), vpaddl_u8(b.val[c]));
		int32x4_t v = vreinterpretq_s32_u32(vmovl_u16(sum));
		cb = vmlaq_n_s32(cb, v, k[3+c]);
		cr = vmlaq_n_s32(cr, v, k[6+c]);
	}
	int16x4x2_t pairs = vzip_s16(vmovn_s32(vshrq_n_s32(cb, 18)), vmovn_s32(vshrq_n_s32(cr, 18)));
	return vqmovun_s16(vcombine_s16(pairs.val[0], pairs.val[1]));
}
#endif

/*
 * Two lines of 8-bit R, G, B as NV12 (BT.601's matrix, which CoreVideo's 420f and 420v and
 * tools/camraw.py take): each pixel's Y (y1 NULL: the second line has none, the picture's last of an
 * odd height), each 2x2's Cb and Cr from the sum of its four. The coefficients in 1/65536ths, video
 * range's scaled to its 219 steps of luma (16 to 235) and 224 of chroma (16 to 240); every value
 * rounded to the nearest step, so that the primaries come back within one step of 0 and 255 (red's and
 * blue's cannot be exact: no 8-bit Y, Cb, Cr is both).
 */
static void
nv12_pair(const uint8_t *rgb0, const uint8_t *rgb1, uint32_t width, uint8_t *y0, uint8_t *y1, uint8_t *uv, bool video_range)
{
	static const int32_t full[9] = { 19595, 38470, 7471, -11058, -21710, 32768, 32768, -27439, -5329 };
	static const int32_t video[9] = { 16829, 33039, 6416, -9714, -19070, 28784, 28784, -24103, -4681 };
	const int32_t *k = video_range ? video : full;
	int32_t oy = (video_range ? 16 << 16 : 0) + (1 << 15);

#if defined(__ARM_NEON) && !defined(PLJ110_ISP_SCALAR)
	/* Read each RGB row once for both Y and UV. The tail stays scalar. */
	while (width >= 8 && y1) {
		uint8x8x3_t a = vld3_u8(rgb0), b = vld3_u8(rgb1);
		vst1_u8(y0, luma8(a, k, oy));
		vst1_u8(y1, luma8(b, k, oy));
		vst1_u8(uv, chroma8(a, b, k));
		y0 += 8;
		y1 += 8;
		uv += 8;
		rgb0 += 24;
		rgb1 += 24;
		width -= 8;
	}
#endif
	for (int l = 0; l < 2; l++) {
		const uint8_t *p = l ? rgb1 : rgb0;
		uint8_t *out = l ? y1 : y0;

		for (uint32_t x = 0; out != NULL && x < width; x++, p += 3) {
			out[x] = (uint8_t)((k[0] * p[0] + k[1] * p[1] + k[2] * p[2] + oy) >> 16);
		}
	}
	for (uint32_t x = 0; x < width; x += 2) {
		uint32_t x1 = x + 1 < width ? x + 1 : x;
		int32_t R = rgb0[3 * x] + rgb0[3 * x1] + rgb1[3 * x] + rgb1[3 * x1];
		int32_t G = rgb0[3 * x + 1] + rgb0[3 * x1 + 1] + rgb1[3 * x + 1] + rgb1[3 * x1 + 1];
		int32_t B = rgb0[3 * x + 2] + rgb0[3 * x1 + 2] + rgb1[3 * x + 2] + rgb1[3 * x1 + 2];
		/*
		 * (the sums are four pixels': 18 bits off, with 128 added and just under half a step to round;
		 * a tie goes down, so that chroma's -127.5, a full colour's, comes out 0 as its +127.5 does 255)
		 */
		int32_t cb = (k[3] * R + k[4] * G + k[5] * B + (128 << 18) + (1 << 17) - 1) >> 18;
		int32_t cr = (k[6] * R + k[7] * G + k[8] * B + (128 << 18) + (1 << 17) - 1) >> 18;

		uv[x] = (uint8_t)(cb < 0 ? 0 : cb > 255 ? 255 : cb);
		uv[x + 1] = (uint8_t)(cr < 0 ? 0 : cr > 255 ? 255 : cr);
	}
}

/* Buffer capacity itself belongs to the caller; reject unsupported shapes before any pixel write. */
static bool
render_shape(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row)
{
	return isp != NULL && f != NULL && raw != NULL && width > 0 && width <= 8192 && height > 0 && height <= 8192 &&
	    f->width >= 4 && f->width <= 8192 && !(f->width % 4) && f->height >= 4 && f->height <= 8192 && !(f->height % 2) &&
	    f->bayer <= 3 && f->black < 1023 && f->stride >= (size_t)f->width / 4 * 5 &&
	    f->stride <= SIZE_MAX / f->height && isfinite(isp->zoom) && isp->zoom >= 1 && isp->zoom <= 16 &&
	    first_row <= end_row && end_row <= height;
}

static bool
render_stride(const void *base, size_t stride, size_t row_bytes, uint32_t height)
{
	return base != NULL && stride >= row_bytes && height > 0 && stride <= SIZE_MAX / height &&
	    (uintptr_t)base <= UINTPTR_MAX - stride * height;
}

bool
isp_render_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	uint8_t line[2][3 * 8192];

	if (!render_shape(isp, f, raw, width, height, first_row, end_row) || ((width | height | first_row | end_row) & 1u) ||
	    !render_stride(y, y_stride, width, height) || !render_stride(uv, uv_stride, width, height / 2)) {
		return false;
	}
	struct pipe p;
	pipe_init(isp, f, &p);
	struct preview_lut table;
	const struct preview_lut *lut = preview_init(&table, isp, &p, f, width, height, end_row - first_row);
	for (uint32_t row = first_row & ~1u; row < end_row && row < height; row += 2) {
		bool second = row + 1 < height;

		render_line(isp, f, raw, width, height, row, line[0], &p, lut);
		render_line(isp, f, raw, width, height, second ? row + 1 : row, line[1], &p, lut);
		nv12_pair(line[0], line[1], width, y + (size_t)row * y_stride, second ? y + (size_t)(row + 1) * y_stride : NULL,
		    uv + (size_t)(row / 2) * uv_stride, video_range);
	}
	return true;
}

bool
isp_render_bgra(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *out, size_t stride,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row)
{
	uint8_t line[3 * 8192];

	if (!render_shape(isp, f, raw, width, height, first_row, end_row) ||
	    !render_stride(out, stride, (size_t)width * 4, height)) {
		return false;
	}
	struct pipe p;
	pipe_init(isp, f, &p);
	for (uint32_t row = first_row; row < end_row && row < height; row++) {
		uint8_t *o = out + (size_t)row * stride;

		render_line(isp, f, raw, width, height, row, line, &p, NULL);
		for (uint32_t x = 0; x < width; x++) {
			o[4 * x] = line[3 * x + 2];
			o[4 * x + 1] = line[3 * x + 1];
			o[4 * x + 2] = line[3 * x];
			o[4 * x + 3] = 255;
		}
	}
	return true;
}

/* ---- every pixel: bilinear demosaic -------------------------------------------------------------------- */

/* the colour of each site of a 2x2 cell (0 R, 1 G, 2 B), position y * 2 + x */
static void
cfa(uint32_t bayer, int colour[4])
{
	int r, b;

	cell_places(bayer, &r, &b);
	for (int i = 0; i < 4; i++) {
		colour[i] = i == r ? 0 : i == b ? 2 : 1;
	}
}

/* demosaic_row clamps y; render_shape requires whole four-site groups. */
static void
unpack_line(const struct hakios_camera_frame *f, const uint8_t *raw, int y, int *out)
{
	const uint8_t *line = raw + (size_t)y * f->stride;
	for (uint32_t x = 0; x < f->width; x += 4) {
		const uint8_t *g = line + (x >> 2) * 5;
		for (unsigned i = 0; i < 4; i++) {
			int v = raw10_site(g, i) - (int)f->black;
			out[x + i] = v < 0 ? 0 : v;
		}
	}
}

/* Interior full-resolution Bayer interpolation is exact in quarter
 * steps. Only unshaded, unmixed channels can be looked up independently. */
struct still_lut {
	uint8_t channel[3][4 * 1023 + 1];
};

/* one line (y) at full size as 8-bit R, G, B, from the lines y - 1, y, y + 1 (l[0..2]) */
static void
full_line(const struct isp *isp, const struct hakios_camera_frame *f, const int *const l[3], uint32_t y, const int colour[4],
    const struct pipe *p, const struct still_lut *lut, uint8_t *rgb, uint32_t begin, uint32_t end)
{
	int w = (int)f->width;
	float v_pos = f->height > 1 ? (float)y / (f->height - 1) : 0, gains[3] = { 1, 1, 1 };

	for (int x = (int)begin; x < (int)end; x++) {
		/* Interior Bayer sites have fixed interpolation weights. RAW10 sums
		 * are exact in int. Preserve the clamped reference at the edges. */
		if (x > 0 && x + 1 < w && y && y + 1 < f->height) {
			int site = (y & 1) * 2 + (x & 1), c = colour[site];
			int v[3];
			v[c] = l[1][x] * 4;
			int horizontal = l[1][x - 1] + l[1][x + 1];
			int vertical = l[0][x] + l[2][x];
			if (c == 1) {
				v[colour[site ^ 1]] = horizontal * 2;
				v[colour[site ^ 2]] = vertical * 2;
			} else {
				v[1] = horizontal + vertical;
				v[2 - c] = l[0][x - 1] + l[0][x + 1] + l[2][x - 1] + l[2][x + 1];
			}
			if (lut) {
				for (int i = 0; i < 3; i++)
					rgb[3 * x + i] = lut->channel[i][v[i]];
			} else {
				if (isp->lsc.on) lsc_at(isp, (float)x / (w - 1), v_pos, gains);
				pixel(isp, p, v[0] * 0.25f * gains[0], v[1] * 0.25f * gains[1], v[2] * 0.25f * gains[2], rgb + 3 * x);
			}
			continue;
		}
		float sum[3] = { 0, 0, 0 };
		int n[3] = { 0, 0, 0 };

		/* each colour: its own value where the site has it, else the mean of its sites in the 3x3 around */
		for (int dy = -1; dy <= 1; dy++) {
			const int *line = l[dy + 1];
			int yy = (int)y + dy;

			yy = yy < 0 ? 0 : yy >= (int)f->height ? (int)f->height - 1 : yy;
			for (int dx = -1; dx <= 1; dx++) {
				int xx = x + dx < 0 ? 0 : x + dx >= w ? w - 1 : x + dx;
				int c = colour[(yy & 1) * 2 + (xx & 1)];

				if (dx == 0 && dy == 0) {
					sum[c] = (float)line[xx] * 64;          /* (its own value wins over the neighbours') */
					n[c] = 64;
				} else if (n[c] < 64) {
					sum[c] += (float)line[xx];
					n[c]++;
				}
			}
		}
		if (isp->lsc.on) {
			lsc_at(isp, w > 1 ? (float)x / (w - 1) : 0, v_pos, gains);
		}
		pixel(isp, p, sum[0] / (n[0] ? n[0] : 1) * gains[0], sum[1] / (n[1] ? n[1] : 1) * gains[1],
		    sum[2] / (n[2] ? n[2] : 1) * gains[2], rgb + 3 * x);
	}
}

bool
isp_render_full_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t first_row, uint32_t end_row, bool video_range)
{
	if (isp == NULL || f == NULL) {
		return false;
	}
	/* Full-size API has always ignored zoom/orientation; use the same complete demosaic path. */
	struct isp full = *isp;

	full.zoom = 1;
	full.turned = false;
	return isp_render_still_nv12(&full, f, raw, y, y_stride, uv, uv_stride, f->width, f->height,
	    first_row, end_row, video_range);
}

/* Any three successive RAW rows have distinct slots. Tags are valid only
 * in this strip, including when zoom revisits a row or rotation reverses the scan. */
static void
demosaic_row(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint32_t row, const int colour[4],
    const struct pipe *p, const struct still_lut *lut, int *const lines[3], int tags[3], uint8_t *rgb, uint32_t begin, uint32_t end)
{
	const int *l[3];
	for (int i = 0; i < 3; i++) {
		int y = (int)row - 1 + i;
		y = y < 0 ? 0 : y >= (int)f->height ? (int)f->height - 1 : y;
		int slot = y % 3;
		if (tags[slot] != y) {
			unpack_line(f, raw, y, lines[slot]);
			tags[slot] = y;
		}
		l[i] = lines[slot];
	}
	full_line(isp, f, l, row, colour, p, lut, rgb, begin, end);
}

static bool
render_still(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range, bool bgra)
{
	if (!render_shape(isp, f, raw, width, height, first_row, end_row) ||
	    (!bgra && ((width | height | first_row | end_row) & 1u)) ||
	    !render_stride(y, y_stride, (size_t)width * (bgra ? 4 : 1), height) ||
	    (!bgra && !render_stride(uv, uv_stride, width, height / 2))) {
		return false;
	}
	uint32_t x0, y0, cw, ch, fw = f->width;
	int colour[4];
	struct pipe p;
	struct sample_column { uint32_t left, right; float weight; };
	int32_t cached[2] = { -1, -1 };
	int tags[3] = { -1, -1, -1 };

	/* render_shape bounds both widths at 8192. One aligned allocation,
	 * owned by this strip, not a growing cache on each dispatch worker. */
	size_t map_bytes = sizeof(struct sample_column) * width;
	size_t raw_bytes = sizeof(int) * 3 * fw;
	struct sample_column *columns = malloc(map_bytes + raw_bytes + 6 * (size_t)(fw + width));
	if (!columns)
		return false;
	int *base = (int *)(columns + width);
	int *lines[3] = { base, base + fw, base + 2 * fw };
	uint8_t *rgb = (uint8_t *)(base + 3 * fw);
	uint8_t *rows[2] = { rgb, rgb + 3 * fw };
	uint8_t *out[2] = { rgb + 6 * fw, rgb + 6 * fw + 3 * width };
	crop(isp, f, width, height, &x0, &y0, &cw, &ch);
	cfa(f->bayer, colour);
	pipe_init(isp, f, &p);
	struct still_lut values;
	const struct still_lut *lut = NULL;
	if (p.identity && !isp->lsc.on && width * (end_row - first_row) >= 16384) {
		for (int c = 0; c < 3; c++) {
			for (int i = 0; i <= white_level(f) * 4; i++)
				values.channel[c][i] = curve(isp, i * 0.25f * p.m[c][c]);
		}
		lut = &values;
	}
	float sx_step = 2.0f * cw / width, sy_step = 2.0f * ch / height;

	/* The horizontal transform is invariant across rows. Include both
	 * bilinear neighbours, even at the boundaries of a digital crop. */
	for (uint32_t x = 0; x < width; x++) {
		float sx = 2.0f * x0 + (x + 0.5f) * sx_step - 0.5f;
		uint32_t left = sx < 0 ? 0 : (uint32_t)sx;
		if (left >= fw) left = fw - 1;
		columns[x] = (struct sample_column){left, left + 1 < fw ? left + 1 : left,
		    sx < (float)left ? 0 : sx - left};
	}
	uint32_t begin = columns[0].left, end = columns[width - 1].right + 1;

	for (uint32_t row = first_row; row < end_row && row < height; row += 2) {
		for (int k = 0; k < 2; k++) {
			uint32_t r = row + k < height ? row + k : row, at = isp->turned ? height - 1 - r : r;
			float sy = 2.0f * y0 + (at + 0.5f) * sy_step - 0.5f, ty;
			uint32_t sy0 = sy < 0 ? 0 : (uint32_t)sy, sy1, slot[2];

			sy0 = sy0 > f->height - 1 ? f->height - 1 : sy0;
			sy1 = sy0 + 1 > f->height - 1 ? f->height - 1 : sy0 + 1;
			ty = sy < (float)sy0 ? 0 : sy - sy0;
			/* the two lines of the sensor it is between, demosaiced (kept from the line before where they are the same) */
			for (int n = 0; n < 2; n++) {
				uint32_t want = n ? sy1 : sy0;

				if (cached[0] == (int32_t)want || cached[1] == (int32_t)want) {
					slot[n] = cached[0] == (int32_t)want ? 0 : 1;
					continue;
				}
				/* (into the slot the other line does not need: sy0's for sy1, and sy1's kept for sy0) */
				slot[n] = n == 1 ? slot[0] ^ 1 : cached[0] == (int32_t)sy1 ? 1 : 0;
				demosaic_row(isp, f, raw, want, colour, &p, lut, lines, tags, rows[slot[n]], begin, end);
				cached[slot[n]] = (int32_t)want;
			}
			const uint8_t *a = rows[slot[0]], *b = rows[slot[1]];
			uint8_t *o = out[k];

			for (uint32_t x = 0; x < width; x++) {
				uint32_t sx0 = columns[x].left, sx1 = columns[x].right;
				float tx = columns[x].weight;
				uint8_t *px = o + 3 * (isp->turned ? width - 1 - x : x);

				for (int c = 0; c < 3; c++) {
					float top = a[3 * sx0 + c] + tx * (a[3 * sx1 + c] - a[3 * sx0 + c]);
					float bottom = b[3 * sx0 + c] + tx * (b[3 * sx1 + c] - b[3 * sx0 + c]);

					px[c] = (uint8_t)(top + ty * (bottom - top) + 0.5f);
				}
			}
		}
		bool second = row + 1 < end_row;

		if (bgra) {
			for (int k = 0; k < (second ? 2 : 1); k++) {
				uint8_t *dest = y + (size_t)(row + k) * y_stride;

				for (uint32_t x = 0; x < width; x++) {
					dest[4 * x] = out[k][3 * x + 2];
					dest[4 * x + 1] = out[k][3 * x + 1];
					dest[4 * x + 2] = out[k][3 * x];
					dest[4 * x + 3] = 255;
				}
			}
		} else {
			nv12_pair(out[0], out[1], width, y + (size_t)row * y_stride, y + (size_t)(row + 1) * y_stride,
			    uv + (size_t)(row / 2) * uv_stride, video_range);
		}
	}
	free(columns);
	return true;
}

bool
isp_render_still_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,
    uint8_t *uv, size_t uv_stride, uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row, bool video_range)
{
	return render_still(isp, f, raw, y, y_stride, uv, uv_stride, width, height, first_row, end_row, video_range, false);
}

bool
isp_render_still_bgra(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *out, size_t stride,
    uint32_t width, uint32_t height, uint32_t first_row, uint32_t end_row)
{
	return render_still(isp, f, raw, out, stride, NULL, 0, width, height, first_row, end_row, false, true);
}

/* ---- lens shading from a flat field --------------------------------------------------------------------- */

bool
isp_lsc_from_flat(struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, float *min_ratio)
{
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2, half_w = cells_w / (LSC_W - 1) / 2, half_h = cells_h / (LSC_H - 1) / 2;
	float level[3][LSC_H][LSC_W], top[3] = { 0, 0, 0 };
	uint32_t clipped = 0, seen = 0;
	int r, b;

	cell_places(f->bayer, &r, &b);
	for (int gy = 0; gy < LSC_H; gy++) {
		for (int gx = 0; gx < LSC_W; gx++) {
			int cx0 = (int)((uint64_t)gx * (cells_w - 1) / (LSC_W - 1)) - (int)half_w;
			int cy0 = (int)((uint64_t)gy * (cells_h - 1) / (LSC_H - 1)) - (int)half_h;
			double sum[3] = { 0, 0, 0 };
			uint32_t n = 0;

			for (int cy = cy0; cy <= cy0 + 2 * (int)half_h; cy += 2) {
				for (int cx = cx0; cx <= cx0 + 2 * (int)half_w; cx += 2) {
					int v[4];

					if (cx < 0 || cy < 0 || cx >= (int)cells_w || cy >= (int)cells_h) {
						continue;
					}
					cell(raw + (size_t)cy * 2 * f->stride, f->stride, (uint32_t)cx, (int)f->black, v);
					sum[0] += v[r];
					sum[2] += v[b];
					for (int j = 0; j < 4; j++) {
						sum[1] += j != r && j != b ? v[j] / 2.0 : 0;
						clipped += v[j] > white_level(f) - 30;
					}
					seen += 4;
					n++;
				}
			}
			for (int c = 0; c < 3; c++) {
				level[c][gy][gx] = n ? (float)(sum[c] / n) : 0;
				top[c] = level[c][gy][gx] > top[c] ? level[c][gy][gx] : top[c];
			}
		}
	}
	/* bright enough to tell shading from noise, and not clipped anywhere that counts */
	if (top[1] < 100 || clipped * 1000 > seen) {
		return false;
	}
	float darkest = 1;

	for (int c = 0; c < 3; c++) {
		for (int gy = 0; gy < LSC_H; gy++) {
			for (int gx = 0; gx < LSC_W; gx++) {
				float l = level[c][gy][gx] > 1 ? level[c][gy][gx] : 1;

				isp->lsc.gain[c][gy][gx] = top[c] / l;
				if (c == 1 && l / top[c] < darkest) {
					darkest = l / top[c];
				}
			}
		}
	}
	isp->lsc.on = true;
	if (min_ratio != NULL) {
		*min_ratio = darkest;
	}
	return true;
}

/* one module's part of a tuning file (tools/camtuning.py): its ranges, and where each range's values are */
static bool
tune_set(const uint8_t **p, const uint8_t *end, struct isp_tune_set *set, size_t floats)
{
	uint32_t n;

	if (end - *p < 4) {
		return false;
	}
	memcpy(&n, *p, 4);
	*p += 4;
	if (n == 0 || n > TUNE_LIGHTS) {
		return false;
	}
	set->lights = n;
	for (uint32_t i = 0; i < n; i++) {
		if (end - *p < 12) {
			return false;
		}
		memcpy(&set->light[i].lux_from, *p, 4);
		memcpy(&set->light[i].lux_to, *p + 4, 4);
		memcpy(&set->light[i].ccts, *p + 8, 4);
		*p += 12;
		if (set->light[i].ccts == 0 || set->light[i].ccts > TUNE_CCTS) {
			return false;
		}
		for (uint32_t j = 0; j < set->light[i].ccts; j++) {
			if ((size_t)(end - *p) < (2 + floats) * 4) {
				return false;
			}
			memcpy(&set->light[i].cct_from[j], *p, 4);
			memcpy(&set->light[i].cct_to[j], *p + 4, 4);
			set->light[i].v[j] = (const float *)(const void *)(*p + 8);     /* (every field is 4 bytes) */
			*p += (2 + floats) * 4;
		}
	}
	return true;
}

bool
isp_load_tuning(struct isp *isp, const char *path)
{
	struct isp_tuning *t = calloc(1, sizeof(*t));
	int fd = open(path, O_RDONLY);
	struct stat st;
	const uint8_t *p, *end;
	bool good = false;

	if (isp->tuning != NULL) {
		free(isp->tuning->file);
		free(isp->tuning);
		isp->tuning = NULL;
	}
	if (t != NULL && fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 8 && st.st_size < (16 << 20) &&
	    (t->file = malloc((size_t)st.st_size)) != NULL && read(fd, t->file, (size_t)st.st_size) == st.st_size) {
		p = t->file;
		end = p + st.st_size;
		good = memcmp(p, "RWCISP02", 8) == 0;
		p += 8;
		good = good && tune_set(&p, end, &t->ccm, 9) && tune_set(&p, end, &t->lsc, 4 * LSC_W * LSC_H) && end - p >= 4;
		if (good) {
			memcpy(&t->refs, p, 4);
			p += 4;
			good = t->refs <= 16 && (size_t)(end - p) >= t->refs * 12;
		}
		if (good) {
			memcpy(t->ref, p, t->refs * 12);
		}
	}
	if (fd >= 0) {
		close(fd);
	}
	if (!good) {
		if (t != NULL) {
			free(t->file);
		}
		free(t);
		return false;
	}
	isp->tuning = t;
	return true;
}

/*
 * Where x falls among ascending ranges [from[i], to[i]]: in one (a = b), or between two (a, b and how
 * far from a's end to b's start, 0 to 1); before the first, the first; after the last, the last.
 */
static void
pick(const float *from, const float *to, uint32_t n, float x, uint32_t *a, uint32_t *b, float *t)
{
	*a = *b = n - 1;
	*t = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (x <= to[i]) {
			*a = *b = i;
			if (i > 0 && x < from[i]) {
				*a = i - 1;
				*t = (x - to[i - 1]) / (from[i] - to[i - 1]);
			}
			return;
		}
	}
}

/* a module's values for this light and temperature: those of the ranges they fall in, or between */
static void
tune_blend(const struct isp_tune_set *set, float lux_index, float cct, size_t floats, float *out)
{
	float from[TUNE_LIGHTS], to[TUNE_LIGHTS], tl;
	uint32_t la, lb;

	for (uint32_t i = 0; i < set->lights; i++) {
		from[i] = set->light[i].lux_from;
		to[i] = set->light[i].lux_to;
	}
	pick(from, to, set->lights, lux_index, &la, &lb, &tl);
	memset(out, 0, floats * sizeof(float));
	for (int k = 0; k < 2; k++) {
		uint32_t l = k ? lb : la, ca, cb;
		float w = k ? tl : 1 - tl, tc;

		if (w == 0) {
			continue;
		}
		pick(set->light[l].cct_from, set->light[l].cct_to, set->light[l].ccts, cct, &ca, &cb, &tc);
		for (size_t i = 0; i < floats; i++) {
			out[i] += w * ((1 - tc) * set->light[l].v[ca][i] + tc * set->light[l].v[cb][i]);
		}
	}
}

void
isp_tune(struct isp *isp, float lux_index, float cct)
{
	const struct isp_tuning *t = isp->tuning;
	float m[9], g[4 * LSC_H * LSC_W];
	const int grid = LSC_H * LSC_W;

	if (t == NULL) {
		return;
	}
	tune_blend(&t->ccm, lux_index, cct, 9, m);
	isp_set_ccm(isp, m);
	tune_blend(&t->lsc, lux_index, cct, 4 * (size_t)grid, g);
	for (int gy = 0; gy < LSC_H; gy++) {
		for (int gx = 0; gx < LSC_W; gx++) {
			int at = gy * LSC_W + gx;

			isp->lsc.gain[0][gy][gx] = g[at];
			isp->lsc.gain[1][gy][gx] = (g[grid + at] + g[2 * grid + at]) / 2;
			isp->lsc.gain[2][gy][gx] = g[3 * grid + at];
		}
	}
	isp->lsc.on = true;
}

/* ---- multi-frame fusion (MFNR/HDR core) -------------------------------------------------------
 * Real fusion in the linear RAW10 domain, replacing the missing UB/NRF processor bundle:
 * N same-geometry frames, each shifted by whole Bayer cells (2px, CFA preserved), merged with
 * exposure-normalised robust averaging (samples far from the reference frame are rejected as
 * motion/ghosting). Output is a packed RAW10 frame the ordinary still renderer consumes, so
 * fusion failure degrades to the single reference frame. No fabricated metadata: the caller
 * reports the frames actually merged. */
bool
isp_fuse_raw10(const struct hakios_camera_frame *f, const uint8_t *const *frames, const float *exposure,
    const int *shift_cells_x, const int *shift_cells_y, unsigned count, uint8_t *out, unsigned *merged)
{
	if (!f || !frames || !out || count < 2 || count > 8 || (f->width & 3) || (f->height & 1))
		return false;
	for (unsigned i = 0; i < count; i++)
		if (!frames[i] || (exposure && !(exposure[i] > 0)))
			return false;
	uint32_t cells_w = f->width / 2, cells_h = f->height / 2;
	unsigned used = 0;
	for (uint32_t cy = 0; cy < cells_h; cy++) {
		for (uint32_t cx = 0; cx < cells_w; cx++) {
			int ref[4];
			cell(frames[0] + (size_t)cy * 2 * f->stride, f->stride, cx, (int)f->black, ref);
			double sum[4] = { ref[0], ref[1], ref[2], ref[3] };
			unsigned n[4] = { 1, 1, 1, 1 };
			for (unsigned i = 1; i < count; i++) {
				int sx = (int)cx + (shift_cells_x ? shift_cells_x[i] : 0);
				int sy = (int)cy + (shift_cells_y ? shift_cells_y[i] : 0);
				if (sx < 0 || sy < 0 || sx >= (int)cells_w || sy >= (int)cells_h)
					continue;
				int v[4];
				cell(frames[i] + (size_t)sy * 2 * f->stride, f->stride, (uint32_t)sx, (int)f->black, v);
				float norm = exposure ? exposure[0] / exposure[i] : 1.0f;
				for (int k = 0; k < 4; k++) {
					double scaled = v[k] * norm;
					double tol = 24.0 + ref[k] * 0.35;
					if (scaled - ref[k] < tol && ref[k] - scaled < tol) {
						sum[k] += scaled;
						n[k]++;
					}
				}
				if (cx == cells_w / 2 && cy == cells_h / 2)
					used++;
			}
			int merged_v[4];
			for (int k = 0; k < 4; k++) {
				double m = sum[k] / n[k] + (int)f->black;
				merged_v[k] = m < 0 ? 0 : m > 1023 ? 1023 : (int)(m + 0.5);
			}
			/* repack two rows of the cell into RAW10 groups */
			for (int row = 0; row < 2; row++) {
				uint8_t *g = out + (size_t)(cy * 2 + row) * f->stride + (size_t)(cx >> 1) * 5;
				unsigned o = (cx & 1) * 2;
				for (int k = 0; k < 2; k++) {
					int val = merged_v[row * 2 + k];
					g[o + k] = (uint8_t)(val >> 2);
					g[4] = (uint8_t)((g[4] & ~(3 << ((o + k) * 2))) | ((val & 3) << ((o + k) * 2)));
				}
			}
		}
	}
	if (merged)
		*merged = used + 1;
	return true;
}

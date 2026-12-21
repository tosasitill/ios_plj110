/* Tilt-compensated magnetic heading, integer only (no kernel FP).
 * Inputs: accel fixed_g 16.16 in iOS sign convention (points down at
 * rest, so Android specific-force up = -fixed_g) and mag fixed 16.16 uT
 * in the same device frame (x right, y toward top edge, z out of screen).
 * Heading is the azimuth of device +y, clockwise from magnetic north.
 * Returns 0 and *mdeg in 0..359999, or -1 when degenerate/implausible:
 * |a| outside 0.5..1.5 g, |m| outside 5..150 uT, or +y near vertical
 * (heading undefined). No declination: true north needs location. */
#ifndef PLJ110_HEADING_H
#define PLJ110_HEADING_H
#include <stdint.h>

static inline int64_t plj110_isqrt64(int64_t v)
{
 int64_t r = 0, bit = (int64_t)1 << 62;
 if (v <= 0) return 0;
 while (bit > v) bit >>= 2;
 while (bit) {
  if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
  else r >>= 1;
  bit >>= 2;
 }
 return r;
}
/* atan2(y,x) in millidegrees, -180000..180000, CORDIC on 16.16 inputs. */
static inline int32_t plj110_atan2_mdeg(int64_t y, int64_t x)
{
 static const int32_t tab[20] = {45000,26565,14036,7125,3576,1789,895,448,
  224,112,56,28,14,7,3,2,1,0,0,0};
 int32_t ang = 0;
 if (!x && !y) return 0;
 if (x < 0) { ang = y >= 0 ? 180000 : -180000; x = -x; y = -y; }
 /* Scale up for CORDIC precision; inputs are <= ~2^23 here. */
 x <<= 8; y <<= 8;
 for (int i = 0; i < 20; i++) {
  int64_t xn = x, yn = y;
  if (y > 0) { x = xn + (yn >> i); y = yn - (xn >> i); ang += tab[i]; }
  else       { x = xn - (yn >> i); y = yn + (xn >> i); ang -= tab[i]; }
 }
 if (ang > 180000) ang -= 360000;
 if (ang <= -180000) ang += 360000;
 return ang;
}
static inline int plj110_heading_mdeg(const int32_t accel_fixed_g[3],
    const int32_t mag_fixed_ut[3], uint32_t *mdeg, int32_t *field_fixed)
{
 /* up = -accel (16.16), normalize to 16.16 unit vector. */
 int64_t a[3], m[3], an = 0, mn = 0;
 for (int i = 0; i < 3; i++) {
  a[i] = -(int64_t)accel_fixed_g[i]; m[i] = mag_fixed_ut[i];
  an += a[i] * a[i]; mn += m[i] * m[i];
 }
 an = plj110_isqrt64(an); mn = plj110_isqrt64(mn);
 if (field_fixed) *field_fixed = (int32_t)mn;
 if (an < 32768 || an > 98304) return -1;          /* 0.5..1.5 g */
 if (mn < 5 * 65536 || mn > 150 * 65536) return -1;
 int64_t up[3];
 for (int i = 0; i < 3; i++) up[i] = a[i] * 65536 / an;
 /* e_y = normalize(y - (y.up)up); degenerate when top edge vertical. */
 int64_t ey[3] = { -up[0] * up[1] / 65536,
                   65536 - up[1] * up[1] / 65536,
                   -up[2] * up[1] / 65536 };
 int64_t eyn = plj110_isqrt64(ey[0]*ey[0] + ey[1]*ey[1] + ey[2]*ey[2]);
 if (eyn < 16384) return -1;                        /* |cos pitch| < 0.25 */
 for (int i = 0; i < 3; i++) ey[i] = ey[i] * 65536 / eyn;
 /* e_x = e_y x up (flat: y x z = x, device right). */
 int64_t ex[3] = { (ey[1]*up[2] - ey[2]*up[1]) / 65536,
                   (ey[2]*up[0] - ey[0]*up[2]) / 65536,
                   (ey[0]*up[1] - ey[1]*up[0]) / 65536 };
 int64_t mx = 0, my = 0;
 for (int i = 0; i < 3; i++) { mx += m[i] * ex[i] / 65536; my += m[i] * ey[i] / 65536; }
 if (!mx && !my) return -1;
 int32_t h = plj110_atan2_mdeg(-mx, my);
 *mdeg = (uint32_t)(h < 0 ? h + 360000 : h);
 return 0;
}
#endif

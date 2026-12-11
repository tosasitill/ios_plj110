#ifndef X9_STATUSBAR_GEOMETRY_H
#define X9_STATUSBAR_GEOMETRY_H
#include <math.h>

/* Units: caller's UIKit points; user requested physical/native pixels.
 * Always apply to the frame reset by Apple's original layout, never to a
 * previously shifted frame. Landscape/external/invalid screens are unchanged.
 * Shift 10 native px downward on the 1254x2760 native panel canvas (user
 * requested 2026-12-11 after 553 confirmed the unshifted 2556 layout).
 */
static inline double x9_statusbar_offset(double native_scale, int portrait)
{
    return portrait && isfinite(native_scale) && native_scale >= 1.0 &&
           native_scale <= 4.0 ? 10.0 / native_scale : 0.0;
}
#endif

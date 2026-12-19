#ifndef PLJ110_STATUSBAR_GEOMETRY_H
#define PLJ110_STATUSBAR_GEOMETRY_H
#include <math.h>

/* SpringBoard 24A446, +[SBApplication _defaultLaunchingSizeForClassicMode:].
 * Mode 11 is the D93 phone canvas, not a tablet or an older fixed-size app.
 * Mode 0 tells the scene and the input/display context to use display bounds. */
static inline long plj110_scene_mode(long mode, int native_d93, double width, double height)
{
    return native_d93 && mode == 11 && width == 402 && height == 874 ? 0 : mode;
}

/* Real phone widths presented by SB and UIKit. Exclude the 600pt startup
 * placeholder, landscape, partial windows, and any external display. */
static inline int plj110_phone_statusbar(double screen_width, double screen_height)
{
    return ((screen_width == 418 && screen_height == 920) ||
            (screen_width == 402 && screen_height == 874));
}

/* Units: caller's UIKit points; user requested physical/native pixels.
 * Always apply to the frame reset by Apple's original layout, never to a
 * previously shifted frame. Landscape/external/invalid screens are unchanged.
 * Shift 20 native px downward on the 1254x2760 native panel canvas (user
 * requested 10 px after 553, then +10 px after 554).
 */
static inline double plj110_statusbar_offset(double native_scale, int portrait)
{
    return portrait && isfinite(native_scale) && native_scale >= 1.0 &&
           native_scale <= 4.0 ? 20.0 / native_scale : 0.0;
}
#endif

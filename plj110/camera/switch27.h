#pragma once
#include <stdbool.h>
#include <math.h>

/* Rear-lens switch decision policy (host-testable, no hardware access).
 *
 * The kernel gives one physical sensor at a time, so a switch is a serial
 * close/open cold start; the only latency userspace controls before that
 * is the decision delay. The old policy always waited 120 ms of candidate
 * stability plus a 450 ms dwell since the previous switch, so a preset tap
 * (0.6x/1x/3x) or a pinch sweep across two anchors (0.6 -> 1 -> 3) paid
 * up to ~570 ms before the cold start even began, on top of it.
 *
 * A crossing is "decisive" when the requested zoom is at least 18% past
 * the anchor boundary in the direction of travel (a preset tap lands far
 * past it; pinch jitter around the anchor does not). Decisive crossings
 * and same-direction sweep continuations switch at the next worker loop
 * iteration. Non-decisive crossings keep the full 120 ms stability and
 * 450 ms reversal dwell, so anchor flapping still cannot burn the
 * kernel's pinned-epoch switch budget. */
struct plj110_switch27 {
    float from_base;        /* base zoom of the live lens (0.6 / 1 / 3) */
    float to_base;          /* base zoom of the candidate lens */
    float zoom;             /* currently requested zoom factor */
    double candidate_ms;    /* how long this candidate has been requested */
    double since_switch_ms; /* time since the last switch; large if none */
    int last_direction;     /* -1 / 0 / +1, direction of the last switch */
};

static inline int plj110_switch27_direction(float from_base, float to_base)
{
    return to_base > from_base ? 1 : to_base < from_base ? -1 : 0;
}

static inline bool plj110_switch27_decisive(const struct plj110_switch27 *s)
{
    if (!s || !isfinite(s->zoom) || s->from_base <= 0 || s->to_base <= 0) return false;
    int direction = plj110_switch27_direction(s->from_base, s->to_base);
    if (direction > 0) return s->zoom >= s->to_base * 1.18f;
    if (direction < 0) return s->zoom <= s->from_base / 1.18f;
    return false;
}

static inline bool plj110_switch27_ready(const struct plj110_switch27 *s)
{
    if (!s) return false;
    int direction = plj110_switch27_direction(s->from_base, s->to_base);
    if (!direction) return false;
    if (plj110_switch27_decisive(s)) return true;
    if (s->candidate_ms < 120) return false;
    /* Sweep continuation (0.6 -> 1 -> 3 in one pinch) is one gesture, not
     * flapping: the dwell only guards direction reversals. */
    if (s->last_direction == direction) return true;
    return s->since_switch_ms >= 450;
}

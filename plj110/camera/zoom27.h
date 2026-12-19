#pragma once
#include <errno.h>
#include <math.h>
#include "../kernel/src/bsd/dev/plj110_camera.h"

struct plj110_zoom27 { uint32_t sensor; float crop; };

/* Logical field of view is relative to the main rear lens. The front
 * camera never participates in rear zoom. Keep the ISP's 16x ceiling. */
static inline int plj110_zoom27_plan(uint32_t mask, float factor, struct plj110_zoom27 *out)
{
    if (!out || !isfinite(factor) || factor < 0.6f || factor > 16.f) return EINVAL;
    uint32_t lens = PLJ110_CAMERA_BACK;
    float base = 1.f;
    if (factor < 1.f) {
        lens = PLJ110_CAMERA_ULTRAWIDE;
        base = 0.6f;
    } else if (factor >= 3.f && (mask & (1u << PLJ110_CAMERA_TELEPHOTO))) {
        lens = PLJ110_CAMERA_TELEPHOTO;
        base = 3.f;
    }
    if (!(mask & (1u << lens))) return ENOTSUP;
    *out = (struct plj110_zoom27){lens, factor / base};
    return 0;
}

static inline float plj110_zoom27_base(uint32_t sensor)
{
    return sensor == PLJ110_CAMERA_ULTRAWIDE ? 0.6f : sensor == PLJ110_CAMERA_TELEPHOTO ? 3.f : 1.f;
}

static inline int plj110_zoom27_session(uint32_t mask, uint32_t sensor, uint32_t remaining,
                                    float factor, struct plj110_zoom27 *out)
{
    if (!out || !isfinite(factor) || factor < 0.6f || factor > 16.f) return EINVAL;
    if (!sensor || sensor > PLJ110_CAMERA_SENSOR_COUNT || !(mask & (1u << sensor))) return ENODEV;
    if (remaining && sensor != PLJ110_CAMERA_FRONT) return plj110_zoom27_plan(mask, factor, out);
    float base = plj110_zoom27_base(sensor);
    if (factor < base || factor > base * 16.f) return ENOTSUP;
    *out = (struct plj110_zoom27){sensor, factor / base};
    return 0;
}

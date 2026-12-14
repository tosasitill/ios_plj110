#pragma once
#include <stdbool.h>
#include "../kernel/src/bsd/dev/x9_torch.h"

/* Check the driver's readback, including the channel and current step.
 * This is a state check, not a measurement of light output. */
static inline bool x9_torch_confirmed(const struct x9_torch_status *s, uint32_t requested)
{
    if (requested > 1000 || s->version != 1 || s->mode != 3 || s->channel > 2 ||
        !(s->flags & X9_TORCH_READY) ||
        (s->flags & (X9_TORCH_OFF_FAILED | X9_TORCH_LEVEL_UNKNOWN))) return false;
    if (!requested) return !(s->enable & 0x1f) && !s->current_ua && !s->level;
    if ((s->flags & (X9_TORCH_NEEDS_ZERO | X9_TORCH_LATCHED)) ||
        s->max_current_ua < 25000 || s->max_current_ua > 100000 ||
        s->max_current_ua % 5000) return false;
    uint32_t ua = (s->max_current_ua * requested / 1000 / 5000) * 5000;
    if (ua < 25000) ua = 25000;
    return (s->enable & 0x1f) == (0x10u | (1u << (2 - s->channel))) &&
           s->current_ua == ua && s->level == ua * 1000 / s->max_current_ua;
}

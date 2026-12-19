/* SPDX-License-Identifier: MIT */
#ifndef PLJ110_TOUCH_WAKE_H
#define PLJ110_TOUCH_WAKE_H

/* Tap-to-wake admission, pure state so it is host-testable.
 * Armed only after an all-released sample while dark, so the finger that
 * locked the screen (or a palm already resting on it) cannot wake it.
 * Fires once per tap; the wake finger stays consumed until release, so
 * the same touch cannot also tap the lock screen once the panel lights.
 * No timers: the dark poll period bounds latency, not this state. */
typedef struct {
	unsigned armed;
	unsigned consumed;
} plj110_tap_wake_t;

/* Returns 1 exactly once, on the tap that should emit a power-key press. */
static inline int
plj110_tap_wake_step(plj110_tap_wake_t *state, int dark, unsigned contacts)
{
	if (!contacts) {
		state->consumed = 0;
		state->armed = dark ? 1 : 0;
		return 0;
	}
	if (dark && state->armed) {
		state->armed = 0;
		state->consumed = 1;
		return 1;
	}
	return 0;
}

/* While true, contacts belong to the wake gesture: suppress HID touch. */
static inline int
plj110_tap_wake_consumed(const plj110_tap_wake_t *state, unsigned contacts)
{
	return state->consumed && contacts != 0;
}

#endif

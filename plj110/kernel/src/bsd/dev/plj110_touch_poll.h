/* SPDX-License-Identifier: MIT */
#ifndef PLJ110_TOUCH_POLL_H
#define PLJ110_TOUCH_POLL_H

/* S3910 still needs a timed read: ATTN can be deasserted on real reports.
 * Never slow the first 32 quiet reads after activity or a lit sample.
 * Dark and quiet, 32 ms halves SPI/CPU wakeups versus 16 ms; a tap is
 * still seen within one period, which bounds tap-to-wake latency.
 * The bound is the requested wait only; SPI time and scheduler jitter are extra. */
static inline unsigned
plj110_touch_poll_ms(unsigned *quiet, int dark, unsigned code, unsigned contacts,
    int fast, int recovering)
{
	if (!dark || contacts || recovering || (code != 0 && code != 2 && code != 4)) {
		*quiet = 0;
		return contacts ? (fast ? 2 : 4) : 4;
	}
	if (*quiet < 32) {
		++*quiet;
		return 4;
	}
	return 32;
}

#endif

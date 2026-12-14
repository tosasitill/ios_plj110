/* SPDX-License-Identifier: MIT */
#ifndef X9_TOUCH_POLL_H
#define X9_TOUCH_POLL_H

/* S3910 still needs a timed read: ATTN can be deasserted on real reports.
 * Never slow the first 32 quiet reads after activity or a lit sample.
 * The bound is the requested wait only; SPI time and scheduler jitter are extra. */
static inline unsigned
x9_touch_poll_ms(unsigned *quiet, int dark, unsigned code, unsigned contacts,
    int fast, int recovering)
{
	if (!dark || contacts || recovering || (code != 0 && code != 2 && code != 4)) {
		*quiet = 0;
		return contacts && fast ? 4 : 8;
	}
	if (*quiet < 32) {
		++*quiet;
		return 8;
	}
	return 16;
}

#endif

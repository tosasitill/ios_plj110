/* SPDX-License-Identifier: MIT */
#ifndef PLJ110_DISPLAY_CADENCE_H
#define PLJ110_DISPLAY_CADENCE_H

#include <stdint.h>

/* Software notification/LK-submit rates only. These do not describe panel
 * timing or prove that a requested DSI mode was applied. */
static inline bool
plj110_display_cadence_supported(uint32_t hz)
{
	return hz == 60 || hz == 120;
}

/* An explicit unsupported rate is an error, not an implicit 60 Hz request.
 * Automatic selection retains the existing measured-TE policy: only a period
 * below 9100 us selects 120 Hz; every other result selects 60 Hz. */
static inline uint32_t
plj110_display_cadence_select(uint32_t configured_hz, bool explicit_hz,
    uint32_t te_period_us)
{
	if (explicit_hz) {
		return plj110_display_cadence_supported(configured_hz) ? configured_hz : 0;
	}
	return te_period_us != 0 && te_period_us < 9100 ? 120 : 60;
}

static inline uint64_t
plj110_display_cadence_period_ns(uint32_t hz)
{
	return (1000000000ULL + hz / 2) / hz;
}

/*
 * 20H392 QuartzCore AppleDisplay::AppleDisplay reads the IOMFB service
 * dictionary IOMFBDisplayRefresh and stores displayMinRefreshInterval (CFNumber
 * read as int) as the frame period in 32.32 fixed-point seconds.
 * AppleCLCDDisplay::heartbeat_rate() uses value * 2^-32 for a display without
 * the VRR flag, and falls back to 1/60 s when the key is missing. The render
 * server's refresh timer is that heartbeat times a minimum frame duration of 1.
 * Returns 0 for rates the kernel cadence does not drive.
 */
static inline uint32_t
plj110_display_min_refresh_interval(uint32_t hz)
{
	if (!plj110_display_cadence_supported(hz)) {
		return 0;
	}
	return (uint32_t)(((1ULL << 32) + hz / 2) / hz);
}

/*
 * Present-copy row bands: split `rows` into `bands` contiguous, near-equal
 * ranges (earlier bands take the remainder). The display workloop copies
 * band 0 and helper threads copy the rest, so the serial 13.8 MB fused
 * present copy (copy_avg 1.3-1.6 ms in the r2194 log, on the same workloop
 * as the 120 Hz vsync notify and the 100 us TE poll) stops blocking frame
 * scheduling for its whole duration. Bands are disjoint and cover every
 * row exactly once, including when bands > rows (empty tail bands).
 */
static inline void
plj110_present_copy_band(uint32_t rows, uint32_t bands, uint32_t index,
    uint32_t *begin, uint32_t *end)
{
	if (bands == 0 || index >= bands) {
		*begin = *end = 0;
		return;
	}
	uint32_t base = rows / bands, rem = rows % bands;
	uint32_t b = index * base + (index < rem ? index : rem);
	*begin = b;
	*end = b + base + (index < rem ? 1 : 0);
}

/*
 * Render fence notice quantum by polls already slept after the spin phase
 * (spin is 4 x 16 us). The old grading (100 us to 1.46 ms, 250 us to
 * 4.46 ms, 500 us to 8.46 ms, then 1 ms) put the common 2-7 ms frame job
 * in the 250/500 us bands, so completion -- and with it the present the
 * completion hook arms -- was noticed a mean 125-250 us late per job.
 * Frame jobs now stay at 100 us to ~4.46 ms and 250 us to ~9.96 ms
 * (mean notice delay 50/125 us); only long jobs grade out to 500 us/1 ms
 * for power. Cost is more fence-page acquire polls per job
 * (fence_polls_avg rises); completion, error and deadline checks are
 * unchanged.
 */
static inline uint32_t
plj110_fence_notice_quantum_us(uint32_t polls_after_spin)
{
	if (polls_after_spin < 44) return 100;	/* to ~4.46 ms with spin */
	if (polls_after_spin < 66) return 250;	/* to ~9.96 ms */
	if (polls_after_spin < 74) return 500;	/* to ~13.96 ms */
	return 1000;
}

#endif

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

#endif

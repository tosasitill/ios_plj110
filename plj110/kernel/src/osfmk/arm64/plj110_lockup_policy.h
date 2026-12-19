/* SPDX-License-Identifier: MIT */
/*
 * PLJ110 lockup detector decisions (plj110_lockup.inc). Pure arithmetic: no kernel
 * headers, host-tested by plj110/lockup/test_lockup_policy.py. All times are one
 * monotonic unit (mach absolute time in the kernel, plain ticks in the
 * harness); 0 always means "never observed".
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define PLJ110LK_MODE_DETECT 1u /* per-CPU heartbeat timers, reports */
#define PLJ110LK_MODE_PUMP   2u /* serve EP0 log requests from IRQ context once the USB worker stalls */

/*
 * Hard lockup: a CPU that is running stopped taking interrupts. Every live CPU
 * takes at least its own heartbeat timer interrupt each period, so the age of
 * its last interrupt is bounded by the period unless interrupts are masked or
 * the core is wedged (for example on a bus access that never completes).
 * A CPU that never took an interrupt (not started) or is not running
 * (offline/sleeping) is never accused.
 */
static inline bool
plj110lk_hard_stale(uint64_t now, bool running, uint64_t last_irq, uint64_t limit)
{
	return running && last_irq != 0 && now > last_irq && now - last_irq >= limit;
}

/*
 * Soft lockup: one non-idle thread observed in kernel mode at every timer
 * sample on a CPU, with no context switch on that CPU in between. Any user
 * mode sample, idle sample, different thread or new dispatch restarts the
 * streak. Returns the streak length (0 when it restarted).
 */
struct plj110lk_streak {
	uintptr_t thread;
	uint64_t since;
	uint64_t dispatch;
};

static inline uint64_t
plj110lk_streak_update(struct plj110lk_streak *s, uint64_t now, uintptr_t thread,
    bool kernel, bool idle, uint64_t last_dispatch)
{
	bool counts = kernel && !idle && thread != 0;
	if (!counts || thread != s->thread || last_dispatch != s->dispatch || s->since == 0) {
		s->thread = counts ? thread : 0;
		s->since = now;
		s->dispatch = last_dispatch;
		return 0;
	}
	return now >= s->since ? now - s->since : 0;
}

/* The USB log worker beats once per loop (<= 1 ms apart). A worker that
 * never beat (not started yet, still waiting for lockdownd) is not stalled. */
static inline bool
plj110lk_usb_stalled(uint64_t now, uint64_t beat, uint64_t limit)
{
	return beat != 0 && now > beat && now - beat >= limit;
}

/*
 * Report pacing per condition episode: report at once when a condition
 * first holds, then at most every `repeat` while it persists. Clearing the
 * condition ends the episode so the next occurrence reports immediately.
 */
static inline bool
plj110lk_report_due(uint64_t *last, bool condition, uint64_t now, uint64_t repeat)
{
	if (!condition) {
		*last = 0;
		return false;
	}
	if (*last != 0 && now - *last < repeat) {
		return false;
	}
	*last = now ? now : 1;
	return true;
}

/* A frame pointer is followed only inside the owning thread's kernel stack,
 * 16-byte aligned with room for the {fp, lr} pair, and strictly upward. */
static inline bool
plj110lk_frame_ok(uint64_t fp, uint64_t prev, uint64_t lo, uint64_t hi)
{
	return fp != 0 && (fp & 0xf) == 0 && fp >= lo && hi >= 16 && fp <= hi - 16 && fp > prev;
}

/* SPDX-License-Identifier: MIT */
#ifndef PLJ110_DISPLAY_MODE_H
#define PLJ110_DISPLAY_MODE_H

#include <stdint.h>

/*
 * Runtime display experiments. The names describe the intended data path;
 * a caller must separately check whether this boot implements that path.
 */
enum {
	PLJ110_DISPLAY_MODE_GLOBAL_CPU = 0,
	PLJ110_DISPLAY_MODE_PRODUCER_CPU = 1,
	PLJ110_DISPLAY_MODE_GPU_SCALE = 2,
	PLJ110_DISPLAY_MODE_CENTERED_DIRECT = 3,
	PLJ110_DISPLAY_MODE_MTK_RSZ = 4,
	PLJ110_DISPLAY_MODE_COUNT = 5,
};

enum {
	PLJ110_DISPLAY_FENCE_DONE = 0,
	PLJ110_DISPLAY_FENCE_PENDING,
	PLJ110_DISPLAY_FENCE_FAILED,
};

enum {
	PLJ110_DISPLAY_SWITCH_STABLE = 0,
	PLJ110_DISPLAY_SWITCH_DRAIN,
	PLJ110_DISPLAY_SWITCH_RESTORE_ARM,
	PLJ110_DISPLAY_SWITCH_RESTORE_WAIT,
	PLJ110_DISPLAY_SWITCH_RESTORE_TRANSFER,
	PLJ110_DISPLAY_SWITCH_SETTLE_TE,
};

/*
 * A switch keeps mode 0 usable throughout. The old mode remains active while
 * presents are blocked, the current transfer drains, slot 0 is shown again,
 * and two fresh TEs have been observed. Any three consecutive periods without
 * progress abandon the request and recover to mode 0.
 */
struct plj110_display_switch {
	uint32_t active;
	uint32_t target;
	uint32_t phase;
	uint32_t fresh_te;
	uint32_t stalled_periods;
	uint64_t transitions;
	uint64_t fallbacks;
	uint64_t rejected;
};

struct plj110_display_switch_observation {
	bool pending_or_armed;
	bool dsi_busy;
	bool fresh_te;
};

struct plj110_display_switch_action {
	bool accept_present;
	bool start_canonical;
	bool activated;
	bool fell_back;
};

static inline bool
plj110_display_mode_known(uint32_t mode)
{
	return mode < PLJ110_DISPLAY_MODE_COUNT;
}

/*
 * A queued value of zero means no GPU submission has ever referenced this
 * surface. The caller then uses its legacy ordering. For a captured producer
 * sequence, a job failure at or beyond that sequence invalidates the frame;
 * a later successful job on the same surface has already advanced "queued".
 */
static inline int
plj110_display_fence_state(uint64_t queued, uint64_t completed, uint64_t failed)
{
	if (queued == 0) return PLJ110_DISPLAY_FENCE_DONE;
	if (failed >= queued) return PLJ110_DISPLAY_FENCE_FAILED;
	if (completed >= queued) return PLJ110_DISPLAY_FENCE_DONE;
	return PLJ110_DISPLAY_FENCE_PENDING;
}

/*
 * A job may run in the same context as later jobs. On success it advances a
 * surface only while this job's sequence is still the surface's newest queued
 * value. A later job that already retagged the surface owns the next
 * completion, so the older job cannot publish that surface early.
 */
static inline bool
plj110_display_job_completes_surface(uint64_t queued, uint64_t job_seq)
{
	return job_seq != 0 && queued == job_seq;
}

/*
 * Failure is conservative. Every surface whose newest queued job is at or
 * beyond the failed job may have seen the failed work, so invalidate it
 * through this sequence. Later successful work can still complete a newer
 * sequence and make a newer frame displayable.
 */
static inline bool
plj110_display_job_fails_surface(uint64_t queued, uint64_t job_seq)
{
	return job_seq != 0 && queued >= job_seq;
}

static inline void
plj110_display_switch_init(struct plj110_display_switch *s, uint32_t mode)
{
	s->active = s->target = mode;
	s->phase = PLJ110_DISPLAY_SWITCH_STABLE;
	s->fresh_te = s->stalled_periods = 0;
	s->transitions = s->fallbacks = s->rejected = 0;
}

static inline bool
plj110_display_switch_accepting(const struct plj110_display_switch *s)
{
	return s->phase == PLJ110_DISPLAY_SWITCH_STABLE;
}

static inline bool
plj110_display_switch_request(struct plj110_display_switch *s, uint32_t mode)
{
	if (!plj110_display_mode_known(mode)) {
		s->rejected++;
		return false;
	}
	if (mode == s->target) {
		return true;
	}
	s->target = mode;
	/* A newer request supersedes an unfinished switch. */
	s->phase = PLJ110_DISPLAY_SWITCH_DRAIN;
	s->fresh_te = s->stalled_periods = 0;
	return true;
}

static inline void
plj110_display_switch_fail(struct plj110_display_switch *s)
{
	if (s->active != PLJ110_DISPLAY_MODE_GLOBAL_CPU ||
	    s->target != PLJ110_DISPLAY_MODE_GLOBAL_CPU) {
		s->fallbacks++;
	}
	s->active = PLJ110_DISPLAY_MODE_GLOBAL_CPU;
	s->target = PLJ110_DISPLAY_MODE_GLOBAL_CPU;
	s->phase = PLJ110_DISPLAY_SWITCH_STABLE;
	s->fresh_te = s->stalled_periods = 0;
}

static inline void
plj110_display_switch_started(struct plj110_display_switch *s, bool armed)
{
	if (s->phase != PLJ110_DISPLAY_SWITCH_RESTORE_ARM) {
		return;
	}
	if (armed) {
		s->phase = PLJ110_DISPLAY_SWITCH_RESTORE_WAIT;
		s->stalled_periods = 0;
	} else {
		plj110_display_switch_fail(s);
	}
}

static inline struct plj110_display_switch_action
plj110_display_switch_step(struct plj110_display_switch *s,
    const struct plj110_display_switch_observation *o)
{
	struct plj110_display_switch_action a = {};
	bool progress = false;

	switch (s->phase) {
	case PLJ110_DISPLAY_SWITCH_STABLE:
		a.accept_present = true;
		break;

	case PLJ110_DISPLAY_SWITCH_DRAIN:
		if (!o->pending_or_armed && !o->dsi_busy) {
			s->phase = PLJ110_DISPLAY_SWITCH_RESTORE_ARM;
			s->stalled_periods = 0;
			a.start_canonical = true;
			progress = true;
		}
		break;

	case PLJ110_DISPLAY_SWITCH_RESTORE_ARM:
		a.start_canonical = true;
		/*
		 * Leave the phase unchanged until plj110_display_switch_started()
		 * confirms that the canonical submit was armed.
		 */
		progress = true;
		break;

	case PLJ110_DISPLAY_SWITCH_RESTORE_WAIT:
		if (o->pending_or_armed || o->dsi_busy) {
			s->phase = PLJ110_DISPLAY_SWITCH_RESTORE_TRANSFER;
			s->stalled_periods = 0;
			progress = true;
		}
		break;

	case PLJ110_DISPLAY_SWITCH_RESTORE_TRANSFER:
		if (!o->pending_or_armed && !o->dsi_busy) {
			s->phase = PLJ110_DISPLAY_SWITCH_SETTLE_TE;
			s->fresh_te = s->stalled_periods = 0;
			progress = true;
		}
		break;

	case PLJ110_DISPLAY_SWITCH_SETTLE_TE:
		if (o->fresh_te) {
			s->fresh_te++;
			s->stalled_periods = 0;
			progress = true;
			if (s->fresh_te >= 2) {
				s->active = s->target;
				s->phase = PLJ110_DISPLAY_SWITCH_STABLE;
				s->fresh_te = s->stalled_periods = 0;
				s->transitions++;
				a.activated = true;
				a.accept_present = true;
			}
		}
		break;

	default:
		plj110_display_switch_fail(s);
		a.fell_back = true;
		a.accept_present = true;
		return a;
	}

	if (!progress && s->phase != PLJ110_DISPLAY_SWITCH_STABLE) {
		if (++s->stalled_periods >= 3) {
			plj110_display_switch_fail(s);
			a.fell_back = true;
			a.accept_present = true;
		}
	}
	return a;
}

#endif

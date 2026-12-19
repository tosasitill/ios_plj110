/*
 * PLJ110 scheduler policy v3: pure decision logic for the MT6993 CPU frequency
 * domains, scene classification and thermal capping. No kernel deps; the
 * governor glue in plj110_gpu_dependencies.c feeds measured inputs and
 * commits the returned OPP index. Host-tested by plj110/sched/.
 *
 * Modelled on the vendor stack in the OPPO MT6993 kernel sources
 * (kernel_device_modules-6.12): schedutil's util/target ratio with headroom
 * (drivers/misc/mediatek/sched/sugov), touch_boost's little-domain floor
 * (performance/touch_boost), FPSGO's frame-driven floors for the big
 * domains (performance/fpsgo_v3) and PPM-style thermal caps that converge
 * before the wall instead of braking at it. XNU has no EAS/PELT here (one
 * SMP cluster, MAX_CPU_CLUSTERS=1), so util is the governor's measured
 * busiest-CPU busy percent per domain, peak-decayed to approximate the
 * frequency-invariant demand PELT would give.
 */
#ifndef PLJ110_SCHED_POLICY_H
#define PLJ110_SCHED_POLICY_H

#include <stdint.h>

enum plj110sched_scene {
	PLJ110SCENE_IDLE = 0,	/* display dark: consolidate, drop fast */
	PLJ110SCENE_LIGHT = 1,	/* lit, no recent interaction */
	PLJ110SCENE_INTERACT = 2,	/* touch or presented frames within 100 ms */
	PLJ110SCENE_CAMERA = 3,	/* camera capture session hint active */
	PLJ110SCENE_LOAD = 4,	/* sustained GPU+CPU load (game-like) */
	PLJ110SCENE_COUNT = 5
};

static inline const char *plj110sched_scene_name(int scene)
{
	switch (scene) {
	case PLJ110SCENE_IDLE: return "idle";
	case PLJ110SCENE_INTERACT: return "interact";
	case PLJ110SCENE_CAMERA: return "camera";
	case PLJ110SCENE_LOAD: return "load";
	default: return "light";
	}
}

/* ---- OPP table helpers (table order is NOT assumed) ---- */

/* Index of the lowest-frequency OPP that is >= khz; the top OPP if none. */
static inline unsigned
plj110sched_opp_at_least(const uint16_t *mhz, unsigned n, uint32_t khz)
{
	int found = -1;
	unsigned top = 0, i;
	for (i = 0; i < n; i++) {
		if (mhz[i] > mhz[top]) {
			top = i;
		}
		if ((uint32_t)mhz[i] * 1000u >= khz &&
		    (found < 0 || mhz[i] < mhz[found])) {
			found = (int)i;
		}
	}
	return found >= 0 ? (unsigned)found : top;
}

/* Index of the highest-frequency OPP that is <= khz; the bottom OPP if none. */
static inline unsigned
plj110sched_opp_at_most(const uint16_t *mhz, unsigned n, uint32_t khz)
{
	int found = -1;
	unsigned bottom = 0, i;
	for (i = 0; i < n; i++) {
		if (mhz[i] < mhz[bottom]) {
			bottom = i;
		}
		if ((uint32_t)mhz[i] * 1000u <= khz &&
		    (found < 0 || mhz[i] > mhz[found])) {
			found = (int)i;
		}
	}
	return found >= 0 ? (unsigned)found : bottom;
}

static inline unsigned
plj110sched_opp_top(const uint16_t *mhz, unsigned n)
{
	unsigned top = 0, i;
	for (i = 0; i < n; i++) {
		if (mhz[i] > mhz[top]) {
			top = i;
		}
	}
	return top;
}

/* ---- Thermal cap ----
 * Smooth convergence: full speed up to 70 C, linear derate to the idle OPP
 * at 95 C, idle OPP at/above 95 C. Unknown temperature fails safe to the
 * boot (LK) frequency, exactly like governor v1. Never below idle_khz. */
#define PLJ110SCHED_THERMAL_START_C 70
#define PLJ110SCHED_THERMAL_FULL_C 95

static inline uint32_t
plj110sched_thermal_cap_khz(int temp_c, int temp_valid, uint32_t top_khz,
    uint32_t idle_khz, uint32_t boot_khz)
{
	uint32_t cap;
	if (!temp_valid) {
		cap = boot_khz;
	} else if (temp_c <= PLJ110SCHED_THERMAL_START_C) {
		cap = top_khz;
	} else if (temp_c >= PLJ110SCHED_THERMAL_FULL_C) {
		cap = idle_khz;
	} else {
		uint32_t span = (uint32_t)(PLJ110SCHED_THERMAL_FULL_C -
		    PLJ110SCHED_THERMAL_START_C);
		uint32_t over = (uint32_t)(temp_c - PLJ110SCHED_THERMAL_START_C);
		cap = top_khz - (top_khz - idle_khz) * over / span;
	}
	if (cap < idle_khz) {
		cap = idle_khz;
	}
	if (cap > top_khz) {
		cap = top_khz;
	}
	return cap;
}

/* ---- Scene classification ---- */

struct plj110sched_signals {
	int dark;		/* display dark */
	int camera_active;	/* capture session hint */
	uint32_t touch_age_ms;	/* UINT32_MAX when never */
	uint32_t swap_age_ms;	/* age of last presented frame */
	unsigned gpu_util;	/* 0..100, last governor window */
	unsigned cpu_peak;	/* 0..100, busiest CPU, previous tick */
};

struct plj110sched_scene_state {
	unsigned load_ticks;	/* consecutive qualifying ticks */
	int scene;
};

/* Load entry needs ~1 s of sustained GPU+CPU pressure at the 50 ms tick;
 * exit is immediate below the holding band (hysteresis 75/70 in, 60/50 hold,
 * below that out). Priority: dark > camera > load > interact > light. */
#define PLJ110SCHED_LOAD_ENTER_TICKS 10

static inline int
plj110sched_scene_update(struct plj110sched_scene_state *st,
    const struct plj110sched_signals *s)
{
	int scene;
	if (s->dark) {
		st->load_ticks = 0;
		st->scene = PLJ110SCENE_IDLE;
		return st->scene;
	}
	if (s->camera_active) {
		st->load_ticks = 0;
		st->scene = PLJ110SCENE_CAMERA;
		return st->scene;
	}
	if (st->scene == PLJ110SCENE_LOAD) {
		if (s->gpu_util >= 60 && s->cpu_peak >= 50) {
			return st->scene;	/* hold */
		}
		st->load_ticks = 0;
	} else if (s->gpu_util >= 75 && s->cpu_peak >= 70) {
		if (++st->load_ticks >= PLJ110SCHED_LOAD_ENTER_TICKS) {
			st->scene = PLJ110SCENE_LOAD;
			return st->scene;
		}
	} else {
		st->load_ticks = 0;
	}
	/* Trigger INTERACT only on actual user interaction (touch or recent
	 * presented frames). Triggering INTERACT on background cpu_peak>=70
	 * locked the entire SoC into 858MHz GPU floor + 0xf1 steering + 50ms
	 * polling under a single busy background thread, heating to 78-81C
	 * and causing cap_hot to throttle CPU to 1.0-1.2GHz (a feedback loop
	 * seen in 665/687 samples of plj110-20261219-021840). */
	scene = (s->touch_age_ms <= 100 || s->swap_age_ms <= 100) ?
	    PLJ110SCENE_INTERACT : PLJ110SCENE_LIGHT;
	st->scene = scene;
	return scene;
}

/* ---- Per-domain frequency decision ---- */

struct plj110sched_domain {
	/* configuration, set once by the glue */
	const uint16_t *opp_mhz;
	unsigned n_opp;
	unsigned domain_id;	/* 0 little, 1 big, 2 prime */
	unsigned idle_idx;	/* lowest OPP >= 500 MHz (glue-chosen) */
	unsigned boot_idx;	/* OPP closest to the LK/boot request */
	/* state */
	unsigned cur_idx;
	unsigned peak_util;	/* decayed peak of measured util */
	uint64_t down_since_ns;	/* first pending down-step time, 0 = none */
	/* observability */
	uint32_t up_commits;
	uint32_t down_commits;
	uint32_t capped_ticks;
};

struct plj110sched_input {
	unsigned util;		/* 0..100 busiest CPU of the domain */
	int temp_c;
	int temp_valid;
	int scene;
	int dark;		/* skip the down-hold while dark */
	uint64_t now_ns;
};

/* Util target (divisor) per scene: lower = more headroom. */
static inline unsigned
plj110sched_target_pct(int scene)
{
	switch (scene) {
	case PLJ110SCENE_LOAD: return 65;
	case PLJ110SCENE_INTERACT: return 70;
	case PLJ110SCENE_CAMERA: return 70;
	default: return 80;
	}
}

/* Frequency floor per scene/domain: fixed kHz or percent of domain top,
 * whichever is higher. INTERACT mirrors vendor touch_boost (little only);
 * CAMERA/LOAD add big/prime floors like FPSGO does for the render path. */
static inline uint32_t
plj110sched_floor_khz(int scene, unsigned domain_id, uint32_t top_khz)
{
	uint32_t fixed = 0, pct = 0;
	switch (scene) {
	case PLJ110SCENE_INTERACT:
		if (domain_id == 0) {
			fixed = 1300000u;
		} else if (domain_id == 1) {
			pct = 40;
		} else {
			pct = 35;
		}
		break;
	case PLJ110SCENE_CAMERA:
		if (domain_id == 0) {
			fixed = 1300000u;
		} else {
			pct = 50;
		}
		break;
	case PLJ110SCENE_LOAD:
		pct = 60;
		break;
	default:
		break;
	}
	{
		uint32_t by_pct = top_khz * pct / 100;
		return fixed > by_pct ? fixed : by_pct;
	}
}

#define PLJ110SCHED_DOWN_HOLD_NS 100000000ull

/*
 * Decide the next OPP index for one domain. Up-steps are immediate;
 * down-steps wait out the hold (unless dark) and move geometrically
 * (at most half the current frequency per hold window) so a bursty
 * workload does not fall off a cliff between bursts.
 */
static inline unsigned
plj110sched_domain_decide(struct plj110sched_domain *d,
    const struct plj110sched_input *in)
{
	const uint16_t *mhz = d->opp_mhz;
	unsigned top_idx = plj110sched_opp_top(mhz, d->n_opp);
	uint32_t top_khz = (uint32_t)mhz[top_idx] * 1000u;
	uint32_t idle_khz = (uint32_t)mhz[d->idle_idx] * 1000u;
	uint32_t boot_khz = (uint32_t)mhz[d->boot_idx] * 1000u;
	uint32_t cur_khz = (uint32_t)mhz[d->cur_idx] * 1000u;
	unsigned util_eff, target;
	uint32_t demand, wanted, cap;
	unsigned next;

	/* Peak-decayed demand: bursts hold the effective util up instead of
	 * collapsing between windows. Decay is scene-paced (Android
	 * schedutil rate-limit analogue): sustained scenes keep the slow
	 * /8 decay (~0.5 s tail at the 50 ms tick); LIGHT decays /4 and
	 * IDLE /2 so a finished burst stops paying for frequency sooner
	 * when nothing is interacting. Up-steps stay immediate. */
	if (in->util > d->peak_util) {
		d->peak_util = in->util;
	} else if (d->peak_util > 0) {
		unsigned div = in->scene == PLJ110SCENE_IDLE ? 2 :
		    in->scene == PLJ110SCENE_LIGHT ? 4 : 8;
		unsigned decay = d->peak_util / div;
		d->peak_util -= decay ? decay : 1;
	}
	util_eff = in->util;
	if (d->peak_util * 3 / 4 > util_eff) {
		util_eff = d->peak_util * 3 / 4;
	}
	if (util_eff > 100) {
		util_eff = 100;
	}

	target = plj110sched_target_pct(in->scene);
	demand = (uint32_t)((uint64_t)cur_khz * util_eff / target);
	wanted = demand;
	{
		uint32_t floor_khz = plj110sched_floor_khz(in->scene,
		    d->domain_id, top_khz);
		if (floor_khz > wanted) {
			wanted = floor_khz;
		}
	}
	cap = plj110sched_thermal_cap_khz(in->temp_c, in->temp_valid, top_khz,
	    idle_khz, boot_khz);
	if (cap < wanted) {
		d->capped_ticks++;
		wanted = cap;
	}
	if (wanted < idle_khz) {
		wanted = idle_khz;
	}
	next = plj110sched_opp_at_least(mhz, d->n_opp, wanted);
	if (next == d->cur_idx) {
		d->down_since_ns = 0;
		return next;
	}
	if (mhz[next] > mhz[d->cur_idx]) {
		d->down_since_ns = 0;
		d->up_commits++;
		d->cur_idx = next;
		return next;
	}
	/* Down-step: geometric limit, then the hold. */
	{
		uint32_t limit_khz = cur_khz / 2;
		if (wanted < limit_khz) {
			next = plj110sched_opp_at_least(mhz, d->n_opp, limit_khz);
			if (mhz[next] >= mhz[d->cur_idx]) {
				next = plj110sched_opp_at_most(mhz, d->n_opp,
				    cur_khz - 1);
			}
		}
	}
	if (next == d->cur_idx) {
		d->down_since_ns = 0;
		return next;
	}
	if (!in->dark) {
		/* LIGHT holds half as long: no interaction to protect, so
		 * return to the efficient OPP sooner after a burst. */
		uint64_t hold = in->scene == PLJ110SCENE_LIGHT ?
		    PLJ110SCHED_DOWN_HOLD_NS / 2 : PLJ110SCHED_DOWN_HOLD_NS;
		if (!d->down_since_ns) {
			d->down_since_ns = in->now_ns;
			return d->cur_idx;
		}
		if (in->now_ns - d->down_since_ns < hold) {
			return d->cur_idx;
		}
	}
	d->down_since_ns = 0;
	d->down_commits++;
	d->cur_idx = next;
	return next;
}

/*
 * GPU governor util target (divisor, percent) per scene. The governor asks
 * for current_khz * util / target, so a lower target buys headroom: the
 * clock settles where busy time = target. 80 is the legacy value.
 *   coord_load (plj110sched bit 4):     LOAD/CAMERA 70.
 *   coord_interact (plj110sched bit 8): INTERACT 40. Boots 485/486 scrolled at
 *     util 54-59% pinned at the 858 MHz floor (858*55/80 is below it), with
 *     12.3 ms of GPU execution per frame on the critical path; at 40 the
 *     same load settles near 1.18 GHz.
 */
static inline unsigned
plj110sched_gpu_target_pct(int scene, int coord_load, int coord_interact)
{
	if (coord_load && (scene == PLJ110SCENE_LOAD || scene == PLJ110SCENE_CAMERA)) {
		return 70;
	}
	if (coord_interact && scene == PLJ110SCENE_INTERACT) {
		return 40;
	}
	return 80;
}

/*
 * GPU governor request with hysteresis (plj110sched bit 8, interact scene).
 * Boot 493 hung twice while bit 8's plain 40% target made the governor
 * commit 26-30 OPP changes in 4 s (858 <-> 1716 MHz): every upshift dropped
 * util below the target, so the next tick stepped down again. The vendor
 * policy (OPPO mt6993 ged_dvfs.c, loading-based) never moves while util sits
 * between its low and high bounds; this keeps that shape with a wider band
 * suited to a 50 ms tick: above `hi` or below `lo` the request is the clock
 * that would put util at `mid`; inside the band it is the current clock.
 * Interact: hi 45, mid 40, lo 25. Hi was 55: glass blur sits at
 * util 54-59% at the 858 MHz floor, so ticks just under 55 held the
 * floor and blur jobs stayed 12-17 ms; hi 45 ramps those ticks to
 * ~1.16 GHz (858*54/40) while the band still settles (harness sim). Every other scene (and bit 8 off) keeps
 * the plain proportional request with plj110sched_gpu_target_pct().
 */
#define PLJ110SCHED_GPU_BAND_HI  45u
#define PLJ110SCHED_GPU_BAND_MID 40u
#define PLJ110SCHED_GPU_BAND_LO  25u

static inline uint32_t
plj110sched_gpu_wanted_khz(int scene, int coord_load, int coord_interact,
    uint32_t base_khz, unsigned util)
{
	if (coord_interact && scene == PLJ110SCENE_INTERACT) {
		if (util >= PLJ110SCHED_GPU_BAND_HI || util <= PLJ110SCHED_GPU_BAND_LO) {
			return (uint32_t)((uint64_t)base_khz * util / PLJ110SCHED_GPU_BAND_MID);
		}
		return base_khz;
	}
	return (uint32_t)((uint64_t)base_khz * util /
	    plj110sched_gpu_target_pct(scene, coord_load, 0));
}

/* ---- DDR/EMI DVFSRC level (load-based, like Android dvfsrc voting) ----
 * MT6993 DT: 10 DRAM OPPs, SW_REQ level 0..9, higher = faster. Android
 * does not lock the top OPP: mtk_gpu_qos/dvfsrc voters raise the level
 * with load and drop it when idle. Scene floors keep display scanout
 * (1254x2760) fed while lit; sustained GPU/CPU load reaches the top;
 * thermal caps converge before the wall. Pure logic, host-tested. */
static inline unsigned
plj110sched_ddr_level(int scene, int dark, unsigned gpu_util,
    unsigned cpu_peak, int temp_c, int temp_known)
{
	unsigned level;
	if (dark || scene == PLJ110SCENE_IDLE)
		level = 2;
	else if (scene == PLJ110SCENE_LOAD || scene == PLJ110SCENE_CAMERA)
		level = 9;
	else if (scene == PLJ110SCENE_INTERACT)
		level = 7;
	else
		level = 5; /* LIGHT: lit scanout + composition headroom */
	if (gpu_util >= 70 || cpu_peak >= 90)
		level = 9;
	else if ((gpu_util >= 40 || cpu_peak >= 70) && level < 7 && !dark)
		level = 7;
	if (temp_known && temp_c >= 90 && level > 5)
		level = 5;
	else if (temp_known && temp_c >= 85 && level > 7)
		level = 7;
	return level;
}

/* v3 adaptive governor period: dark idle 1s, quiet LIGHT 200ms, else 50ms.
 * Wake on work/touch via gov_events, so longer period only cuts polling. */
static inline unsigned
plj110sched_gov_period_ms(int scene, int dark, unsigned gpu_util,
    unsigned cpu_peak, int gpu_idle)
{
	if (dark && gpu_idle && cpu_peak < 5)
		return 1000;
	if (scene == PLJ110SCENE_LIGHT && gpu_util < 10 && cpu_peak < 20)
		return 200;
	return 50;
}

#endif /* PLJ110_SCHED_POLICY_H */

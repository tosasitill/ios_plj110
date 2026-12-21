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

/*
 * GPU governor v2 (plj110sched bit 8): frame-deadline-aware, smoothed
 * load voting. Replaces the plain band request above in the glue; the
 * band function stays as the legacy/bit-off path and for its tests.
 *
 * Why v1 flapped 390 <-> 858/1014/1170 MHz at util 0-50% and heated
 * 47 -> 68 C: (1) raw single-window util fed the request directly, so
 * bursty frame work (a few serialized jobs, then a gap) swung the
 * request every 50 ms tick; (2) the interact band settled at 40% util,
 * so any quiet window at <=25% commanded a large down-step and the
 * next burst commanded it straight back up, with only a 100 ms
 * down-hold and no step limit either way; (3) any nonzero GPU work in
 * a lit window pinned the 858 MHz interact floor (624 MHz in LIGHT)
 * however small the job, and the thermal cap only started converging
 * at 65 C over a span that barely limited anything at 68 C; (4) there
 * was no frame signal at all -- 50% util can be six comfortable
 * 120 Hz frames or two deadline-missing ones, and v1 could not tell
 * them apart, so it bought headroom everywhere.
 *
 * v2: asymmetric EWMA + peak-decayed util (fast rise, slow fall, like
 * the CPU domains); a util target that depends on the presented-frame
 * rate (headroom only while frames actually arrive fast); a direct
 * frame-busy demand (busy time per presented frame vs a 7 ms budget
 * at >=50 fps, 12 ms below that -- protect 60 fps instead of chasing
 * 120 Hz at the top voltage rail when the work cannot reach it); an
 * 8%/10% deadband around the current clock so OPP quantization does
 * not flap; up-steps limited to +45% per tick (bypassed only after
 * two consecutive deadline-hot windows or near-saturation), down-steps
 * to -28% after a 250 ms interact / 150 ms light hold; an active
 * floor that follows real demand (858 MHz only on touch, >=50 fps or
 * >=35% effective util; 624 MHz otherwise in interact; 468 MHz for
 * quiet LIGHT) instead of any-nonzero-work; and a thermal cap that
 * converges from 60 C to the active floor at 82 C (idle at >=88 C),
 * applied immediately. Idle fast-drop stays in the glue: no work for
 * 100 ms still goes straight to the slowest OPP. Touch never selects
 * GPU max; it only earns the 858 MHz floor for its lease.
 */
struct plj110sched_gpu_state {
	unsigned util_ewma;	/* percent, asymmetric EWMA of raw util */
	unsigned peak_util;	/* percent, decayed peak of raw util */
	unsigned fps_ewma;	/* presented frames/s, asymmetric EWMA */
	unsigned frame_hot_ticks; /* consecutive deadline-hot windows */
	unsigned frame_busy_ewma_us; /* smoothed busy us/frame */
	uint64_t down_since_ms;	/* first pending down-step, 0 = none */
};

struct plj110sched_gpu_input {
	int scene;
	int dark;
	int touch;		/* touch lease active this tick */
	unsigned util;		/* 0..100, raw busy percent this window */
	unsigned swaps;		/* presented frames this window */
	unsigned window_ms;	/* sampling window length */
	uint32_t base_khz;	/* current GPU clock */
	uint32_t floor_khz;	/* active floor (624 MHz on device) */
	uint32_t ceiling_khz;	/* governor ceiling */
	uint32_t idle_khz;	/* slowest OPP */
	int temp_c;
	int temp_valid;
	uint64_t now_ms;	/* monotonic milliseconds */
};

struct plj110sched_gpu_decision {
	uint32_t wanted_khz;
	uint32_t floor_khz;	/* demand-scaled active floor applied */
	uint32_t cap_khz;	/* thermal cap applied */
	unsigned util_eff;	/* smoothed util the decision used */
	unsigned fps;		/* smoothed presented-frame rate */
	unsigned frame_busy_us;	/* busy us per presented frame, 0 = n/a */
	int thermal_capped;
};

#define PLJ110SCHED_GPU_INTERACT_FLOOR_KHZ 858000u
#define PLJ110SCHED_GPU_THERMAL_START_C 60
#define PLJ110SCHED_GPU_THERMAL_FLOOR_C 82
#define PLJ110SCHED_GPU_THERMAL_IDLE_C 88

static inline uint32_t
plj110sched_gpu_thermal_cap_khz(int temp_c, int temp_valid,
    uint32_t ceiling_khz, uint32_t floor_khz, uint32_t idle_khz)
{
	if (!temp_valid) {
		return floor_khz;
	}
	if (temp_c <= PLJ110SCHED_GPU_THERMAL_START_C) {
		return ceiling_khz;
	}
	if (temp_c >= PLJ110SCHED_GPU_THERMAL_IDLE_C) {
		return idle_khz;
	}
	if (temp_c >= PLJ110SCHED_GPU_THERMAL_FLOOR_C) {
		return floor_khz;
	}
	if (ceiling_khz <= floor_khz) {
		return ceiling_khz;
	}
	return ceiling_khz - (ceiling_khz - floor_khz) *
	    (uint32_t)(temp_c - PLJ110SCHED_GPU_THERMAL_START_C) /
	    (uint32_t)(PLJ110SCHED_GPU_THERMAL_FLOOR_C -
	    PLJ110SCHED_GPU_THERMAL_START_C);
}

/* Util target (divisor) by scene and presented-frame rate: lower buys
 * headroom. Fast presentation earns it; slow or absent frames mean the
 * content, not the clock, sets the pace, so settle nearer the work. */
static inline unsigned
plj110sched_gpu_mid_pct(int scene, unsigned fps, unsigned util_eff)
{
	unsigned mid;
	switch (scene) {
	case PLJ110SCENE_LOAD:
	case PLJ110SCENE_CAMERA:
		mid = 60;
		break;
	case PLJ110SCENE_INTERACT:
		mid = fps >= 50 ? 48 : fps >= 25 ? 55 : 65;
		break;
	case PLJ110SCENE_LIGHT:
		mid = fps >= 50 ? 55 : fps >= 25 ? 65 : 75;
		break;
	default:
		mid = 80;
		break;
	}
	/* Near-saturation is a deadline risk in any presenting scene. */
	if (util_eff >= 85 && scene != PLJ110SCENE_IDLE &&
	    scene != PLJ110SCENE_LIGHT && mid > 50) {
		mid = 50;
	}
	return mid;
}

static inline uint32_t
plj110sched_gpu_decide(struct plj110sched_gpu_state *st,
    const struct plj110sched_gpu_input *in,
    struct plj110sched_gpu_decision *dec)
{
	unsigned util = in->util > 100 ? 100 : in->util;
	unsigned fps_raw = 0, fps_eff, util_eff, mid;
	uint32_t wanted, floor_khz, cap_khz, frame_wanted = 0;
	unsigned frame_busy_us = 0, frame_target_us = 0;
	int emergency = 0, thermal_capped = 0;
	int active = util > 0 || in->swaps > 0 || in->touch;

	if (in->window_ms) {
		fps_raw = in->swaps * 1000u / in->window_ms;
		if (fps_raw > 240) {
			fps_raw = 240;
		}
	}
	/* Asymmetric smoothing: rise at 1/2, fall at 1/4 (util) so one
	 * quiet window cannot collapse the request and one spike cannot
	 * pin the ceiling; the peak decays like the CPU domains. */
	if (util > st->util_ewma) {
		st->util_ewma += (util - st->util_ewma + 1) / 2;
	} else if (util < st->util_ewma) {
		st->util_ewma -= (st->util_ewma - util + 3) / 4;
	}
	if (fps_raw > st->fps_ewma) {
		st->fps_ewma += (fps_raw - st->fps_ewma + 1) / 2;
	} else if (fps_raw < st->fps_ewma) {
		st->fps_ewma -= (st->fps_ewma - fps_raw + 3) / 4;
	}
	if (util > st->peak_util) {
		st->peak_util = util;
	} else if (st->peak_util > 0) {
		unsigned div = (in->scene == PLJ110SCENE_IDLE ||
		    in->scene == PLJ110SCENE_LIGHT) ? 4 : 8;
		unsigned decay = st->peak_util / div;
		st->peak_util -= decay ? decay : 1;
	}
	util_eff = st->util_ewma;
	if (st->peak_util * 3 / 4 > util_eff) {
		util_eff = st->peak_util * 3 / 4;
	}
	if (util_eff > 100) {
		util_eff = 100;
	}

	/* A window that actually presented at 60/120 fps earns the
	 * fast-presentation target now, not after the EWMA catches up;
	 * the EWMA still governs how fast the rate is forgotten. */
	fps_eff = st->fps_ewma > fps_raw ? st->fps_ewma : fps_raw;
	mid = plj110sched_gpu_mid_pct(in->scene, fps_eff, util_eff);
	wanted = (uint32_t)((uint64_t)in->base_khz * util_eff / mid);

	/* Frame-deadline demand: busy time per presented frame. Needs at
	 * least two swaps (one swap quantizes too coarsely at 50 ms). */
	if (in->swaps >= 2 && in->window_ms && util > 0 &&
	    in->scene != PLJ110SCENE_IDLE && !in->dark) {
		frame_busy_us = util * in->window_ms * 10u / in->swaps;
		/* Demand follows the smoothed frame cost, not one tick:
		 * a single expensive frame in an otherwise comfortable
		 * stream must not pull the clock up (and the down-hold
		 * then drop it back) every animation phase. The raw
		 * value still counts deadline-hot windows for the
		 * emergency bypass below. */
		if (frame_busy_us > st->frame_busy_ewma_us) {
			st->frame_busy_ewma_us +=
			    (frame_busy_us - st->frame_busy_ewma_us + 1) / 2;
		} else {
			st->frame_busy_ewma_us -=
			    (st->frame_busy_ewma_us - frame_busy_us + 3) / 4;
		}
		frame_target_us = fps_eff >= 50 ? 7000u : 12000u;
		/* Hysteresis: inside 85..100% of the frame budget the
		 * frame demand anchors near the current clock instead
		 * of vanishing, so settling just under budget does not
		 * drop a step and immediately re-demand it. */
		if (st->frame_busy_ewma_us > frame_target_us * 85 / 100) {
			frame_wanted = (uint32_t)((uint64_t)in->base_khz *
			    st->frame_busy_ewma_us / frame_target_us);
			if (frame_wanted > wanted) {
				wanted = frame_wanted;
			}
		}
		if (frame_busy_us > frame_target_us * 6 / 5) {
			st->frame_hot_ticks++;
		} else {
			st->frame_hot_ticks = 0;
		}
	} else {
		st->frame_hot_ticks = 0;
		st->frame_busy_ewma_us -= st->frame_busy_ewma_us / 4;
	}
	emergency = st->frame_hot_ticks >= 2 || util_eff >= 90;

	/* Demand-scaled active floor (see header comment). */
	if (in->dark || in->scene == PLJ110SCENE_IDLE) {
		floor_khz = in->idle_khz;
	} else if (in->scene == PLJ110SCENE_LOAD ||
	    in->scene == PLJ110SCENE_CAMERA) {
		floor_khz = in->floor_khz >
		    PLJ110SCHED_GPU_INTERACT_FLOOR_KHZ ? in->floor_khz :
		    PLJ110SCHED_GPU_INTERACT_FLOOR_KHZ;
	} else if (in->scene == PLJ110SCENE_INTERACT) {
		floor_khz = (in->touch || fps_eff >= 50 ||
		    util_eff >= 35) ?
		    (in->floor_khz > PLJ110SCHED_GPU_INTERACT_FLOOR_KHZ ?
		    in->floor_khz : PLJ110SCHED_GPU_INTERACT_FLOOR_KHZ) :
		    in->floor_khz;
	} else { /* LIGHT */
		floor_khz = (fps_eff >= 25 || util_eff >= 20) ?
		    in->floor_khz : in->floor_khz * 3 / 4;
	}
	if (active && wanted < floor_khz) {
		wanted = floor_khz;
	}

	cap_khz = plj110sched_gpu_thermal_cap_khz(in->temp_c, in->temp_valid,
	    in->ceiling_khz, in->floor_khz, in->idle_khz);
	if (wanted > cap_khz) {
		wanted = cap_khz;
		thermal_capped = 1;
	}
	if (in->base_khz > cap_khz) {
		thermal_capped = 1;
	}
	/* Touch earns its floor in one tick even from the idle OPP;
	 * the step limit still governs everything above the floor. */
	if (in->touch && wanted <= PLJ110SCHED_GPU_INTERACT_FLOOR_KHZ) {
		emergency = 1;
	}

	if (wanted > in->base_khz) {
		st->down_since_ms = 0;
		if (!emergency &&
		    wanted <= in->base_khz * 108 / 100) {
			wanted = in->base_khz;	/* deadband: hold */
		} else if (!emergency &&
		    wanted > in->base_khz * 145 / 100) {
			wanted = in->base_khz * 145 / 100;
		}
	} else if (wanted < in->base_khz) {
		if (!thermal_capped && !in->dark &&
		    wanted >= in->base_khz * 90 / 100) {
			wanted = in->base_khz;	/* deadband: hold */
			st->down_since_ms = 0;
		} else if (!thermal_capped && !in->dark &&
		    in->scene != PLJ110SCENE_IDLE) {
			uint64_t hold_ms =
			    in->scene == PLJ110SCENE_LIGHT ? 150 : 250;
			if (!st->down_since_ms) {
				st->down_since_ms = in->now_ms;
				wanted = in->base_khz;
			} else if (in->now_ms - st->down_since_ms < hold_ms) {
				wanted = in->base_khz;
			} else {
				/* One geometric step, then re-hold. */
				if (wanted < in->base_khz * 72 / 100) {
					wanted = in->base_khz * 72 / 100;
				}
				st->down_since_ms = 0;
			}
		} else {
			st->down_since_ms = 0;
		}
	} else {
		st->down_since_ms = 0;
	}

	if (wanted > in->ceiling_khz) {
		wanted = in->ceiling_khz;
	}
	if (wanted < in->idle_khz) {
		wanted = in->idle_khz;
	}
	if (dec) {
		dec->wanted_khz = wanted;
		dec->floor_khz = floor_khz;
		dec->cap_khz = cap_khz;
		dec->util_eff = util_eff;
		dec->fps = fps_eff;
		dec->frame_busy_us = frame_busy_us;
		dec->thermal_capped = thermal_capped;
	}
	return wanted;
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
		/* Interact alone no longer pins the high DRAM gear: a
		 * touch lease or a slow animation at <20% GPU util is
		 * fed by the LIGHT level (scanout-proven); real work
		 * raises it via the util/cpu rules below. */
		level = gpu_util >= 20 ? 7 : 5;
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
	if (scene == PLJ110SCENE_LIGHT && gpu_util < 15 && cpu_peak < 25)
		return 200;
	return 50;
}

#endif /* PLJ110_SCHED_POLICY_H */

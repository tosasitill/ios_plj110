/* Host harness for the PLJ110 scheduler policy v2 header
 * (plj110/kernel/src/bsd/dev/plj110_sched_policy.h). Drives synthetic OPP tables
 * and signal sequences through the exact kernel logic and asserts the
 * decisions: OPP selection, thermal cap curve, scene classification and
 * the per-domain up/down commit rules. Tables are synthetic shapes, not
 * captured MT6993 LUTs. */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "plj110_sched_policy.h"
#include "plj110_touch_poll.h"

static int checks, failures;
#define CHECK(cond, ...) do { ++checks; if (!(cond)) { ++failures; \
	printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

static const uint16_t little_mhz[] = {500, 800, 1100, 1400, 1700, 2000, 2300, 2700};
static const uint16_t big_mhz[] = {500, 900, 1300, 1800, 2300, 2900, 3500};
static const uint16_t prime_mhz[] = {500, 1200, 2000, 2800, 3600, 4210};
static const uint16_t unordered_mhz[] = {2000, 500, 2700, 1100};

static void
domain_init(struct plj110sched_domain *d, const uint16_t *mhz, unsigned n,
    unsigned id, unsigned idle, unsigned boot, unsigned cur)
{
	memset(d, 0, sizeof(*d));
	d->opp_mhz = mhz; d->n_opp = n; d->domain_id = id;
	d->idle_idx = idle; d->boot_idx = boot; d->cur_idx = cur;
}

static struct plj110sched_input
input(unsigned util, int temp, int valid, int scene, int dark, uint64_t now)
{
	struct plj110sched_input in;
	in.util = util; in.temp_c = temp; in.temp_valid = valid;
	in.scene = scene; in.dark = dark; in.now_ns = now;
	return in;
}

static void test_opp_helpers(void)
{
	CHECK(plj110sched_opp_at_least(unordered_mhz, 4, 1000000) == 3,
	    "at_least 1000MHz -> 1100 idx3, got %u",
	    plj110sched_opp_at_least(unordered_mhz, 4, 1000000));
	CHECK(plj110sched_opp_at_least(unordered_mhz, 4, 2800000) == 2,
	    "at_least above top -> top idx2, got %u",
	    plj110sched_opp_at_least(unordered_mhz, 4, 2800000));
	CHECK(plj110sched_opp_at_least(unordered_mhz, 4, 500000) == 1,
	    "at_least exact bottom -> idx1, got %u",
	    plj110sched_opp_at_least(unordered_mhz, 4, 500000));
	CHECK(plj110sched_opp_at_most(unordered_mhz, 4, 1000000) == 1,
	    "at_most 1000MHz -> 500 idx1, got %u",
	    plj110sched_opp_at_most(unordered_mhz, 4, 1000000));
	CHECK(plj110sched_opp_at_most(unordered_mhz, 4, 400000) == 1,
	    "at_most below bottom -> bottom idx1, got %u",
	    plj110sched_opp_at_most(unordered_mhz, 4, 400000));
	CHECK(plj110sched_opp_top(unordered_mhz, 4) == 2, "top idx2, got %u",
	    plj110sched_opp_top(unordered_mhz, 4));
}

static void test_thermal_cap(void)
{
	const uint32_t top = 4210000, idle = 500000, boot = 1200000;
	CHECK(plj110sched_thermal_cap_khz(90, 0, top, idle, boot) == boot,
	    "invalid temp -> boot cap");
	CHECK(plj110sched_thermal_cap_khz(25, 1, top, idle, boot) == top,
	    "25C -> top");
	CHECK(plj110sched_thermal_cap_khz(70, 1, top, idle, boot) == top,
	    "70C -> top (curve start)");
	CHECK(plj110sched_thermal_cap_khz(95, 1, top, idle, boot) == idle,
	    "95C -> idle");
	CHECK(plj110sched_thermal_cap_khz(110, 1, top, idle, boot) == idle,
	    "110C -> idle");
	CHECK(plj110sched_thermal_cap_khz(82, 1, top, idle, boot) ==
	    top - (top - idle) * 12 / 25, "82C -> linear mid, got %u",
	    plj110sched_thermal_cap_khz(82, 1, top, idle, boot));
	{
		uint32_t prev = top;
		int t;
		for (t = 60; t <= 110; t++) {
			uint32_t cap = plj110sched_thermal_cap_khz(t, 1, top, idle, boot);
			CHECK(cap <= prev && cap >= idle && cap <= top,
			    "cap monotone/bounded at %dC: %u", t, cap);
			prev = cap;
		}
	}
}

static struct plj110sched_signals
signals(int dark, int cam, uint32_t touch, uint32_t swap,
    unsigned gpu, unsigned cpu)
{
	struct plj110sched_signals s;
	s.dark = dark; s.camera_active = cam; s.touch_age_ms = touch;
	s.swap_age_ms = swap; s.gpu_util = gpu; s.cpu_peak = cpu;
	return s;
}

static void test_scene(void)
{
	struct plj110sched_scene_state st;
	struct plj110sched_signals s;
	int i, scene;

	memset(&st, 0, sizeof(st));
	s = signals(1, 1, 0, 0, 100, 100);
	CHECK(plj110sched_scene_update(&st, &s) == PLJ110SCENE_IDLE,
	    "dark beats camera/load");

	memset(&st, 0, sizeof(st));
	s = signals(0, 1, UINT32_MAX, UINT32_MAX, 0, 0);
	CHECK(plj110sched_scene_update(&st, &s) == PLJ110SCENE_CAMERA,
	    "camera hint -> camera");

	memset(&st, 0, sizeof(st));
	s = signals(0, 0, 50, UINT32_MAX, 0, 0);
	CHECK(plj110sched_scene_update(&st, &s) == PLJ110SCENE_INTERACT,
	    "fresh touch -> interact");
	s = signals(0, 0, UINT32_MAX, 50, 0, 0);
	CHECK(plj110sched_scene_update(&st, &s) == PLJ110SCENE_INTERACT,
	    "fresh swap -> interact");
	s = signals(0, 0, UINT32_MAX, UINT32_MAX, 0, 0);
	CHECK(plj110sched_scene_update(&st, &s) == PLJ110SCENE_LIGHT,
	    "stale signals -> light");

	memset(&st, 0, sizeof(st));
	s = signals(0, 0, UINT32_MAX, UINT32_MAX, 80, 80);
	for (i = 0; i < PLJ110SCHED_LOAD_ENTER_TICKS - 1; i++) {
		scene = plj110sched_scene_update(&st, &s);
	}
	CHECK(scene != PLJ110SCENE_LOAD, "load needs sustained pressure");
	scene = plj110sched_scene_update(&st, &s);
	CHECK(scene == PLJ110SCENE_LOAD, "load after %d ticks, got %s",
	    PLJ110SCHED_LOAD_ENTER_TICKS, plj110sched_scene_name(scene));
	s = signals(0, 0, UINT32_MAX, UINT32_MAX, 65, 55);
	CHECK(plj110sched_scene_update(&st, &s) == PLJ110SCENE_LOAD,
	    "load holds inside hysteresis band");
	s = signals(0, 0, UINT32_MAX, UINT32_MAX, 40, 30);
	CHECK(plj110sched_scene_update(&st, &s) == PLJ110SCENE_LIGHT,
	    "load exits below band");
	s = signals(0, 0, UINT32_MAX, UINT32_MAX, 74, 80);
	for (i = 0; i < PLJ110SCHED_LOAD_ENTER_TICKS + 2; i++) {
		scene = plj110sched_scene_update(&st, &s);
	}
	CHECK(scene != PLJ110SCENE_LOAD, "gpu 74%% never enters load");
}

static void test_domain_ramp(void)
{
	struct plj110sched_domain d;
	struct plj110sched_input in;
	domain_init(&d, little_mhz, 8, 0, 0, 2, 0);

	in = input(0, 25, 1, PLJ110SCENE_LIGHT, 0, 0);
	CHECK(plj110sched_domain_decide(&d, &in) == 0, "idle util stays at idle OPP");
	CHECK(d.up_commits == 0, "no spurious up commit");

	in = input(100, 25, 1, PLJ110SCENE_LIGHT, 0, 1000000);
	CHECK(plj110sched_domain_decide(&d, &in) == 1,
	    "full util steps 500->800, got idx %u", d.cur_idx);
	in.now_ns += 1000000;
	CHECK(plj110sched_domain_decide(&d, &in) == 2,
	    "sustained full util steps 800->1100, got idx %u", d.cur_idx);
	in.now_ns += 1000000;
	CHECK(plj110sched_domain_decide(&d, &in) == 3,
	    "sustained full util steps 1100->1400, got idx %u", d.cur_idx);
	CHECK(d.up_commits == 3, "3 up commits, got %u", d.up_commits);
}

static void test_domain_floors(void)
{
	struct plj110sched_domain d;
	struct plj110sched_input in;

	domain_init(&d, little_mhz, 8, 0, 0, 2, 0);
	in = input(0, 25, 1, PLJ110SCENE_INTERACT, 0, 0);
	CHECK(plj110sched_domain_decide(&d, &in) == 3,
	    "interact floor lifts little to 1400 (first OPP >= 1300), got %u",
	    d.cur_idx);

	/* FPSGO-style interact floors: big 40% of 3500 = 1400, prime 35%
	 * of 4210 = 1473 -> first OPPs at/above those (big table idx for
	 * 1400, prime 2000). Steered render threads must not land on
	 * idle-OPP big/prime cores. */
	domain_init(&d, big_mhz, 7, 1, 0, 2, 0);
	in = input(0, 25, 1, PLJ110SCENE_INTERACT, 0, 0);
	CHECK(plj110sched_floor_khz(PLJ110SCENE_INTERACT, 1, 3500000u) == 1400000u,
	    "interact big floor 40%% of top");
	CHECK(plj110sched_floor_khz(PLJ110SCENE_INTERACT, 2, 4210000u) == 1473500u,
	    "interact prime floor 35%% of top");
	CHECK(big_mhz[plj110sched_domain_decide(&d, &in)] >= 1400,
	    "interact floors big at/above 1400, got %u", d.cur_idx);

	domain_init(&d, big_mhz, 7, 1, 0, 2, 0);
	in = input(0, 25, 1, PLJ110SCENE_CAMERA, 0, 0);
	CHECK(plj110sched_domain_decide(&d, &in) == 3,
	    "camera floor lifts big to 1800 (50%% of 3500), got %u", d.cur_idx);

	domain_init(&d, prime_mhz, 6, 2, 0, 2, 0);
	in = input(0, 25, 1, PLJ110SCENE_LOAD, 0, 0);
	CHECK(plj110sched_domain_decide(&d, &in) == 3,
	    "load floor lifts prime to 2800 (60%% of 4210), got %u", d.cur_idx);
}

static void test_domain_thermal(void)
{
	struct plj110sched_domain d;
	struct plj110sched_input in;

	/* Hot: cap at idle OPP; the drop is geometric and held, not a cliff. */
	domain_init(&d, prime_mhz, 6, 2, 0, 1, 5);
	in = input(100, 100, 1, PLJ110SCENE_LIGHT, 0, 1000000000ull);
	CHECK(plj110sched_domain_decide(&d, &in) == 5,
	    "first hot tick starts the down-hold, stays at top");
	CHECK(d.capped_ticks == 1, "cap counted");
	in.now_ns += 150000000ull;
	CHECK(plj110sched_domain_decide(&d, &in) == 3,
	    "after hold, geometric step 4210->2800, got %u", d.cur_idx);
	CHECK(d.down_commits == 1, "one down commit");

	/* Unknown temperature: fail safe to the boot OPP. */
	domain_init(&d, prime_mhz, 6, 2, 0, 1, 5);
	in = input(100, 0, 0, PLJ110SCENE_LIGHT, 1, 0);
	CHECK(plj110sched_domain_decide(&d, &in) == 3,
	    "unknown temp caps toward boot (1200): geometric 4210->2800, got %u",
	    d.cur_idx);
	in.now_ns += 1000000;
	CHECK(plj110sched_domain_decide(&d, &in) == 2,
	    "geometric again 2800->2000, got %u", d.cur_idx);
	in.now_ns += 1000000;
	CHECK(plj110sched_domain_decide(&d, &in) == 1,
	    "then reaches boot OPP 1200, got %u", d.cur_idx);
}

static void test_domain_down_rules(void)
{
	struct plj110sched_domain d;
	struct plj110sched_input in;

	/* Dark: no hold, but still geometric. */
	domain_init(&d, little_mhz, 8, 0, 0, 2, 7);
	in = input(0, 25, 1, PLJ110SCENE_IDLE, 1, 0);
	CHECK(plj110sched_domain_decide(&d, &in) == 3,
	    "dark drop 2700->1400 (half), got %u", d.cur_idx);
	in.now_ns += 1000000;
	CHECK(plj110sched_domain_decide(&d, &in) == 1,
	    "dark drop 1400->800, got %u", d.cur_idx);
	in.now_ns += 1000000;
	CHECK(plj110sched_domain_decide(&d, &in) == 0,
	    "dark drop 800->500 idle, got %u", d.cur_idx);

	/* Lit LIGHT: 50 ms hold (half) before the first down-step. */
	domain_init(&d, little_mhz, 8, 0, 0, 2, 7);
	in = input(0, 25, 1, PLJ110SCENE_LIGHT, 0, 500000000ull);
	CHECK(plj110sched_domain_decide(&d, &in) == 7, "hold starts, no step");
	in.now_ns += 40000000ull;
	CHECK(plj110sched_domain_decide(&d, &in) == 7, "still holding at +40ms");
	in.now_ns += 20000000ull;
	CHECK(plj110sched_domain_decide(&d, &in) == 3,
	    "step after 60ms in LIGHT, got %u", d.cur_idx);
}

static void test_domain_peak_decay(void)
{
	struct plj110sched_domain d;
	struct plj110sched_input in;

	/* One saturated tick, then silence: peak decay keeps the domain up
	 * through the hold instead of collapsing with the window. */
	domain_init(&d, little_mhz, 8, 0, 0, 2, 3);
	in = input(100, 25, 1, PLJ110SCENE_LIGHT, 0, 0);
	(void)plj110sched_domain_decide(&d, &in);
	{
		unsigned after_spike = d.cur_idx;
		in = input(0, 25, 1, PLJ110SCENE_LIGHT, 0, 50000000ull);
		CHECK(plj110sched_domain_decide(&d, &in) == after_spike,
		    "silent tick after spike holds %u, got %u",
		    after_spike, d.cur_idx);
		CHECK(d.peak_util >= 70, "peak still elevated (LIGHT /4 decay): %u", d.peak_util);
	}
}

static void test_gpu_target(void)
{
	/* Legacy: every scene 80 with no coordination bit. */
	for (int sc = 0; sc < PLJ110SCENE_COUNT; sc++)
		CHECK(plj110sched_gpu_target_pct(sc, 0, 0) == 80, "legacy scene %d", sc);
	CHECK(plj110sched_gpu_target_pct(PLJ110SCENE_LOAD, 1, 0) == 70, "load 70");
	CHECK(plj110sched_gpu_target_pct(PLJ110SCENE_CAMERA, 1, 0) == 70, "camera 70");
	CHECK(plj110sched_gpu_target_pct(PLJ110SCENE_INTERACT, 1, 0) == 80, "bit4 alone leaves interact");
	CHECK(plj110sched_gpu_target_pct(PLJ110SCENE_INTERACT, 0, 1) == 40, "interact 40");
	CHECK(plj110sched_gpu_target_pct(PLJ110SCENE_INTERACT, 1, 1) == 40, "both bits interact 40");
	CHECK(plj110sched_gpu_target_pct(PLJ110SCENE_LIGHT, 1, 1) == 80, "light stays 80");
	CHECK(plj110sched_gpu_target_pct(PLJ110SCENE_IDLE, 1, 1) == 80, "idle stays 80");
	CHECK(plj110sched_gpu_target_pct(PLJ110SCENE_LOAD, 0, 1) == 80, "bit8 alone leaves load");
	/* 485/486 scroll: 858 MHz at 55% util. Legacy wants 590 MHz (below the
	 * floor, so no ramp); interact wants ~1180 MHz. */
	CHECK(858000u * 55 / plj110sched_gpu_target_pct(PLJ110SCENE_INTERACT, 1, 0) < 858000u, "legacy stays pinned");
	CHECK(858000u * 55 / plj110sched_gpu_target_pct(PLJ110SCENE_INTERACT, 1, 1) > 1150000u, "interact ramps");
}

static uint32_t
pick_opp(uint32_t khz)
{
	/* 26 MHz-ish steps between the 858 MHz floor and 1716 MHz, like the
	 * MT6993 virtual OPP table the governor rounds up into. */
	uint32_t f = 858000;
	if (khz <= f)
		return f;
	while (f < khz && f < 1716000)
		f += 26000;
	return f > 1716000 ? 1716000 : f;
}

static void test_gpu_band(void)
{
	/* Inside 25..45% the interact request is the current clock. */
	CHECK(plj110sched_gpu_wanted_khz(PLJ110SCENE_INTERACT, 1, 1, 1180000, 40) == 1180000, "mid holds");
	CHECK(plj110sched_gpu_wanted_khz(PLJ110SCENE_INTERACT, 1, 1, 1180000, 44) == 1180000, "below hi holds");
	/* Glass blur at the floor: util 54 must ramp, not hold 858. */
	CHECK(plj110sched_gpu_wanted_khz(PLJ110SCENE_INTERACT, 1, 1, 858000, 54) == 858000u * 54 / 40, "blur util ramps");
	CHECK(plj110sched_gpu_wanted_khz(PLJ110SCENE_INTERACT, 1, 1, 1180000, 26) == 1180000, "above lo holds");
	/* Outside it, the clock that puts util at 40%. */
	CHECK(plj110sched_gpu_wanted_khz(PLJ110SCENE_INTERACT, 1, 1, 858000, 60) == 1287000, "up to mid");
	CHECK(plj110sched_gpu_wanted_khz(PLJ110SCENE_INTERACT, 1, 1, 1534000, 20) == 767000, "down to mid");
	/* Bit 8 off and every other scene: the old proportional request. */
	CHECK(plj110sched_gpu_wanted_khz(PLJ110SCENE_INTERACT, 1, 0, 858000, 55) == 858000u * 55 / 80, "bit8 off legacy");
	CHECK(plj110sched_gpu_wanted_khz(PLJ110SCENE_LIGHT, 1, 1, 858000, 55) == 858000u * 55 / 80, "light legacy");
	CHECK(plj110sched_gpu_wanted_khz(PLJ110SCENE_LOAD, 1, 1, 858000, 55) == 858000u * 55 / 70, "load 70");

	/* 485/486-like noisy interact load: busy share at the 858 MHz floor
	 * jumping 44..64% around the measured ~54% mean (scroll windows read
	 * util 54-59% at 858 MHz):
	 * count clock changes over 40 ticks for the old plain 40% target and
	 * for the band. */
	static const unsigned busy858[8] = {58, 44, 64, 48, 62, 46, 60, 50};
	uint32_t old_f = 858000, band_f = 858000;
	unsigned old_changes = 0, band_changes = 0;
	for (int t = 0; t < 40; t++) {
		unsigned b = busy858[t % 8];
		unsigned u_old = (unsigned)((uint64_t)b * 858000 / old_f);
		unsigned u_band = (unsigned)((uint64_t)b * 858000 / band_f);
		uint32_t n_old = pick_opp((uint32_t)((uint64_t)old_f * u_old / 40));
		uint32_t n_band = pick_opp(plj110sched_gpu_wanted_khz(PLJ110SCENE_INTERACT, 1, 1, band_f, u_band));
		old_changes += n_old != old_f;
		band_changes += n_band != band_f;
		old_f = n_old;
		band_f = n_band;
	}
	CHECK(old_changes >= 15, "plain target flaps (%u changes)", old_changes);
	CHECK(band_changes <= 2, "band settles (%u changes)", band_changes);
	CHECK(band_f > 858000, "band still leaves the floor (%u kHz)", band_f);
}


/* ---- GPU governor v2 ---- */
static struct plj110sched_gpu_input
gpu_in(int scene, unsigned util, unsigned swaps, uint32_t base,
    int temp, uint64_t now_ms)
{
	struct plj110sched_gpu_input in;
	memset(&in, 0, sizeof(in));
	in.scene = scene; in.util = util; in.swaps = swaps;
	in.window_ms = 50; in.base_khz = base;
	in.floor_khz = 624000; in.ceiling_khz = 1716000;
	in.idle_khz = 390000; in.temp_c = temp; in.temp_valid = 1;
	in.now_ms = now_ms;
	return in;
}

/* 78 MHz-step OPP table through every observed device clock
 * (390/624/858/1014/1170/1716 are all multiples of 78 MHz). */
static uint32_t pick_opp78(uint32_t khz)
{
	uint32_t f = 390000;
	while (f < khz && f < 1716000)
		f += 78000;
	return f;
}

static void test_gpu_v2(void)
{
	struct plj110sched_gpu_state st;
	struct plj110sched_gpu_decision dec;
	struct plj110sched_gpu_input in;
	uint32_t w;
	int t;

	/* Thermal convergence: 60C full, 68C caps near 1.32 GHz (the
	 * observed hot point; v1 barely limited there), 82C floor,
	 * 88C idle, unknown temperature fails safe to the floor. */
	CHECK(plj110sched_gpu_thermal_cap_khz(60,1,1716000,624000,390000)==1716000,"cap60");
	w = plj110sched_gpu_thermal_cap_khz(68,1,1716000,624000,390000);
	CHECK(w > 1170000 && w < 1404000, "cap68 %u", w);
	CHECK(plj110sched_gpu_thermal_cap_khz(82,1,1716000,624000,390000)==624000,"cap82");
	CHECK(plj110sched_gpu_thermal_cap_khz(88,1,1716000,624000,390000)==390000,"cap88");
	CHECK(plj110sched_gpu_thermal_cap_khz(40,0,1716000,624000,390000)==624000,"cap unknown");

	/* Single spike must not upclock: EWMA/peak smoothing. */
	memset(&st,0,sizeof(st));
	in = gpu_in(PLJ110SCENE_INTERACT, 50, 0, 858000, 50, 1000);
	w = plj110sched_gpu_decide(&st,&in,&dec);
	CHECK(w <= 858000, "single spike holds (%u eff=%u)", w, dec.util_eff);
	CHECK(dec.util_eff <= 40, "spike smoothed eff=%u", dec.util_eff);

	/* Quiet interact (util 20, slow frames) drops the 858 pin to the
	 * 624 floor after the 250 ms hold, one geometric step. */
	memset(&st,0,sizeof(st)); st.util_ewma=20; st.peak_util=20; st.fps_ewma=30;
	w = 858000;
	for (t=0;t<8;t++) {
		in = gpu_in(PLJ110SCENE_INTERACT, 20, 1, pick_opp78(w), 50, 1000+t*50);
		w = plj110sched_gpu_decide(&st,&in,&dec);
		if (t<5) CHECK(w==858000,"down-hold t=%d w=%u",t,w);
	}
	CHECK(w==624000,"quiet interact -> 624 (%u floor=%u)",w,dec.floor_khz);

	/* Quiet LIGHT allows 468 MHz instead of pinning 624. */
	memset(&st,0,sizeof(st)); st.util_ewma=10; st.peak_util=10;
	w = 624000;
	for (t=0;t<6;t++) {
		in = gpu_in(PLJ110SCENE_LIGHT, 10, 0, pick_opp78(w), 50, 2000+t*50);
		w = plj110sched_gpu_decide(&st,&in,&dec);
	}
	CHECK(w==468000,"quiet light -> 468 (%u)",w);

	/* Touch earns the 858 floor in one tick from idle, never max. */
	memset(&st,0,sizeof(st));
	in = gpu_in(PLJ110SCENE_INTERACT, 5, 0, 390000, 50, 3000);
	in.touch = 1;
	w = plj110sched_gpu_decide(&st,&in,&dec);
	CHECK(w==858000,"touch floor one tick (%u)",w);

	/* Frame-deadline demand: 60 fps, busy 13.3 ms/frame at 858.
	 * First tick step-limited (+45%), second hot tick emergency. */
	memset(&st,0,sizeof(st)); st.frame_busy_ewma_us=13000;
	in = gpu_in(PLJ110SCENE_INTERACT, 80, 3, 858000, 50, 4000);
	w = plj110sched_gpu_decide(&st,&in,&dec);
	CHECK(dec.frame_busy_us==13333,"frame busy %u",dec.frame_busy_us);
	CHECK(w==858000u*145/100,"step-limited up (%u)",w);
	in = gpu_in(PLJ110SCENE_INTERACT, 80, 3, 1248000, 50, 4050);
	w = plj110sched_gpu_decide(&st,&in,&dec);
	CHECK(w>1248000,"emergency up (%u)",w);

	/* Comfortable 120 Hz frames (util 50, 6 swaps, 4.2 ms/frame)
	 * settle at/below 858 instead of v1's 1014/1170 excursions. */
	memset(&st,0,sizeof(st)); st.util_ewma=50; st.peak_util=50; st.fps_ewma=120;
	in = gpu_in(PLJ110SCENE_INTERACT, 50, 6, 858000, 50, 5000);
	w = plj110sched_gpu_decide(&st,&in,&dec);
	CHECK(w<=858000,"120Hz comfortable holds (%u frame=%u)",w,dec.frame_busy_us);

	/* DDR: quiet interact no longer pins level 7. */
	CHECK(plj110sched_ddr_level(PLJ110SCENE_INTERACT,0,10,10,50,1)==5,"ddr quiet interact");
	CHECK(plj110sched_ddr_level(PLJ110SCENE_INTERACT,0,30,10,50,1)==7,"ddr busy interact");
	CHECK(plj110sched_ddr_level(PLJ110SCENE_LOAD,0,10,10,50,1)==9,"ddr load");
	/* Period: quiet LIGHT polls at 200 ms over a wider quiet band. */
	CHECK(plj110sched_gov_period_ms(PLJ110SCENE_LIGHT,0,14,24,0)==200,"light quiet 200");
	CHECK(plj110sched_gov_period_ms(PLJ110SCENE_LIGHT,0,15,24,0)==50,"light busy 50");
}

/* Same synthetic workload through v1 (band+858 floor+100 ms hold) and
 * v2: demand is busy-equivalent MHz; util at clock f is demand/f.
 * Trace = baseline-like interact: util@858 swings 0..55%, ~60 fps
 * presentation with gaps. Metrics: commits, mean clock (power proxy
 * also as mean f^2), mean busy ms per presented frame. */
static void test_gpu_v2_sim(void)
{
	static const unsigned dem858[8] = {50,20,45,5,55,30,0,40};
	static const unsigned swaps_t[8] = {3,2,3,0,3,2,0,3};
	uint32_t f_old=858000, f_new=858000;
	unsigned ch_old=0, ch_new=0, frames=0;
	uint64_t sum_old=0, sum_new=0;
	double pwr_old=0, pwr_new=0, fb_old=0, fb_new=0;
	int down_old=0, idle_old=0, idle_new=0;
	struct plj110sched_gpu_state st;
	memset(&st,0,sizeof(st));
	for (int t=0;t<240;t++) {
		unsigned sw = swaps_t[t%8];
		/* util at clock f for demand that reads dem858% at 858 MHz */
		unsigned u_old = dem858[t%8]*858000u/f_old;
		unsigned u_new = dem858[t%8]*858000u/f_new;
		if (u_old>100)u_old=100;
		if (u_new>100)u_new=100;
		/* v1 */
		uint32_t want_old = plj110sched_gpu_wanted_khz(
		    PLJ110SCENE_INTERACT,1,1,f_old,u_old);
		if (u_old && want_old<858000) want_old=858000;
		uint32_t n_old = pick_opp78(want_old);
		idle_old = u_old?0:idle_old+1;
		if (!u_old && idle_old>=2) n_old=390000;
		if (n_old<f_old && u_old) { /* 100 ms down-hold */
			if (++down_old<2) n_old=f_old; else down_old=0;
		} else down_old=0;
		/* v2 */
		struct plj110sched_gpu_input in =
		    gpu_in(PLJ110SCENE_INTERACT,u_new,sw,f_new,55,10000+t*50);
		uint32_t want_new = plj110sched_gpu_decide(&st,&in,NULL);
		uint32_t n_new = pick_opp78(want_new);
		idle_new = u_new?0:idle_new+1;
		if (!u_new && idle_new>=2) n_new=390000;
		ch_old += n_old!=f_old; ch_new += n_new!=f_new;
		f_old=n_old; f_new=n_new;
		if (t>=40) { /* skip warm-up */
			sum_old+=f_old; sum_new+=f_new;
			pwr_old+=(double)f_old*f_old; pwr_new+=(double)f_new*f_new;
			if (sw) {
				frames+=sw;
				/* total busy ms this tick; /frames below */
				fb_old += (double)dem858[t%8]*858000.0/f_old*0.5;
				fb_new += (double)dem858[t%8]*858000.0/f_new*0.5;
			}
		}
	}
	unsigned mean_old=(unsigned)(sum_old/200), mean_new=(unsigned)(sum_new/200);
	printf("gpu sim interact: commits old=%u new=%u mean_khz old=%u new=%u "
	    "pwr_proxy_ratio=%.3f frame_busy_ms old=%.2f new=%.2f\n",
	    ch_old,ch_new,mean_old,mean_new,pwr_new/pwr_old,
	    fb_old/frames, fb_new/frames);
	CHECK(ch_new*2<=ch_old,"v2 commits %u vs v1 %u",ch_new,ch_old);
	CHECK(mean_new<mean_old,"v2 mean clock %u vs v1 %u",mean_new,mean_old);
	CHECK(pwr_new<pwr_old*0.9,"v2 power proxy %.3f",pwr_new/pwr_old);
	/* Frame busy per presented frame stays inside the 8.33 ms
	 * 120 Hz budget (v1 bought extra margin at +90 commits and a
	 * higher mean clock; v2 spends that margin, bounded). */
	CHECK(fb_new/frames<=8.33,"frame busy new %.2f ms",fb_new/frames);
	CHECK(fb_new<=fb_old*1.25,"frame busy new %.1f old %.1f",fb_new,fb_old);

	/* Sustained blur-like load (util 55% at 858, 40 fps, ~13.8 ms
	 * busy/frame): v2 must still leave the floor and cut frame
	 * time, settling instead of flapping. */
	{
		struct plj110sched_gpu_state bs; uint32_t bf=858000;
		unsigned bch=0;
		memset(&bs,0,sizeof(bs));
		for (int t=0;t<60;t++) {
			unsigned bu=55*858000u/bf; if (bu>100)bu=100;
			struct plj110sched_gpu_input in=
			    gpu_in(PLJ110SCENE_INTERACT,bu,2,bf,55,20000+t*50);
			uint32_t nf=pick_opp78(plj110sched_gpu_decide(&bs,&in,NULL));
			bch+=nf!=bf; bf=nf;
		}
		printf("gpu sim blur: settle=%u kHz commits=%u frame_busy=%.2f ms\n",
		    bf,bch,55*858000.0/bf*0.5/2);
		CHECK(bf>=1014000,"blur leaves floor (%u)",bf);
		CHECK(bch<=6,"blur settles (%u commits)",bch);
		CHECK(55*858000.0/bf*0.5/2<12.0,"blur frame busy %.2f",
		    55*858000.0/bf*0.5/2);
	}
}

static void test_touch_poll(void)
{
	unsigned quiet = 0;
	for (unsigned i = 0; i < 32; i++) {
		CHECK(plj110_touch_poll_ms(&quiet, 1, 0, 0, 1, 0) == 8, "quiet grace %u", i);
	}
	for (unsigned code = 0; code <= 4; code += 2) {
		CHECK(plj110_touch_poll_ms(&quiet, 1, code, 0, 1, 0) == 16 && quiet == 32,
		    "bounded idle wait, code %u", code);
	}
	CHECK(plj110_touch_poll_ms(&quiet, 0, 0, 0, 1, 0) == 8 && !quiet, "lit resets");
	quiet = 32;
	CHECK(plj110_touch_poll_ms(&quiet, 1, 0x11, 0, 1, 0) == 8 && !quiet, "release resets");
	quiet = 32;
	CHECK(plj110_touch_poll_ms(&quiet, 1, 0, 0, 1, 1) == 8 && !quiet, "recovery resets");
	quiet = 32;
	CHECK(plj110_touch_poll_ms(&quiet, 1, 1, 0, 1, 0) == 8 && !quiet, "other reply resets");
	for (int dark = 0; dark <= 1; dark++) {
		for (int fast = 0; fast <= 1; fast++) {
			quiet = 32;
			CHECK(plj110_touch_poll_ms(&quiet, dark, 0, 2, fast, 0) == (fast ? 4u : 8u)
			    && !quiet, "held slot overrides idle reply");
			CHECK(plj110_touch_poll_ms(&quiet, dark, 0x11, 1, fast, 0) == (fast ? 4u : 8u),
			    "first contact");
		}
	}

	/* Same synthetic 10 s window, 1 ms per read. Not device wakeups or energy. */
	unsigned counts[3] = {};
	for (unsigned mode = 0; mode < 3; mode++) {
		quiet = 0;
		for (unsigned ms = 0; ms < 10000; ) {
			unsigned wait = mode == 0 ? 8 : plj110_touch_poll_ms(&quiet, mode == 2, 0, 0, 0, 0);
			counts[mode]++;
			ms += 1 + wait;
		}
	}
	printf("synthetic 10s touch polls (1ms/read): old=%u lit=%u dark=%u\n",
	    counts[0], counts[1], counts[2]);
	CHECK(counts[0] == 1112 && counts[1] == counts[0] && counts[2] == 604, "idle poll counts");
}

static void test_v3_period(void){CHECK(plj110sched_gov_period_ms(PLJ110SCENE_IDLE,1,0,0,1)==1000,"dark");CHECK(plj110sched_gov_period_ms(PLJ110SCENE_LIGHT,0,0,0,1)==200,"light");CHECK(plj110sched_gov_period_ms(PLJ110SCENE_INTERACT,0,50,50,0)==50,"interact");}
int main(void)
{
	test_opp_helpers();
	test_thermal_cap(); test_v3_period();
	test_scene();
	test_domain_ramp();
	test_domain_floors();
	test_domain_thermal();
	test_domain_down_rules();
	test_domain_peak_decay();
	test_gpu_target();
	test_gpu_band();
	test_gpu_v2();
	test_gpu_v2_sim();
	test_touch_poll();
	printf("sched policy harness: %d checks, %d failures\n", checks, failures);
	printf("RESULT %s\n", failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}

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
	test_touch_poll();
	printf("sched policy harness: %d checks, %d failures\n", checks, failures);
	printf("RESULT %s\n", failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}

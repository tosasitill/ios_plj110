/* Host harness for plj110/kernel/src/osfmk/arm64/plj110_lockup_policy.h: drives
 * synthetic timelines through the exact kernel decision functions. */
#include <stdio.h>
#include <string.h>
#include "plj110_lockup_policy.h"

static int checks, failures;
#define CHECK(cond, ...) do { ++checks; if (!(cond)) { ++failures; \
	printf("FAIL %s:%d: ", __func__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

static void
test_hard(void)
{
	CHECK(!plj110lk_hard_stale(5000, true, 0, 3000), "never-started CPU accused");
	CHECK(!plj110lk_hard_stale(5000, false, 1000, 3000), "offline CPU accused");
	CHECK(!plj110lk_hard_stale(3999, true, 1000, 3000), "below limit accused");
	CHECK(plj110lk_hard_stale(4000, true, 1000, 3000), "at limit not accused");
	CHECK(plj110lk_hard_stale(90000, true, 1000, 3000), "long stall not accused");
	/* A heartbeat written after `now` was sampled (another CPU raced ahead). */
	CHECK(!plj110lk_hard_stale(1000, true, 1500, 3000), "future heartbeat accused");
}

static void
test_streak(void)
{
	struct plj110lk_streak s;
	memset(&s, 0, sizeof(s));
	CHECK(plj110lk_streak_update(&s, 100, 0xa0, true, false, 7) == 0, "first sample starts a streak");
	CHECK(plj110lk_streak_update(&s, 600, 0xa0, true, false, 7) == 500, "same thread/dispatch continues");
	CHECK(plj110lk_streak_update(&s, 4100, 0xa0, true, false, 7) == 4000, "streak length");
	/* Any break restarts at the breaking sample. */
	CHECK(plj110lk_streak_update(&s, 4200, 0xa0, false, false, 7) == 0, "user sample restarts");
	CHECK(plj110lk_streak_update(&s, 4300, 0xa0, true, false, 7) == 0, "after user: fresh streak");
	CHECK(plj110lk_streak_update(&s, 5300, 0xa0, true, false, 7) == 1000, "fresh streak grows");
	CHECK(plj110lk_streak_update(&s, 5400, 0xa0, true, false, 8) == 0, "new dispatch restarts");
	CHECK(plj110lk_streak_update(&s, 5500, 0xb0, true, false, 8) == 0, "other thread restarts");
	CHECK(plj110lk_streak_update(&s, 5600, 0xb0, true, true, 8) == 0, "idle restarts");
	CHECK(s.thread == 0, "idle is not tracked as a thread");
	CHECK(plj110lk_streak_update(&s, 5700, 0xb0, true, true, 8) == 0, "idle never accumulates");
	CHECK(plj110lk_streak_update(&s, 9700, 0xb0, true, true, 8) == 0, "long idle never accumulates");
	CHECK(plj110lk_streak_update(&s, 9800, 0, true, false, 8) == 0, "null thread never accumulates");
}

static void
test_usb(void)
{
	CHECK(!plj110lk_usb_stalled(50000, 0, 3000), "unstarted worker accused");
	CHECK(!plj110lk_usb_stalled(3500, 1000, 3000), "fresh beat accused");
	CHECK(plj110lk_usb_stalled(4000, 1000, 3000), "stale beat not accused");
	CHECK(!plj110lk_usb_stalled(900, 1000, 3000), "future beat accused");
}

static void
test_pacing(void)
{
	uint64_t last = 0;
	CHECK(!plj110lk_report_due(&last, false, 100, 5000), "no condition, no report");
	CHECK(plj110lk_report_due(&last, true, 200, 5000), "first occurrence reports");
	CHECK(!plj110lk_report_due(&last, true, 700, 5000), "persisting: paced");
	CHECK(!plj110lk_report_due(&last, true, 5199, 5000), "persisting: still paced");
	CHECK(plj110lk_report_due(&last, true, 5200, 5000), "persisting: repeat interval");
	CHECK(!plj110lk_report_due(&last, false, 5300, 5000), "clear ends episode");
	CHECK(last == 0, "episode state cleared");
	CHECK(plj110lk_report_due(&last, true, 5400, 5000), "new episode reports at once");
	last = 0;
	CHECK(plj110lk_report_due(&last, true, 0, 5000) && last != 0, "time zero still marks the episode");
}

static void
test_frames(void)
{
	const uint64_t lo = 0x1000, hi = 0x5000;
	CHECK(plj110lk_frame_ok(0x1000, 0, lo, hi), "stack base frame");
	CHECK(plj110lk_frame_ok(0x4ff0, 0x1000, lo, hi), "last pair that fits");
	CHECK(!plj110lk_frame_ok(0x5000, 0x1000, lo, hi), "pair past the top");
	CHECK(!plj110lk_frame_ok(0x0ff0, 0, lo, hi), "below the stack");
	CHECK(!plj110lk_frame_ok(0x2008, 0x1000, lo, hi), "misaligned");
	CHECK(!plj110lk_frame_ok(0x2000, 0x2000, lo, hi), "non-increasing (loop)");
	CHECK(!plj110lk_frame_ok(0x1800, 0x2000, lo, hi), "downward");
	CHECK(!plj110lk_frame_ok(0, 0, lo, hi), "null fp");
	CHECK(!plj110lk_frame_ok(0x10, 0, 0, 8), "stack smaller than a pair");
}

int
main(void)
{
	test_hard();
	test_streak();
	test_usb();
	test_pacing();
	test_frames();
	printf("checks=%d failures=%d\n", checks, failures);
	printf("RESULT %s\n", failures ? "FAIL" : "PASS");
	return failures ? 1 : 0;
}

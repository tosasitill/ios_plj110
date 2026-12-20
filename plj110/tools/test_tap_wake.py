"""Host checks for tap-to-wake admission and dark poll period."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / 'plj110/kernel/src/bsd/dev'

HARNESS = r"""
#include <stdio.h>
#include "plj110_touch_wake.h"
#include "plj110_touch_poll.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d %s\n", __LINE__, #c); return 1; } } while (0)
int main(void) {
    plj110_tap_wake_t s = {0, 0};
    /* Finger already down when the screen goes dark: no wake. */
    CHECK(plj110_tap_wake_step(&s, 1, 1) == 0);
    CHECK(plj110_tap_wake_step(&s, 1, 1) == 0);
    /* Release while dark arms; next tap fires exactly once. */
    CHECK(plj110_tap_wake_step(&s, 1, 0) == 0);
    CHECK(plj110_tap_wake_step(&s, 1, 2) == 1);
    CHECK(plj110_tap_wake_step(&s, 1, 2) == 0);
    /* Wake finger stays consumed after the panel lights. */
    CHECK(plj110_tap_wake_consumed(&s, 2));
    CHECK(plj110_tap_wake_step(&s, 0, 2) == 0);
    CHECK(plj110_tap_wake_consumed(&s, 2));
    /* Release clears consumption; lit touches never fire. */
    CHECK(plj110_tap_wake_step(&s, 0, 0) == 0);
    CHECK(!plj110_tap_wake_consumed(&s, 1));
    CHECK(plj110_tap_wake_step(&s, 0, 1) == 0);
    /* A later dark tap fires again. */
    CHECK(plj110_tap_wake_step(&s, 1, 0) == 0);
    CHECK(plj110_tap_wake_step(&s, 1, 1) == 1);

    unsigned quiet = 0;
    for (int i = 0; i < 32; i++)
        CHECK(plj110_touch_poll_ms(&quiet, 1, 0, 0, 0, 0) == 4);
    CHECK(plj110_touch_poll_ms(&quiet, 1, 0, 0, 0, 0) == 32);
    CHECK(plj110_touch_poll_ms(&quiet, 0, 0, 0, 0, 0) == 4);
    CHECK(quiet == 0);
    CHECK(plj110_touch_poll_ms(&quiet, 1, 0x11, 1, 1, 0) == 2);
    CHECK(plj110_touch_poll_ms(&quiet, 1, 0x11, 1, 0, 0) == 4);
    puts("PASS tap_wake");
    return 0;
}
"""


class TapWakeTests(unittest.TestCase):
    def test_state_and_poll(self):
        with tempfile.TemporaryDirectory(prefix='plj110-tap-wake-') as td:
            src = Path(td) / 'harness.c'
            src.write_text(HARNESS)
            exe = Path(td) / 'harness'
            cc = os.environ.get('CC', 'clang')
            build = subprocess.run(
                [cc, '-std=c11', '-Wall', '-Wextra', '-Werror',
                 '-I', str(DEV), str(src), '-o', str(exe)],
                capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertIn('PASS tap_wake', run.stdout)

    def test_driver_wiring(self):
        # The driver lives in plj110_touch_ext.c; plj110_touch.c does not
        # exist, which is why this test could never pass as written.
        text = (DEV / 'plj110_touch_ext.c').read_text()
        self.assertIn('#include "plj110_touch_wake.h"', text)
        self.assertIn('plj110_hid_key(0,1);delay(40000);plj110_hid_key(0,0);', text)
        # Native-feel stack wired in: ATTN early wake, restart. SPI runs
        # at 406250Hz on purpose: at 6.5MHz the S3910 startup header
        # reads back wrong on PLJ110 (see spi_prepare comment).
        self.assertIn('clock=406250Hz', text)
        self.assertIn('const uint32_t cfg2=0x001f001f;', text)
        self.assertIn('wr(0x28,cfg2)', text)
        self.assertIn('clock_interval_to_deadline(250,NSEC_PER_USEC,&slice)', text)
        self.assertIn('worker exited; restarting in %u ms', text)
        self.assertIn('previous=%03x HID dispatched\\n",reports,mask,previous', text)
        self.assertIn('tap-to-wake contacts=%03x', text)


if __name__ == '__main__':
    unittest.main()

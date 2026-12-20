"""Host checks for the GPS shim qualify failure-reason channel.

The shim USB log is truncated before the GPS lines, so a refused layout
must reach the kernel as {version=1, flags=0, reserved=PLJ110_GPS_FAIL_*}
in the ADT placeholder and surface in the kernel init log. Ready must
stay 0 until a real CONNV2 provider registers; nothing here may turn a
failure record into a layout grant.
"""
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / 'plj110/kernel/src/bsd/dev'
SHIM = ROOT / 'plj110/shim/gps_handoff.c'

HARNESS = r"""
#include <stdio.h>
#include "plj110_gps_handoff.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d %s\n", __LINE__, #c); return 1; } } while (0)
int main(void) {
    /* Untouched mkadt placeholder: shim walk failed or never ran. */
    CHECK(plj110_gps_fail_reason(0, 0, 0) == PLJ110_GPS_FAIL_PLACEHOLDER);
    CHECK(plj110_gps_fail_reason(2, 0, 5) == PLJ110_GPS_FAIL_PLACEHOLDER);
    /* Shim-recorded refusals pass through verbatim. */
    CHECK(plj110_gps_fail_reason(1, 0, PLJ110_GPS_FAIL_COLLECT) == 1);
    CHECK(plj110_gps_fail_reason(1, 0, PLJ110_GPS_FAIL_IDENTITY) == 5);
    CHECK(plj110_gps_fail_reason(1, 0, PLJ110_GPS_FAIL_CCIF) == 11);
    /* Version 1 with no reason recorded is still a placeholder verdict. */
    CHECK(plj110_gps_fail_reason(1, 0, 0) == PLJ110_GPS_FAIL_PLACEHOLDER);
    /* Qualified layout: no failure; reserved must be 0, and a nonzero
     * reserved beside LAYOUT_VERIFIED stays visible (kernel rejects). */
    CHECK(plj110_gps_fail_reason(1, PLJ110_GPS_LAYOUT_VERIFIED, 0)
          == PLJ110_GPS_FAIL_NONE);
    CHECK(plj110_gps_fail_reason(1, PLJ110_GPS_LAYOUT_VERIFIED, 5) == 5);
    CHECK(sizeof(struct plj110_gps_handoff) == PLJ110_GPS_HANDOFF_BYTES);
    puts("PASS gps_handoff_reason");
    return 0;
}
"""


class GpsHandoffReasonTests(unittest.TestCase):
    def test_fail_reason_classification(self):
        with tempfile.TemporaryDirectory(prefix='plj110-gps-reason-') as td:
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
            self.assertIn('PASS gps_handoff_reason', run.stdout)

    def test_codes_are_unique_and_complete(self):
        header = (DEV / 'plj110_gps_handoff.h').read_text()
        codes = dict(re.findall(
            r'#define (PLJ110_GPS_FAIL_\w+)\s+(\d+)u', header))
        self.assertEqual(sorted(int(v) for v in codes.values()),
                         list(range(12)))

    def test_shim_records_every_refusal(self):
        shim = SHIM.read_text()
        for code in ('COLLECT', 'CELLS', 'RANGES', 'IDENTITY', 'REGION',
                     'RESERVE', 'OFFSETS', 'LEGACY', 'HIF', 'CCIF'):
            self.assertIn(f'PLJ110_GPS_FAIL_{code}', shim)
        # Failure record: version 1, flags stay 0, reason in reserved.
        self.assertIn('fail.version=1;fail.reserved=gps_fail_reason;', shim)
        self.assertNotIn('fail.flags', shim)

    def test_kernel_logs_reason_and_never_fakes_ready(self):
        gps = (DEV / 'plj110_gps.c').read_text()
        self.assertIn('shim qualify failed reason=%u', gps)
        self.assertIn('consys HIF layout qualified flags=%x', gps)
        self.assertIn('plj110_gps_fail_reason(h.version, h.flags,', gps)
        # layout_valid still requires the full field check incl. reserved.
        self.assertIn('h.reserved ||', gps)
        # ready is set only by backend registration, never by init/layout.
        self.assertEqual(gps.count('st.ready = 1'), 1)


if __name__ == '__main__':
    unittest.main()

"""Host checks: com.apple.gpsd is disabled by default, mirrored in 0004.

gpsd drives the Apple GNSS ASIC over SPI and asserts in
CommSpi::createIoPlugin (GnssHalCommSpi.cpp:128,
"#spi,fail,IOServiceGetMatchingService") when no IOKit service named
"gnss" exists; launchd KeepAlive then respawns it into a sig6 loop
(r2194: 13 crashes in ~136 s, all pc in __assert_rtn called from
createIoPlugin+0x698, lr CommSpi::open+252). PLJ110 has no such ASIC;
the MT6993 receiver sits behind locationd QMI PDS. The job must stay
disabled unless plj110_gpsd=1, in both kern_exec.c and its 0004 patch
mirror (prepare regenerates from the patch; a workspace-only edit is
silently lost, as the Sileo libs were).
"""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KERN = ROOT / "plj110/kernel/src/bsd/kern/kern_exec.c"
PATCH = ROOT / "plj110/xnu/ios27/0004-plj110.patch"

NEEDLES = [
    "static const char gpsd[] = \"com.apple.gpsd\";",
    "gpsd_flag = plj110_arg(\"plj110_gpsd\", 0) != 1;",
    "if (jobs[0] == 0 && !lite_flag && !fp_flag && !gpsd_flag) {",
    "for (int s = 0; s < 4; s++) {",
    "s == 2 ? (gpsd_flag ? gpsd : NULL) : jobs;",
]


class GpsdDisabledJobTests(unittest.TestCase):
    def test_kern_exec_disables_gpsd_by_default(self):
        src = KERN.read_text()
        for needle in NEEDLES:
            self.assertIn(needle, src)
        # locationd itself must not be in the default-disabled set:
        # it owns the QMI PDS path to the real MT6993 receiver.
        self.assertNotIn("static const char gpsd[] = \"com.apple.locationd\"",
                         src)

    def test_0004_patch_mirrors_kern_exec(self):
        patch = PATCH.read_text()
        for needle in NEEDLES:
            self.assertTrue(any(needle in line and line.startswith("+")
                                for line in patch.splitlines()), needle)

    def test_0004_kern_exec_hunk_counts(self):
        # Every hunk in the kern_exec.c section must declare counts that
        # match its body, or prepare fails to apply the patch.
        lines = PATCH.read_text().splitlines()
        start = next(i for i, l in enumerate(lines)
                     if l.startswith("diff --git a/bsd/kern/kern_exec.c"))
        end = next(i for i in range(start + 1, len(lines))
                   if lines[i].startswith("diff --git "))
        i = start
        checked = 0
        while i < end:
            m = re.match(r"@@ -(\d+),(\d+) \+(\d+),(\d+) @@", lines[i])
            if not m:
                i += 1
                continue
            old_n, new_n = int(m.group(2)), int(m.group(4))
            body = []
            j = i + 1
            while j < end and not lines[j].startswith("@@ "):
                body.append(lines[j])
                j += 1
            got_old = sum(1 for l in body if l.startswith((" ", "-")))
            got_new = sum(1 for l in body if l.startswith((" ", "+")))
            self.assertEqual((got_old, got_new), (old_n, new_n),
                             f"hunk at patch line {i + 1}: {lines[i]}")
            checked += 1
            i = j
        self.assertGreaterEqual(checked, 5)


if __name__ == "__main__":
    unittest.main()

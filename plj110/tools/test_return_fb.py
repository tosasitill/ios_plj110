"""Host checks for return-to-fastboot TOPRGU handling.

The direct-reset path lives in the 0052 patch while the tree keys.c
carries the orderly path; both must clear NONRST_REG1 (+0x20, the
camera/haptic breadcrumb) before writing the reboot-mode magic, log
the full TOPRGU window, and honour the plj110_fbtest=1 A/B switch.
This test pins the two copies together so they cannot drift.
"""
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEV = ROOT / 'plj110/kernel/src/bsd/dev'
KEYS = DEV / 'plj110_keys.c'
PATCH = (ROOT / 'plj110/xnu/ios27'
         / '0052-plj110-bga-layer-and-early-fastboot.patch')


def extract_function(text, name):
    match = re.search(
        r'(static (?:uint32_t|void) ' + name + r'\([^)]*\)\n\{.*?\n\})',
        text, re.S)
    assert match, name
    return match.group(1)


class ReturnFbTests(unittest.TestCase):
    def test_reboot_mode_value(self):
        keys = KEYS.read_text()
        fn = extract_function(keys, 'reboot_mode_value')
        harness = (
            '#include <stdio.h>\n#include <stdint.h>\n'
            '#define PLJ110_BOOTLOADER_MAGIC 3u\n' + fn + r'''
int main(void) {
    const uint32_t cases[] = {0, 0xffffffffu, 0x40002000u, 0xc5a50003u,
                              0x60002003u, 0x00000800u};
    for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        uint32_t v = reboot_mode_value(cases[i]);
        if ((v & 0xfu) != 3u) return 1;          /* BOOT_BOOTLOADER */
        if (v & (1u << 11)) return 2;            /* reboot flag clear */
        if ((v >> 29) != 3u) return 3;           /* stage KERNEL */
        uint32_t keep = ~(0xfu | (1u << 11) | (7u << 29));
        if ((v & keep) != (cases[i] & keep)) return 4;
    }
    if (reboot_mode_value(0x40002000u) != 0x60002003u) return 5;
    puts("PASS return_fb_value");
    return 0;
}
''')
        with tempfile.TemporaryDirectory(prefix='plj110-return-fb-') as td:
            src = Path(td) / 'harness.c'
            src.write_text(harness)
            exe = Path(td) / 'harness'
            cc = os.environ.get('CC', 'clang')
            build = subprocess.run(
                [cc, '-std=c11', '-Wall', '-Wextra', '-Werror',
                 str(src), '-o', str(exe)],
                capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertIn('PASS return_fb_value', run.stdout)

    def test_clear_helper_in_tree(self):
        keys = KEYS.read_text()
        self.assertIn('#define PLJ110_WATCHDOG_NONRST1_OFF 0x20u', keys)
        self.assertIn('static void reboot_clear_nonrst1(void)', keys)
        self.assertIn('plj110_arg("plj110_fbtest", 0) == 1', keys)
        self.assertIn(
            'TOPRGU +0x00=%08x +0x0c=%08x +0x20=%08x%s +0x24=%08x', keys)
        # Orderly path (tree) clears before writing the magic: the call
        # in reboot_halt_restart precedes its reboot_mode_write.
        halt = keys[keys.index('static int reboot_halt_restart'):]
        self.assertLess(halt.index('reboot_clear_nonrst1();'),
                        halt.index('reboot_mode_write(wanted);'))

    def test_direct_path_in_patch_matches_tree(self):
        patch = PATCH.read_text()
        keys = KEYS.read_text()
        # Both direct-path writes (armed early write, worker) clear first.
        self.assertEqual(patch.count('+ reboot_clear_nonrst1();'), 1)
        self.assertEqual(patch.count('+  reboot_clear_nonrst1();'), 1)
        worker = patch[patch.index('direct path: sync'):]
        self.assertLess(worker.index('+ reboot_clear_nonrst1();'),
                        worker.index('+ reboot_mode_write(wanted);'))
        armed = patch[patch.index('early mode write') - 600:]
        self.assertLess(armed.index('+  reboot_clear_nonrst1();'),
                        armed.index('+  reboot_mode_write('
                                    'reboot_mode_value(now));'))
        # Magic/PSCI contract identical in tree and patch copies.
        for token in ('0x84000009u', 'reboot_mode_value'):
            self.assertIn(token, keys)
            self.assertIn(token, patch)
        # No SWRST-first regression: watchdog stays the fallback only.
        self.assertIn('PSCI SYSTEM_RESET returned; watchdog fallback',
                      patch)


if __name__ == '__main__':
    unittest.main()

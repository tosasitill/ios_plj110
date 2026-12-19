#!/usr/bin/env python3
"""Offline regression: 0086 background-app inactive floor stays wired.

The patch only takes effect if plj110-boot.sh lists it after 0059 (whose
context it anchors on), and the src reference copy must carry the same
policy so the two never drift apart silently again.
"""
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]


class BgAppFloorTests(unittest.TestCase):
    def test_patch_policy(self):
        patch = (HERE / '0086-plj110-bg-app-inactive-floor.patch').read_text()
        self.assertIn('isApp(p)', patch)
        self.assertIn('int mb = 384;', patch)
        self.assertIn('"plj110_bg_app_mb"', patch)
        self.assertIn('pressure policy unchanged', patch)

    def test_boot_chain_order(self):
        boot = (ROOT / 'plj110/build/plj110-boot.sh').read_text()
        self.assertLess(boot.index('0059-plj110-icon-budget'),
                        boot.index('0086-plj110-bg-app-inactive-floor'))

    def test_src_mirror(self):
        src = (ROOT / 'plj110/kernel/src/bsd/kern/kern_memorystatus.c').read_text()
        self.assertIn('0086-plj110-bg-app-inactive-floor.patch', src)
        self.assertIn('isApp(p)', src)
        self.assertIn('"plj110_bg_app_mb"', src)


if __name__ == '__main__':
    unittest.main()

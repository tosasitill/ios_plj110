#!/usr/bin/env python3
"""Offline: exercise the actual iOS 27 display patches, ADT and C++ presenter."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
X9 = HERE.parent
PATCHES = X9 / 'xnu/ios27'
ARM = Path('iokit/Kernel/arm')
PE = Path('pexpert/arm/pe_serial.c')
sys.path.insert(0, str(X9 / 'tools'))
import mkadt
from shared import adt
from x9_boot_defaults import board_defaults


def child(tree, name):
    return next(n for n in tree.children if n.name == name)


def apply_display(root, number):
    patch, = PATCHES.glob(number + '-*.patch')
    subprocess.run(['git', '-C', root, 'apply', '--include=iokit/Kernel/arm/*',
                    '--include=' + str(PE), patch], check=True)


class D93Tests(unittest.TestCase):
    def test_reject_mismatch(self):
        self.assertEqual(mkadt.d93_display(b''), (False, False))
        with self.assertRaises(ValueError):
            mkadt.d93_display(b'X9 DISPLAY FILL: D93 1206x2622\0X9 DISPLAY FILL: D93 1254x2760')
        with self.assertRaises(ValueError):
            mkadt.d93_display(b'X9 DISPLAY FILL: D93 1256x2760')
        with self.assertRaises(ValueError):
            mkadt.build(d93_native=True)
        with self.assertRaises(ValueError):
            mkadt.build(d93=True, d93_native=True, fill=False)

    def profile(self, root, native, size):
        fb = (root / ARM / 'SweetFramebuffer.cpp').read_bytes()
        d93, point = mkadt.d93_display(fb)
        self.assertEqual((d93, point), (True, native))
        self.assertEqual(board_defaults(root / PE)['x9_fill_layout'], int(native))
        geometry = (root / ARM / 'X9DisplayGeometry.h').read_text()
        dims = re.findall(r'#define X9_CANVAS_[WH] (\d+)u', geometry)
        self.assertEqual(tuple(map(int, dims)), size)
        blob = adt.serialize(mkadt.build(seed=bytes(256), d93=d93, d93_native=point))
        tree, end = adt.parse(blob)
        self.assertEqual(end, len(blob))
        self.assertEqual(child(tree, 'chosen').prop('display-scale'), mkadt.u32(3))
        self.assertEqual(child(tree, 'product').prop('artwork-device-subtype'), mkadt.u32(2622))
        disp = child(child(tree, 'arm-io'), 'disp0')
        self.assertEqual(disp.prop('canvas-width'), mkadt.u32(size[0]))
        self.assertEqual(disp.prop('canvas-height'), mkadt.u32(size[1]))
        # Remove exactly the two allowed differences, then compare every byte.
        disp.props = [(k, f, bytes(4) if k in ('canvas-width', 'canvas-height') else v)
                      for k, f, v in disp.props]
        return adt.serialize(tree)

    def test_patch_and_present(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'kernel/src'
            # 0004 supplies the same board display defaults as the checked-in PE.
            for rel in (PE, ARM / 'SweetFramebuffer.cpp', ARM / 'X9DisplayGeometry.h',
                        ARM / 'X9DisplayBackend.inc'):
                (src / rel).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(X9 / 'kernel/src' / rel, src / rel)
            subprocess.run(['git', '-C', src, 'init', '-q'], check=True)
            for number in ('0046', '0049', '0052'):
                apply_display(src, number)
            old = self.profile(src, False, (1206, 2622))
            apply_display(src, '0070')
            self.assertEqual(old, self.profile(src, True, (1254, 2760)))

            # Relative includes in test_fill.cpp must see the patched copy, not
            # the iOS 16 overlay. Test every panel pixel and both HID axes.
            test = Path(tmp) / 'display/test_fill.cpp'
            test.parent.mkdir()
            shutil.copyfile(HERE / 'test_fill.cpp', test)
            exe = Path(tmp) / 'fill'
            flags = shlex.split(os.environ.get('CXXFLAGS', ''))
            subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++11', '-O2',
                            '-Wall', '-Wextra', '-Werror', *flags, test, '-o', exe], check=True)
            subprocess.run([exe], check=True)


if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
"""Offline fill candidate: logical ADT/API invariants and real kernel helpers."""
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ARM = HERE.parent / 'kernel/src/iokit/Kernel/arm'
sys.path.insert(0, str(HERE.parent / 'tools'))
import mkadt
import plj110_boot_defaults


class FillTests(unittest.TestCase):
    def test_shared_geometry_matches_adt(self):
        text = (ARM / 'PLJ110DisplayGeometry.h').read_text()
        macros = dict((k, int(v)) for k, v in re.findall(r'#define (PLJ110_(?:PANEL|CANVAS|D22_CANVAS)_[WH]) (\d+)u', text))
        self.assertEqual((macros['PLJ110_CANVAS_W'], macros['PLJ110_CANVAS_H']), (mkadt.CANVAS_W, mkadt.CANVAS_H))
        self.assertEqual((macros['PLJ110_D22_CANVAS_W'], macros['PLJ110_D22_CANVAS_H']), (mkadt.D22_CANVAS_W, mkadt.D22_CANVAS_H))
        self.assertEqual((macros['PLJ110_PANEL_W'], macros['PLJ110_PANEL_H']), (mkadt.FB_W, mkadt.FB_H))
        self.assertEqual((mkadt.CANVAS_W / 3, mkadt.CANVAS_H / 3), (418, 920))
        for fill, expected in [(True, (1254, 2760)), (False, (1125, 2436))]:
            with self.subTest(fill=fill):
                tree = mkadt.build(fill=fill, seed=bytes(64))
                io = next(node for node in tree.children if node.name == 'arm-io')
                display = next(node for node in io.children if node.name == 'disp0')
                canvas = tuple(struct.unpack('<I', display.prop(key))[0]
                               for key in ('canvas-width', 'canvas-height'))
                self.assertEqual(canvas, expected)
        # This switch is deliberately not part of the ADT/MG identity.
        self.assertNotIn('plj110_fill', (HERE.parent / 'tools/product_identity.py').read_text())

    def test_default_on_and_independent_ui(self):
        self.assertEqual(plj110_boot_defaults.value([], 'plj110_fill'), 1)
        self.assertEqual(plj110_boot_defaults.value([], 'plj110_fill_layout'), 1)
        self.assertEqual(plj110_boot_defaults.value(['plj110_fill=1'], 'plj110_fill'), 1)
        self.assertEqual(plj110_boot_defaults.value(['plj110_fill=0'], 'plj110_fill'), 0)
        self.assertEqual(plj110_boot_defaults.value(['plj110_fill_layout=0'], 'plj110_fill_layout'), 0)
        self.assertEqual(plj110_boot_defaults.value(['plj110_fill=0', 'plj110_fill=1'], 'plj110_fill'), 0)
        self.assertEqual(plj110_boot_defaults.value(['plj110_fill=0'], 'plj110_ui'), 1)
        self.assertEqual(plj110_boot_defaults.value(['plj110_ui=0'], 'plj110_fill'), 1)
        self.assertEqual(plj110_boot_defaults.value(['plj110_fill=1', 'plj110_ui=0'], 'plj110_ui'), 0)

    def test_runtime_layout_wiring(self):
        framebuffer = (ARM / 'PLJ110Framebuffer.cpp').read_text()
        hid = (ARM / 'hid/PLJ110HID.cpp').read_text()
        self.assertIn('debug.plj110_fill_layout', framebuffer)
        self.assertIn('sysctl_plj110_fill_fused', framebuffer)
        self.assertIn('plj110_center_present(panel, fRowBytes, canvas, fRowBytes, center_fused)', framebuffer)
        self.assertIn('plj110_fill_expand_runs(panel, fRowBytes, canvas, fRowBytes', framebuffer)
        self.assertIn('plj110_center_normalized(x, PLJ110_FILL_CENTER_X, PLJ110_CANVAS_W)', hid)
        self.assertIn('plj110_fill_layout_get() == PLJ110_FILL_LAYOUT_CENTER', hid)

    def test_real_cpp_helpers(self):
        compiler = os.environ.get('CXX', shutil.which('c++'))
        self.assertTrue(compiler, 'host C++ compiler required')
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / 'test_fill'
            flags = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] if os.environ.get('PLJ110_TEST_SANITIZE') == '1' else []
            subprocess.run([compiler, '-std=c++11', '-O2', '-Wall', '-Wextra', '-Werror',
                            *shlex.split(os.environ.get('CXXFLAGS', '')), *flags,
                            str(HERE / 'test_fill.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    unittest.main()

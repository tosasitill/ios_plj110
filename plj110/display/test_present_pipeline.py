#!/usr/bin/env python3
"""Offline regression: parallel present copy bands, fence notice quantum,
edge columns from source, and the kernel wiring that uses them.

Baseline (r2194 USB log): copy_avg 1.3-1.6 ms serial on the display
workloop, fence wait_us 2-7 ms in the 250/500 us notice bands,
present latency avg 5-10 ms. These tests pin the pure scheduling/copy
helpers and the source-level contracts (fallback discharges the claimed
acquire, helpers drain WC before signalling, submit stays after the
barrier); device numbers come from the copy-par / cadence log lines.
"""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ARM = HERE.parent / 'kernel/src/iokit/Kernel/arm'
OUT = HERE.parent / 'out'


class PresentPipelineTests(unittest.TestCase):
    def test_real_cpp_helpers(self):
        compiler = os.environ.get('CXX', shutil.which('c++'))
        self.assertTrue(compiler, 'host C++ compiler required')
        OUT.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='present-pipeline-', dir=OUT) as tmp:
            source = Path(tmp) / 'test.cpp'
            binary = Path(tmp) / 'test_present_pipeline'
            source.write_text(r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include "PLJ110DisplayCadence.h"
#include "PLJ110DisplayGeometry.h"

// Old fence grading, for the notice-delay comparison.
static uint32_t old_quantum(uint32_t n) {
    if (n < 14) return 100;
    if (n < 26) return 250;
    if (n < 34) return 500;
    return 1000;
}
// Mean notice delay (us) for a job finishing uniformly inside the
// quantum that contains wait_us, spin phase excluded from both.
static double mean_notice(uint32_t wait_us, bool old) {
    uint32_t t = 64;  // 4 x 16 us spin
    for (uint32_t n = 0;; n++) {
        uint32_t q = old ? old_quantum(n)
                         : plj110_fence_notice_quantum_us(n);
        if (wait_us < t + q) return q / 2.0;
        t += q;
    }
}

int main(void) {
    // Band partition: disjoint, ordered, covers every row exactly once.
    const uint32_t row_cases[] = {0, 1, 3, 4, 5, 511, 512, 2760, 2761};
    for (uint32_t rows : row_cases) {
        for (uint32_t bands = 1; bands <= 8; bands++) {
            uint32_t expect = 0;
            for (uint32_t i = 0; i < bands; i++) {
                uint32_t b = 0, e = 0;
                plj110_present_copy_band(rows, bands, i, &b, &e);
                assert(b == expect && e >= b && e <= rows);
                expect = e;
            }
            assert(expect == rows);
        }
    }
    // Steady-state geometry: 2760 rows over 4 bands is 690 each.
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t b = 0, e = 0;
        plj110_present_copy_band(2760, 4, i, &b, &e);
        assert(b == i * 690 && e == b + 690);
    }
    uint32_t b = 9, e = 9;
    plj110_present_copy_band(2760, 0, 0, &b, &e);
    assert(b == 0 && e == 0);
    plj110_present_copy_band(2760, 4, 4, &b, &e);
    assert(b == 0 && e == 0);

    // Fence quantum schedule boundaries.
    assert(plj110_fence_notice_quantum_us(0) == 100);
    assert(plj110_fence_notice_quantum_us(43) == 100);
    assert(plj110_fence_notice_quantum_us(44) == 250);
    assert(plj110_fence_notice_quantum_us(65) == 250);
    assert(plj110_fence_notice_quantum_us(66) == 500);
    assert(plj110_fence_notice_quantum_us(73) == 500);
    assert(plj110_fence_notice_quantum_us(74) == 1000);
    // Frame-band waits notice sooner than the old grading; long waits
    // are never worse.
    for (uint32_t wait = 1000; wait <= 20000; wait += 250) {
        assert(mean_notice(wait, false) <= mean_notice(wait, true));
    }
    assert(mean_notice(3000, false) == 50);    // was 125
    assert(mean_notice(6600, false) == 125);   // was 250
    assert(mean_notice(12000, false) == 250);  // was 500

    // Edge columns come from the source, interior/padding untouched,
    // and banded calls compose to the whole-frame result.
    const uint32_t src_stride = 5120, dst_stride = 5120;
    static uint8_t src[5120 * PLJ110_CANVAS_H];
    static uint8_t dst[5120 * PLJ110_PANEL_H];
    static uint8_t dst_banded[5120 * PLJ110_PANEL_H];
    memset(src, 0x11, sizeof(src));
    memset(dst, 0x22, sizeof(dst));
    memcpy(dst_banded, dst, sizeof(dst));
    for (uint32_t y = 0; y < PLJ110_CANVAS_H; y++) {
        uint32_t first = 0xff000000u | y, last = 0xff800000u | y;
        memcpy(&src[(size_t)y * src_stride], &first, 4);
        memcpy(&src[(size_t)y * src_stride + (PLJ110_CANVAS_W - 1) * 4],
               &last, 4);
    }
    plj110_center_edges_from_source(dst, dst_stride, src,
                                    src_stride, 0, PLJ110_CANVAS_H);
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t y0 = 0, y1 = 0;
        plj110_present_copy_band(PLJ110_CANVAS_H, 4, i, &y0, &y1);
        plj110_center_edges_from_source(dst_banded, dst_stride,
                                        src, src_stride, y0, y1);
    }
    assert(memcmp(dst, dst_banded, sizeof(dst)) == 0);
    for (uint32_t y = 0; y < PLJ110_PANEL_H; y++) {
        uint32_t left = 0, right = 0;
        memcpy(&left, &dst[(size_t)y * dst_stride], 4);
        memcpy(&right, &dst[(size_t)y * dst_stride +
                            (PLJ110_PANEL_W - 1) * 4], 4);
        assert(left == (0xff000000u | y));
        assert(right == (0xff800000u | y));
        // Interior and row padding keep their sentinel.
        assert(dst[(size_t)y * dst_stride + 4] == 0x22);
        assert(dst[(size_t)y * dst_stride + PLJ110_PANEL_W * 4] == 0x22);
    }
    return 0;
}
''')
            flags = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] \
                if os.environ.get('PLJ110_TEST_SANITIZE') == '1' else []
            subprocess.run([compiler, '-std=c++11', '-O2', '-Wall', '-Wextra',
                            '-Werror', *shlex.split(os.environ.get('CXXFLAGS', '')),
                            *flags, '-I', str(ARM), str(source), '-o', str(binary)],
                           check=True)
            subprocess.run([str(binary)], check=True)

    def test_kernel_wiring(self):
        fb = (ARM / 'PLJ110Framebuffer.cpp').read_text()
        # Parallel path exists, is bounded to the fused steady state, and
        # the barrier completes before the LK submit in presentFill.
        self.assertIn('plj110_present_copy_parallel(panel, fRowBytes,', fb)
        self.assertIn('const bool want_parallel = PLJ110_CENTER_NATIVE && panel_content != nullptr && !sample_next &&', fb)
        self.assertIn('plj110_surface_cpu_acquire_claim(s, &acquire_va, &acquire_length)', fb)
        # Fallback discharges the claimed acquire before serial copy.
        self.assertIn('plj110_copy_fallbacks++;', fb)
        self.assertIn('plj110_surface_cpu_invalidate_range(acquire_va, acquire_length);', fb)
        # Helpers drain WC stores before signalling done; workloop waits
        # for every band before returning to presentFill's submit.
        helper = fb[fb.index('plj110_copy_helper(void *arg'):]
        helper = helper[:helper.index('plj110_copy_helpers_start')]
        self.assertLess(helper.index('dsb sy'), helper.index('++plj110_copy_done'))
        self.assertIn('while (plj110_copy_done < plj110_copy_bands - 1)', fb)
        # Edges from source, not WC readback, on fused paths.
        self.assertIn('plj110_center_edges_from_source(job.panel, job.panel_stride,', fb)
        self.assertIn('center_edges_done = true;', fb)
        # Per-window evidence line.
        self.assertIn('PLJ110 DISPLAY copy-par: frames=%llu fallbacks=%llu', fb)

    def test_fence_quantum_wiring(self):
        re_inc = (ARM / 'PLJ110RenderEngine.inc').read_text()
        csf = (ARM / 'PLJ110CSF.cpp').read_text()
        # Included at CSF top level, not inside its anonymous namespace.
        self.assertLess(csf.index('#include "PLJ110DisplayCadence.h"'),
                        csf.index('namespace {'))
        self.assertIn('plj110_fence_notice_quantum_us(n-render_fence_spin_limit)', re_inc)
        self.assertNotIn('sleep_us(500);return;', re_inc)

    def test_surface_acquire_split(self):
        surf = (ARM / 'PLJ110Surface.cpp').read_text()
        self.assertIn('plj110_surface_cpu_acquire_claim(PLJ110Surface *s', surf)
        self.assertIn('plj110_surface_cpu_invalidate_range(uintptr_t va, uint64_t length)', surf)
        # cpu_acquire keeps its old whole-surface semantics via the split.
        tail = surf[surf.index('plj110_surface_cpu_acquire(PLJ110Surface *s)'):]
        self.assertIn('plj110_surface_cpu_acquire_claim(s, &va, &length)', tail[:400])
        self.assertIn('plj110_surface_cpu_invalidate_range(va, length)', tail[:400])


if __name__ == '__main__':
    unittest.main()

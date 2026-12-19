#!/usr/bin/env python3
"""Offline regression for PLJ110 software display-cadence validation."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ARM = HERE.parent / 'kernel/src/iokit/Kernel/arm'
OUT = HERE.parent / 'out'


class CadenceTests(unittest.TestCase):
    def test_real_cpp_helpers(self):
        compiler = os.environ.get('CXX', shutil.which('c++'))
        self.assertTrue(compiler, 'host C++ compiler required')
        OUT.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='cadence-', dir=OUT) as tmp:
            source = Path(tmp) / 'test.cpp'
            binary = Path(tmp) / 'test_cadence'
            source.write_text(r'''
#include <cassert>
#include <cstdint>
#include "PLJ110DisplayCadence.h"

int main(void) {
    assert(plj110_display_cadence_supported(60));
    assert(plj110_display_cadence_supported(120));
    const uint32_t invalid[] = {0, 1, 59, 61, 90, 119, 121, UINT32_MAX};
    for (uint32_t hz : invalid) {
        assert(!plj110_display_cadence_supported(hz));
        assert(plj110_display_cadence_select(hz, true, 8333) == 0);
    }
    assert(plj110_display_cadence_select(60, true, 8333) == 60);
    assert(plj110_display_cadence_select(120, true, 16667) == 120);

    assert(plj110_display_cadence_select(60, false, 0) == 60);
    assert(plj110_display_cadence_select(60, false, 9099) == 120);
    assert(plj110_display_cadence_select(60, false, 9100) == 60);
    assert(plj110_display_cadence_select(60, false, 11111) == 60);
    assert(plj110_display_cadence_select(60, false, 16667) == 60);

    assert(plj110_display_cadence_period_ns(60) == 16666667ULL);
    assert(plj110_display_cadence_period_ns(120) == 8333333ULL);

    // QuartzCore 32.32 fixed-point frame period; read back as a signed int.
    assert(plj110_display_min_refresh_interval(60) == 71582788U);
    assert(plj110_display_min_refresh_interval(120) == 35791394U);
    assert(plj110_display_min_refresh_interval(120) <= (uint32_t)INT32_MAX);
    for (uint32_t hz : invalid) {
        assert(plj110_display_min_refresh_interval(hz) == 0);
    }
    return 0;
}
''')
            flags = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] \
                if os.environ.get('PLJ110_TEST_SANITIZE') == '1' else []
            subprocess.run([compiler, '-std=c++11', '-O2', '-Wall', '-Wextra', '-Werror',
                            *shlex.split(os.environ.get('CXXFLAGS', '')), *flags,
                            '-I', str(ARM), str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)

    def test_kernel_uses_validated_cadence(self):
        source = (ARM / 'PLJ110Framebuffer.cpp').read_text()
        self.assertIn('#include "PLJ110DisplayCadence.h"', source)
        self.assertIn('!plj110_display_cadence_supported((uint32_t)want)', source)
        self.assertIn('fTickHz = plj110_display_cadence_select(hz, hz_explicit, after)', source)
        self.assertNotIn('fTickHz = hz == 120 ? 120 : 60', source)

    def test_kernel_publishes_quartzcore_refresh_before_register(self):
        source = (ARM / 'PLJ110Framebuffer.cpp').read_text()
        start = source.index('AppleCLCD::start(IOService *provider)')
        publish = source.index('setProperty("IOMFBDisplayRefresh", refresh)', start)
        self.assertIn('refresh->setObject("displayMinRefreshInterval", min)', source)
        self.assertIn('plj110_display_min_refresh_interval(fTickHz)', source)
        self.assertIn('plj110_arg("plj110_ca_refresh", 1)', source)
        self.assertLess(source.index('fTickHz = plj110_display_cadence_select', start), publish)
        self.assertLess(publish, source.index('registerService();', publish))


if __name__ == '__main__':
    unittest.main()

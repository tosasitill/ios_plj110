#!/usr/bin/env python3
"""Offline regression for the X9 display mode switch state machine."""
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


class DisplayModeTests(unittest.TestCase):
    def test_real_cpp_state_machine(self):
        compiler = os.environ.get('CXX', shutil.which('c++'))
        self.assertTrue(compiler, 'host C++ compiler required')
        OUT.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='display-mode-', dir=OUT) as tmp:
            source = Path(tmp) / 'test.cpp'
            binary = Path(tmp) / 'test_display_mode'
            source.write_text(r'''
#include <cassert>
#include <cstdint>
#include "X9DisplayMode.h"

static x9_display_switch_observation obs(bool pending, bool busy, bool te = false) {
    x9_display_switch_observation o = {};
    o.pending_or_armed = pending;
    o.dsi_busy = busy;
    o.fresh_te = te;
    return o;
}

static x9_display_switch_action step(x9_display_switch *s, bool pending, bool busy, bool te = false) {
    x9_display_switch_observation o = obs(pending, busy, te);
    return x9_display_switch_step(s, &o);
}

int main(void) {
    /* A frame sampled before submission has no fence. A captured sequence is
     * complete only after its own surface completion, and a failure at or
     * beyond that sequence invalidates the captured frame. */
    assert(x9_display_fence_state(0, 0, 0) == X9_DISPLAY_FENCE_DONE);
    assert(x9_display_fence_state(7, 6, 0) == X9_DISPLAY_FENCE_PENDING);
    assert(x9_display_fence_state(7, 7, 0) == X9_DISPLAY_FENCE_DONE);
    assert(x9_display_fence_state(7, 9, 0) == X9_DISPLAY_FENCE_DONE);
    assert(x9_display_fence_state(7, 7, 7) == X9_DISPLAY_FENCE_FAILED);
    assert(x9_display_fence_state(7, 8, 6) == X9_DISPLAY_FENCE_DONE);
    assert(x9_display_fence_state(7, 6, 3) == X9_DISPLAY_FENCE_PENDING);

    /* A success advances only the surfaces whose newest queued job is this
     * job. If a later job retagged the surface, that job owns completion. */
    assert(x9_display_job_completes_surface(7, 7));
    assert(!x9_display_job_completes_surface(8, 7));
    assert(!x9_display_job_completes_surface(6, 7));
    assert(!x9_display_job_completes_surface(0, 7));

    /* Failure invalidates the failed sequence and every newer queued owner,
     * while an older, already-completed surface is left alone. */
    assert(x9_display_job_fails_surface(7, 7));
    assert(x9_display_job_fails_surface(8, 7));
    assert(!x9_display_job_fails_surface(6, 7));
    assert(!x9_display_job_fails_surface(0, 7));

    x9_display_switch s;
    x9_display_switch_init(&s, X9_DISPLAY_MODE_GLOBAL_CPU);
    assert(x9_display_switch_accepting(&s));
    assert(!x9_display_switch_request(&s, X9_DISPLAY_MODE_COUNT));
    assert(s.rejected == 1 && s.active == 0 && x9_display_switch_accepting(&s));
    assert(x9_display_switch_request(&s, 0));

    /* Normal 0 -> 1 switch drains a submitted frame and its transfer. */
    assert(x9_display_switch_request(&s, X9_DISPLAY_MODE_PRODUCER_CPU));
    assert(s.phase == X9_DISPLAY_SWITCH_DRAIN);
    auto a = step(&s, true, true);
    assert(!a.accept_present && s.phase == X9_DISPLAY_SWITCH_DRAIN);
    a = step(&s, false, true);
    assert(s.phase == X9_DISPLAY_SWITCH_DRAIN);
    a = step(&s, false, false);
    assert(a.start_canonical && s.phase == X9_DISPLAY_SWITCH_RESTORE_ARM);
    x9_display_switch_started(&s, true);
    assert(s.phase == X9_DISPLAY_SWITCH_RESTORE_WAIT);
    a = step(&s, true, false);
    assert(s.phase == X9_DISPLAY_SWITCH_RESTORE_TRANSFER);
    a = step(&s, false, true);
    assert(s.phase == X9_DISPLAY_SWITCH_RESTORE_TRANSFER);
    a = step(&s, false, false);
    assert(s.phase == X9_DISPLAY_SWITCH_SETTLE_TE);
    a = step(&s, false, false, true);
    assert(s.fresh_te == 1 && !a.activated);
    a = step(&s, false, false, true);
    assert(a.activated && a.accept_present);
    assert(s.active == X9_DISPLAY_MODE_PRODUCER_CPU && s.phase == X9_DISPLAY_SWITCH_STABLE);
    assert(s.transitions == 1 && s.fallbacks == 0);

    /* Repeating the active mode does not start another transition. */
    assert(x9_display_switch_request(&s, X9_DISPLAY_MODE_PRODUCER_CPU));
    assert(s.phase == X9_DISPLAY_SWITCH_STABLE && s.transitions == 1);

    /* A newer request supersedes an unfinished switch; the old mode remains active. */
    assert(x9_display_switch_request(&s, 2));
    assert(s.phase == X9_DISPLAY_SWITCH_DRAIN && s.active == 1 && s.target == 2);
    assert(x9_display_switch_request(&s, 0));
    assert(s.active == 1 && s.target == 0 && s.phase == X9_DISPLAY_SWITCH_DRAIN);

    /* Three periods without progress drop presents and recover to mode 0. */
    step(&s, true, true);
    step(&s, true, true);
    a = step(&s, true, true);
    assert(a.fell_back && a.accept_present);
    assert(s.active == 0 && s.target == 0 && s.phase == X9_DISPLAY_SWITCH_STABLE);
    assert(s.fallbacks == 1);

    /* An unavailable canonical submit also falls back rather than enabling a mode. */
    assert(x9_display_switch_request(&s, 1));
    step(&s, false, false);
    assert(s.phase == X9_DISPLAY_SWITCH_RESTORE_ARM);
    x9_display_switch_started(&s, false);
    assert(s.active == 0 && s.target == 0 && x9_display_switch_accepting(&s));
    assert(s.fallbacks == 2);

    /* Failure before activation never exposes the target mode. */
    assert(x9_display_switch_request(&s, 1));
    step(&s, false, false);
    x9_display_switch_started(&s, true);
    step(&s, true, false);
    x9_display_switch_fail(&s);
    assert(s.active == 0 && s.target == 0 && x9_display_switch_accepting(&s));
    return 0;
}
''')
            flags = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] \
                if os.environ.get('X9_TEST_SANITIZE') == '1' else []
            subprocess.run([compiler, '-std=c++11', '-O2', '-Wall', '-Wextra', '-Werror',
                            *shlex.split(os.environ.get('CXXFLAGS', '')), *flags,
                            '-I', str(ARM), str(source), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
"""Offline regression: gpu-wait is armed at swap time, not only at a tick.

Before this, a frame whose producer fence passed between vsync ticks (or
was already complete at SwapEnd) waited up to a full tick (8.3/16.7 ms)
before presenting. These checks pin the swap-time arming, its guards, and
the counter that makes the effect measurable in the cadence log.
"""
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
FB = HERE.parent / 'kernel/src/iokit/Kernel/arm/PLJ110Framebuffer.cpp'


class PresentArmTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = FB.read_text()
        start = cls.source.index('AppleCLCD::swap(const uint8_t *rec)')
        cls.swap = cls.source[start:cls.source.index('AppleCLCD::scanFrom', start)]

    def test_swap_arms_gpu_wait(self):
        self.assertIn('bool swapArm = false;', self.swap)
        self.assertIn('plj110_frame_fence_state(fPending, fPendProducerSeq,', self.swap)
        self.assertIn('__atomic_store_n(&fPLJ110GpuWait, true, __ATOMIC_RELEASE);', self.swap)
        self.assertIn('plj110GpuTimerArm();', self.swap)

    def test_swap_arm_guards(self):
        # No arming while powered off, on the console, without the timer
        # (plj110g bit 4 off), or for a producer-failed frame.
        self.assertIn('fPLJ110GpuTimer != NULL && !fPowerOff && !fConsShown', self.swap)
        self.assertIn('swapArm = state != PLJ110_DISPLAY_FENCE_FAILED;', self.swap)

    def test_completed_producer_presents_without_global_watermark(self):
        self.assertIn('fPLJ110WaitSeq = swapWait;', self.swap)
        self.assertNotIn('fPLJ110WaitSeq = swapWait ? swapWait : fPendSeq;', self.swap)
        self.assertIn('fPLJ110WaitSeq <= plj110_render_async_completed()', self.swap)

    def test_counter_is_logged_and_reset(self):
        self.assertIn('fCadenceSwapArm++;', self.swap)
        self.assertIn('swap_armed=%llu', self.source)
        self.assertIn('fCadenceGpuDone=fCadenceGpuDoneLate=fCadenceSwapArm=', self.source)


if __name__ == '__main__':
    unittest.main()

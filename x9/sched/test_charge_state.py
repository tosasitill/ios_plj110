#!/usr/bin/env python3
"""Run X9's production gauge poll and IOPM publication with memory-only I/O."""
from pathlib import Path
import subprocess
import tempfile
import unittest


HERE = Path(__file__).resolve().parent
ARM = HERE.parent / "kernel" / "src" / "iokit" / "Kernel" / "arm"


class TestChargeState(unittest.TestCase):
    def test_poll_and_publish(self):
        bridge = (ARM / "SweetX9Battery.cpp").read_text()
        gauge = (ARM / "X9Gauge.inc").read_text()
        # Keep the real IOPM setters, guard, validation and poll. Do not even link
        # the kernel timer, physical bus mappings, or MMIO transport into this test.
        code = bridge[bridge.index("static uint64_t guardSampleNS;"):
                      bridge.index('#include "X9Gauge.inc"')]
        code += gauge[gauge.index("static void gaugePoll(void)"):
                      gauge.index("class X9GaugeWorker")]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "production.inc").write_text(code)
            exe = Path(tmp) / "charge"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-O1", "-fsanitize=address,undefined", "-I", tmp,
                            "-I", str(ARM), str(HERE / "test_charge_state.cpp"),
                            "-o", str(exe)], check=True)
            for case in ("read", "lock", "telemetry", "states", "reject"):
                with self.subTest(case=case):
                    subprocess.run([str(exe), case], check=True)


if __name__ == "__main__":
    unittest.main()

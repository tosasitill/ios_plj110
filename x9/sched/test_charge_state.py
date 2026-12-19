#!/usr/bin/env python3
"""Run PLJ110's production gauge poll and IOPM publication with memory-only I/O."""
from pathlib import Path
import subprocess
import tempfile
import unittest


HERE = Path(__file__).resolve().parent
ARM = HERE.parent / "kernel" / "src" / "iokit" / "Kernel" / "arm"


class TestChargeState(unittest.TestCase):
    def test_unbound_pd_contract_evidence(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "pd"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-O1", "-fsanitize=address,undefined", "-I", str(ARM),
                            str(HERE / "test_pd_contract_evidence.cpp"), "-o", str(exe)],
                           check=True)
            subprocess.run([str(exe)], check=True)

    def test_poll_and_publish(self):
        bridge = (ARM / "PLJ110Battery.cpp").read_text()
        gauge = (ARM / "PLJ110Gauge.inc").read_text()
        # Keep the real IOPM setters, guard, validation and poll. Do not even link
        # the kernel timer, physical bus mappings, or real MMIO primitives.
        code = bridge[bridge.index("static uint64_t guardSampleNS;"):
                      bridge.index('#include "PLJ110Gauge.inc"')]
        # Real byte-read commands run against a fake PMIF register file.
        code += gauge[gauge.index("static bool pwait("):gauge.index("static bool gaugePrepare")]
        code += gauge[gauge.index('#include "PLJ110MT6379TCPC.inc"'):
                      gauge.index("class PLJ110GaugeWorker")]
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "production.inc").write_text(code)
            exe = Path(tmp) / "charge"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-O1", "-fsanitize=address,undefined", "-I", tmp,
                            "-I", str(ARM), str(HERE / "test_charge_state.cpp"),
                            "-o", str(exe)], check=True)
            for case in ("read", "lock", "telemetry", "states", "reject",
                         "port", "parent", "vid", "pid", "disabled", "bus",
                         "timeout", "lock2", "unstable", "invalid", "fault", "allowlist"):
                with self.subTest(case=case):
                    subprocess.run([str(exe), case], check=True)


if __name__ == "__main__":
    unittest.main()

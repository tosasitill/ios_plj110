#!/usr/bin/env python3
"""Exercise PD and vendor policy handoffs on the same physical port lease."""
from pathlib import Path
import subprocess
import tempfile
import unittest


HERE = Path(__file__).resolve().parent
ARM = HERE.parent / "kernel" / "src" / "iokit" / "Kernel" / "arm"


class TestChargeArbitration(unittest.TestCase):
    def test_charge_arbitration(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "handoff"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-O1", "-fsanitize=address,undefined", "-I", str(ARM),
                            str(HERE / "test_charge_arbitration.cpp"), "-o", str(exe)],
                           check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()

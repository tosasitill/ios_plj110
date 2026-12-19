#!/usr/bin/env python3
"""Exercise the vendor policy with a memory-only board owner and no hardware."""
from pathlib import Path
import subprocess
import tempfile
import unittest


HERE = Path(__file__).resolve().parent
ARM = HERE.parent / "kernel" / "src" / "iokit" / "Kernel" / "arm"


class TestVendorCharge(unittest.TestCase):
    def test_vendor_session(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "vendor"
            subprocess.run(["clang++", "-std=c++11", "-Wall", "-Wextra", "-Werror",
                            "-O1", "-fsanitize=address,undefined", "-I", str(ARM),
                            str(HERE / "test_vendor_charge.cpp"), "-o", str(exe)],
                           check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()

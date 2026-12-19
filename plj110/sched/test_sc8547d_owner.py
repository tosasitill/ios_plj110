#!/usr/bin/env python3
"""Exercise the SC8547D provider adapter with a memory-only I2C/CPA owner."""
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ARM = HERE.parent / "kernel" / "src" / "iokit" / "Kernel" / "arm"


class TestSC8547DOwner(unittest.TestCase):
    def test_owner(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "sc8547d"
            subprocess.run(["clang++", "-std=c++11", "-Wall", "-Wextra", "-Werror",
                            "-fno-exceptions", "-fno-rtti", "-O1",
                            "-fsanitize=address,undefined", "-I", str(ARM),
                            str(HERE / "test_sc8547d_owner.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()

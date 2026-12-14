#!/usr/bin/env python3
"""Exercise the actual unbound sink policy through a memory-only MT6379 regmap."""
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ARM = HERE.parent / "kernel" / "src" / "iokit" / "Kernel" / "arm"


class TestTCPCITransport(unittest.TestCase):
    def test_transport(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "pps"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fno-exceptions", "-fno-rtti", "-O1",
                            "-fsanitize=address,undefined", "-I", str(ARM),
                            str(HERE / "test_tcpci_transport.cpp"), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()

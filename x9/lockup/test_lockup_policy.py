#!/usr/bin/env python3
"""Host tests for the lockup detector decision header (plj110_lockup_policy.h).

Compiles the production header into a small C harness and asserts the hard,
soft, USB-stall, pacing and frame-walk decisions on synthetic timelines."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ARM64 = HERE.parent / "kernel" / "src" / "osfmk" / "arm64"


class TestLockupPolicy(unittest.TestCase):
    def test_policy_behavior(self):
        compiler = shutil.which("cc") or shutil.which("clang")
        self.assertIsNotNone(compiler, "no host C compiler on PATH")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "harness"
            build = subprocess.run(
                [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                 "-I", str(ARM64), str(HERE / "test_lockup_policy_harness.c"),
                 "-o", str(exe)],
                capture_output=True, text=True)
            self.assertEqual(build.returncode, 0,
                             f"harness build failed:\n{build.stdout}\n{build.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0,
                             f"harness failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("RESULT PASS", run.stdout)


if __name__ == "__main__":
    unittest.main()

"""Host unit tests for MinimalAppleACM registry, ABI, and XNU 8796 descriptor wiring."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ARM_DIR = ROOT / "plj110" / "kernel" / "src" / "iokit" / "Kernel" / "arm"
HOST_TEST_C = ROOT / "plj110" / "tools" / "minimal_acm_host_test.c"
REGISTRY_C = ARM_DIR / "MinimalAppleACMRegistry.c"
DRIVER_CPP = ARM_DIR / "MinimalAppleACM.cpp"


def host_cc_cmd():
    cc = os.environ.get("CC", "clang")
    cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-Werror"]
    sdk = os.environ.get("SDKROOT")
    if not sdk:
        try:
            sdk = subprocess.check_output(
                ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True
            ).strip()
        except Exception:
            sdk = ""
    if sdk:
        cmd += ["-isysroot", sdk]
    return cmd


class MinimalACMHostTests(unittest.TestCase):
    def test_upstream_registry_and_abi(self):
        with tempfile.TemporaryDirectory() as td:
            out_bin = Path(td) / "minimal_acm_host_test"
            cmd = host_cc_cmd() + [
                f"-I{ARM_DIR}",
                str(HOST_TEST_C),
                str(REGISTRY_C),
                "-o",
                str(out_bin),
            ]
            subprocess.run(cmd, check=True)
            res = subprocess.run([str(out_bin)], check=True, capture_output=True, text=True)
            self.assertIn("ALL PASSED", res.stdout)

    def test_xnu8796_descriptor_output_size_wired(self):
        src = DRIVER_CPP.read_text()
        self.assertIn("arguments->structureOutputDescriptorSize", src)
        self.assertIn("IOMallocData(sizeof(MinimalACMRegistry))", src)
        self.assertIn("OSTypeAlloc(AppleCredentialManager)", src)


if __name__ == "__main__":
    unittest.main()

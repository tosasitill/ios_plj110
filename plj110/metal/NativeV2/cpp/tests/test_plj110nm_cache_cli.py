#!/usr/bin/env python3
"""Run with: python3 tests/test_plj110nm_cache_cli.py [path/to/plj110nm_compile] -v"""
import errno
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


compiler = Path(__file__).resolve().parents[1] / "build" / "plj110nm_compile"


class CacheCLI(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not compiler.is_file():
            raise unittest.SkipTest("build the host plj110nm_compile first")

    def setUp(self):
        workspace = tempfile.TemporaryDirectory(prefix="plj110nm-cli-")
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name)

    def invoke(self, *args):
        return subprocess.run([compiler, *args], cwd=self.root, capture_output=True,
                              text=True, timeout=15, check=False)

    def check_io(self, result, cause):
        self.assertEqual(result.returncode, 1, result)
        self.assertIn(f"status=-21 stage=user-v3 errno={cause} (", result.stderr)
        self.assertEqual(result.stdout, "")

    def test_initialize_and_reopen(self):
        path = self.root / "new" / "cache"
        for _ in range(2):
            result = self.invoke("--check-cache", path)
            self.assertEqual(result.returncode, 0, result)
            self.assertIn("stage=user-v3", result.stdout)
            self.assertIn("not tested", result.stdout)
            self.assertTrue((path / "v3").is_dir())
            self.assertEqual(list((path / "v3").iterdir()), [])

    def test_v3_is_a_file(self):
        blocker = self.root / "v3"
        blocker.write_bytes(b"unchanged")
        self.check_io(self.invoke("--check-cache", self.root), errno.ENOTDIR)
        # A real compile invocation must report the same cause, not a later
        # parse failure on the deliberately invalid input.
        self.check_io(self.invoke("--cache", self.root, blocker, "main"), errno.ENOTDIR)
        self.assertEqual(blocker.read_bytes(), b"unchanged")
        self.assertEqual(list(self.root.iterdir()), [blocker])

    def test_too_long(self):
        limit = os.pathconf(self.root, "PC_NAME_MAX")
        if limit < 0:
            self.skipTest("no filesystem name limit")
        path = self.root / ("a" * (limit + 1))
        self.check_io(self.invoke("--check-cache", path), errno.ENAMETOOLONG)

    @unittest.skipIf(os.geteuid() == 0, "root may create directories despite mode 0500")
    def test_denied(self):
        self.root.chmod(0o500)
        try:
            self.check_io(self.invoke("--check-cache", self.root), errno.EACCES)
            self.assertEqual(list(self.root.iterdir()), [])
        finally:
            self.root.chmod(0o700)

    def test_empty_directory(self):
        result = self.invoke("--check-cache", "")
        self.assertEqual(result.returncode, 1, result)
        self.assertIn("non-empty cache directory", result.stderr)
        self.assertNotIn("errno=", result.stderr)


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        compiler = Path(sys.argv.pop(1)).resolve()
    if not compiler.is_file():
        sys.exit(f"host plj110nm_compile not found: {compiler}")
    unittest.main()

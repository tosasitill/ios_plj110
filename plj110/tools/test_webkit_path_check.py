#!/usr/bin/env python3
import errno
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
WEB = Path("System/Library/ExtensionKit/Extensions/WebContentExtension.appex/Info.plist")
CONTROL = WEB.with_name("Info.plist").parent.parent / "SiriAUSP.appex/Info.plist"
SYSTEM = Path("System/Cryptexes/OS")
PREBOOT = Path("private/preboot/Cryptexes/OS")


class Probe(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.parent = Path(tmp.name)
        cls.fixture = cls.parent / "root"
        cls.bin = cls.parent / "safari-path"
        subprocess.run(
            ["/usr/bin/cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
             f'-DPLJ110_FIXTURE_ROOT="{cls.fixture}"', str(HERE / "webkit_path_check.c"),
             "-o", str(cls.bin)], check=True)

    def setUp(self):
        self.fixture.mkdir()
        import shutil
        self.addCleanup(shutil.rmtree, self.fixture)
        self.write(CONTROL)
        self.write(PREBOOT / WEB)
        (self.fixture / SYSTEM).parent.mkdir(parents=True)
        (self.fixture / SYSTEM).symlink_to("../../private/preboot/Cryptexes/OS")
        self.symlink_extension()

    def write(self, path, data=b"not exposed"):
        target = self.fixture / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)

    def symlink_extension(self):
        extension = self.fixture / WEB.parent
        extension.symlink_to("../../../../System/Cryptexes/OS/" + str(WEB.parent))

    def check(self, output, status=1):
        result = subprocess.run([self.bin], timeout=1, capture_output=True, text=True)
        self.assertEqual(result.returncode, status)
        self.assertEqual(result.stdout.splitlines(), output)
        self.assertNotIn(str(self.parent), result.stdout)
        self.assertNotIn("not exposed", result.stdout)

    def test_all_aliases_resolve(self):
        self.check(["control readable", "extension readable", "canonical readable",
                    "preboot readable", "extension/canonical same_file=yes",
                    "canonical/preboot same_file=yes"], status=0)

    def test_canonical_link_missing(self):
        (self.fixture / SYSTEM).unlink()
        self.check(["control readable", f"extension stat_errno={errno.ENOENT}",
                    f"canonical stat_errno={errno.ENOENT}", "preboot readable"])

    def test_separate_extension_shadow(self):
        (self.fixture / WEB.parent).unlink()
        self.write(WEB)
        self.check(["control readable", "extension readable", "canonical readable",
                    "preboot readable", "extension/canonical same_file=no",
                    "canonical/preboot same_file=yes"], status=0)

    def test_empty_payload_or_unexpected_fifo(self):
        p = self.fixture / PREBOOT / WEB
        p.write_bytes(b"")
        self.check(["control readable", "extension empty", "canonical empty", "preboot empty"])
        p.unlink()
        os.mkfifo(p)
        self.check(["control readable", "extension not_regular", "canonical not_regular",
                    "preboot not_regular"])

    def test_args_do_not_access_paths(self):
        result = subprocess.run([self.bin, str(self.fixture)], timeout=1, capture_output=True)
        self.assertEqual(result.returncode, 2)
        self.assertFalse(result.stdout)


if __name__ == "__main__":
    unittest.main()

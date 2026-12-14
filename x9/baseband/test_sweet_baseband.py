"""Verify the SWEET build's offline QcomBaseband input boundary."""
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

X9 = Path(__file__).resolve().parents[1]
PROFILE = X9 / "xnu/ios27"
BRIDGE = Path("iokit/Kernel/arm/X9Baseband.cpp")
SOURCES = X9 / "baseband/qcom/baseband"


class SweetBaseband(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.src = root / "local copy"
        self.out = root / "sweet copy"
        shutil.copytree(SOURCES, self.src)
        self.work = self.out / "work"
        (self.work / BRIDGE.parent).mkdir(parents=True)
        shutil.copyfile(X9 / "kernel/src" / BRIDGE, self.work / BRIDGE)
        subprocess.run(["git", "init", "-q", self.work], check=True)

    def shell(self, code, expected="", check=True):
        return subprocess.run(["bash", "-euo", "pipefail", "-c",
            'profile=$1; source "$profile/sweet-baseband.sh"; ' + code,
            "check", PROFILE, self.src, self.out, expected],
            text=True, check=check, capture_output=True)

    def identity(self):
        return self.shell('sweet_bb_identity "$2"').stdout.strip()

    def test_local_tree(self):
        self.shell('sweet_bb_stage "$2" "$3" "$4"', self.identity())
        source = self.work / BRIDGE
        body = source.read_text()
        path = re.search(r'#include "([^"]+/coachz_baseband.cpp)"', body)[1]
        copied = (source.parent / path).resolve(strict=True)
        self.assertEqual(copied, (self.out / "baseband/qcom/baseband/coachz_baseband.cpp").resolve())
        self.assertEqual(body.replace(path, "../" + path), (X9 / "kernel/src" / BRIDGE).read_text())
        self.assertEqual(copied.read_bytes(), (SOURCES / copied.name).read_bytes())
        manifest = (PROFILE / "sweet-overlay.list").read_text().splitlines()
        for header in ("x9_sms_receipt.h", "x9_modem_bridge.h"):
            self.assertIn("bsd/dev/" + header, manifest)
            self.assertEqual((copied.parent / "../../../kernel/src/bsd/dev" / header).resolve(),
                             (self.work / "bsd/dev" / header).resolve())

    def test_change_invalidates_identity_and_stale_copy(self):
        baseline = self.identity()
        header = self.src / "coachz_bb_control.h"
        header.write_bytes(header.read_bytes() + b"\\n/* offline fixture */\\n")
        changed = self.identity()
        self.assertNotEqual(changed, baseline)
        header.rename(self.src / "renamed.h")
        self.assertNotEqual(self.identity(), changed)
        result = self.shell('sweet_bb_stage "$2" "$3" "$4"', baseline, check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("sources changed", result.stderr)


if __name__ == "__main__":
    unittest.main()

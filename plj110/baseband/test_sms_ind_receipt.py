"""Host-only WMS/IMSA client and notification regressions: no modem, SIM, or real messages."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest


SOURCE = Path(__file__).resolve().parents[1] / "tools/tests/sms_init_host.cpp"


class SmsReceipt(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "sms_init_host"
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        subprocess.run(compiler + ["-std=c++17", "-O1", "-fsanitize=address,undefined",
                                   "-fno-omit-frame-pointer", str(SOURCE), "-o", str(cls.exe)],
                       check=True)

    def run_case(self, case):
        result = subprocess.run([str(self.exe), case], capture_output=True, text=True,
                                env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


for case in re.findall(r'\{"((?:sms_(?:ind|ack|rebind)|ims_read|smsc_read)_\w+)"', SOURCE.read_text()):
    setattr(SmsReceipt, "test_" + case, lambda self, case=case: self.run_case(case))


if __name__ == "__main__":
    unittest.main()

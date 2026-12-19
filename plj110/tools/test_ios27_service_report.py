import subprocess
import sys
import unittest
from pathlib import Path

from ios27_service_report import summarize


class ServiceReport(unittest.TestCase):
    def test_window_format_sources_and_redaction(self):
        lines = [
            "2026-12-14 09:30:00.009 Df CommCenter[23] unrelated secret-fragment",
            "2026-12-14 09:30:00.200 Df audiomxd[33] VA Init Status: 5 No Audio Device Available",
            "2026-12-14 09:30:00.100 Df CommCenter[23] [com.apple.telephony.abm:bbu] CHIPID=0xBEEF Querying first stage",
            "2026-12-14 09:30:00.999 Df iconservicesagent[22] fully transparent image",
            "2026-12-14 09:30:01.000 Df iconservicesagent[22] fully transparent image",
            "2026-12-14 09:30:00.plj1109 Df iconservicesagent[22] fully transparent image",
        ]
        r = summarize(lines, "2026-12-14 09:30:00.000", "2026-12-14 09:30:01.000")
        self.assertEqual(r["first_utc"], "2026-12-14 09:30:00.100")
        self.assertEqual(r["last_utc"], "2026-12-14 09:30:00.999")
        self.assertEqual(r["events"], {"first_stage": 1, "transparent": 1})
        self.assertEqual(r["chip_types"], {"0xbeef": 1})
        self.assertEqual(r["va_status"], {"5": 1})
        self.assertNotIn("secret-fragment", repr(r))

    def test_cli_rejects_reversed_or_timezone_qualified_window(self):
        program = Path(__file__).with_name("ios27_service_report.py")
        for end in ("2026-12-14T09:29:00", "2026-12-14T09:31:00+00:00"):
            r = subprocess.run(
                [sys.executable, "-IB", str(program), "/missing-should-not-read",
                 "--start", "2026-12-14T09:30:00", "--end", end],
                capture_output=True, text=True,
            )
            self.assertEqual(r.returncode, 2)
            self.assertIn("increasing UTC", r.stderr)


if __name__ == "__main__":
    unittest.main()

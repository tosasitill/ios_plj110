"""Synthetic offline traces. Never depend on a real subscriber, archive or device."""
import json
import unittest

from ios27_cellular_report import summarize, usb_summary


def line(t, category, message, **fields):
    row = dict(boot_uuid="a" * 32, pid=10, process="/Support/CommCenter",
               timestamp=f"2026-12-15T15:29:{t}Z", category=category, message=message)
    row.update(fields)
    return json.dumps(row)


SC = "DATA.ServiceController"
BEGIN = "DATA:: ========================== Begin Dump Data Service =========================="
END = "DATA:: ========================== Dump Data Service End =========================="
MISSING = "DATA:: fTicketAvailableSink: false"
ENABLED = "DATA:: fActivationEnabled = true"
ACTIVE = "DATA:: fBasebandActivatedSink = true"
UNASSIGNED = ("DATA.DATA.Connection.Internet.1: connectionFailureAlertHandler: "
              "[Observer] canactivate: f(kDataNotSupported{context is not assigned })")
READY = ("setQMIChannelState: Changing state from "
         "QMIDataContextIPBase::QMIContextCommunicationChannelState::WAITING_FOR_IP_PREF_RESPONSE "
         "to QMIDataContextIPBase::QMIContextCommunicationChannelState::INITIALIZED")


class CellularReportTest(unittest.TestCase):
    def test_out_of_order_dual_sim_and_pre_reset_snapshot(self):
        rows = [line("40", "pp.mas", "No baseband activation ticket found")]
        rows += [line(f"41.00000000{i}", SC, m)
                 for i, m in enumerate((BEGIN, MISSING, ENABLED, ACTIVE, END))]
        rows += [line("42", "DATA.QMIContext.1:0:IPv6", READY),
                 line("43", SC, "Baseband activation status: false"),
                 line("44", SC, "Baseband activation status: true"),
                 line("45", "DATA.QMIContext.1:0:IPv4", READY),
                 line("46", "DATA.ServiceController.1", "handleDataAttachRawStatusChanged: true"),
                 line("47", "DATA.Connection.Internet.1", UNASSIGNED),
                 line("48", "DATA.QMIContext.2:0:IPv6", READY)]
        report = summarize(reversed(rows))
        self.assertEqual(report["last_dump"], dict(at_ms=1000, activation_enabled=True,
                         ticket_available=False, baseband_activated=True))
        self.assertEqual(report["last_activation_off_ms"], 3000)
        self.assertEqual(report["ticket_missing_ms"], 0)
        self.assertEqual(report["since_last_off"]["sim1"], dict(
            ipv4_initialized_ms=5000, last_attach=dict(at_ms=6000, attached=True),
            context_unassigned_ms=7000))
        self.assertEqual(report["since_last_off"]["sim2"], dict(ipv6_initialized_ms=8000))

    def test_incomplete_conflicting_and_separate_snapshots(self):
        for messages in ((BEGIN, MISSING, END, BEGIN, ENABLED, ACTIVE, END),
                         (BEGIN, MISSING, ENABLED, ACTIVE),
                         (BEGIN, MISSING, ENABLED, ACTIVE, "DATA:: fTicketAvailableSink: true", END),
                         (BEGIN, MISSING, ENABLED, ACTIVE, END, BEGIN)):
            with self.subTest(messages=messages):
                rows = [line(f"{i+20}", SC, msg) for i, msg in enumerate(messages)]
                self.assertIsNone(summarize(rows)["last_dump"])

    def test_historical_missing_is_not_a_current_ticket_failure(self):
        rows = [line("11", "pp.mas", "No baseband activation ticket found")]
        rows += [line(f"{i+20}", SC, msg) for i, msg in enumerate(
            (BEGIN, MISSING, ENABLED, ACTIVE, END, BEGIN,
             "DATA:: fTicketAvailableSink: true", ENABLED, ACTIVE, END))]
        report = summarize(rows)
        self.assertTrue(report["last_dump"]["ticket_available"])
        self.assertEqual(report["ticket_missing_ms"], 0)
        self.assertEqual(report["since_last_off"]["sim1"], {})

    def test_keep_post_cycle_dictionary_checks_and_capture_coverage_separate(self):
        rows = [
            line("17", "pp.mas", "No baseband activation ticket found"),
            line("18", "pp.mdl", "isTicketAvailable = false source = PRIVATE"),
            line("19", "server.activation", "No ticket dictionary to extract URL"),
            line("20", SC, "Baseband activation status: false"),
            line("21", SC, "Baseband activation status: true"),
            line("22", "server.activation", "No ticket dictionary to extract URL"),
            line("23", "server.activation", "No ticket dictionary to extract URL"),
            line("24", "pp", "Unlocking postponement ticket"),
            line("29", "some.other.category", "PRIVATE"),
        ]
        report = summarize(reversed(rows))
        self.assertEqual(report["capture_last_ms"], 12000)
        self.assertEqual(report["activation_stream_last_ms"], 7000)
        self.assertEqual(report["ticket_status"], dict(at_ms=1000, available=False))
        self.assertEqual(report["post_cycle_ticket"], dict(
            status=None, missing_ms=None, no_dictionary=dict(last_ms=6000, lines=2)))
        self.assertIsNone(report["last_dump"])
        self.assertNotIn("PRIVATE", json.dumps(report))

    def test_unavailable_snapshot_and_new_availability_do_not_conflict(self):
        rows = [
            line("10", SC, "Baseband activation status: false"),
            line("11", "pp.mdl", "isTicketAvailable = false source = PRIVATE"),
            line("12", "pp.mas", "No baseband activation ticket found"),
            line("13", "pp.mdl", "isTicketAvailable = true source = PRIVATE"),
            line("14", "pp.mdl", "isTicketAvailable = false source = "),
        ]
        report = summarize(rows)
        self.assertEqual(report["post_cycle_ticket"], dict(
            status=dict(at_ms=3000, available=True), missing_ms=2000, no_dictionary=None))
        self.assertEqual(report["activation_stream_last_ms"], 4000)
        self.assertEqual(report["capture_last_ms"], 4000)
        self.assertNotIn("PRIVATE", json.dumps(report))

    def test_ignore_unrelated_contexts_and_private_text(self):
        records = [line("20", SC, "DATA:: fTicketAvailableSink: false PRIVATE"),
                   line("20", "DATA.QMIContext.1:4:IPv4", READY),
                   line("22", "DATA.Connection.Internet.2", UNASSIGNED),
                   line("22", "DATA.Connection.Internet.1", UNASSIGNED, process="/Other"),
                   line("23", "DATA.Connection.Internet.1", "PRIVATE " + UNASSIGNED),
                   line("24", "DATA.Settings.1:0", "PRIVATE")]
        report = summarize(records)
        self.assertEqual(report["since_last_off"], {"sim1": {}, "sim2": {}})
        for secret in ("PRIVATE", "a" * 32, "/Support", "2026-12-15"):
            self.assertNotIn(secret, json.dumps(report))

    def test_refuse_combined_or_unverifiable_input(self):
        row = line("10", SC, BEGIN)
        for bad in (line("11", SC, END, boot_uuid="b" * 32), line("11", SC, END, pid=11),
                    line("11", SC, END, boot_uuid=""), line("11", SC, END, boot_uuid="0" * 32),
                    line("11", SC, END, timestamp="bad"), "not JSON", "{}"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                summarize([row, bad])
        with self.assertRaises(ValueError):
            summarize([line("15", SC, MISSING, process="/Other")])

    def test_separate_usb_intervals_and_no_identifiers(self):
        reports = usb_summary([
            "[ 0.00] Darwin Kernel Version 26.0:",
            "[ 1.00] PLJ110 WDS: Start msg 0x0020 SIM1 mux 1 family 4 APN length 3 native-ready 1 session-ready 1",
            "[ 2.00] PLJ110 CELL ROUTE: mux 1 bound 1 retiring 0 TX 1/42B RX 2/77B",
            "[ 0.00] Darwin Kernel Version 26.0:",
            "[ 1.00] PLJ110 IDENTITY: product=PRIVATE board=PRIVATE",
            "[ 2.00] PLJ110 CELL ROUTE: mux 2 bound 0 retiring 0 TX 0/0B RX 0/0B",
        ])
        self.assertEqual([r["wds_start_lines"] for r in reports], [1, 0])
        self.assertEqual(reports[0]["last_routes"][1]["rx_bytes"], 77)
        self.assertNotIn(1, reports[1]["last_routes"])
        self.assertNotIn("PRIVATE", json.dumps(reports))


if __name__ == "__main__":
    unittest.main()

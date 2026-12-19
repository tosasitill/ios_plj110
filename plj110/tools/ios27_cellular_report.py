#!/usr/bin/env python3
"""Offline D93 24A446 cellular evidence. Pipe unifiedlog_iterator JSONL to stdin.

Accept exactly one CommCenter process per run. Output only fixed labels, counters,
booleans and elapsed times from the first CommCenter record. USB is independent:
never align the clocks, join boots or infer a connection from control events.
An activation snapshot is historical; never carry it forward as current state.
"""
import argparse
import calendar
import datetime
import json
from pathlib import Path
import re
import sys
import uuid

if __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parent))
from ios27_boot_report import read_log

CLOCK = re.compile(r"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d)(?:\.(\d{1,9}))?Z")
DUMP = {
    "fTicketAvailableSink: ": "ticket_available",
    "fActivationEnabled = ": "activation_enabled",
    "fBasebandActivatedSink = ": "baseband_activated",
}
ACTIVATION_STREAMS = frozenset(("pp", "pp.mdl", "pp.mas", "server.activation"))
TICKET_STATUS = re.compile(r"isTicketAvailable = (true|false) source = [^\r\n]+")
CHANNEL = re.compile(r"DATA\.QMIContext\.([12]):0:IPv([46])")
READY = ("setQMIChannelState: Changing state from "
         "QMIDataContextIPBase::QMIContextCommunicationChannelState::WAITING_FOR_IP_PREF_RESPONSE "
         "to QMIDataContextIPBase::QMIContextCommunicationChannelState::INITIALIZED")


def event(category, message):
    if category == "DATA.ServiceController":
        if message in ("Baseband activation status: true", "Baseband activation status: false"):
            return "baseband", message.endswith("true")
        if re.fullmatch(r"DATA:: =+ Begin Dump Data Service =+", message):
            return "begin", None
        if re.fullmatch(r"DATA:: =+ Dump Data Service End =+", message):
            return "end", None
        for label, key in DUMP.items():
            if message in ("DATA:: " + label + "true", "DATA:: " + label + "false"):
                return key, message.endswith("true")
    if category == "pp.mas" and message == "No baseband activation ticket found":
        return "ticket_missing", None
    if category == "pp.mdl" and (match := TICKET_STATUS.fullmatch(message)):
        return "ticket_status", match[1] == "true"
    if category == "server.activation" and message == "No ticket dictionary to extract URL":
        return "no_ticket_dictionary", None
    if match := CHANNEL.fullmatch(category):
        if message == READY:
            return "ipv" + match[2] + "_initialized", match[1]
    for slot in ("1", "2"):
        if category == "DATA.ServiceController." + slot:
            if message in ("handleDataAttachRawStatusChanged: true", "handleDataAttachRawStatusChanged: false"):
                return "attach", (slot, message.endswith("true"))
        if category == "DATA.Connection.Internet." + slot:
            prefix = "DATA." + category + ": "
            reason = "f(kDataNotSupported{context is not assigned })"
            if message in (prefix + "connectionFailureAlertHandler: [Observer] canactivate: " + reason,
                           prefix + "prepareToReactivate: can not reactivate: " + reason,
                           "activateConnection: Availability: false (context is not assigned )"):
                return "context_unassigned", slot


def summarize(lines):
    first = last = activation_last = owner = None
    events = []
    for seq, line in enumerate(lines):
        row = json.loads(line)
        if not isinstance(row, dict) or not isinstance(row.get("process"), str):
            raise ValueError("invalid unified log record")
        if not row["process"].endswith("/CommCenter"):
            continue
        stamp = CLOCK.fullmatch(row.get("timestamp") or "")
        boot = uuid.UUID(row.get("boot_uuid") or "")
        pid = row.get("pid")
        if not stamp or not boot.int or type(pid) is not int or pid <= 0:
            raise ValueError("missing time or process identity")
        if owner is not None and owner != (boot, pid):
            raise ValueError("multiple CommCenter processes or boots")
        owner = boot, pid
        seconds = calendar.timegm(datetime.datetime.fromisoformat(stamp[1]).timetuple())
        ns = seconds * 10**9 + int((stamp[2] or "").ljust(9, "0"))
        first = ns if first is None else min(first, ns)
        last = ns if last is None else max(last, ns)
        category = row.get("category") or ""
        if category in ACTIVATION_STREAMS:
            activation_last = ns if activation_last is None else max(activation_last, ns)
        if item := event(category, row.get("message") or ""):
            events.append((ns, seq, *item))
    if owner is None:
        raise ValueError("no CommCenter records")

    # Archive iteration order is not chronological. Separate the last off/on
    # cycle from a complete service dump, even within the same boot and PID.
    def elapsed(ns):
        return None if ns is None else (ns - first) // 10**6

    result = dict(last_dump=None, ticket_missing_ms=None, ticket_status=None, last_activation_off_ms=None,
                  last_baseband=None, capture_last_ms=elapsed(last),
                  activation_stream_last_ms=elapsed(activation_last), post_cycle_ticket=None,
                  since_last_off={"sim1": {}, "sim2": {}})
    snapshot = None
    for ns, _, key, value in sorted(events):
        ms = elapsed(ns)
        post_cycle = result["post_cycle_ticket"]
        if key == "begin":
            result["last_dump"] = None
            snapshot = {}
        elif key == "end":
            if snapshot is not None and snapshot.keys() == set(DUMP.values()):
                result["last_dump"] = dict(snapshot, at_ms=ms)
            snapshot = None
        elif key in DUMP.values():
            if snapshot is not None:
                if key in snapshot:
                    snapshot = None
                else:
                    snapshot[key] = value
        elif key == "ticket_missing":
            result["ticket_missing_ms"] = ms
            if post_cycle is not None:
                post_cycle["missing_ms"] = ms
        elif key == "ticket_status":
            result["ticket_status"] = dict(at_ms=ms, available=value)
            if post_cycle is not None:
                post_cycle["status"] = result["ticket_status"]
        elif key == "no_ticket_dictionary":
            if post_cycle is not None:
                previous = post_cycle["no_dictionary"]
                post_cycle["no_dictionary"] = dict(last_ms=ms, lines=1 if previous is None else previous["lines"]+1)
        elif key == "baseband":
            result["last_baseband"] = dict(at_ms=ms, activated=value)
            if not value:
                result["last_activation_off_ms"] = ms
                result["post_cycle_ticket"] = dict(status=None, missing_ms=None, no_dictionary=None)
                result["since_last_off"] = {"sim1": {}, "sim2": {}}
                snapshot = None
        elif key == "attach":
            slot, attached = value
            result["since_last_off"]["sim" + slot]["last_attach"] = dict(at_ms=ms, attached=attached)
        else:
            result["since_last_off"]["sim" + value][key + "_ms"] = ms
    return result


def usb_summary(lines):
    return [dict(last_routes=boot["last_routes"], last_rx=boot["cellular"]["last_rx"],
                 last_control=boot["cellular"].get("last_control"),
                 wds_start_lines=boot["cellular"]["wds_start_lines"]) for boot in read_log(lines)]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--usb", type=Path, help="optional USB capture (independent intervals)")
    args = parser.parse_args()
    try:
        report = {"commcenter": summarize(sys.stdin)}
        if args.usb:
            with args.usb.open(errors="replace", newline="\n") as stream:
                report["usb_intervals"] = usb_summary(stream)
    except (OSError, ValueError, TypeError, AttributeError):
        parser.error("supply one decoded CommCenter JSONL boot/process and a readable USB capture")
    print(json.dumps(report, indent=2))

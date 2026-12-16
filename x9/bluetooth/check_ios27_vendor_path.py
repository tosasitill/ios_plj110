#!/usr/bin/env python3
"""Verify controller-versus-vendor selection using saved logs, not live devices."""

import argparse
import hashlib
from collections import Counter
import json
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / 'tools')]
from check_ios27_evidence import DIAG_VSC, STOCK_UUID, rows
from bluetooth_hci_facts import facts

STOCK = '/usr/sbin/bluetoothd'
VERSION_COMPANY = 0x0046  # The actual Bluetooth SIG company code, not the chip ID.
MAX_ATTEMPTS = 1024
MAX_EVENTS_PER_ATTEMPT = 256
BOOT_UUID = re.compile(r'(?:[0-9a-fA-F]{32}|[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12})\Z')
INFO = re.compile(r'GetControllerInfo: .*, Chip BCM_4399, FrmV v0, .*LMPv 0 \(Unknown\),')
VSC = re.compile(r'(?:status\s+)?STATUS 701, opcode 0x0000([0-9A-F]{4}),.*\Z')
BOOTING = 'Booting chipset'
REPLY = 'BlueTool finished running boot script'
STACK = 'Stack initialization complete'
BCM = 'BCM_4399 supports the following VSCs'
BAD_SIZE = 'Invalid data size 0 (status=65535)'
TIMEOUT = DIAG_VSC + ' timedout waiting for controller'
RESTART = f'Bluetooth error - restarting {{ build=release, reason=3602, context="{DIAG_VSC}" }}'
NEEDED = ('supported_commands_le_bytes', 'le_features_le_bytes')
PREFIXES = ('command supported mask is:', 'LE local supported features')


def controller_signatures(paths):
    if len(paths) < 2:
        raise ValueError('need two independent closed MT6653 captures')
    # Distinct files alone are not independent captures: reject copied bytes
    # or hard links. Pairing and addresses are not decoded or reported.
    seen = set()
    expected = None
    for path in paths:
        with path.open('rb') as f:
            raw = f.read(16 * 1024 * 1024 + 1)
        if len(raw) > 16 * 1024 * 1024:
            raise ValueError('capture exceeds 16 MiB diagnostic input limit')
        unique = hashlib.sha256(raw).digest()
        if unique in seen:
            raise ValueError('duplicate input capture')
        seen.add(unique)
        record = facts(raw)
        c = record['controller']
        if (record['reset_epochs'] < 1 or record['dropped'] or record['truncated']
                or record['read_errors'] or record['unfinished_reads']
                or c.get('manufacturer') != VERSION_COMPANY
                or any(key not in c for key in NEEDED)):
            raise ValueError('capture lacks successful MT6653 baseline reads in one reset epoch')
        required_fields = ('hci_version', 'hci_revision', 'lmp_version', 'lmp_subversion', *NEEDED)
        if expected is not None and any(expected[k] != c[k] for k in required_fields):
            raise ValueError('controller baselines disagree')
        expected = c
    return tuple(bytes.fromhex(expected[k]) for k in NEEDED)


def event(message):
    m = message.strip()
    fixed = {BOOTING: 'booting', REPLY: 'reply', STACK: 'stack', BCM: 'bcm',
             BAD_SIZE: 'bad_size', TIMEOUT: 'timeout', RESTART: 'restart'}
    if m in fixed:
        return fixed[m], None
    if INFO.match(m):
        return 'bcm_before_version_observed', None
    v = VSC.fullmatch(m)
    if v and v[1] == 'FCE2':
        return 'fce2', None
    for i, prefix in enumerate(PREFIXES):
        if m.startswith(prefix):
            try:
                payload = bytes.fromhex(m[len(prefix):])
            except ValueError:
                payload = b''
            return ('supported_commands', 'le_features')[i], payload
    return None, None


def analyze(path, expected):
    counts = Counter()
    traces = {}
    boot = None
    for line in rows(path, counts):
        if b'bluetoothd' not in line:
            continue
        try:
            rec = json.loads(line)
        except (ValueError, UnicodeDecodeError):
            counts['invalid_record'] += 1
            continue
        if not isinstance(rec, dict) or rec.get('process') != STOCK:
            continue
        uuid = rec.get('process_uuid')
        if not isinstance(uuid, str) or uuid.replace('-', '').upper() != STOCK_UUID[STOCK]:
            counts['other_binary'] += 1
            continue
        this_boot = rec.get('boot_uuid')
        if not isinstance(this_boot, str) or not BOOT_UUID.fullmatch(this_boot):
            counts['invalid_record'] += 1
            continue
        this_boot = this_boot.replace('-', '').upper()
        if boot is None:
            boot = this_boot
        elif this_boot != boot:
            raise ValueError('unified log contains more than one boot for the stock daemon')
        message = rec.get('message')
        if not isinstance(message, str):
            continue
        kind, payload = event(message)
        if kind is None:
            continue
        pid, stamp = rec.get('pid'), rec.get('time')
        if (type(pid) is not int or pid <= 0 or type(stamp) not in (int, float)
                or not 0 < stamp < 4e18):
            counts['invalid_record'] += 1
            continue
        if pid not in traces:
            if len(traces) >= MAX_ATTEMPTS:
                raise ValueError('unexpectedly many daemon process attempts')
            traces[pid] = []
        trace = traces[pid]
        if len(trace) >= MAX_EVENTS_PER_ATTEMPT:
            raise ValueError('unexpectedly many tracked events for one daemon PID')
        trace.append((stamp, kind, payload))

    for trace in traces.values():
        # Archived chunks can be delivered out of file order. Compare time
        # within a single boot and daemon process, never between files/PIDs.
        a, fce2, ambiguous = {}, 0, False
        for stamp, kind, payload in sorted(trace, key=lambda e: e[0]):
            if 'restart' in a:
                ambiguous = True
                break
            if kind == 'fce2':
                fce2 += 1
                if fce2 == 2:
                    a[kind] = stamp
                elif fce2 > 2:
                    ambiguous = True
                continue
            if payload is not None:
                previous = a.get(kind + '_data')
                if previous is not None and previous != payload:
                    ambiguous = True
                a[kind + '_data'] = payload
            a.setdefault(kind, stamp)
        if ambiguous:
            counts['ambiguous_attempts'] += 1
            continue
        if 'bcm_before_version_observed' in a:
            if 'reply' not in a:
                counts['bcm_observed_without_boot_reply'] += 1
            elif a['bcm_before_version_observed'] < a['reply']:
                counts['bcm_observed_before_boot_reply'] += 1
        matched = all(a.get(k + '_data') == e for k, e in
                      zip(('supported_commands', 'le_features'), expected))
        broadcom = 'bcm' in a
        if broadcom:
            counts['bcm_vendor_table'] += 1
        if matched:
            counts['standard_hci_matches_mt6653'] += 1
        # Optional exact chain helps separate unrelated restarts:
        # both supported-command/feature responses precede vendor init.
        seq = ('stack', 'bcm', 'fce2', 'bad_size', 'timeout', 'restart')
        if (matched and all(k in a for k in seq) and
                max(a['supported_commands'], a['le_features']) < a['stack'] and
                all(a[left] < a[right] for left, right in zip(seq, seq[1:]))):
            counts['mt6653_hci_bcm_vendor_restart'] += 1

    return {
        'counts': dict(counts),
        'vendor_path': ('incompatible_vendor_selected'
                        if counts['mt6653_hci_bcm_vendor_restart']
                        else 'not_established'),
        'system_scan_pairing_audio_verified': False,
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--hci', type=Path, action='append', required=True,
                   help='independent original Android H4 btsnoop capture; provide at least two')
    p.add_argument('--unified', type=Path, required=True, help='one saved stock-daemon JSONL boot')
    args = p.parse_args()
    try:
        status = analyze(args.unified, controller_signatures(args.hci))
    except (OSError, ValueError) as exc:
        p.error(getattr(exc, 'strerror', None) or str(exc))
    print(json.dumps(status, sort_keys=True, indent=2))


if __name__ == '__main__':
    main()

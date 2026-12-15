#!/usr/bin/env python3
"""Read already captured Bluetooth logs; emit only allowlisted counts.

No live facilities, changes, addresses, keys, media, or raw messages. USB
ordering matters; unified log supplies stock boot-script counts separately.
Callers must select files from the same boot. A supervised route/listening or
pairing observation is never inferred from controller traffic.
"""
import argparse
from collections import Counter
import json
from pathlib import Path
import re

RADIO = re.compile(
    rb'X9 BT EVIDENCE g=(\d{1,10}) kind=(tx-command|tx-data|rx-data|reset-complete|command-status|'
    rb'classic-report|le-report|classic-link|le-link|disconnect|authentication|encrypted|'
    rb'encryption-off|classic-key-event|simple-pairing|sync-link) code=([0-9a-f]{4}) status=([0-9a-f]{2})\s*$')
CHANNEL = b'X9 BT: UART.SK channel ready=1'
STOCK_UUID = {
    '/usr/sbin/BlueTool': '4D871095178B3F28BF3804DE8CA22BE6',
    '/usr/sbin/bluetoothd': '8E49197BE6BC3F3BA8D3DF4BEDD37F01',
}
FIRMWARE = b'X9 BT: complete firmware session chip=6653 baud=24000000 driver-own verified'
BLUE = {
    '/usr/sbin/BlueTool': {
        'entered fwPos == NO_FW_FOUND': 'stock_no_fw_found',
    },
    '/usr/sbin/bluetoothd': {
        'HCI Transport is set to H4': 'stock_h4_selected',
        'BlueTool timed out running boot script!': 'stock_boot_timeout',
        'BlueTool finished running boot script': 'stock_boot_reply',
    }
}
RECORD_LIMIT = 64 * 1024


def rows(path, e):
    """Skip, drain and count oversized records, without buffering a full log."""
    with path.open('rb') as f:
        while line := f.readline(RECORD_LIMIT):
            if len(line) == RECORD_LIMIT and not line.endswith(b'\n'):
                e['oversize_record'] += 1
                while line and not line.endswith(b'\n'):
                    line = f.readline(RECORD_LIMIT)
            else:
                yield line


def usb(path, counters):
    generations = {}
    channel = False
    for line in rows(path, counters):
        if FIRMWARE in line:
            counters['board_firmware_ready'] += 1
        if b'X9 BT: UART.SK control register errno=' in line:
            counters['uartsk_registered' if b'control register errno=0' in line
                     else 'uartsk_register_failed'] += 1
        if CHANNEL in line:
            counters['uartsk_channel_ready'] += 1
            channel = True
        if b'X9 BT: UART.SK first RX published' in line:
            counters['uartsk_rx_published'] += 1
        if b'X9 BT USER:' in line and b'X9 BlueTool27: script=boot errno=' in line:
            counters['adapter_boot_ok' if b'script=boot errno=0' in line
                     else 'adapter_boot_failed'] += 1
        if b'X9 BT EVIDENCE limit reached' in line:
            counters['trace_limit'] += 1
        match = RADIO.search(line)
        if not match or not channel:
            continue
        epoch, name, code, status = match.groups()
        code, status = int(code, 16), int(status, 16)
        name = name.decode('ascii')
        if len(generations) >= 512 and epoch not in generations:
            counters['discarded_epoch'] += 1
            continue
        g = generations.setdefault(epoch, Counter())
        if name == 'tx-command' and code == 0x0c03:
            g['tx_reset'] += 1
        if name == 'reset-complete' and code == 0x0c03 and not status and g['tx_reset']:
            g['reset_round_trip'] += 1
        if status:
            counters['controller_event_failure'] += 1
            continue
        if name in ('classic-report', 'le-report', 'authentication', 'encrypted',
                    'classic-key-event', 'simple-pairing', 'sync-link'):
            g[name] += 1
        elif name.endswith('-link'):
            g[name] += 1
            if g['link_then_disconnect']:
                g['later_link_same_channel'] += 1
        elif name == 'disconnect' and (g['le-link'] or g['classic-link']):
            g['link_then_disconnect'] += 1
        elif name in ('rx-data', 'tx-data') and code in (2,3,5):
            g[name + '-' + {2:'acl',3:'sco',5:'iso'}[code]] += 1
    # Never emit the generation identifiers or imply same accessory identity.
    return list(generations.values())


def disk(path, counters):
    for line in rows(path, counters):
        if b'BlueTool' not in line and b'bluetoothd' not in line:
            continue
        try:
            rec = json.loads(line)
        except (ValueError, UnicodeDecodeError):
            counters['malformed_unified_record'] += 1
            continue
        if not isinstance(rec, dict):
            continue
        p = rec.get('process')
        if not isinstance(p, str) or p not in STOCK_UUID:
            continue
        uuid = rec.get('process_uuid')
        if not isinstance(uuid, str) or uuid.replace('-', '').upper() != STOCK_UUID[p]:
            counters['nonstock_process_record'] += 1
            continue
        m = rec.get('message')
        if not isinstance(m, str):
            continue
        for signature, key in BLUE[p].items():
            if signature in m:
                counters[key] += 1


def report(usb_path, disk_path=None):
    counts = Counter()
    epochs = usb(usb_path, counts)
    if disk_path:
        disk(disk_path, counts)
    if counts['board_firmware_ready'] != 1:
        first = 'firmware_not_established_or_multiple_boots'
    elif not counts['uartsk_channel_ready'] and not counts['stock_boot_reply'] and counts['stock_boot_timeout']:
        first = 'stock_boot_script'
    elif not counts['uartsk_channel_ready']:
        first = 'uartsk_channel'
    elif not any(g['reset_round_trip'] for g in epochs):
        first = 'drained_tx_and_matching_rx'
    elif not counts['uartsk_rx_published']:
        first = 'rx_publication'
    else:
        first = 'supervised_device_acceptance'
    return {
        'schema': 1,
        'first_unverified': first,
        'counts': dict(counts),
        'channel_evidence': [dict(g) for g in epochs],
        'acceptance_requires_supervised_test': [
            'Settings discovery of the authorized accessory',
            'bond, confirmed same-device disconnect/reconnect and persistence',
            'native A2DP output route and heard playback',
            'native HFP input/output and verified microphone/audio (if supported)',
        ],
        'capture_supplied_as_same_boot': bool(disk_path),
        'notes': 'HCI evidence and RX publication are not observed pairing, reconnect, or audio.',
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--usb', type=Path, required=True)
    parser.add_argument('--unified', type=Path, help='corresponding one-boot JSONL log')
    args = parser.parse_args()
    try:
        print(json.dumps(report(args.usb, args.unified), indent=2, sort_keys=True))
    except OSError as exc:
        parser.error(exc.strerror)


if __name__ == '__main__':
    main()

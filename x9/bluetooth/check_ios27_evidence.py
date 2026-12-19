#!/usr/bin/env python3
"""Read already captured Bluetooth logs; emit only allowlisted counts.

No live facilities, changes, addresses, keys, media, or raw messages. USB
ordering matters; unified log supplies stock bootstrap and restart counts.
Callers must select files from the same boot. A supervised route/listening or
pairing observation is never inferred from controller traffic.
"""
import argparse
from collections import Counter
import json
from pathlib import Path
import re

RADIO = re.compile(
    rb'PLJ110 BT EVIDENCE g=(\d{1,10}) kind=(tx-command|tx-data|rx-data|reset-complete|command-status|'
    rb'classic-report|le-report|classic-link|le-link|disconnect|authentication|encrypted|'
    rb'encryption-off|classic-key-event|simple-pairing|sync-link) code=([0-9a-f]{4}) status=([0-9a-f]{2})\s*$')
CHANNEL = b'PLJ110 BT: UART.SK channel ready=1'
PUBLISHED = re.compile(
    rb'PLJ110 BT: UART.SK first RX published generation=(\d{1,10}) bytes=[1-9]\d{0,9}\s*$')
RELOAD_FAILED = re.compile(rb'PLJ110 BT: dynamic FW section \d+ failed errno=[1-9]\d*\b')
DIAG_VSC = 'BD_VSC_OLYMPIC_SET_DIAG_DEBUG_EVENT_BEHAVIOR'
STOCK_UUID = {
    '/usr/sbin/BlueTool': '4D871095178B3F28BF3804DE8CA22BE6',
    '/usr/sbin/bluetoothd': '8E49197BE6BC3F3BA8D3DF4BEDD37F01',
}
FIRMWARE = b'PLJ110 BT: complete firmware session chip=6653 baud=24000000 driver-own verified'
BLUE = {
    '/usr/sbin/BlueTool': {
        'entered fwPos == NO_FW_FOUND': 'stock_no_fw_found',
    },
    '/usr/sbin/bluetoothd': {
        'HCI Transport is set to H4': 'stock_h4_selected',
        'BlueTool timed out running boot script!': 'stock_boot_timeout',
        'BlueTool finished running boot script': 'stock_boot_reply',
        'BCM_4399 supports the following VSCs': 'stock_bcm4399_selection',
        DIAG_VSC + ' timedout waiting for controller': 'stock_diag_vsc_timeout',
        'Bluetooth error - restarting { build=release, reason=3602, '
        f'context="{DIAG_VSC}" }}': 'stock_diag_vsc_restart',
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
    generations = []
    channel = False
    current = published = None
    reset_state = 'idle'
    g = None
    for line in rows(path, counters):
        if FIRMWARE in line:
            counters['board_firmware_ready'] += 1
        if b'PLJ110 BT: UART.SK control register errno=' in line:
            counters['uartsk_registered' if b'control register errno=0' in line
                     else 'uartsk_register_failed'] += 1
        if RELOAD_FAILED.search(line):
            counters['dynamic_reload_failed'] += 1
        if b'PLJ110 BT: UART.SK channel ready=' in line:
            # Even the same generation number cannot bridge two channels.
            channel = line.rstrip().endswith(CHANNEL)
            if channel:
                counters['uartsk_channel_ready'] += 1
            current = published = g = None
            reset_state = 'idle'
        publication = PUBLISHED.search(line)
        if channel and publication:
            counters['uartsk_rx_published'] += 1
            published = publication[1]
        if b'PLJ110 BT USER:' in line and b'PLJ110 BlueTool27: script=boot errno=' in line:
            counters['adapter_boot_ok' if b'script=boot errno=0' in line
                     else 'adapter_boot_failed'] += 1
        if b'PLJ110 BT EVIDENCE limit reached' in line:
            counters['trace_limit'] += 1
        match = RADIO.search(line)
        if not match or not channel:
            continue
        epoch, name, code, status = match.groups()
        code, status = int(code, 16), int(status, 16)
        name = name.decode('ascii')
        if current is None and len(generations) < 512:
            current = epoch
            g = Counter()
            generations.append(g)
        if current != epoch:
            counters['discarded_epoch'] += 1
            continue
        if code == 0x0c03:
            if name == 'tx-command' and not status:
                g['tx_reset'] += 1
                reset_state = 'pending'
            elif reset_state == 'pending' and (
                    name == 'reset-complete' or (name == 'command-status' and status)):
                reset_state = 'failed' if status else 'complete'
                if not status:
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
    # Historical channels are still useful for diagnosis, not acceptance.
    return generations, reset_state == 'complete', current is not None and current == published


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
    epochs, reset, published = usb(usb_path, counts)
    if disk_path:
        disk(disk_path, counts)
    if counts['board_firmware_ready'] != 1:
        first = 'firmware_not_established_or_multiple_boots'
    elif counts['dynamic_reload_failed']:
        first = 'dynamic_firmware_reload'
    elif counts['stock_diag_vsc_restart'] or counts['stock_diag_vsc_timeout']:
        # Stock bluetoothd's explicit failure, not an assumed meaning of
        # event 0x0f (Command Status) or a vendor opcode in a USB dump.
        first = 'stock_vendor_initialization'
    elif not counts['uartsk_channel_ready'] and not counts['stock_boot_reply'] and counts['stock_boot_timeout']:
        first = 'stock_boot_script'
    elif not counts['uartsk_channel_ready']:
        first = 'uartsk_channel'
    elif not reset:
        first = 'drained_tx_and_matching_rx'
    elif not published:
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

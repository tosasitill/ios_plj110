#!/usr/bin/env python3
"""Count service failures in a time-bounded, compact UTC 'log show' export.

Only counters, times and chipset types are retained. Never export user
identifiers, raw messages, image names, provisioning data or audio samples.
"""
import argparse
from collections import Counter
from datetime import datetime
import json
from pathlib import Path
import re

STAMP = re.compile(r'^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}$')
CHIP = re.compile(r'\bCHIPID=(0x[\da-fA-F]+)\b')
STATUS = re.compile(r'VA Init Status: (\d+)')
EVENTS = {
    'CommCenter': {
        'first_stage': 'Querying first stage',
        'no_manifest': 'hasManifestSource() = 0',
        'unpersonalized': 'END(kBBUReturnUnPersonalizedImageError): bootup',
    },
    'audiomxd': {
        'speaker_active': 'Speaker Transport Type:',
        'actuator_active': 'Actuator Transport Type:',
        'dsp_config_error': 'Exception getting configuration data from',
        'no_haptics_vad': 'Could not find haptics VAD',
        'no_virtual_device': 'vaemGetVirtualAudioDeviceIDs: No Audio Device Available',
    },
    'iconservicesagent': {
        'ci_stitch_error': 'stitched libraries are not supported',
        'renderbox_error': 'command buffer error:',
        'transparent': 'fully transparent image',
    },
}


def summarize(lines, start, end):
    counts, types, statuses = Counter(), Counter(), Counter()
    first = last = None
    for line in lines:
        stamp = line[:23]
        if not STAMP.fullmatch(stamp) or not start <= stamp < end:
            continue
        fields = line[24:].split(None, 2)
        if len(fields) < 3:
            continue
        process = fields[1].partition('[')[0]
        if process not in EVENTS:
            continue
        message = fields[2]
        if process == 'CommCenter' and '[com.apple.telephony.abm:bbu]' not in message:
            continue
        first = stamp if first is None else min(first, stamp)
        last = stamp if last is None else max(last, stamp)
        if process == 'CommCenter':
            if match := CHIP.search(message):
                types[match[1].lower()] += 1
        if process == 'audiomxd' and (match := STATUS.search(message)):
            statuses[match[1]] += 1
        for key, pattern in EVENTS[process].items():
            if pattern in message:
                counts[key] += 1
    return dict(first_utc=first, last_utc=last, events=counts, chip_types=types, va_status=statuses)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    for option in ('--start', '--end'):
        parser.add_argument(option, required=True, type=datetime.fromisoformat, help='UTC ISO timestamp without timezone')
    args = parser.parse_args()
    if args.start.tzinfo or args.end.tzinfo or args.start >= args.end:
        parser.error('provide increasing UTC times without offsets')
    with args.log.open(errors='replace') as stream:
        print(json.dumps(summarize(stream, args.start.isoformat(' ', 'milliseconds'),
                                   args.end.isoformat(' ', 'milliseconds')), indent=2))

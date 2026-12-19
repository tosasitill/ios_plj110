#!/usr/bin/env python3
"""Append-only bplist00 delta generator for 24A446 /System/Library/xpc/launchd.plist.

Follows plj110/bluetooth/launch_cache.py: keeps every original object and offset
byte-for-byte, appends only the org.unixnu.anisetted and org.unixnu.corefp-helper
LaunchDaemons entries (plus the new LaunchDaemons dict and root dict), and emits
a tiny C header containing ONLY the appended bytes/offsets/trailer (zero Apple
binary bytes in Git or the kernel image).
"""
from __future__ import annotations

import argparse
import hashlib
import io
import plistlib
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_INPUT = ROOT / '.local/plj110/ios27/launchd.plist'
DEFAULT_HEADER = ROOT / 'plj110/kernel/generated/plj110_launchcache27.inc'

EXPECTED_SHA256 = 'd207fd6fc7ab9bfb77455aa9e8e7da2c0db94519243862154e63b1839aaf7762'
EXPECTED_SIZE = 2474924
EXPECTED_OFFSET_SIZE = 4
EXPECTED_REF_SIZE = 4
EXPECTED_NUM_OBJECTS = 85392
EXPECTED_TOP_OBJECT = 0
EXPECTED_TABLE_OFFSET = 2133324

ANISETTED_KEY = '/System/Library/LaunchDaemons/org.unixnu.anisetted.plist'
ANISETTED_JOB = {
    'EnablePressuredExit': False,
    'ExitTimeOut': 3,
    'JetsamProperties': {
        'ActiveSoftMemoryLimit': 48,
        'InactiveHardMemoryLimit': 32,
        'JetsamMemoryLimit': 48,
        'JetsamPriority': 100,
    },
    'KeepAlive': True,
    'Label': 'org.unixnu.anisetted',
    'ProcessType': 'Adaptive',
    'ProgramArguments': ['/private/var/plj110/apple-auth/libexec/unixnu-anisetted'],
    'RunAtLoad': True,
    'StandardErrorPath': '/private/var/log/unixnu-anisetted.log',
    'StandardOutPath': '/private/var/log/unixnu-anisetted.log',
    'ThrottleInterval': 1,
    'UserName': 'root',
}

COREFP_KEY = '/System/Library/LaunchDaemons/org.unixnu.corefp-helper.plist'
COREFP_JOB = {
    'Label': 'org.unixnu.corefp-helper',
    'ProgramArguments': [
        '/private/var/plj110/corefp/bin/unixnu-corefp-helper',
        '--socket',
        '/private/var/run/unixnu-corefp-helper.sock',
        '--adi-root',
        '/private/var/db/unixnu-corefp',
        '--lib',
        '/private/var/db/unixnu-corefp/lib/libCoreFP.so',
    ],
    'RunAtLoad': True,
    'KeepAlive': {'SuccessfulExit': False},
    'StandardErrorPath': '/private/var/log/unixnu-corefp-helper.log',
    'StandardOutPath': '/private/var/log/unixnu-corefp-helper.log',
}


def build_delta(original: bytes):
    if len(original) != EXPECTED_SIZE:
        raise ValueError(f'unexpected launchd.plist size {len(original)} != {EXPECTED_SIZE}')
    digest = hashlib.sha256(original).hexdigest()
    if digest != EXPECTED_SHA256:
        raise ValueError(f'unexpected launchd.plist sha256 {digest} != {EXPECTED_SHA256}')
    w, r, cnt, root, tbl = struct.unpack('>6xBBQQQ', original[-32:])
    if (w, r, cnt, root, tbl) != (
        EXPECTED_OFFSET_SIZE,
        EXPECTED_REF_SIZE,
        EXPECTED_NUM_OBJECTS,
        EXPECTED_TOP_OBJECT,
        EXPECTED_TABLE_OFFSET,
    ):
        raise ValueError(f'unexpected bplist00 geometry: {(w, r, cnt, root, tbl)}')

    parser = plistlib._BinaryPlistParser(dict)
    old = parser.parse(io.BytesIO(original))
    for ref in range(cnt):
        parser._read_object(ref)

    daemons = dict(old['LaunchDaemons'])
    if ANISETTED_KEY in daemons or COREFP_KEY in daemons:
        raise ValueError('unixnu jobs already present in input launchd.plist')
    daemons[ANISETTED_KEY] = ANISETTED_JOB
    daemons[COREFP_KEY] = COREFP_JOB
    new = dict(old, LaunchDaemons=daemons)

    stream = io.BytesIO()
    stream.write(original[:tbl])
    writer = plistlib._BinaryPlistWriter(stream, sort_keys=False, skipkeys=False)
    writer._objlist = list(parser._objects)
    writer._objtable = {}
    writer._objidtable = {}
    for ref, obj in enumerate(writer._objlist):
        if isinstance(obj, plistlib._scalars):
            writer._objtable[(type(obj), obj)] = ref
        else:
            writer._objidtable[id(obj)] = ref
    writer._flatten(new)

    appended = writer._objlist[cnt:]
    total = len(writer._objlist)
    if plistlib._count_to_size(total) > r:
        raise ValueError('ref width would change')
    writer._ref_size = r
    writer._ref_format = plistlib._BINARY_FORMAT[r]
    writer._object_offsets = list(parser._object_offsets) + [0] * len(appended)
    for obj in appended:
        writer._write_object(obj)

    new_tbl = stream.tell()
    if plistlib._count_to_size(new_tbl) > w:
        raise ValueError('offset width would change')
    appended_objs = stream.getvalue()[tbl:]
    appended_offsets = writer._object_offsets[cnt:]
    new_trailer = struct.pack('>6xBBQQQ', w, r, total, writer._getrefnum(new), new_tbl)

    # Full verification using stdlib plistlib
    full = (
        original[:tbl]
        + appended_objs
        + original[tbl : tbl + cnt * w]
        + struct.pack('>' + 'I' * len(appended_offsets), *appended_offsets)
        + new_trailer
    )
    parsed = plistlib.loads(full)
    if parsed['LaunchDaemons'][ANISETTED_KEY] != ANISETTED_JOB:
        raise ValueError('round-trip mismatch for anisetted')
    if parsed['LaunchDaemons'][COREFP_KEY] != COREFP_JOB:
        raise ValueError('round-trip mismatch for corefp-helper')
    if len(parsed['LaunchDaemons']) != len(old['LaunchDaemons']) + 2:
        raise ValueError('unexpected LaunchDaemons count after append')
    return appended_objs, appended_offsets, new_trailer, full


def c_array(name: str, data: bytes) -> str:
    lines = [f'static const uint8_t {name}[] = {{']
    for i in range(0, len(data), 16):
        lines.append('    ' + ''.join(f'0x{b:02x},' for b in data[i : i + 16]))
    lines.append('};')
    return '\n'.join(lines)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--input', type=Path, default=DEFAULT_INPUT)
    ap.add_argument('--header', type=Path, default=DEFAULT_HEADER)
    args = ap.parse_args()

    original = args.input.read_bytes()
    objs, offs, trailer, full = build_delta(original)
    off_bytes = struct.pack('>' + 'I' * len(offs), *offs)
    full_sha = hashlib.sha256(full).digest()

    header = '\n'.join([
        '/* Generated by plj110/apple-auth/launch_cache27.py; append-only delta only (no Apple bytes). */',
        '#define PLJ110_LAUNCHCACHE27_READY 1',
        f'#define PLJ110_LAUNCHCACHE27_ORIG_SIZE {EXPECTED_SIZE}u',
        f'#define PLJ110_LAUNCHCACHE27_ORIG_TABLE {EXPECTED_TABLE_OFFSET}u',
        f'#define PLJ110_LAUNCHCACHE27_ORIG_OBJECTS {EXPECTED_NUM_OBJECTS}u',
        f'#define PLJ110_LAUNCHCACHE27_ORIG_TABLE_BYTES {EXPECTED_NUM_OBJECTS * EXPECTED_OFFSET_SIZE}u',
        f'#define PLJ110_LAUNCHCACHE27_NEW_SIZE {len(full)}u',
        f'#define PLJ110_LAUNCHCACHE27_NEW_OBJECTS {EXPECTED_NUM_OBJECTS + len(offs)}u',
        c_array('plj110_lc27_orig_trailer', original[-32:]),
        c_array('plj110_lc27_appended_objs', objs),
        c_array('plj110_lc27_appended_offs', off_bytes),
        c_array('plj110_lc27_new_trailer', trailer),
        c_array('plj110_lc27_full_sha', full_sha),
        '',
    ])
    args.header.parent.mkdir(parents=True, exist_ok=True)
    args.header.write_text(header)
    print(
        f'launch_cache27: orig={len(original)} -> new={len(full)} '
        f'appended_objs={len(objs)}B appended_offs={len(offs)} ({len(off_bytes)}B) '
        f'new_sha256={full_sha.hex()[:16]}'
    )


if __name__ == '__main__':
    main()

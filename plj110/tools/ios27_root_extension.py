#!/usr/bin/env python3
"""Append one new pinned+immutable file to the iOS 27 APFS root window.

User approval 2026-12-12: grow the 9.5 GiB 24A446 container to 32 GiB in
place. This only allocates the file (pinfile O_EXCL create + chattr +i),
captures its live extents and writes a NEW private manifest with
extension_policy. No raw writes: the blocks keep their old contents until the
kernel asks APFS to grow (patch 0042, plj110_rootgrow=1). Existing files are only
read and must be identical before and after.

  ios27_root_extension.py --manifest OLD --out NEW --size-mib N [--serial S] --yes
  --adopt: the file already exists (a previous run stopped after creation).
"""
import argparse
import copy
import json
import os
from pathlib import Path
import shlex
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from apfs_userdata import adb_serial, reclassify  # noqa: E402
from ios27_root_manifest import DIR, PINFILE, ROOT, adb, apfs_container, capture, header  # noqa: E402
from ufs_root_manifest import adt_protected, device, load, validate  # noqa: E402

FILE = DIR + '/ios27-24a446-os-extension-1.img'


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--manifest', type=Path, required=True)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--size-mib', type=int, required=True)
    ap.add_argument('--serial')
    ap.add_argument('--adopt', action='store_true')
    ap.add_argument('--yes', action='store_true')
    a = ap.parse_args()
    if not a.yes:
        raise ValueError('explicit user approval and --yes are required')
    out = a.out.resolve()
    if not out.is_relative_to((ROOT / '.local').resolve()) or out.exists():
        raise ValueError('output must be a new file inside .local')
    if not 1024 <= a.size_mib <= 32768 or a.size_mib % 2:
        raise ValueError('extension size must be an even number of MiB in 1..32 GiB')
    old = load(a.manifest, native=True)
    if old.get('root_kind') != 'apfs-container-24A446' or old.get('extension_policy'):
        raise ValueError('requires the 24A446 APFS root manifest without an extension')
    serial = adb_serial(a.serial)
    blocks = old['partition_blocks']
    policies = [old] + [old[k] for k in ('log_policy', 'firmware_policy', 'apfs_policy') if old.get(k)]

    def live():
        state = {}
        for p in policies:
            now = capture(serial, p['device_file'], blocks)
            if any(now[k] != p[k] for k in ('inode', 'bytes', 'extents')):
                raise ValueError(p['device_file'] + ': identity or map changed since the manifest')
            state[p['device_file']] = now
        return state

    before = live()
    size, nx_uuid = apfs_container(header(serial, old['device_file']))
    if size != old['bytes'] or nx_uuid[:8].hex() != old['volume_uuid_hex']:
        raise ValueError('root container identity/size mismatch')
    q = shlex.quote(FILE)
    want = a.size_mib << 20
    if not a.adopt:
        free = int(adb(serial, 'df -k /data/local/tmp | tail -n 1').split()[3])
        if free * 1024 < want + (32 << 30):
            raise ValueError('refusing to leave Android less than 32 GiB free')
        adb(serial, f'test ! -e {q} && test ! -L {q}')
        print(f'creating {a.size_mib} MiB pinned file...', flush=True)
        adb(serial, f'{PINFILE} create {q} {a.size_mib}')
        adb(serial, f'chattr +i {q}')
    ext = capture(serial, FILE, blocks)
    if ext['bytes'] != want:
        raise ValueError('extension size mismatch')
    used = sorted((e['partition_block'], e['blocks']) for s in list(before.values()) + [ext] for e in s['extents'])
    if any(x + n > y for (x, n), (y, _) in zip(used, used[1:])):
        raise ValueError('extension overlaps a live dedicated file')
    result = copy.deepcopy(old)
    # F2FS just gave these blocks to this file, so any historical reservation
    # on them belongs to a file that no longer exists.
    result['write_policy']['protected_extents'] = reclassify(old['write_policy']['protected_extents'], ext['extents'])
    result['extension_policy'] = {'version': 1, 'kind': 'dedicated-root-extension', 'pinned': True,
                                  'immutable': True, **ext}
    validate(result, native=True)
    if live() != before:
        raise ValueError('an existing file changed during allocation')
    total, runs = device(result)
    os.umask(0o077)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(result, indent=2) + '\n')
    print(f'device {old["bytes"]} + {want} = {total} B, {len(runs)}/16384 root extents, '
          f'{len(adt_protected(result))}/32768 protected runs')
    print('wrote', out)


if __name__ == '__main__':
    main()

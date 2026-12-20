#!/usr/bin/env python3
"""Build the private native-UFS root manifest for the iOS 27 (24A446) APFS root.

User decision 2026-12-12: boot the 24A446 userland instead of the 20H392 one.
The two raw APFS containers were downloaded, decrypted and written on the
phone (plj110/tools/pinned_image_install.sh) into new pinned+immutable files:

  root window   ios27-24a446-os.img          System volume (unsealed), read-write
  apfs window   ios27-24a446-cryptex-os.img  SystemOS cryptex (sealed), read-only

This tool only reads over adb (stat/lsattr/pinfile status/extents/rawreadat)
and writes one JSON file under .local. It re-captures each file's live
identity and extents, checks the base manifest's log and baseband files are
unchanged, reclassifies historical protected reservations that f2fs has
since handed to the two new immutable files (the same proof as
apfs_userdata.py provision, user-approved 2026-11-28), and validates the
result (overlap, bounds) with ufs_root_manifest.validate.
"""
import argparse
import copy
import datetime
import hashlib
import json
import os
import re
import shlex
import struct
import subprocess
import sys
import uuid
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from ufs_manifest import extents as android_to_partition  # noqa: E402
from ufs_root_manifest import validate  # noqa: E402
from apfs_userdata import reclassify  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
DEVICE = '/dev/block/sdc100'
PINFILE = '/data/local/tmp/plj110-ios-pan92-20261027-1215/pinfile'
DIR = '/data/local/tmp/plj110-ios27-24a446/pinned'
OS_FILE = DIR + '/ios27-24a446-os.img'
CRYPTEX_FILE = DIR + '/ios27-24a446-cryptex-os.img'


def provisioned_pinfile(manifest):
    """Use the helper beside the pinned firmware, even after a host rename."""
    firmware = manifest.get('firmware_policy', {}).get('device_file')
    if not firmware:
        return PINFILE
    directory = Path(firmware).parent
    if not re.fullmatch(r'/data/local/tmp/[a-z0-9]+-ios-pan92-20261027-1215', str(directory)):
        raise ValueError('unexpected Android firmware reservation directory')
    return str(directory / 'pinfile')


def adb(serial, command):
    p = subprocess.run(['adb', '-s', serial, 'exec-out', 'su', '-c', command], capture_output=True, timeout=600)
    if p.returncode:
        raise RuntimeError('adb failed: ' + command + ': ' + p.stderr.decode(errors='replace')[-400:])
    return p.stdout


def capture(serial, path, partition_blocks, *, pinfile=PINFILE):
    q = shlex.quote(path)
    tool = shlex.quote(pinfile)
    lines = adb(serial, f'stat -c "%i %s %f" {q} && lsattr {q} && {tool} status {q}').decode().splitlines()
    inode, size, mode = lines[0].split()
    if (int(mode, 16) & 0o170000) != 0o100000:
        raise ValueError(path + ': not a regular file')
    if 'i' not in lines[1].split()[0] or ': pinned (GC move failures 0)' not in lines[2]:
        raise ValueError(path + ': pin/immutable protection missing or GC move failures')
    table = json.loads(adb(serial, f'{tool} extents {q} --json'))
    return {'device_file': path, 'inode': int(inode), 'bytes': int(size), 'android_extents': table,
            'extents': android_to_partition(table, partition_blocks)['extents']}


def header(serial, path, length=65536):
    data = adb(serial, f'{PINFILE} rawreadat {shlex.quote(path)} {DEVICE} 0 {length} 2>/dev/null')
    if len(data) != length:
        raise ValueError(path + ': short raw header read')
    return data


def apfs_container(data):
    if data[32:36] != b'NXSB':
        raise ValueError('block 0 is not an APFS container superblock')
    block, count = struct.unpack_from('<IQ', data, 36)
    return block * count, data[0x48:0x58]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--base', type=Path, required=True, help='previous native root manifest (geometry, log, bbfw, reservations)')
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--serial', required=True)
    ap.add_argument('--os-sha256', required=True)
    ap.add_argument('--cryptex-sha256', required=True)
    ap.add_argument('--system-volume-uuid', required=True)
    ap.add_argument('--cryptex-volume-uuid', required=True)
    a = ap.parse_args()
    out = a.out.resolve()
    if not out.is_relative_to((ROOT / '.local').resolve()) or out.exists():
        raise ValueError('output must be a new file inside .local')
    base = json.loads(a.base.read_text())
    blocks = base['partition_blocks']

    # Live dedicated files that stay: disk log and external baseband pack.
    for key in ('log_policy', 'firmware_policy'):
        policy = base.get(key)
        if policy:
            live = capture(a.serial, policy['device_file'], blocks)
            if live['inode'] != policy['inode'] or live['extents'] != policy['extents'] or live['bytes'] != policy['bytes']:
                raise ValueError(key + ' file identity or map changed since the base manifest')

    root = capture(a.serial, OS_FILE, blocks)
    cryptex = capture(a.serial, CRYPTEX_FILE, blocks)
    head = header(a.serial, OS_FILE)
    size, nx_uuid = apfs_container(head)
    if size != root['bytes']:
        raise ValueError('OS container size differs from its file')
    csize, _ = apfs_container(header(a.serial, CRYPTEX_FILE, 4096))
    if csize != cryptex['bytes']:
        raise ValueError('cryptex container size differs from its file')

    result = {k: copy.deepcopy(base[k]) for k in ('schema', 'lun', 'partition_first', 'partition_blocks',
                                                   'partition_guid_hex', 'device_serial')}
    result.update({
        'runtime': 'native-ufs-root', 'root_kind': 'apfs-container-24A446',
        'created': datetime.datetime.now().astimezone().isoformat(),
        'device_file': root['device_file'], 'inode': root['inode'], 'bytes': root['bytes'],
        'android_extents': root['android_extents'], 'extents': root['extents'],
        'sha256': a.os_sha256, 'header_bytes': 65536, 'header_sha256': hashlib.sha256(head).hexdigest(),
        # 8-byte identity slot (HFS finder-info UUID on the old root): first
        # half of the APFS container UUID at nx_superblock+0x48.
        'volume_uuid_hex': nx_uuid[:8].hex(),
        'raw_readback_verified': True, 'immutable': True, 'mutable_after_XNU_boot': True,
        'root_apfs': {'container_uuid': str(uuid.UUID(bytes=nx_uuid)).upper(),
                      'system_volume_uuid': str(uuid.UUID(a.system_volume_uuid)).upper()},
    })
    protected = base['write_policy']['protected_extents']
    own = root['extents'] + cryptex['extents']
    after = reclassify(protected, own)
    result['write_policy'] = {'version': 1, 'kind': 'dedicated-mutable-copy', 'protected_extents': after,
                              'initial_sha256': a.os_sha256, 'initial_content_verified': True}
    for key in ('log_policy', 'firmware_policy'):
        if base.get(key):
            result[key] = copy.deepcopy(base[key])
    result['apfs_policy'] = {
        'version': 1, 'kind': 'dedicated-apfs-container', 'pinned': True, 'immutable': True,
        'readonly': True, 'role': 'cryptex-os', **cryptex, 'image_sha256': a.cryptex_sha256,
        'initial_content_verified': True, 'cryptex_volume_uuid': str(uuid.UUID(a.cryptex_volume_uuid)).upper(),
        'mount_point': '/private/preboot/Cryptexes/OS'}
    validate(result, native=True)
    os.umask(0o077)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(result, indent=2) + '\n')
    print(f'root {root["bytes"]} B / {len(root["extents"])} extents; cryptex {cryptex["bytes"]} B / '
          f'{len(cryptex["extents"])} extents; protected {len(protected)} -> {len(after)} runs')
    print('wrote', out)


if __name__ == '__main__':
    main()

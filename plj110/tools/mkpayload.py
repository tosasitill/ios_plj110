#!/usr/bin/env python3
"""Pack arm64 PLJ110 XNU or an arm64e fileset for the direct shim."""
import argparse
import hashlib
import struct
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from shared import payload


KERNEL_TAG = b'HelioDarwin-PLJ110-0186\n'
STUB_TAG = b'PLJ110 STUB: direct kernel entry\n'


def build(kernel, adt, cmdline, ramdisk=None, *, loader_stub=False, sparse_ramdisk=False,
          encode_segment=None):
    if len(cmdline.encode()) >= payload.BOOT_LINE_LENGTH or '\0' in cmdline:
        raise ValueError('boot arguments must fit 607 bytes and contain no NUL')
    data = Path(kernel).read_bytes()
    tag = STUB_TAG if loader_stub else KERNEL_TAG
    if tag not in data:
        raise ValueError('not an PLJ110 loader stub' if loader_stub else
                         'kernel lacks PLJ110 board isolation: rebuild PLJ110 with patch 0186')
    macho = payload.parse_macho(data)
    fileset = struct.unpack_from('<I', data, 12)[0] == 12
    if fileset:
        if loader_stub or ramdisk or sparse_ramdisk:
            raise ValueError('PLJ110 filesets require native storage')
        from plj110_fileset import validate_collection
        validate_collection(Path(kernel), data, macho)
    elif macho['cputype'] != 0x100000c or macho['cpusub'] != 0:
        raise ValueError('use a plain arm64 PLJ110 kernel, not arm64e/PAC')
    if macho['entry'] is None:
        raise ValueError('kernel has no LC_UNIXTHREAD entry')
    if sparse_ramdisk and not ramdisk:
        raise ValueError('sparse RAMDisk transport requires a root image')
    blob, info = payload.build(str(kernel), str(adt), cmdline,
                               str(ramdisk) if ramdisk and not sparse_ramdisk else None,
                               fileset_data=data if fileset else None, encode_segment=encode_segment)
    if sparse_ramdisk:
        from sparse_ramdisk import append_ramdisk
        blob, rd_info = append_ramdisk(blob, Path(ramdisk).read_bytes(), payload.add_ramdisk_to_adt)
        info.update(rd_info)
    info['kernel_sha256'] = hashlib.sha256(data).hexdigest()
    info['kernel_kind'] = 'loader-test-stub' if loader_stub else 'PLJ110-XNU-candidate'
    if fileset:
        info.update(kernel_kind='PLJ110-arm64e-fileset-experimental', fixup_owner='XNU',
                    runtime_qualified=False)
    info['plj110_board_isolation_tag'] = not loader_stub
    info['payload_sha256'] = hashlib.sha256(blob).hexdigest()
    return blob, info


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('kernel', type=Path)
    ap.add_argument('adt', type=Path)
    ap.add_argument('out', type=Path)
    ap.add_argument('--cmdline', default='debug=0xc serial=3 cpus=1 keepsyms=1 -v')
    ap.add_argument('--ramdisk', type=Path, help='optional md0 image, not the Android vendor ramdisk')
    ap.add_argument('--sparse-ramdisk', action='store_true')
    a = ap.parse_args()
    blob, info = build(a.kernel, a.adt, a.cmdline, a.ramdisk, sparse_ramdisk=a.sparse_ramdisk)
    a.out.parent.mkdir(parents=True, exist_ok=True)
    a.out.write_bytes(blob)
    a.out.with_suffix('.json').write_text(json.dumps(info, indent=2) + '\n')
    print(f'{a.out}: {len(blob)} bytes, entry {info["entry"]}')


if __name__ == '__main__':
    main()

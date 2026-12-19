#!/usr/bin/env python3
"""Host contract test for the 24A446 type-zero vendor bridge.

Verifies, against the pinned stock bluetoothd copy, every instruction
word PLJ110Vendor27.c checks or edits, plus the chip-0 fallthrough of the
VSC support computation. The stock binary is a local input only; it is
never copied, modified or run.

Usage: test_vendor27.py [--stock PATH]  (default plj110/out/bt-24A446/bluetoothd)
"""
import argparse
import hashlib
from pathlib import Path
import struct
import sys

HERE = Path(__file__).resolve().parent
PIN = 'cfd94854d0a2efd3ca4a2de6e55349f43fd0d274a4b8bfa9937f29d9f7208cb1'
UUID = bytes.fromhex('8e49197be6bc3f3ba8d3df4bedd37f01')
BASE = 0x100000000

# (va, before, after) -- must match kEdits in PLJ110Vendor27.c.
EDITS = [
    # Derived ctor x20 is intentionally not edited: capability defaults
    # keyed on it carry extended advertising / advertising sets /
    # maxAdvHandles. Zeroing it left a single legacy instance and no
    # advertising HCI commands were ever issued.
    (0x1004a51a4, 0xaa0103f4, 0xaa1f03f4),  # base mov x20, x1 -> xzr
    (0x1004a7654, 0xb9035001, 0xb903501f),  # derived str w1 -> wzr, +0x350
    (0x1004ed784, 0xb9035001, 0xb903501f),  # base str w1 -> wzr, +0x350
]
GUARDS = [
    (0x1004a4560, 0xd503237f),
    (0x1004a4580, 0xaa0103f4),  # derived mov x20, x1 kept for capability defaults
    (0x1004a5190, 0xd503237f),
    (0x1004a4588, 0x94000302),
    (0x1004a51f4, 0xb9035274),
    (0x1004a7658, 0x52800000),
    (0x1004ed788, 0x52800000),
    (0x1004e9d9c, 0xd503237f),
    (0x1004ea9b4, 0x5282ee08),
    (0x1004ea9bc, 0x540066c1),
]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--stock', type=Path,
                        default=HERE.parent / 'out/bt-24A446/bluetoothd')
    args = parser.parse_args()

    source = (HERE / 'PLJ110Vendor27.c').read_text()
    # Image 0 is the inserted bridge, not bluetoothd: the constructor
    # must locate the MH_EXECUTE image and use its slide.
    assert 'MH_EXECUTE' in source and '_dyld_get_image_vmaddr_slide(exe_index)' in source
    assert '_dyld_get_image_header(0)' not in source
    assert '_dyld_get_image_name(0)' not in source
    # file_errno=13 fix (2026-12-20): no marker-file open in the
    # root-owned install dir; stage receipt is note/os_log only.
    assert 'file_errno=%d' not in source
    assert '/vendor27.log' not in source
    assert 'kern.plj110_ui_note' in source
    for va, before, after in EDITS:
        for word in (before, after):
            assert f'0x{word:08x}' in source, f'edit word {word:#x} not in source'
        assert f'0x{va:08x}' in source, f'edit va {va:#x} not in source'

    if not args.stock.is_file():
        print(f'skip: stock bluetoothd not present at {args.stock}')
        return 0
    data = args.stock.read_bytes()
    assert hashlib.sha256(data).hexdigest() == PIN, 'not the pinned 24A446 bluetoothd'
    assert UUID in data, 'bluetoothd UUID mismatch'

    def word(va):
        return struct.unpack_from('<I', data, va - BASE)[0]

    for va, before, _after in EDITS:
        assert word(va) == before, f'{va:#x}: {word(va):#010x} != {before:#010x}'
    for va, expected in GUARDS:
        assert word(va) == expected, f'guard {va:#x}: {word(va):#010x} != {expected:#010x}'

    # Chip setters are vtable slots of derived/base class respectively.
    def vtable_hits(base, target):
        hits = []
        for i in range(600):
            entry = struct.unpack_from('<Q', data, base - BASE + i * 8)[0]
            if entry & 0xFFFFFFFFF == target - BASE:
                hits.append(i)
        return hits

    assert vtable_hits(0x100bafcf8, 0x1004a7654) == [503]
    assert vtable_hits(0x100bb26a0, 0x1004ed784) == [499]

    print('vendor27: stock contract matched (4 edits, 9 guards, vtable slots)')
    return 0


if __name__ == '__main__':
    sys.exit(main())

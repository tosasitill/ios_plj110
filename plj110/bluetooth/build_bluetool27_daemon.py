#!/usr/bin/env python3
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import struct
import subprocess

HERE = Path(__file__).resolve().parent
GENERATED = HERE.parent / 'kernel/generated'
MAX_BYTES = 512 * 1024


def write_changed(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    encoded = text.encode()
    if not path.is_file() or path.read_bytes() != encoded:
        path.write_bytes(encoded)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--developer-dir', required=True, type=Path)
    parser.add_argument('--out', required=True, type=Path)
    args = parser.parse_args()

    clang = args.developer_dir / 'Toolchains/XcodeDefault.xctoolchain/usr/bin/clang'
    sdk = args.developer_dir / 'Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk'
    args.out.mkdir(parents=True, exist_ok=True)
    binary = args.out / 'BlueTool'
    entitlements = args.out / 'BlueTool.entitlements'

    subprocess.run([
        str(clang), '-target', 'arm64e-apple-ios17.0', '-isysroot', str(sdk),
        '-Os', '-Wall', '-Wextra', '-Werror', '-fblocks', '-fstack-protector-strong',
        '-framework', 'CoreFoundation', '-framework', 'IOKit',
        str(HERE / 'PLJ110BlueTool27Daemon.c'),
        str(HERE / 'PLJ110BlueTool27.c'),
        str(HERE / 'PLJ110Bootstrap16.c'),
        '-o', str(binary),
    ], check=True)

    entitlements.write_bytes(plistlib.dumps({
        'com.apple.private.security.no-sandbox': True,
        'com.apple.bluetooth.control': True,
        'com.apple.security.exception.iokit-user-client-class': ['PLJ110BluetoothUserClient'],
    }, fmt=plistlib.FMT_XML))

    subprocess.run([
        '/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none',
        '--identifier', 'com.apple.BlueTool', '--entitlements', str(entitlements),
        str(binary),
    ], check=True)
    subprocess.run(['/usr/bin/codesign', '--verify', '--strict', str(binary)], check=True)

    data = binary.read_bytes()
    if not 32 <= len(data) <= MAX_BYTES:
        raise ValueError(f'BlueTool27 size out of bounds: {len(data)}')
    magic, cpu, subtype, file_type = struct.unpack_from('<4I', data)
    if (magic, cpu, subtype & 0x00FFFFFF, file_type) != (0xFEEDFACF, 0x0100000C, 2, 2):
        raise ValueError(f'BlueTool27 is not arm64e MH_EXECUTE: {(hex(magic), hex(cpu), subtype & 0xFFFFFF, file_type)}')

    digest = hashlib.sha256(data).digest()
    lines = [
        '#define PLJ110_BLUETOOL27_PRESENT 1',
        'static const uint8_t plj110_bluetool27_sha[32] = {' + ','.join(str(byte) for byte in digest) + '};',
        'static const uint8_t plj110_bluetool27_data[] = {',
    ]
    lines += [','.join(str(byte) for byte in data[offset:offset + 24]) + ','
              for offset in range(0, len(data), 24)]
    lines.append('};')
    write_changed(GENERATED / 'plj110_bluetool27.inc', '\n'.join(lines) + '\n')

    (args.out / 'bluetool27.json').write_text(json.dumps({
        'bytes': len(data),
        'sha256': digest.hex(),
        'identifier': 'com.apple.BlueTool',
        'arch': 'arm64e',
    }, indent=2) + '\n')
    print(f'PLJ110 bluetool27: {len(data)} bytes sha256={digest.hex()[:16]}', flush=True)


if __name__ == '__main__':
    main()

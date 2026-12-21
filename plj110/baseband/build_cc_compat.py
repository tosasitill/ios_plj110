#!/usr/bin/env python3
"""Build/sign/embed the own-code CommCenter call-domain adapter (iOS 27, arm64e). No device IO."""
import argparse
import hashlib
import json
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
PLJ110 = HERE.parent


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--developer-dir', required=True, type=Path)
    ap.add_argument('--out', required=True, type=Path)
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    dev = a.developer_dir
    clang = dev / 'Toolchains/XcodeDefault.xctoolchain/usr/bin/clang'
    sdk = dev / 'Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk'
    library = a.out / 'PLJ110CCCompat.dylib'
    command = [str(clang), '-target', 'arm64e-apple-ios16.0', '-isysroot', str(sdk),
               '-Os', '-Wall', '-Wextra', '-Werror', '-dynamiclib',
               '-install_name', '/usr/lib/PLJ110CCCompat.dylib',
               str(HERE / 'cc_compat.c'), '-o', str(library)]
    subprocess.run(command, check=True)
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none', str(library)], check=True)
    data = library.read_bytes()
    if not data or len(data) > 128 * 1024:
        raise ValueError('CommCenter adapter exceeds 128 KiB budget')
    digest = hashlib.sha256(data).digest()
    path = f'/private/var/plj110/telephony/PLJ110CCCompat-{digest.hex()[:16]}.dylib'
    lines = ['/* Generated own code. Do not commit. */',
             f'#define PLJ110_CC_COMPAT_PATH "{path}"',
             'static const uint8_t plj110_cc_compat_sha[32] = {' +
             ','.join(f'0x{b:02x}' for b in digest) + '};',
             'static const uint8_t plj110_cc_compat_data[] = {']
    lines += [','.join(f'0x{b:02x}' for b in data[i:i + 16]) + ','
              for i in range(0, len(data), 16)]
    text = '\n'.join(lines) + '\n};\n'
    header = PLJ110 / 'kernel/generated/plj110_cc_compat.inc'
    header.parent.mkdir(parents=True, exist_ok=True)
    if not header.exists() or header.read_text() != text:
        header.write_text(text)
    (a.out / 'cc-compat-build.json').write_text(json.dumps({
        'schema': 1, 'ios_build': '24A446', 'arch': 'arm64e', 'bytes': len(data),
        'sha256': digest.hex(), 'ios_path': path, 'target': 'CommCenter',
        'answers': 'sd::IMSSubscriberConfig::carrierBlocksCallsOverCS -> false',
        'disable_boot_arg': 'plj110_cc_compat=0',
        'runtime_verified': False, 'device_installation_executed': False, 'argv': command,
    }, indent=2) + '\n')
    print(f'PLJ110 CC COMPAT: signed {len(data)} bytes; plj110_cc_compat=0 disables injection; no device IO')


if __name__ == '__main__':
    main()

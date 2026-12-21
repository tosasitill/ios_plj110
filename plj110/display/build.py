#!/usr/bin/env python3
"""Build/sign/embed own-code SpringBoard/MobilePhone UI bridge. No device IO."""
import argparse
import hashlib
import json
import os
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
PLJ110 = HERE.parent


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--developer-dir', required=True, type=Path)
    ap.add_argument('--out', required=True, type=Path)
    ap.add_argument('--arch', choices=('arm64', 'arm64e'), default='arm64',
                    help='arm64e is the iOS 27 build (system processes are arm64e; dyld gives them no arm64 bundle)')
    a = ap.parse_args()
    a.out.mkdir(parents=True, exist_ok=True)
    dev = a.developer_dir
    clang = dev / 'Toolchains/XcodeDefault.xctoolchain/usr/bin/clang'
    sdk = dev / 'Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk'
    library = a.out / 'libx9-ui-bridge.dylib'
    native = a.arch == 'arm64e' and (os.environ.get('PLJ110_D93_DISPLAY') or 'native') == 'native'
    command = [str(clang), '-target', f'{a.arch}-apple-ios16.0', '-isysroot', str(sdk),
               f'-DPLJ110_NATIVE_D93={int(native)}',
               '-Os', '-fobjc-arc', '-Wall', '-Wextra', '-Werror', '-dynamiclib',
               '-framework', 'UIKit', '-framework', 'Foundation', '-framework', 'CoreGraphics',
               '-framework', 'QuartzCore',
               '-install_name', '/usr/lib/libx9-ui-bridge.dylib',
               str(HERE / 'statusbar.m'), '-o', str(library)]
    subprocess.run(command, check=True)
    subprocess.run(['/usr/bin/codesign', '--force', '--sign', '-', '--timestamp=none',
                    str(library)], check=True)
    data = library.read_bytes()
    # 144 KiB: r2194 sat 4 bytes short of a 16 KiB __TEXT page boundary
    # (129472 B); the island-dump probe crosses it, so the signed dylib
    # grows by one whole page (146192 B) for ~1 KiB of code. The kernel
    # embeds it via sizeof with no fixed cap; boot grows by the same page.
    if not data or len(data) > 144 * 1024:
        raise ValueError('UI bridge exceeds 144 KiB budget')
    digest = hashlib.sha256(data).digest()
    path = f'/private/var/plj110/display/libx9-ui-bridge-{digest.hex()[:16]}.dylib'
    lines = ['/* Generated own code. Do not commit. */',
             f'#define PLJ110_UI_BRIDGE_PATH "{path}"',
             *(['#define PLJ110_UI_BRIDGE_ARM64E 1'] if a.arch == 'arm64e' else []),
             'static const uint8_t plj110_ui_bridge_sha[32] = {' +
             ','.join(f'0x{b:02x}' for b in digest) + '};',
             'static const uint8_t plj110_ui_bridge_data[] = {']
    lines += [','.join(f'0x{b:02x}' for b in data[i:i+16]) + ','
              for i in range(0, len(data), 16)]
    text = '\n'.join(lines) + '\n};\n'
    header = PLJ110 / 'kernel/generated/plj110_ui_bridge.inc'
    header.parent.mkdir(parents=True, exist_ok=True)
    if not header.exists() or header.read_text() != text:
        header.write_text(text)
    (a.out / 'display-build.json').write_text(json.dumps({
        'schema': 1, 'ios_build': '24A446' if a.arch == 'arm64e' else '20H392', 'arch': a.arch, 'bytes': len(data),
        'sha256': digest.hex(), 'ios_path': path, 'boot_arg': 'plj110_ui=1',
        'disable_boot_arg': 'plj110_ui=0',
        'artwork_subtype': 2622 if a.arch == 'arm64e' else 2556, 'offset_native_pixels': 20,
        'native_d93_scenes': native,
        'uikit_statusbar_provider': None,  # apps keep UIKit native choice (r2194)
        'portrait_main_display_only': True,
        'targets': ['SpringBoard', 'MobilePhone'] + (['UIKit applications'] if a.arch == 'arm64e' else []),
        'mobile_phone_uuid': '578B5552-73DB-3937-AF87-6CEB88D2E690',
        'mobile_phone_screen_size': 4,
        'keyboard_diagnostics': 'read-only frame/bounds observations',
        'runtime_verified': False,
        'device_installation_executed': False, 'argv': command,
    }, indent=2) + '\n')
    print(f'PLJ110 UI: signed {len(data)} bytes; plj110_ui=0 disables injection; no device IO')


if __name__ == '__main__':
    main()

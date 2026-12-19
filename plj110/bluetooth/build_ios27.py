#!/usr/bin/env python3
"""Host-only 24A446 Bluetooth contract check and PLJ110 bootstrap cross-build.

Local original component copies are inputs, never copied to the output or run.
This does not edit a service, sign or install a payload, or contact a device.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
OUT = HERE.parent / 'out'
PRIVATE = HERE.parents[1] / '.local'
# Same 24A446 system volume as the paired kernel log and unified log.
PINS = {
    'BlueTool': 'fa9066960d36a5d7cd0bd17bcf2bac41f393061e6177a2bd58d39da5c4cb974c',
    'bluetoothd': 'cfd94854d0a2efd3ca4a2de6e55349f43fd0d274a4b8bfa9937f29d9f7208cb1',
    'BTAudioHALPlugin': '4fd3017a350d1cccc1c89ccccba90955920d09df137cc443cefee92a3373e971',
    'bluetoothaudiod': 'bb8196303731a526460715bbe31d6a7e657f8ae1caf0dfc6494b498f575ee2fd',
    'launchd.plist': 'd207fd6fc7ab9bfb77455aa9e8e7da2c0db94519243862154e63b1839aaf7762',
}


def verify(stock):
    images = {}
    for name, expected in PINS.items():
        path = (stock / name).resolve(strict=True)
        if not any(path.is_relative_to(parent.resolve()) for parent in (OUT, PRIVATE)):
            raise ValueError('stock inputs must stay in plj110/out or .local')
        if not path.is_file() or path.stat().st_size > 16 * 1024 * 1024:
            raise ValueError(f'{name}: invalid input')
        image = path.read_bytes()
        if hashlib.sha256(image).hexdigest() != expected:
            raise ValueError(f'{name}: not the reviewed 24A446 original')
        images[name] = image
    jobs = plistlib.loads(images['launchd.plist'])['LaunchDaemons']
    for name, args in [('BlueTool', ['-R']), ('bluetoothd', []), ('bluetoothaudiod', [])]:
        label = 'com.apple.' + name
        job = jobs['/System/Library/LaunchDaemons/' + label + '.plist']
        services = job['MachServices']
        service = 'com.apple.BTAudioHALPlugin.xpc' if name == 'bluetoothd' else label
        if (job['Label'] != label or job.get('UserName') != 'mobile'
                or job.get('ProgramArguments') != ['/usr/sbin/' + name, *args]
                or services.get(service) is not True):
            raise ValueError(f'{name}: unexpected stock launch contract')
    # Sanity guards only. Message field types come from the reviewed producer
    # and consumer call sites, not from the presence of a string.
    for field in ('kMsgId', 'kMsgArgs', 'RunBuiltinScript', 'script', 'btaddress',
                  'boot', 'init', 'deepsleep', 'result', 'firmware', 'manufacturer'):
        if any(field.encode() + b'\0' not in images[i] for i in ('BlueTool', 'bluetoothd')):
            raise ValueError(f'unexpected script contract: {field}')
    if (b'com.apple.uart.sk.bluetooth\0' not in images['bluetoothd'] or
            b'com.apple.BTAudioHALPlugin.xpc\0' not in images['BTAudioHALPlugin']):
        raise ValueError('unreviewed H4 or HAL component')


def host_test():
    env = os.environ.copy()
    clt = Path('/Library/Developer/CommandLineTools')
    if (clt / 'usr/bin/clang').is_file():
        env['DEVELOPER_DIR'] = str(clt)
    env.pop('SDKROOT', None)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test_bluetool27'
        subprocess.run(['xcrun', '--sdk', 'macosx', 'clang', '-std=c11', '-fblocks',
                        '-Wall', '-Wextra', '-Werror', '-O1', '-fsanitize=address,undefined',
                        HERE / 'test_bluetool27.c', '-o', exe], env=env, check=True)
        subprocess.run([exe], env=env, check=True)


# A review bundle intentionally has no launchd job, installer, executable,
# entitlements, trust materials, stock binaries, device IDs or firmware.
ARTIFACTS = ('PLJ110BlueTool27.o', 'PLJ110Bootstrap16.o', 'PLJ110BTAppEvidence.o')
BLOCKERS = [
    'No authorized platform BlueTool board-provider or supported MT6653 script contract supplied.',
    'Stock service ownership, platform identity, signing policy and sandbox are unchanged.',
    'Matching PLJ110 kernel requires opt-in UART.SK; target link and device verification are separate.',
]


def bundle_manifest(output):
    hashes = {}
    for name in ARTIFACTS:
        path = output / name
        if path.is_symlink() or not path.is_file() or path.stat().st_size > 1024*1024:
            raise ValueError(f'missing or invalid review object: {name}')
        raw = path.read_bytes()
        # MH_MAGIC_64, ARM64, arm64e subtype (ignore feature flags), MH_OBJECT.
        if len(raw) < 32:
            raise ValueError(f'truncated Mach-O object: {name}')
        magic, cpu, subtype, file_type = struct.unpack_from('<4I', raw)
        if (magic, cpu, subtype & 0x00FFFFFF, file_type) != (0xFEEDFACF, 0x0100000C, 2, 1):
            raise ValueError(f'not an arm64e MH_OBJECT: {name}')
        hashes[name] = hashlib.sha256(raw).hexdigest()
        symbols = subprocess.check_output(['/usr/bin/nm', str(path)], text=True)
        if any(s in symbols for s in ('_xpc_connection_create_mach_service', '_dispatch_main')) or any(
            s.split()[-1] == '_main' for s in symbols.splitlines() if s.strip()
        ):
            raise ValueError(f'review object may register a service or run standalone: {name}')
    return {
        'schema': 1, 'stock': '24A446', 'artifact_type': 'object-review-only',
        'installable': False, 'job': None, 'device_verified': False,
        'objects_sha256': hashes, 'blockers': BLOCKERS,
    }


def verify_bundle(output):
    if not output.resolve().is_relative_to(OUT.resolve()):
        raise ValueError('review bundles must stay in plj110/out')
    if {p.name for p in output.iterdir()} != {*ARTIFACTS, 'review.json'}:
        raise ValueError('unexpected review bundle contents')
    index = output / 'review.json'
    if index.is_symlink() or not index.is_file() or index.stat().st_size > 16384:
        raise ValueError('invalid review manifest')
    if json.loads(index.read_text()) != bundle_manifest(output):
        raise ValueError('review manifest/object mismatch')


def build():
    # Only target objects: never a daemon that claims Apple's mach service.
    sdk = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'],
                                  text=True).strip()
    OUT.mkdir(exist_ok=True)
    output = Path(tempfile.mkdtemp(prefix='bt27-review-', dir=OUT))
    for name in ARTIFACTS:
        source = HERE / (Path(name).stem + ('.m' if name == 'PLJ110BTAppEvidence.o' else '.c'))
        subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-target', 'arm64e-apple-ios17.0',
                        '-isysroot', sdk, '-Os', '-Wall', '-Wextra', '-Werror', '-fblocks',
                        '-fstack-protector-strong', '-c', source, '-o', output / name], check=True)
    manifest = bundle_manifest(output)
    (output / 'review.json').write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
    verify_bundle(output)
    print(f'arm64e objects only (not installable): {output.relative_to(HERE.parents[1])}')
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--stock', type=Path, help='directory with the five original inputs')
    parser.add_argument('--host-test', action='store_true', help='run macOS libxpc fixtures')
    parser.add_argument('--build', action='store_true', help='cross-build non-installable review objects')
    parser.add_argument('--check-bundle', type=Path, help='check a previously built review directory')
    args = parser.parse_args()
    if not (args.stock or args.host_test or args.check_bundle):
        parser.error('expected --host-test, --stock or --check-bundle')
    if args.build and not args.stock:
        parser.error('--build requires --stock')
    if args.stock:
        try:
            verify(args.stock)
        except (ValueError, OSError, KeyError) as exc:
            parser.error(str(exc))
        print('24A446: five stock inputs and job contracts matched', flush=True)
    if args.host_test:
        host_test()
    if args.build:
        build()
    if args.check_bundle:
        try:
            verify_bundle(args.check_bundle)
        except (OSError, ValueError, subprocess.CalledProcessError) as exc:
            parser.error(str(exc))
        print('review bundle verified; no install or device evidence')


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Build plj110-rootexec + giveMeRoot for <arch>-apple-ios16.0
(default arm64; iOS 27 built-in: --arch arm64e).

plj110-rootexec's caller table comes from callers.json (the Sileo app; its
hash stays unpinned/null until the Sileo packaging step supplies the real
one -- fail closed until then). giveMeRoot is an unprivileged translator.
Also compiles and runs the host policy unit tests. Never touches a device.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent
TARGET = 'arm64-apple-ios16.0'


def run(cmd, **kw):
    print('+', ' '.join(map(str, cmd)), flush=True)
    subprocess.run(list(map(str, cmd)), check=True, **kw)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--developer-dir', type=Path, required=True)
    ap.add_argument('--arch', choices=('arm64', 'arm64e'), default='arm64')
    a = ap.parse_args()
    global TARGET
    TARGET = f'{a.arch}-apple-ios16.0'
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    dev = a.developer_dir
    sdk = dev / 'Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk'
    clang = dev / 'Toolchains/XcodeDefault.xctoolchain/usr/bin/clang'
    cross = [str(clang), '-target', TARGET, '-isysroot', str(sdk),
             '-O2', '-Wall', '-Wextra']

    host_sdk = '/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk'
    run(['/usr/bin/clang', '-isysroot', host_sdk, '-Wall', '-Wextra',
         HERE / 'test_policy.c', '-o', out / 'test_policy'])
    run([out / 'test_policy'])

    callers = json.loads((HERE / 'callers.json').read_text())

    def table(name, entries):
        rows = ',\n    '.join(
            '{ "%s", %s }' % (e['path'],
                              '"%s"' % e['sha256'] if e['sha256'] else 'NULL')
            for e in entries)
        return f'static const plj110_caller_entry {name}[] = {{\n    {rows}\n}};\n'

    gen = out / 'rootexec_callers.h'
    gen.write_text(table('PLJ110_ROOTEXEC_CALLERS', callers['rootexec_callers']))
    run(cross + [HERE / 'giveMeRoot.c', '-o', out / 'giveMeRoot'])
    run(['codesign', '-s', '-', '-f', out / 'giveMeRoot'])
    run(cross + [HERE / 'plj110-rootexec.c', '-I', out, '-o', out / 'plj110-rootexec'])
    run(['codesign', '-s', '-', '-f', out / 'plj110-rootexec'])

    files = {}
    for name, mode in (('giveMeRoot', '0755'), ('plj110-rootexec', '4755')):
        data = (out / name).read_bytes()
        files[('/Applications/Sileo.app/' + name) if name == 'giveMeRoot' else ('/var/storm/usr/bin/' + name)] = {
            'size': len(data), 'sha256': hashlib.sha256(data).hexdigest(),
            'mode': mode}
    manifest = {'target': TARGET, 'files': files,
                'notes': ['plj110-rootexec must be installed mode 4755 root:wheel; '
                          'whether the setuid bit is effective on the root '
                          'volume is on-device discriminator 3 (README).',
                          'Sileo caller pinned in callers.json; rebuild rootexec after every Sileo rebuild. Was: unpinned until the Sileo '
                          'packaging step pins its SHA256.']}
    (out / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print('rootexec manifest:', json.dumps(files, indent=1)[:200])


if __name__ == '__main__':
    main()

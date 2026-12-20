#!/usr/bin/env python3
"""Embed the signed PLJ110Installer.app into a kernel table (do not commit output).

  gen-installer-app.py <runtime-root>/Applications/PLJ110Installer.app

Writes plj110/kernel/generated/plj110_installer_app.inc. kern_exec.c installs it onto
the APFS root's /Applications during the PID1 window (plj110_installer_app=1,
default) and AppSync's SpringBoard hook registers it via plj110-jbctl --register.
"""
import hashlib, lzma, sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
OUT = REPO / 'plj110/kernel/generated/plj110_installer_app.inc'
EXEC = 'PLJ110Installer'


def main():
    app = Path(sys.argv[1])
    if app.name != 'PLJ110Installer.app' or not (app / EXEC).is_file():
        sys.exit('expected a signed PLJ110Installer.app with its executable')
    files = sorted(p for p in app.rglob('*') if p.is_file())
    lines = ['/* Generated signed PLJ110Installer.app. Do not commit. */',
             '#ifndef PLJ110_INSTALLER_FILE_STRUCT',
             '#define PLJ110_INSTALLER_FILE_STRUCT',
             'struct plj110_installer_file { const char *name; uint32_t bytes; uint32_t raw_bytes; const uint8_t *data; uint8_t sha[32]; uint16_t mode; };',
             '#endif']
    table = []
    identity = hashlib.sha256()
    for i, f in enumerate(files):
        data = f.read_bytes()
        rel = f.relative_to(app).as_posix()
        packed = lzma.compress(data, format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC32, filters=[{'id': lzma.FILTER_LZMA2, 'preset': 9, 'dict_size': 1 << 21}])
        if len(packed) >= len(data):
            packed = data
        lines.append(f'static const uint8_t plj110_installer_data_{i}[] = {{')
        for o in range(0, len(packed), 16):
            lines.append(','.join(f'0x{b:02x}' for b in packed[o:o + 16]) + ',')
        lines.append('};')
        sha = ','.join(f'0x{b:02x}' for b in hashlib.sha256(data).digest())
        mode = '0755' if rel == EXEC else '0644'
        identity.update(rel.encode('utf-8') + b'\0' + mode.encode('ascii'))
        identity.update(hashlib.sha256(data).digest())
        table.append(f'{{"{rel}",{len(packed)},{len(data)},plj110_installer_data_{i},{{{sha}}},{mode}}},')
    lines.append('static const struct plj110_installer_file plj110_installer_files[] = {')
    lines += table
    lines.append('};')
    lines.append(f'#define PLJ110_INSTALLER_APP_ID "{identity.hexdigest()[:24]}"')
    OUT.write_text('\n'.join(lines) + '\n')
    print(f'{OUT}: {len(files)} files, {sum(f.stat().st_size for f in files)} bytes')


if __name__ == '__main__':
    main()

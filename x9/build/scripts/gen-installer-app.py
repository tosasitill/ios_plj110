#!/usr/bin/env python3
"""Embed the signed X9Installer.app into a kernel table (do not commit output).

  gen-installer-app.py <runtime-root>/Applications/X9Installer.app

Writes x9/kernel/generated/x9_installer_app.inc. kern_exec.c installs it onto
the APFS root's /Applications during the PID1 window (x9_installer_app=1,
default) and AppSync's SpringBoard hook registers it via x9-jbctl --register.
"""
import hashlib, sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
OUT = REPO / 'x9/kernel/generated/x9_installer_app.inc'
EXEC = 'X9Installer'


def main():
    app = Path(sys.argv[1])
    if app.name != 'X9Installer.app' or not (app / EXEC).is_file():
        sys.exit('expected a signed X9Installer.app with its executable')
    files = sorted(p for p in app.rglob('*') if p.is_file())
    lines = ['/* Generated signed X9Installer.app. Do not commit. */',
             'struct x9_installer_file { const char *name; uint32_t bytes; const uint8_t *data; uint8_t sha[32]; uint16_t mode; };']
    table = []
    identity = hashlib.sha256()
    for i, f in enumerate(files):
        data = f.read_bytes()
        rel = f.relative_to(app).as_posix()
        lines.append(f'static const uint8_t x9_installer_data_{i}[] = {{')
        for o in range(0, len(data), 16):
            lines.append(','.join(f'0x{b:02x}' for b in data[o:o + 16]) + ',')
        lines.append('};')
        sha = ','.join(f'0x{b:02x}' for b in hashlib.sha256(data).digest())
        mode = '0755' if rel == EXEC else '0644'
        identity.update(rel.encode('utf-8') + b'\0' + mode.encode('ascii'))
        identity.update(hashlib.sha256(data).digest())
        table.append(f'{{"{rel}",{len(data)},x9_installer_data_{i},{{{sha}}},{mode}}},')
    lines.append('static const struct x9_installer_file x9_installer_files[] = {')
    lines += table
    lines.append('};')
    lines.append(f'#define X9_INSTALLER_APP_ID "{identity.hexdigest()[:24]}"')
    OUT.write_text('\n'.join(lines) + '\n')
    print(f'{OUT}: {len(files)} files, {sum(f.stat().st_size for f in files)} bytes')


if __name__ == '__main__':
    main()

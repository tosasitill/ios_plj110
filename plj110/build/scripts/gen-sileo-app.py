#!/usr/bin/env python3
"""Embed Sileo.app + giveMeRoot + plj110-rootexec into a kernel table.

  gen-sileo-app.py <Sileo.app> <rootexec-build-dir>

rootexec-build-dir is plj110/sileo/rootexec/build.py output (fresh arm64e
giveMeRoot + plj110-rootexec, caller hash pinned to the Sileo binary).
Writes plj110/kernel/generated/plj110_sileo_app.inc (do not commit).
kern_exec.c publishes /Applications/Sileo.app and
/private/var/storm/usr/bin/plj110-rootexec (04755) in the PID1 window.
"""
import hashlib, json, lzma, sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
OUT = REPO / 'plj110/kernel/generated/plj110_sileo_app.inc'
EXECS = {'Sileo', 'giveMeRoot'}


def emit(lines, table, prefix, i, rel, data, mode, identity):
    # XZ-compressed when smaller: boot payload has a 20 MiB ceiling and
    # Sileo alone is ~7 MB raw / ~2.7 MB compressed. kern_exec unpacks with XZ Embedded.
    packed = lzma.compress(data, format=lzma.FORMAT_XZ, check=lzma.CHECK_CRC32, filters=[{'id': lzma.FILTER_LZMA2, 'preset': 9, 'dict_size': 1 << 21}])
    if len(packed) >= len(data):
        packed = data
    lines.append(f'static const uint8_t {prefix}_data_{i}[] = {{')
    for o in range(0, len(packed), 16):
        lines.append(','.join(f'0x{b:02x}' for b in packed[o:o + 16]) + ',')
    lines.append('};')
    sha = ','.join(f'0x{b:02x}' for b in hashlib.sha256(data).digest())
    identity.update(rel.encode('utf-8') + b'\0' + mode.encode('ascii'))
    identity.update(hashlib.sha256(data).digest())
    table.append(f'{{"{rel}",{len(packed)},{len(data)},{prefix}_data_{i},{{{sha}}},{mode}}},')


def main():
    app, rxdir = Path(sys.argv[1]), Path(sys.argv[2])
    if app.name != 'Sileo.app' or not (app / 'Sileo').is_file():
        sys.exit('expected Sileo.app with its executable')
    givemeroot = rxdir / 'giveMeRoot'
    rootexec = rxdir / 'plj110-rootexec'
    if not givemeroot.is_file() or not rootexec.is_file():
        sys.exit('expected fresh giveMeRoot + plj110-rootexec build dir')
    # Caller pin must match the exact Sileo binary being embedded.
    callers = json.loads((REPO / 'plj110/sileo/rootexec/callers.json').read_text())
    want = callers['rootexec_callers'][0]
    got = hashlib.sha256((app / 'Sileo').read_bytes()).hexdigest()
    if want['path'] != '/Applications/Sileo.app/Sileo' or want['sha256'] != got:
        sys.exit(f'caller pin mismatch: json={want} sileo_sha256={got}')
    lines = ['/* Generated Sileo.app + rootexec. Do not commit. */',
             '#ifndef PLJ110_INSTALLER_FILE_STRUCT',
             '#define PLJ110_INSTALLER_FILE_STRUCT',
             'struct plj110_installer_file { const char *name; uint32_t bytes; uint32_t raw_bytes; const uint8_t *data; uint8_t sha[32]; uint16_t mode; };',
             '#endif']
    table, identity, total = [], hashlib.sha256(), 0
    files = sorted(p for p in app.rglob('*') if p.is_file() and p.name != 'giveMeRoot')
    for i, f in enumerate(files):
        rel = f.relative_to(app).as_posix()
        data = f.read_bytes(); total += len(data)
        emit(lines, table, 'plj110_sileo', i, rel, data,
             '0755' if rel in EXECS else '0644', identity)
    data = givemeroot.read_bytes(); total += len(data)
    emit(lines, table, 'plj110_sileo', len(files), 'giveMeRoot', data, '0755', identity)
    lines.append('static const struct plj110_installer_file plj110_sileo_files[] = {')
    lines += table
    lines.append('};')
    rxtable = []
    data = rootexec.read_bytes(); total += len(data)
    emit(lines, rxtable, 'plj110_rootexec', 0, 'plj110-rootexec', data, '04755', identity)
    lines.append('static const struct plj110_installer_file plj110_rootexec_files[] = {')
    lines += rxtable
    lines.append('};')
    lines.append(f'#define PLJ110_SILEO_APP_ID "{identity.hexdigest()[:24]}"')
    OUT.write_text('\n'.join(lines) + '\n')
    print(f'{OUT}: {len(table)} app files + rootexec, {total} bytes, '
          f'sileo_sha256={got[:16]}')


if __name__ == '__main__':
    main()

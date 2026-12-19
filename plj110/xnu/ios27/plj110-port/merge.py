#!/usr/bin/env python3
"""Three-way merge the 8796 PLJ110 source (0001 patch tree plus kernel overlay)
into a 12377 work tree.

base   = pristine xnu-8796.141.3 (tag in the dxb checkout)
theirs = PLJ110 8796 file: plj110/kernel/src overlay if present, else the patched dxb file
ours   = 12377 work tree file

Usage: merge.py DXB_XNU OVERLAY WORK REPORT.json [--only PREFIX ...]
New PLJ110 files are copied when absent from 12377. Files present in 12377 are
merged with git merge-file; conflicts keep markers and are listed in the report.
"""
import json
import subprocess
import sys
from pathlib import Path

dxb, overlay, work, report = (Path(a).resolve() for a in sys.argv[1:5])
only = sys.argv[sys.argv.index('--only') + 1:] if '--only' in sys.argv else []
TAG = 'xnu-8796.141.3'


def git(*args, check=True):
    return subprocess.run(['git', '-C', str(dxb), *args], capture_output=True, check=check)


changed = set(git('diff', '--name-only', TAG).stdout.decode().split())
changed |= set(git('ls-files', '--others', '--exclude-standard').stdout.decode().split())
for path in overlay.rglob('*'):
    if path.is_file() and path.name != '.DS_Store':
        changed.add(str(path.relative_to(overlay)))
if only:
    changed = {c for c in changed if any(c.startswith(p) for p in only)}

result = {'copied': [], 'merged': [], 'conflict': {}, 'deleted_upstream': [], 'identical': []}
for rel in sorted(changed):
    theirs_path = overlay / rel if (overlay / rel).is_file() else dxb / rel
    if not theirs_path.is_file():
        continue
    theirs = theirs_path.read_bytes()
    base = git('show', f'{TAG}:{rel}', check=False)
    target = work / rel
    if base.returncode != 0:
        if target.exists():
            if target.read_bytes() == theirs:
                result['identical'].append(rel)
                continue
            # A new PLJ110 file collides with a newer upstream file: merge with empty base.
            base_bytes = b''
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(theirs)
            result['copied'].append(rel)
            continue
    else:
        base_bytes = base.stdout
        if not target.exists():
            result['deleted_upstream'].append(rel)
            continue
    tmp = work / '.plj110-merge'
    tmp.mkdir(exist_ok=True)
    (tmp / 'base').write_bytes(base_bytes)
    (tmp / 'theirs').write_bytes(theirs)
    proc = subprocess.run(['git', 'merge-file', '-L', '12377', '-L', '8796', '-L', 'plj110',
                           str(target), str(tmp / 'base'), str(tmp / 'theirs')])
    if proc.returncode == 0:
        result['merged'].append(rel)
    elif proc.returncode > 0:
        result['conflict'][rel] = proc.returncode
    else:
        raise SystemExit(f'merge-file failed on {rel}')
tmp = work / '.plj110-merge'
if tmp.exists():
    for f in tmp.iterdir():
        f.unlink()
    tmp.rmdir()
report.write_text(json.dumps(result, indent=1))
print({k: len(v) for k, v in result.items()})

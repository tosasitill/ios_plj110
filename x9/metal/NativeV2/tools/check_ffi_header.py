#!/usr/bin/env python3
"""Check objc/plj110nm.h against rust/plj110nm-ffi: same exported names, and every record whose size the
Rust side asserts (const _: () = assert!(size_of::<T>() == N)) has that size in host cc."""
import re, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
srcs = sorted((ROOT / 'rust/plj110nm-ffi/src').rglob('*.rs'))
rust = '\n'.join(p.read_text() for p in srcs if p.name not in ('tests.rs', 'v1.rs'))
header = (ROOT / 'objc/plj110nm.h').read_text()
exported = set(re.findall(r'#\[unsafe\(no_mangle\)\]\s*pub (?:unsafe )?extern "C" fn (plj110nm_\w+)', rust))
declared = set(re.findall(r'\b(plj110nm_\w+)\s*\(', header))
if exported != declared:
    sys.exit(f'plj110nm.h out of step: missing in header={sorted(exported - declared)} not exported={sorted(declared - exported)}')
sizes = dict(re.findall(r'size_of::<(PLJ110Nm\w+)>\(\) == (\d+)', rust))
sizes.update({'PLJ110NmBackendOps': '48', 'PLJ110NmDeviceInfo': '88'})
names = sorted(sizes)
body = ''.join(f'printf("%zu\\n",sizeof({n}));' for n in names)
src = '#include <stdio.h>\n#include "plj110nm.h"\nint main(void){' + body + 'return 0;}\n'
with tempfile.TemporaryDirectory() as t:
    (Path(t) / 'c.c').write_text(src)
    subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', '-I', str(ROOT / 'objc'), str(Path(t) / 'c.c'), '-o', str(Path(t) / 'c')], check=True)
    got = subprocess.run([str(Path(t) / 'c')], check=True, capture_output=True, text=True).stdout.split()
bad = [(n, sizes[n], g) for n, g in zip(names, got) if sizes[n] != g]
if bad:
    sys.exit(f'record sizes differ from Rust (name, rust, c): {bad}')
print(f'plj110nm.h ok: {len(exported)} functions, {len(names)} records size-checked')

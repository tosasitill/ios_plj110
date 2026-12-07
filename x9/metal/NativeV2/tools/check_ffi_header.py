#!/usr/bin/env python3
"""Check objc/x9nm.h against rust/x9nm-ffi: same exported names, same record sizes (host cc)."""
import re, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
rust = (ROOT / 'rust/x9nm-ffi/src/lib.rs').read_text()
header = (ROOT / 'objc/x9nm.h').read_text()
exported = set(re.findall(r'#\[unsafe\(no_mangle\)\]\s*pub (?:unsafe )?extern "C" fn (x9nm_\w+)', rust))
declared = set(re.findall(r'\b(x9nm_\w+)\s*\(', header))
if exported != declared:
    sys.exit(f'x9nm.h out of step: missing in header={sorted(exported - declared)} not exported={sorted(declared - exported)}')
src = '#include <stdio.h>\n#include "x9nm.h"\nint main(void){printf("%zu %zu\\n",sizeof(X9nmBackendOps),sizeof(X9nmDeviceInfo));return 0;}\n'
with tempfile.TemporaryDirectory() as t:
    (Path(t) / 'c.c').write_text(src)
    subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', '-I', str(ROOT / 'objc'), str(Path(t) / 'c.c'), '-o', str(Path(t) / 'c')], check=True)
    sizes = subprocess.run([str(Path(t) / 'c')], check=True, capture_output=True, text=True).stdout.split()
if sizes != ['48', '88']:
    sys.exit(f'record sizes differ from Rust: {sizes}')
print(f'x9nm.h ok: {len(exported)} functions, X9nmBackendOps=48 X9nmDeviceInfo=88')

#!/usr/bin/env python3
"""Prove that a NativeMetal V2 (new-line) artifact carries no metal2vulkan / PanVK / Vulkan.

    python3 -I plj110/build/scripts/check-native-line-artifact.py --binary PLJ110GeneralMetal<N>.bundle/PLJ110GeneralMetal \
        [--archive lib.a ...] [--nm TOOL]

Checks, each must find nothing:
  1. symbols (defined and undefined, nm -a) of the binary and of every --archive: metal2vulkan,
     PanVK, the ash crate, Vulkan API entry points (vkCreateInstance ...), Mesa's Vulkan runtime
     (vk_*), MoltenVK;
  2. archive members (ar t) named after metal2vulkan / PanVK / Vulkan;
  3. byte strings of the binary naming a Vulkan loader, a PanVK bundle or metal2vulkan (load
     commands, dlopen paths, PLJ110_PANVK_BUNDLE_PATH).
nm: xcrun nm on the Mac, else llvm-nm, else nm (Mach-O needs llvm-nm or xcrun off the Mac).
Exit 0 with a one-line summary when clean, 1 with the offending names otherwise.
"""
import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

SYMBOL = re.compile(r'(?i:metal2vulkan|panvk|moltenvk)|_ZN3ash|3ash\d|\b_?vk[A-Z][A-Za-z0-9]{2,}\b|\b_?vk_[a-z][a-z0-9_]*\b')
MEMBER = re.compile(r'(?i)metal2vulkan|panvk|vulkan|moltenvk|^ash-|^vk_')
STRINGS = [b'metal2vulkan', b'PLJ110PanVK', b'libvulkan', b'vulkan.framework', b'MoltenVK', b'libMoltenVK', b'panvk']


def nm_tool(explicit):
    if explicit:
        return [explicit]
    if shutil.which('xcrun'):
        return ['xcrun', 'nm']
    for t in ('llvm-nm', 'nm'):
        if shutil.which(t):
            return [t]
    sys.exit('no nm tool found')


def symbols(nm, path):
    r = subprocess.run(nm + ['-a', str(path)], capture_output=True, text=True, errors='replace')
    if r.returncode != 0 and not r.stdout:
        sys.exit(f'{nm[0]} failed on {path}: {r.stderr.strip()[:300]}')
    out = []
    for line in r.stdout.splitlines():
        parts = line.split()
        if parts and not line.endswith(':'):
            out.append(parts[-1])
    return out


def members(path):
    tool = ['xcrun', 'ar'] if shutil.which('xcrun') else ['ar']
    r = subprocess.run(tool + ['t', str(path)], capture_output=True, text=True, errors='replace')
    return [m for m in r.stdout.splitlines() if m and not m.startswith('__.SYMDEF')]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--binary', type=Path, action='append', default=[])
    ap.add_argument('--archive', type=Path, action='append', default=[])
    ap.add_argument('--nm')
    a = ap.parse_args()
    if not a.binary and not a.archive:
        ap.error('nothing to check')
    nm = nm_tool(a.nm)
    bad = []
    nsyms = 0
    for path in a.binary + a.archive:
        if not path.is_file():
            sys.exit(f'missing {path}')
        syms = symbols(nm, path)
        nsyms += len(syms)
        bad += [f'{path.name}: symbol {s}' for s in sorted(set(syms)) if SYMBOL.search(s)]
    for path in a.archive:
        bad += [f'{path.name}: member {m}' for m in members(path) if MEMBER.search(m)]
    for path in a.binary:
        data = path.read_bytes()
        bad += [f'{path.name}: string {s.decode()}' for s in STRINGS if s in data]
    if bad:
        print('NEW-LINE ARTIFACT CHECK FAILED: metal2vulkan / PanVK / Vulkan found')
        for b in bad[:200]:
            print('  ' + b)
        if len(bad) > 200:
            print(f'  ... {len(bad) - 200} more')
        return 1
    print(f'new-line artifact clean: {len(a.binary)} binaries, {len(a.archive)} archives, {nsyms} symbols; '
          'zero metal2vulkan / PanVK / Vulkan symbols, objects or loader strings')
    return 0


if __name__ == '__main__':
    sys.exit(main())

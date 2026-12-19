#!/usr/bin/env python3
"""Generate the plj110nm C headers and Rust #[repr(C)] bindings from schema/*.schema.

The JSON schemas are the single source of truth. --check regenerates in memory and
fails on drift; --verify additionally compiles a C offset dump with the host cc and
runs the Rust layout test, comparing both against the JSON (three-way check).
"""
import argparse, json, re, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCHEMAS = ['resource_contract', 'fence_contract', 'command_batch', 'rpc_protocol']
PRIM = {'u8': ('uint8_t', 'u8', 1), 'u16': ('uint16_t', 'u16', 2), 'u32': ('uint32_t', 'u32', 4), 'u64': ('uint64_t', 'u64', 8),
        'i32': ('int32_t', 'i32', 4), 'i64': ('int64_t', 'i64', 8), 'f32': ('float', 'f32', 4), 'f64': ('double', 'f64', 8)}
FLOATS = {'f32', 'f64'}


def has_float(sn, structs):
    """True when a struct (transitively) holds a float field: Rust cannot derive Eq for it."""
    for f in structs[sn]['fields']:
        base, _ = parse_type(f['type'])
        if base in FLOATS or (base not in PRIM and has_float(base, structs)):
            return True
    return False
INCLUDES = {'fence_contract': ['resource_contract'], 'command_batch': ['resource_contract', 'fence_contract'], 'rpc_protocol': []}


DOCS = None


def load():
    return {n: json.loads((ROOT / 'schema' / f'{n}.schema').read_text()) for n in SCHEMAS}


def all_structs(docs):
    out = {}
    for d in docs.values():
        out.update(d.get('structs', {}))
    return out


def parse_type(t):
    m = re.fullmatch(r'(\w+)(?:\[(\d+)\])?', t)
    return m.group(1), int(m.group(2)) if m.group(2) else None


def type_size(t, structs):
    base, n = parse_type(t)
    size = PRIM[base][2] if base in PRIM else structs[base]['size']
    return size * (n or 1)


def type_align(t, structs):
    base, _ = parse_type(t)
    return PRIM[base][2] if base in PRIM else structs[base]['align']


def check_layout(docs):
    """Packed-by-construction check: declared offsets equal natural C layout, no holes, size matches."""
    structs = all_structs(docs)
    errors = []
    for name, s in structs.items():
        off = 0
        align = 1
        for f in s['fields']:
            a = type_align(f['type'], structs)
            align = max(align, a)
            if off % a:
                off += a - off % a
                errors.append(f'{name}.{f["name"]}: implicit padding before field')
            if f['offset'] != off:
                errors.append(f'{name}.{f["name"]}: offset {f["offset"]} != natural {off}')
            off = f['offset'] + type_size(f['type'], structs)
        if off % align:
            errors.append(f'{name}: tail padding {align - off % align}')
            off += align - off % align
        if off != s['size'] or align != s['align']:
            errors.append(f'{name}: size/align {off}/{align} != declared {s["size"]}/{s["align"]}')
    return errors


def c_value(v):
    if isinstance(v, str):
        return v + ('ULL' if len(v) > 10 else 'u')
    return f'{v}u' if v >= 0 else str(v)


def gen_c(name, d):
    guard = f'PLJ110NM_{name.upper()}_H'
    L = ['/* SPDX-License-Identifier: MIT */', f'/* Generated from schema/{name}.schema by tools/gen_schema.py. Do not edit. */',
         f'#ifndef {guard}', f'#define {guard}', '#include <stdint.h>']
    for inc in INCLUDES.get(name, []):
        L.append(f'#include "{inc}.h"')
    L += ['#ifdef __cplusplus', 'extern "C" {', '#endif', '']
    pfx = 'PLJ110NM' if name != 'rpc_protocol' else 'PLJ110_RENDER'
    L.append(f'#define {pfx}_{name.upper()}_ABI_MAJOR {d["abi_major"]}u')
    L.append(f'#define {pfx}_{name.upper()}_ABI_MINOR {d["abi_minor"]}u')
    for k, v in d.get('constants', {}).items():
        L.append(f'#define {k} {c_value(v)}')
    for k, v in d.get('hardware_constants', {}).items():
        L.append(f'#define PLJ110NM_HW_{k} {c_value(v)}')
    L.append('')
    for en, e in d.get('enums', {}).items():
        items = e.get('values') or e.get('bitflags')
        prefix = re.sub(r'(?<!^)(?=[A-Z])', '_', en.replace('PLJ110Nm','Plj110nm').replace('PLJ110','Plj110')).upper()
        L.append(f'/* {en}: {e["repr"]} */')
        L.append('enum {')
        for k, v in items.items():
            L.append(f'    {prefix}_{k} = {v}u,')
        L.append('};')
        L.append('')
    structs = all_structs({name: d})
    for sn, s in d.get('structs', {}).items():
        L.append(f'typedef struct {sn} {{')
        for f in s['fields']:
            base, n = parse_type(f['type'])
            ct = PRIM[base][0] if base in PRIM else base
            L.append(f'    {ct} {f["name"]}{f"[{n}]" if n else ""};')
        L.append(f'}} {sn};')
        L.append('')
    L.append('#ifndef PLJ110NM_STATIC_ASSERT')
    L.append('#if defined(__cplusplus)')
    L.append('#define PLJ110NM_STATIC_ASSERT static_assert')
    L.append('#define PLJ110NM_ALIGNOF alignof')
    L.append('#else')
    L.append('#define PLJ110NM_STATIC_ASSERT _Static_assert')
    L.append('#define PLJ110NM_ALIGNOF _Alignof')
    L.append('#endif')
    L.append('#endif')
    for sn, s in d.get('structs', {}).items():
        L.append(f'PLJ110NM_STATIC_ASSERT(sizeof({sn}) == {s["size"]}, "{sn} size");')
        L.append(f'PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF({sn}) == {s["align"]}, "{sn} align");')
    L += ['', '#ifdef __cplusplus', '}', '#endif', f'#endif /* {guard} */', '']
    return '\n'.join(L)


def rust_value(v):
    if isinstance(v, str):
        return v.replace('0x', '0x', 1)
    return str(v)


def gen_rust(name, d):
    L = ['// SPDX-License-Identifier: MIT', f'//! Generated from schema/{name}.schema by tools/gen_schema.py. Do not edit.', '#![allow(non_camel_case_types, dead_code)]']
    uses = INCLUDES.get(name, [])
    for u in uses:
        L.append(f'use crate::{u}::*;')
    L.append('')
    pfx = 'PLJ110NM' if name != 'rpc_protocol' else 'PLJ110_RENDER'
    L.append(f'pub const {pfx}_{name.upper()}_ABI_MAJOR: u32 = {d["abi_major"]};')
    L.append(f'pub const {pfx}_{name.upper()}_ABI_MINOR: u32 = {d["abi_minor"]};')
    for k, v in d.get('constants', {}).items():
        L.append(f'pub const {k}: u64 = {rust_value(v)};')
    for k, v in d.get('hardware_constants', {}).items():
        L.append(f'pub const PLJ110NM_HW_{k}: u64 = {rust_value(v)};')
    L.append('')
    for en, e in d.get('enums', {}).items():
        items = e.get('values') or e.get('bitflags')
        L.append(f'/// {en} ({"bitflags" if "bitflags" in e else "values"}, {e["repr"]}).')
        L.append(f'pub mod {re.sub(r"(?<!^)(?=[A-Z])", "_", en.replace('PLJ110Nm','Plj110nm').replace('PLJ110','Plj110')).lower()} {{')
        for k, v in items.items():
            L.append(f'    pub const {k}: {e["repr"]} = {v};')
        L.append('}')
        L.append('')
    every = all_structs(DOCS) if DOCS else d.get('structs', {})
    for sn, s in d.get('structs', {}).items():
        L.append('#[repr(C)]')
        L.append('#[derive(Clone, Copy, Debug, Default, PartialEq)]' if has_float(sn, every) else '#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]')
        L.append(f'pub struct {sn} {{')
        for f in s['fields']:
            base, n = parse_type(f['type'])
            rt = PRIM[base][1] if base in PRIM else base
            L.append(f'    pub {f["name"]}: {f"[{rt}; {n}]" if n else rt},')
        L.append('}')
        L.append(f'const _: () = assert!(core::mem::size_of::<{sn}>() == {s["size"]});')
        L.append(f'const _: () = assert!(core::mem::align_of::<{sn}>() == {s["align"]});')
        for f in s['fields']:
            L.append(f'const _: () = assert!(core::mem::offset_of!({sn}, {f["name"]}) == {f["offset"]});')
        L.append('')
    L.append('/// (struct, field, offset) rows for tools/gen_schema.py --verify.')
    L.append(f'pub const {name.upper()}_LAYOUT: &[(&str, &str, usize)] = &[')
    for sn, s in d.get('structs', {}).items():
        L.append(f'    ("{sn}", "", core::mem::size_of::<{sn}>()),')
        for f in s['fields']:
            L.append(f'    ("{sn}", "{f["name"]}", core::mem::offset_of!({sn}, {f["name"]})),')
    L.append('];')
    L.append('')
    return '\n'.join(L)


def outputs(docs):
    out = {}
    for n, d in docs.items():
        out[ROOT / 'schema' / 'include' / 'plj110nm' / f'{n}.h'] = gen_c(n, d)
        out[ROOT / 'rust' / 'plj110nm-schema' / 'src' / f'{n}.rs'] = gen_rust(n, d)
    # The kernel builds from its own tree: it gets a generated copy of the v2 RPC records.
    k = gen_c('rpc_protocol', docs['rpc_protocol']).replace(
        '/* Generated from', '/* Kernel copy of schema/include/plj110nm/rpc_protocol.h. Generated from', 1)
    out[ROOT.parents[1] / 'kernel' / 'src' / 'iokit' / 'Kernel' / 'arm' / 'PLJ110RenderABIv2.h'] = k
    return out


def expected_rows(docs):
    rows = set()
    for d in docs.values():
        for sn, s in d.get('structs', {}).items():
            rows.add((sn, '', s['size']))
            for f in s['fields']:
                rows.add((sn, f['name'], f['offset']))
    return rows


def verify_c(docs):
    src = ['#include <stdio.h>', '#include <stddef.h>'] + [f'#include "{n}.h"' for n in SCHEMAS] + ['int main(void){']
    for d in docs.values():
        for sn, s in d.get('structs', {}).items():
            src.append(f'printf("%s||%zu\\n","{sn}",sizeof({sn}));')
            for f in s['fields']:
                src.append(f'printf("%s|%s|%zu\\n","{sn}","{f["name"]}",offsetof({sn},{f["name"]}));')
    src.append('return 0;}')
    with tempfile.TemporaryDirectory() as t:
        c = Path(t) / 'dump.c'
        c.write_text('\n'.join(src))
        exe = Path(t) / 'dump'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT / 'schema/include/plj110nm'), str(c), '-o', str(exe)], check=True)
        got = {tuple(l.split('|')) for l in subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout.split()}
    return {(a, b, int(c)) for a, b, c in got}


def verify_rust():
    r = subprocess.run(['cargo', 'test', '-q', '-p', 'plj110nm-schema', '--', '--nocapture', 'layout_dump'], cwd=ROOT / 'rust', check=True, capture_output=True, text=True)
    rows = set()
    for l in r.stdout.splitlines():
        if l.startswith('LAYOUT|'):
            _, a, b, c = l.split('|')
            rows.add((a, b, int(c)))
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--check', action='store_true')
    ap.add_argument('--verify', action='store_true')
    a = ap.parse_args()
    global DOCS
    docs = load()
    DOCS = docs
    errors = check_layout(docs)
    if errors:
        sys.exit('layout errors:\n  ' + '\n  '.join(errors))
    drift = []
    for p, text in outputs(docs).items():
        if a.check or a.verify:
            if not p.is_file() or p.read_text() != text:
                drift.append(str(p.relative_to(ROOT)))
        else:
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(text)
    if drift:
        sys.exit('generated files out of date (run tools/gen_schema.py): ' + ', '.join(drift))
    if a.verify:
        want = expected_rows(docs)
        c, rs = verify_c(docs), verify_rust()
        for label, got in (('C', c), ('Rust', rs)):
            if got != want:
                sys.exit(f'{label} layout differs from JSON: missing={sorted(want - got)[:8]} extra={sorted(got - want)[:8]}')
        print(f'schemas ok: {len(want)} layout rows agree across JSON, C (cc offsetof) and Rust (offset_of!)')
    elif not a.check:
        print('generated', len(outputs(docs)), 'files')


if __name__ == '__main__':
    main()

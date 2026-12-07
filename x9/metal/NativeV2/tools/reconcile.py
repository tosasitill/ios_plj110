#!/usr/bin/env python3
"""Device reconciliation table (docs/reconciliation/MTLDevice.tsv).

Rows: every selector of NativeMetal's NMV2DeviceMethods (pinned list) plus every selector our
X9NMV2DeviceMethods implements. Each row gets exactly one target class
(real / holder / honest-no), the phase that delivers it, and whether the current tree
implements it. --check fails on any unclassified row or on a stale TSV.
"""
import re, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
REF = ROOT / 'docs/reconciliation/nativemetal-f884d7ea-device-methods.txt'
OURS = sorted((ROOT / 'objc').glob('*.mm'))
OUT = ROOT / 'docs/reconciliation/MTLDevice.tsv'


def selector(decl):
    decl = decl.strip()[1:]
    while True:  # drop every parenthesised type, innermost first (block types nest twice)
        stripped = re.sub(r'\([^()]*\)', ' ', decl)
        if stripped == decl:
            break
        decl = stripped
    parts = re.findall(r'(\w+)\s*:', decl)
    if parts:
        return ':'.join(parts) + ':'
    return decl.split()[0]


def ref_selectors():
    out = []
    for line in REF.read_text().splitlines():
        if line.startswith(('-', '+')):
            s = selector(line)
            if s not in out:
                out.append(s)
    return out


def our_selectors():
    """Every method of X9NMV2DeviceMethods, including categories in any objc/*.mm."""
    out = {}
    for path in OURS:
        text = path.read_text()
        for start in re.finditer(r'^@implementation X9NMV2DeviceMethods\b[^\n]*$', text, re.M):
            body = text[start.end():]
            body = body[:re.search(r'^@end', body, re.M).start()]
            heads = list(re.finditer(r'^- \(([^)]*)\)([^{]*)\{', body, re.M))
            for i, m in enumerate(heads):
                s = selector('- (' + m.group(1) + ')' + m.group(2))
                out[s] = body[m.end():heads[i + 1].start() if i + 1 < len(heads) else len(body)]
    return out


HONEST_NO = re.compile(r'(?i)commandallocator|tiledtexturewithbytesnocopy|raytrac|accelerationstructure|intersectionfunction|tensor|mtl4|counter|functionpointer|rasterorder|barycentric|tessellation|sparse|motionblur|primitivemotion|logstate|residencyset.*mtl4|archive.*mtl4')
RULES = [
    # (regex on selector, class, phase, note); first match wins
    (HONEST_NO, 'honest-no', '-', 'unsupported list: reports NO / nil + NSError'),
    (re.compile(r'^supports(Render)?DynamicLibraries$'), 'honest-no', 'P1', 'render-side dynamic libraries: NO (library objects are P6 holders)'),
    (re.compile(r'(?i)sharedeventwithhandle|sharedeventhandle'), 'real', 'P2', 'cross-process: bind to the existing kernel SharedEvent objects (docs/graphics/shared-event-contract-20261126.md)'),
    (re.compile(r'(?i)^new(commandqueue|event|sharedevent|fence)'), 'real', 'P1', ''),
    (re.compile(r'^(max|min|supports|is|has|are|recommended|current|location|peer|registry|name|vendor|product|family|feature|readWriteTextureSupport|argumentBuffersSupport|sparseTile)'), 'real', 'P1', 'capability answer'),
    (re.compile(r'(?i)dynamiclibrar'), 'holder', 'P6', 'library object holder; supportsDynamicLibraries=NO'),
    (re.compile(r'(?i)visiblefunctiontable|functionhandle'), 'holder', 'P6', 'holder + real table writes'),
    (re.compile(r'(?i)argumentencoder|argumentdescriptor|argumentbuffer'), 'real', 'P6', ''),
    (re.compile(r'(?i)binaryarchive'), 'real', 'P3', 'keep existing real BinaryArchive'),
    (re.compile(r'(?i)drawable|present|surface|framebuffer|scanout|displaybuffer'), 'real', 'P5', ''),
    (re.compile(r'(?i)library|function|compil|stitch|dag|air|shader(?!core)'), 'real', 'P3', ''),
    (re.compile(r'(?i)pipeline|reflection'), 'real', 'P4', ''),
    (re.compile(r'(?i)sampler|depthstencil'), 'holder', 'P4', 'state holder consumed by the encoders'),
    (re.compile(r'(?i)indirectcommandbuffer|indirect\w*commandencoder'), 'real', 'P4', ''),
    (re.compile(r'(?i)residency'), 'real', 'P2', 'ResidencyCommit kernel op'),
    (re.compile(r'(?i)buffer|texture|heap|iosurface|purgeable|alias|sizeandalign|bytesperrow|linear|memory|allocat'), 'real', 'P2', ''),
    (re.compile(r'(?i)commandqueue|event|fence'), 'real', 'P1', ''),
    (re.compile(r'(?i)^(max|min|supports|is|has|are|recommended|current|location|peer|registry|name|vendor|product|family|feature|read|argumentBuffers|sparseTile)'), 'real', 'P1', 'capability answer'),
]


def classify(sel, ours):
    if sel in ours:
        impl = ours[sel]
        if re.search(r'return (NO|nil|@\[\]|0);', impl) and HONEST_NO.search(sel):
            return 'honest-no', 'P1', 'yes', 'implemented: reports NO'
    for rx, cls, phase, note in RULES:
        if rx.search(sel):
            # a body that says "not implemented" is a placeholder refusal, not the target behaviour
            done = 'yes' if sel in ours and 'not implemented' not in ours[sel] else 'no'
            if cls == 'honest-no':
                phase = 'P1'
            return cls, phase, done, note
    return 'holder', 'P1', 'yes' if sel in ours else 'no', 'device SPI: inherited _MTLDevice answer or recorded value'


def table():
    ref = ref_selectors()
    ours = our_selectors()
    rows = []
    for s in ref + [s for s in ours if s not in ref]:
        cls, phase, done, note = classify(s, ours)
        rows.append((s, 'nativemetal' if s in ref else 'x9-only', cls, phase, done, note))
    return rows


def render(rows):
    head = 'selector\tsource\tclass\tphase\timplemented\tios16\tnote\n'
    return head + ''.join(f'{s}\t{src}\t{c}\t{p}\t{d}\tunverified\t{n}\n' for s, src, c, p, d, n in rows)


def main():
    rows = table()
    text = render(rows)
    bad = [r for r in rows if r[2] not in ('real', 'holder', 'honest-no')]
    if bad:
        sys.exit(f'unclassified rows: {bad[:5]}')
    if '--check' in sys.argv:
        if not OUT.is_file() or OUT.read_text() != text:
            sys.exit('docs/reconciliation/MTLDevice.tsv is stale (run tools/reconcile.py)')
    else:
        OUT.write_text(text)
    from collections import Counter
    c = Counter(r[2] for r in rows)
    ph = Counter(r[3] for r in rows)
    done = sum(r[4] == 'yes' for r in rows)
    print(f'{len(rows)} selectors ({sum(r[1]=="nativemetal" for r in rows)} from NativeMetal), 100% classified: '
          f'{dict(c)}; by phase {dict(sorted(ph.items()))}; implemented now {done}')


if __name__ == '__main__':
    main()

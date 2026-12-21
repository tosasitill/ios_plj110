#!/usr/bin/env python3
"""Reconciliation tables for the 27 interface classes of the NativeMetal V2 rewrite.

For every class: the pinned method list of NativeMetal V2's implementing class (UniXNU/NativeMetal
f884d7ea, objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm) plus every selector our objc/*.mm
implements for the matching PLJ110NMV2 class (categories, declared properties and superclasses
included). Each row gets exactly one target class (real / holder / honest-no), the phase that
delivers it, and whether the current tree implements it. Output: docs/reconciliation/<Class>.tsv
and SUMMARY.md.

  tools/reconcile.py                 regenerate the tables
  tools/reconcile.py --check         fail on an unclassified row or a stale table (run_host_checks.sh)
  tools/reconcile.py --extract REF   re-pin the NativeMetal method lists from a NativeMetal checkout
"""
import re
import sys
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DOCS = ROOT / 'docs/reconciliation'
PIN_DEVICE = DOCS / 'nativemetal-f884d7ea-device-methods.txt'
PIN_CLASSES = DOCS / 'nativemetal-f884d7ea-class-methods.txt'
REF_MM = 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm'
NM_COMMIT = 'f884d7ea60213e366d6b3da4d3427ac151b41ad2'
BT = chr(96)

REFLECTION = ['TextureReferenceType', 'PointerType', 'ArrayType', 'StructMember', 'StructType', 'Argument',
              'RenderPipelineReflection', 'ComputePipelineReflection', 'FunctionReflection', 'FunctionConstant']

# (table, NativeMetal classes, our class candidates, protocol fallback, default class, default phase, note)
CLASSES = [
    ('MTLDevice', ['NMV2DeviceMethods'], ['PLJ110NMV2DeviceMethods'], None, None, None, ''),
    ('MTLCommandQueue', ['NMV2CommandQueue'], ['PLJ110NMV2CommandQueue'], 'MTLCommandQueue', 'real', 'P1', ''),
    ('MTLCommandBuffer', ['NMV2CommandBuffer'], ['PLJ110NMV2CommandBuffer'], 'MTLCommandBuffer', 'real', 'P1', ''),
    ('MTLRenderCommandEncoder', ['NMV2RenderCommandEncoder'], ['PLJ110NMV2RenderEncoder', 'PLJ110NMV2RenderCommandEncoder'], None, 'real', 'P4', ''),
    ('MTLDeferredRenderCommandEncoder', ['NMV2DeferredRenderCommandEncoder'], ['PLJ110NMV2DeferredRenderEncoder'], None, 'real', 'P4', 'records into a child recorder; spliced by the parallel encoder'),
    ('MTLParallelRenderCommandEncoder', ['NMV2ParallelRenderCommandEncoder'], ['PLJ110NMV2ParallelRenderEncoder'], 'MTLParallelRenderCommandEncoder', 'real', 'P4', ''),
    ('MTLComputeCommandEncoder', ['NMV2ComputeCommandEncoder'], ['PLJ110NMV2ComputeEncoder', 'PLJ110NMV2ComputeCommandEncoder'], 'MTLComputeCommandEncoder', 'real', 'P4', ''),
    ('MTLBlitCommandEncoder', ['NMV2BlitCommandEncoder'], ['PLJ110NMV2BlitEncoder', 'PLJ110NMV2BlitCommandEncoder'], 'MTLBlitCommandEncoder', 'real', 'P4', ''),
    ('MTLBuffer', ['NMV2Buffer'], ['PLJ110NMV2Buffer'], 'MTLBuffer', 'real', 'P2', ''),
    ('MTLTexture', ['NMV2Texture'], ['PLJ110NMV2Texture'], 'MTLTexture', 'real', 'P2', ''),
    ('MTLHeap', ['NMV2Heap'], ['PLJ110NMV2Heap'], 'MTLHeap', 'real', 'P2', ''),
    ('MTLResidencySet', ['NMV2ResidencySet'], ['PLJ110NMV2ResidencySet'], None, 'real', 'P2', ''),
    ('MTLLibrary', ['NMV2Library'], ['PLJ110NMV2Library'], 'MTLLibrary', 'real', 'P3', ''),
    ('MTLDynamicLibrary', ['NMV2DynamicLibrary'], ['PLJ110NMV2DynamicLibrary'], 'MTLDynamicLibrary', 'real', 'P3', 'real: recorded dependencies/preloaded libraries link visible functions at pipeline creation; serialize trailer + file stamp reload'),
    ('MTLFunction', ['NMV2Function'], ['PLJ110NMV2Function'], 'MTLFunction', 'real', 'P3', ''),
    ('MTLFunctionHandle', ['NMV2FunctionHandle'], ['PLJ110NMV2FunctionHandle'], 'MTLFunctionHandle', 'holder', 'P6', 'holder'),
    ('MTLVisibleFunctionTable', ['NMV2VisibleFunctionTable'], ['PLJ110NMV2VisibleFunctionTable'], 'MTLVisibleFunctionTable', 'holder', 'P6', 'holder + real table writes'),
    ('MTLArgumentEncoder', ['NMV2ArgumentEncoder'], ['PLJ110NMV2ArgumentEncoder'], 'MTLArgumentEncoder', 'real', 'P6', 'Tier-2 layout: GPU VAs and descriptor-heap resource IDs'),
    ('MTLComputePipelineState', ['NMV2ComputePipelineState'], ['PLJ110NMV2ComputePipelineState', 'PLJ110NMV2ComputePipeline'], 'MTLComputePipelineState', 'real', 'P4', ''),
    ('MTLRenderPipelineState', ['NMV2RenderPipelineState'], ['PLJ110NMV2RenderPipelineState', 'PLJ110NMV2RenderPipeline'], 'MTLRenderPipelineState', 'real', 'P4', ''),
    ('MTLSamplerState', ['NMV2SamplerState'], ['PLJ110NMV2SamplerState', 'PLJ110NMV2Sampler'], 'MTLSamplerState', 'holder', 'P4', 'state holder consumed by the encoders'),
    ('MTLDepthStencilState', ['NMV2DepthStencilState'], ['PLJ110NMV2DepthStencilState'], 'MTLDepthStencilState', 'holder', 'P4', 'state holder consumed by the encoders'),
    ('MTLEvent', ['NMV2Event'], ['PLJ110NMV2Event'], None, 'real', 'P1', ''),
    ('MTLSharedEvent', ['NMV2SharedEvent'], ['PLJ110NMV2SharedEvent'], 'MTLSharedEvent', 'real', 'P1', ''),
    ('MTLFence', ['NMV2Fence'], ['PLJ110NMV2Fence'], 'MTLFence', 'real', 'P4', 'real fence with MTLRenderStages (NativeMetal has a 5-line holder; not copied)'),
    ('MTLBinaryArchive', ['NMV2BinaryArchive'], ['PLJ110NMV2BinaryArchive'], 'MTLBinaryArchive', 'real', 'P3', 'real archive (NativeMetal is all stubs; not copied)'),
    ('Reflection', ['NMV2' + n for n in REFLECTION], ['PLJ110NMV2' + n for n in REFLECTION], None, 'real', 'P3', 'reflection object graph'),
    # not one of the 27 classes, but one of the 8 missing surfaces of the spec
    ('MTLDrawable', ['NMV2GLDrawable'], ['PLJ110NMV2Drawable', 'PLJ110NMV2MetalDrawable'], 'MTLDrawable', 'real', 'P5', 'present surface'),
]

HONEST_NO = re.compile(r'(?i)commandallocator|tiledtexturewithbytesnocopy|raytrac|accelerationstructure|intersectionfunction|tensor|mtl4|counter|rasterorder|barycentric|tessellation|drawpatches|patchcontrol|stageinregion|sparse|texturemapping|motionblur|primitivemotion|logstate|residencyset.*mtl4|archive.*mtl4|mesh|rasterizationrate')
# Timestamp counters are real (PLJ110NMV2Counters.mm: CSF STORE_STATE TIMESTAMP);
# only these selectors escape the counter honest-no bucket. MTL4/texture-access
# counters and queue-internal counter SPI stay honest-no.
COUNTER_REAL = re.compile(r'^(supportsCounterSampling:|counterSets|newCounterSampleBufferWithDescriptor:error:|sampleCountersInBuffer:atSampleIndex:withBarrier:|sampleCounter:index:flags:|recordCounterEnd:index:flags:|emitCounterEnds|resolveCounters:inRange:destinationBuffer:destinationOffset:)$')
DEVICE_RULES = [
    # (regex on selector, class, phase, note); first match wins
    (COUNTER_REAL, 'real', 'P1', 'timestamp counter set: CSF STORE_STATE TIMESTAMP (PLJ110NMV2Counters.mm)'),
    (HONEST_NO, 'honest-no', '-', 'unsupported list: reports NO / nil + NSError'),
    (re.compile(r'^supports(Render)?DynamicLibraries$'), 'real', 'P3', 'dynamic libraries link at pipeline creation (compute + render stages)'),
    (re.compile(r'(?i)sharedeventwithhandle|sharedeventhandle'), 'real', 'P2', 'cross-process: bind to the existing kernel SharedEvent objects (docs/graphics/shared-event-contract-20261126.md)'),
    (re.compile(r'(?i)^new(commandqueue|event|sharedevent|fence)'), 'real', 'P1', ''),
    (re.compile(r'^(max|min|supports|is|has|are|recommended|current|location|peer|registry|name|vendor|product|family|feature|readWriteTextureSupport|argumentBuffersSupport|sparseTile)'), 'real', 'P1', 'capability answer'),
    (re.compile(r'(?i)dynamiclibrar'), 'real', 'P3', 'newDynamicLibrary:/WithURL: real; dependencies recorded via MTLCompileOptions.libraries'),
    (re.compile(r'(?i)visiblefunctiontable|functionhandle'), 'real', 'P6', 'runtime function-id dispatch (docs/visible-function-tables.md)'),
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
]
# class tables: honest-no first, NativeMetal-internal hooks, then the class default
CLASS_RULES = [
    (COUNTER_REAL, 'real', 'timestamp counter sampling/resolve (PLJ110NMV2Counters.mm)'),
    (HONEST_NO, 'honest-no', 'unsupported list: refuses (NO / nil / ignored + counted)'),
    (re.compile(r'^(nmV2|nm_|_nm)'), 'holder', 'NativeMetal-internal hook; the PLJ110 equivalent is a helper function'),
]
PHASE_RULES = [
    (re.compile(r'(?i)present|drawable'), 'P5'),
    (re.compile(r'(?i)(render|compute|blit|resourcestate)commandencoder'), 'P4'),
]
REFUSAL = re.compile(r'not implemented|plj110nmv2_refuse')
# classes that implement forwardingTargetForSelector: to an object of another class of ours
FORWARDS = {'PLJ110NMV2DeferredRenderEncoder': 'PLJ110NMV2RenderEncoder'}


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


def method_heads(body):
    """(kind, selector, declaration, method body) for every method of an @implementation body."""
    lines = body.split('\n')
    out = []
    i = 0
    while i < len(lines):
        if re.match(r'^[-+] \(', lines[i]):
            head = lines[i]
            j = i
            while '{' not in head and j + 1 < len(lines):
                j += 1
                head += ' ' + lines[j].strip()
            decl = head.split('{')[0]
            k = j + 1
            while k < len(lines) and not re.match(r'^[-+] \(', lines[k]):
                k += 1
            text = head[len(decl):] + '\n' + '\n'.join(lines[j + 1:k])
            out.append((head[0], selector(decl), ' '.join(decl.split()), text))
            i = k
        else:
            i += 1
    return out


def impl_blocks(text):
    """{class: [(kind, selector, decl, body)]} for every @implementation (categories merged)."""
    out = {}
    for m in re.finditer(r'^@implementation (\w+)\b[^\n]*$', text, re.M):
        rest = text[m.end():]
        end = re.search(r'^@end\b', rest, re.M)
        body = rest[:end.start()] if end else rest
        out.setdefault(m.group(1), []).extend(method_heads(body))
    return out


# ---------------------------------------------------------------------------------------------
# pinned NativeMetal lists

def extract(ref_root):
    text = (Path(ref_root) / REF_MM).read_text()
    blocks = impl_blocks(text)
    lines = [f'# NativeMetal V2 implementing-class method declarations, UniXNU/NativeMetal {NM_COMMIT}',
             f'# {REF_MM} (full declarations, continuation lines joined); "@class X" starts the list of class X']
    for _, refs, *_ in CLASSES[1:]:
        for r in refs:
            lines.append(f'@class {r}')
            lines.extend(d for _, _, d, _ in blocks.get(r, []))
    PIN_CLASSES.write_text('\n'.join(lines) + '\n')
    print(f'pinned {PIN_CLASSES.relative_to(ROOT)}')


def pinned_class_lists():
    out = {}
    cur = None
    if not PIN_CLASSES.is_file():
        sys.exit(f'{PIN_CLASSES} missing (run tools/reconcile.py --extract /root/ref/NativeMetal)')
    for line in PIN_CLASSES.read_text().splitlines():
        if line.startswith('@class '):
            cur = line.split()[1]
            out.setdefault(cur, [])
        elif cur and line.startswith(('-', '+')):
            s = selector(line)
            if s not in out[cur]:
                out[cur].append(s)
    return out


def pinned_device_list():
    out = []
    for line in PIN_DEVICE.read_text().splitlines():
        if line.startswith(('-', '+')):
            s = selector(line)
            if s not in out:
                out.append(s)
    return out


# ---------------------------------------------------------------------------------------------
# our tree

def our_tree():
    impls, supers, protos, props = {}, {}, {}, {}
    for path in sorted((ROOT / 'objc').glob('*.mm')) + sorted((ROOT / 'objc').glob('*.h')):
        text = path.read_text(errors='replace')
        for cls, methods in impl_blocks(text).items():
            d = impls.setdefault(cls, {})
            for _, s, _, body in methods:
                d.setdefault(s, body)
        for m in re.finditer(r'^@interface (\w+)\s*:\s*(\w+)\s*(<[^>{]*>)?', text, re.M):
            supers[m.group(1)] = m.group(2)
            protos[m.group(1)] = set(re.findall(r'\w+', m.group(3) or ''))
        for m in re.finditer(r'^@interface (\w+)\b[^\n]*$', text, re.M):
            rest = text[m.end():]
            end = re.search(r'^@end\b', rest, re.M)
            body = rest[:end.start()] if end else rest
            for p in re.finditer(r'^@property\s*(\([^)]*\))?\s*[^;]*?\b(\w+)\s*;', body, re.M):
                attrs = p.group(1) or ''
                name = p.group(2)
                getter = re.search(r'getter\s*=\s*(\w+)', attrs)
                acc = props.setdefault(m.group(1), {})
                acc[getter.group(1) if getter else name] = '@property'
                if 'readonly' not in attrs:
                    acc['set' + name[0].upper() + name[1:] + ':'] = '@property'
    return impls, supers, protos, props


def our_methods(cls, tree):
    impls, supers, _, props = tree
    out = {}
    seen = set()
    c = cls
    while c and c not in seen and (c in impls or c in props or c in supers):
        seen.add(c)
        for s, b in impls.get(c, {}).items():
            out.setdefault(s, b)
        for s, b in props.get(c, {}).items():
            out.setdefault(s, b)
        c = supers.get(c)
    return out


def resolve_ours(entry, tree, claimed):
    _, _, cands, proto, *_ = entry
    impls, _, protos, _ = tree
    found = [c for c in cands if c in impls]
    if found:
        return found
    if proto:
        for c, ps in sorted(protos.items()):
            if proto in ps and c not in claimed and c in impls:
                return [c]
    return []


# ---------------------------------------------------------------------------------------------
# classification

def classify_device(sel, ours):
    if sel in ours:
        impl = ours[sel]
        if re.search(r'return (NO|nil|@\[\]|0);', impl) and HONEST_NO.search(sel) and not COUNTER_REAL.search(sel):
            return 'honest-no', 'P1', 'yes', 'implemented: reports NO'
    for rx, cls, phase, note in DEVICE_RULES:
        if rx.search(sel):
            done = 'yes' if sel in ours and not REFUSAL.search(ours[sel]) else 'no'
            if cls == 'honest-no':
                phase = 'P1'
            return cls, phase, done, note
    return 'holder', 'P1', 'yes' if sel in ours else 'no', 'device SPI: inherited _MTLDevice answer or recorded value'


def classify_class(sel, ours, default_cls, default_phase, note):
    phase = default_phase
    for rx, ph in PHASE_RULES:
        if rx.search(sel):
            phase = ph
            break
    cls = default_cls
    for rx, c, n in CLASS_RULES:
        if rx.search(sel):
            cls, note = c, n
            break
    if sel in ('setResponsibleTaskIDs:count:', 'setResponsibleProcess:'):
        cls, note = 'holder', 'accepted without per-task attribution'
    if cls == 'holder' and re.match(r'^(nmV2|nm_|_nm)', sel):
        return cls, phase, 'n/a', note
    if sel in ours:
        body = ours[sel]
        done = 'no' if (cls != 'honest-no' and REFUSAL.search(body) and len(body) < 400) else 'yes'
    else:
        done = 'no'
    return cls, phase, done, note


def build_tables():
    tree = our_tree()
    claimed = set()
    tables = []
    ref_lists = None
    for entry in CLASSES:
        name, refs, cands, proto, dcls, dphase, note = entry
        if name == 'MTLDevice':
            ref = pinned_device_list()
            ours = our_methods('PLJ110NMV2DeviceMethods', tree)
            rows = []
            for s in ref + [s for s in ours if s not in ref]:
                c, p, d, n = classify_device(s, ours)
                rows.append((s, 'nativemetal' if s in ref else 'plj110-only', c, p, d, n))
            tables.append((name, ['PLJ110NMV2DeviceMethods'], rows))
            continue
        if ref_lists is None:
            ref_lists = pinned_class_lists()
        rows = []
        if name == 'Reflection':
            for r, ourname in zip(refs, cands):
                ours = our_methods(ourname, tree)
                ref = ref_lists.get(r, [])
                for s in ref + [s for s in ours if s not in ref]:
                    c, p, d, n = classify_class(s, ours, dcls, dphase, note)
                    rows.append((f'MTL{r[4:]}.{s}', 'nativemetal' if s in ref else 'plj110-only', c, p, d, n))
            found = [c for c in cands if c in tree[0]]
        else:
            found = resolve_ours(entry, tree, claimed)
            claimed.update(found)
            ours = {}
            forwarded = set()
            for c in found:
                for s, b in our_methods(c, tree).items():
                    ours.setdefault(s, b)
                target = FORWARDS.get(c)
                if target and 'forwardingTargetForSelector:' in ours:
                    for s, b in our_methods(target, tree).items():
                        if s not in ours:
                            ours[s] = b
                            forwarded.add((s, target))
            fwd = dict(forwarded)
            ref = []
            for r in refs:
                ref += [s for s in ref_lists.get(r, []) if s not in ref]
            for s in ref + [s for s in ours if s not in ref and s not in fwd]:
                c, p, d, n = classify_class(s, ours, dcls, dphase, note)
                if s in fwd:
                    n = f'forwarded to {fwd[s]} (records into the child recorder)'
                rows.append((s, 'nativemetal' if s in ref else 'plj110-only', c, p, d, n))
        tables.append((name, found, rows))
    return tables


def render(rows):
    head = 'selector\tsource\tclass\tphase\timplemented\tios16\tnote\n'
    return head + ''.join(f'{s}\t{src}\t{c}\t{p}\t{d}\tunverified\t{n}\n' for s, src, c, p, d, n in rows)


def summary(tables):
    q = lambda s: BT + s + BT
    out = ['# Reconciliation summary', '',
           'Generated by ' + q('tools/reconcile.py') + '; do not edit. Reference: UniXNU/NativeMetal ' + q(NM_COMMIT[:8]) +
           ' implementing classes (pinned lists in this directory).',
           'Every row is classified real / holder / honest-no. ' + q('implemented') + ' reflects the current tree: a body that only '
           'refuses counts as not implemented, except on honest-no rows. ObjC++ is not compiled on the host, so '
           + q('implemented') + ' means present in source, not device-verified.', '',
           '| table | PLJ110 class(es) | NativeMetal | plj110-only | real | holder | honest-no | implemented | open |',
           '|---|---|---:|---:|---:|---:|---:|---:|---:|']
    tot = Counter()
    for name, found, rows in tables:
        c = Counter(r[2] for r in rows)
        nm = sum(r[1] == 'nativemetal' for r in rows)
        done = sum(r[4] in ('yes', 'n/a') for r in rows)
        opened = len(rows) - done
        tot.update({'rows': len(rows), 'nm': nm, 'real': c['real'], 'holder': c['holder'], 'no': c['honest-no'], 'done': done, 'open': opened})
        cls = ', '.join(q(f) for f in found) or '(missing)'
        out.append(f'| [{name}]({name}.tsv) | {cls} | {nm} | {len(rows) - nm} | {c["real"]} | {c["holder"]} | {c["honest-no"]} | {done} | {opened} |')
    out.append(f'| **total** | | {tot["nm"]} | {tot["rows"] - tot["nm"]} | {tot["real"]} | {tot["holder"]} | {tot["no"]} | {tot["done"]} | {tot["open"]} |')
    out += ['', '100% of rows are classified (' + q('--check') + ' fails otherwise). ' + q('n/a') +
            ': NativeMetal-internal hooks (' + q('nmV2*') + ') with no Metal-visible meaning.',
            'MTLDrawable is not one of the 27 classes; it is listed because it is one of the 8 surfaces the spec requires.', '']
    return '\n'.join(out), tot


def main():
    if '--extract' in sys.argv:
        extract(sys.argv[sys.argv.index('--extract') + 1])
        return
    tables = build_tables()
    files = {}
    for name, _, rows in tables:
        bad = [r for r in rows if r[2] not in ('real', 'holder', 'honest-no')]
        if bad:
            sys.exit(f'{name}: unclassified rows: {bad[:5]}')
        files[DOCS / f'{name}.tsv'] = render(rows)
    text, tot = summary(tables)
    files[DOCS / 'SUMMARY.md'] = text
    if '--check' in sys.argv:
        stale = [p.name for p, t in files.items() if not p.is_file() or p.read_text() != t]
        if stale:
            sys.exit(f'stale reconciliation tables: {", ".join(stale)} (run tools/reconcile.py)')
    else:
        for p, t in files.items():
            p.write_text(t)
    print(f'{len(tables)} tables, {tot["rows"]} rows ({tot["nm"]} from NativeMetal), 100% classified: '
          f'real {tot["real"]} holder {tot["holder"]} honest-no {tot["no"]}; implemented now {tot["done"]}, open {tot["open"]}')


if __name__ == '__main__':
    main()

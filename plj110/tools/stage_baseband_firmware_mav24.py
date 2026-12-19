#!/usr/bin/env python3
"""Provision one separate, 96 MiB, pinned+immutable baseband file for iOS 27 (24A446).

Layout: bytes [0, 34 MiB) hold the existing Mav17 20H392 pack unchanged (the D22 path reads it
from offset 0), then at 34 MiB an "PLJ110BBF024" part with the original Mav24-3.02.02 bbcfg.mbn
(u64 size, sha256, data 4096 bytes later). The kernel (plj110_baseband_firmware.inc) installs that
original bbcfg instead of its sparse copy. Starts from the current native iOS 27 root manifest,
whose firmware_policy (the 34 MiB Mav17 file) is left in place as a protected extent.

Requires explicit --create --yes after user approval. Never reuses an existing file in create
mode. Raw writes target only the new file's verified extents with old-content checks and
readback; root/cryptex/extension/plugin/log/old firmware files are read-only.
"""
import argparse, copy, datetime, hashlib, json, os, shlex, struct, subprocess, sys, zipfile
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from ufs_manifest import extents
from ufs_root_manifest import load, validate
from userdata_device import resolve_userdata
from ios27_root_manifest import PINFILE

ROOT = Path(__file__).resolve().parents[2]
BLOCK = 4096
MIB = 1 << 20
ALLOCATION = 96 * MIB
BASE24 = 34 * MIB
NAME = 'baseband-Mav17-Mav24-24A446.pack'
BBFW24_SHA = '39cbc0b0bc78dd40acfafa674686e30b7206c5a0e219a9a49803402dc6fb17ad'


def digest(data):
    return hashlib.sha256(data).hexdigest()


def now():
    return datetime.datetime.now().astimezone().isoformat()


def save(path, value):
    temporary = path.with_suffix(path.suffix + '.tmp')
    with temporary.open('w') as f:
        os.chmod(temporary, 0o600)
        json.dump(value, f, indent=2)
        f.write('\n')
        f.flush()
        os.fsync(f.fileno())
    temporary.replace(path)


def overlap(a, b):
    return a['partition_block'] < b['partition_block'] + b['blocks'] and b['partition_block'] < a['partition_block'] + a['blocks']


def uncovered(start, count, covers):
    left = [(start, start + count)]
    for e in covers:
        p, end = e['partition_block'], e['partition_block'] + e['blocks']
        nxt = []
        for a, b in left:
            if b <= p or end <= a:
                nxt.append((a, b))
            else:
                if a < p:
                    nxt.append((a, p))
                if end < b:
                    nxt.append((end, b))
        left = nxt
        if not left:
            break
    return left


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--root-manifest', type=Path, required=True)
    ap.add_argument('--mav17-pack', type=Path, required=True, help='the PLJ110BBF001 pack in the current firmware file')
    ap.add_argument('--mav24-bbfw', type=Path, required=True)
    ap.add_argument('--state-dir', type=Path, required=True)
    ap.add_argument('--serial', required=True)
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument('--create', action='store_true')
    mode.add_argument('--resume', action='store_true')
    ap.add_argument('--yes', action='store_true')
    a = ap.parse_args()
    if not a.yes:
        raise ValueError('explicit user approval and --yes are required')
    os.umask(0o077)
    state_dir = a.state_dir.resolve()
    if not state_dir.is_relative_to((ROOT / '.local').resolve()):
        raise ValueError('private staging state must be inside the gitignored .local directory')
    m = load(a.root_manifest, native=True)
    old_fw = m.get('firmware_policy')
    if m.get('root_kind') != 'apfs-container-24A446' or not m.get('write_policy') or not old_fw:
        raise ValueError('requires the native 24A446 root manifest with the Mav17 firmware_policy')
    mav17 = a.mav17_pack.read_bytes()
    if mav17[:8] != b'PLJ110BBF001' or len(mav17) != old_fw['payload_bytes'] or digest(mav17) != old_fw['sha256'] or len(mav17) > BASE24:
        raise ValueError('Mav17 pack does not match the provisioned firmware_policy')
    raw24 = a.mav24_bbfw.read_bytes()
    if digest(raw24) != BBFW24_SHA:
        raise ValueError('unexpected Mav24 bbfw')
    bbcfg = zipfile.ZipFile(a.mav24_bbfw).read('bbcfg.mbn')
    head = bytearray(BLOCK)
    head[:8] = b'PLJ110BBF024'
    head[8:16] = struct.pack('<Q', len(bbcfg))
    head[16:48] = hashlib.sha256(bbcfg).digest()
    pack = mav17 + bytes(BASE24 - len(mav17)) + bytes(head) + bbcfg
    if len(pack) > ALLOCATION:
        raise ValueError('combined pack exceeds the 96 MiB allocation')
    serial = a.serial
    base_dir = str(Path(old_fw['device_file']).parent)
    path = base_dir + '/' + NAME
    tool = PINFILE
    q = shlex.quote
    binding = {'root_manifest_sha256': digest(a.root_manifest.read_bytes()), 'pack_sha256': digest(pack),
               'device_file': path, 'allocation_bytes': ALLOCATION, 'adb_serial': serial}
    state_file = state_dir / 'provisioning.json'
    if a.create:
        state_dir.mkdir(parents=True, exist_ok=False)
        state = {'binding': binding, 'started': now(), 'phase': 'preflight'}
        save(state_file, state)
    else:
        state = json.loads(state_file.read_text())
        if state['binding'] != binding or 'firmware' not in state:
            raise ValueError('resume state does not match this root/package/device/file')
        if state.get('phase') == 'complete':
            raise ValueError('already complete')
    audit = (state_dir / 'operations.jsonl').open('a')

    def record(value):
        audit.write(json.dumps({'time': now(), **value}) + '\n')
        audit.flush()

    def adb(command, data=None, timeout=180):
        p = subprocess.run(['adb', '-s', serial] + (['exec-out'] if data is None else ['shell', '-T']) +
                           ['su', '-c', command], input=data, capture_output=True, timeout=timeout)
        record({'command': command, 'input_bytes': 0 if data is None else len(data),
                'returncode': p.returncode, 'stdout_bytes': len(p.stdout)})
        if p.returncode:
            raise RuntimeError('adb operation failed: ' + p.stderr[-800:].decode(errors='replace'))
        return p.stdout

    def preflight(manifest, name):
        p = subprocess.run([sys.executable, '-I', str(ROOT / 'plj110/tools/check_plaintext_root.py'),
                            '--manifest', str(manifest), '--serial', serial], capture_output=True, timeout=900)
        (state_dir / name).write_bytes(p.stdout + p.stderr)
        record({'preflight': name, 'returncode': p.returncode})
        if p.returncode:
            raise RuntimeError('root/firmware preflight failed; see private ' + name)
        print(p.stdout.decode().strip()[-1500:], flush=True)

    def capture(file):
        status = adb('stat -c "%i %s %f" ' + q(file) + ' && lsattr ' + q(file) + ' && ' + q(tool) + ' status ' + q(file)).decode().splitlines()
        inode, size, mode_bits = status[0].split()
        if (int(mode_bits, 16) & 0o170000) != 0o100000:
            raise ValueError('not a regular pinned file')
        if 'i' not in status[1].split()[0] or ': pinned (GC move failures 0)' not in status[2]:
            raise ValueError('pin/immutable protection missing or GC move failures present: ' + file)
        table = json.loads(adb(q(tool) + ' extents ' + q(file) + ' --json'))
        return {'device_file': file, 'inode': int(inode), 'bytes': int(size), 'android_extents': table,
                'extents': extents(table, m['partition_blocks'])['extents']}

    try:
        device = resolve_userdata(lambda c: adb(c).decode(), m)
        print('Verified physical userdata:', device, flush=True)

        def root_header():
            header = adb(q(tool) + ' rawreadat ' + q(m['device_file']) + ' ' + device + ' 0 65536 2>/dev/null')
            if len(header) != 65536:
                raise ValueError('short root header read')
            return digest(header)

        preflight(a.root_manifest, 'preflight-before.log')
        root_before = root_header()
        plugins = json.loads((ROOT / 'plj110/mailbox/mailbox-manifest.json').read_text())
        original = [m['device_file'], old_fw['device_file']] + [f['file'] for f in plugins['files']]
        for key in ('log_policy', 'apfs_policy', 'extension_policy'):
            if m.get(key):
                original.append(m[key]['device_file'])
        before = {file: capture(file) for file in dict.fromkeys(original)}
        if any(before[old_fw['device_file']][k] != old_fw[k] for k in ('inode', 'bytes', 'android_extents', 'extents')):
            raise ValueError('existing Mav17 firmware file identity/map changed')
        save(state_dir / 'existing-files-before.json', before)
        if a.create:
            adb('test ! -e ' + q(path) + ' && test ! -L ' + q(path))
            adb(q(tool) + ' create ' + q(path) + ' ' + str(ALLOCATION // MIB))
            adb('chattr +i ' + q(path))
            fw = capture(path)
            if fw['bytes'] != ALLOCATION or len(fw['extents']) > 256:
                raise ValueError('new allocation size/extent count mismatch')
            fw.update({'version': 1, 'kind': 'dedicated-readonly-bbfw', 'pinned': True, 'immutable': True,
                       'initial_content_verified': False, 'payload_bytes': len(pack), 'sha256': digest(pack),
                       'mav17_payload_bytes': len(mav17), 'mav17_sha256': digest(mav17),
                       'mav24_offset': BASE24, 'mav24_bbcfg_bytes': len(bbcfg), 'mav24_bbcfg_sha256': digest(bbcfg)})
            state.update({'firmware': fw, 'phase': 'allocated-unvalidated', 'root_header_before': root_before})
            save(state_file, state)
        else:
            fw = state['firmware']
        identity = {k: fw[k] for k in ('device_file', 'inode', 'bytes', 'android_extents', 'extents')}
        if capture(path) != identity:
            raise ValueError('captured allocation identity/map changed')
        reserved = list(m['extents'])
        for key in ('log_policy', 'apfs_policy', 'extension_policy', 'firmware_policy'):
            reserved += m.get(key, {}).get('extents', [])
        reserved += [e for f in before.values() for e in f['extents']]
        if any(overlap(e, o) for e in fw['extents'] for o in reserved):
            raise ValueError('new file overlaps a live root/cryptex/extension/plugin/log/firmware file')
        protected = m['write_policy']['protected_extents']
        # Blocks Android just allocated to this new file have no live owner. Like the Mav17 tool,
        # move only that intersection from protected_extents into the firmware reservation (still
        # excluded from every iOS write view); the old exclusion union must stay covered.
        collisions = [{'protected_index': i, 'old': o} for i, o in enumerate(protected)
                      for e in fw['extents'] if overlap(e, o)]
        protected_after = [{'partition_block': x, 'blocks': y - x} for o in protected
                           for x, y in uncovered(o['partition_block'], o['blocks'], fw['extents'])]
        if any(uncovered(o['partition_block'], o['blocks'], protected_after + fw['extents']) for o in protected):
            raise ValueError('reservation reclassification would lose an existing exclusion')
        save(state_dir / 'reservation-reclassification.json', {'collisions': collisions, 'old_exclusion_union_preserved': True})
        print('reclassified', len(collisions), 'protected runs into the firmware reservation', flush=True)
        # The old Mav17 file stays pinned on disk; keep its blocks excluded as protected extents.
        protected_after += [dict(e) for e in old_fw['extents']]
        state['phase'] = 'allocated'
        save(state_file, state)

        def write_at(offset, data):
            if offset % BLOCK or not data or len(data) % BLOCK or len(data) > 256 * 1024 or offset + len(data) > ALLOCATION:
                raise ValueError('raw write exceeds this file-only operation')
            old = adb(q(tool) + ' rawreadat ' + q(path) + ' ' + device + f' {offset} {len(data)} 2>/dev/null')
            if len(old) != len(data):
                raise ValueError('short old-range read; refusing write')
            if old != data:
                reply = adb(q(tool) + ' rawwriteat ' + q(path) + ' ' + device + f' {offset} {digest(old)} --yes', data).decode()
                if f'wrote {len(data)} bytes' not in reply or 'sha256 read back: ' + digest(data) not in reply:
                    raise ValueError('raw write/readback mismatch')
            record({'range_offset': offset, 'range_bytes': len(data), 'old_sha256': digest(old),
                    'new_sha256': digest(data), 'written': old != data})

        if capture(path) != identity:
            raise ValueError('new file identity/protection/map changed before write')
        packet = pack + bytes((-len(pack)) % BLOCK)
        write_at(0, bytes(BLOCK))
        state['phase'] = 'staging'
        save(state_file, state)
        for offset in range(BLOCK, len(packet), 256 * 1024):
            write_at(offset, packet[offset:offset + 256 * 1024])
            if (offset - BLOCK) % (8 * MIB) == 0:
                print('BBFW staged', min(offset + 256 * 1024, len(packet)), '/', len(packet), 'bytes', flush=True)
                if capture(path) != identity:
                    raise ValueError('new file identity/map changed during staging')
        write_at(0, packet[:BLOCK])
        report = adb(q(tool) + ' rawhash ' + q(path) + ' ' + device + ' ' + str(len(pack)), timeout=600).decode()
        (state_dir / 'payload-rawhash.txt').write_text(report)
        if not any(line.startswith(digest(pack) + '  ') and line.endswith('first ' + str(len(pack)) + ' bytes') for line in report.splitlines()):
            raise ValueError('final raw payload SHA256 mismatch')
        after = {file: capture(file) for file in before}
        save(state_dir / 'existing-files-after.json', after)
        if after != before or root_header() != root_before or capture(path) != identity:
            raise ValueError('existing identity/map, root header, or new file changed during staging')
        fw['initial_content_verified'] = True
        result = copy.deepcopy(m)
        result['write_policy']['protected_extents'] = protected_after
        result['firmware_policy'] = fw
        result['created'] = now()
        validate(result, native=True)
        manifest = state_dir / 'root-manifest.json'
        save(manifest, result)
        preflight(manifest, 'preflight-after.log')
        state.update({'phase': 'complete', 'completed': now(), 'published_manifest': str(manifest)})
        save(state_file, state)
        print('BBFW committed:', len(pack), 'payload bytes (Mav17 prefix + Mav24 bbcfg) in a separate 96 MiB file; raw hash verified.', flush=True)
        print('Private manifest:', manifest, flush=True)
    finally:
        audit.close()


if __name__ == '__main__':
    main()

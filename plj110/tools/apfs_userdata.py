#!/usr/bin/env python3
"""APFS container on Android userdata: a dedicated pinned+immutable file.

User request 2026-11-28: "开始做 apfs 不用管数据但还是用 data-a-live 设计在
userdata 上 pin，不删我的安卓数据". iOS-side content is disposable; Android data
is never touched. The design follows the existing dedicated windows
(log_policy / firmware_policy / extension_policy):

  image      macOS host, no sudo: sparse raw file -> newfs_apfs -C -> diskutil
             apfs addVolume (System role; Data role with --data-role) ->
             feature allowlist check against iOS 16 apfs 2142 -> sidecar json.
  inspect    re-run the offline checks on an image.
  provision  device (adb root): `pinfile create` a NEW file next to the root
             image (O_EXCL; never reuses a path), chattr +i, capture its live
             extents, prove no overlap with root/plugin/log/firmware/extension
             and every protected run, then raw-write ONLY the image's non-zero
             256 KiB chunks plus the checkpoint-descriptor area into that
             file's own verified extents (block 0 invalidated first, written
             last). Emits a private root manifest with apfs_policy.
  rewrite    same file identity (from provisioning state), new image content.

Why sparse writes are sufficient: an APFS container is reached only through
block 0 and the checkpoint descriptor ring (both written explicitly here, with
zeros where the image is zero); every other block is reached only through
references from those, so stale bytes in unreferenced blocks are never read.

No flash, reboot, mount, unpin, immutable removal, Android file deletion, or
writes outside the new file's extents. Device steps require --yes.
"""
import argparse
import copy
import datetime
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shlex
import stat
import struct
import subprocess
import sys
from xml.parsers.expat import ExpatError

sys.path.insert(0, str(Path(__file__).resolve().parent))

ROOT = Path(__file__).resolve().parents[2]
DEVICE = '/dev/block/sdc100'
NAME = 'iosapfs-container-1.img'
SYSTEM_NAME = 'iosapfs-system-data-1.img'
BLOCK = 4096
CHUNK = 256 * 1024
NEWFS = '/System/Library/Filesystems/apfs.fs/Contents/Resources/newfs_apfs'

ROLE_SYSTEM, ROLE_DATA = 0x0001, 0x0040
# Bits iOS 16.7 apfs (2142.140.9) is known to accept; anything else rejects.
NX_INCOMPAT_OK = 0x2          # NX_INCOMPAT_VERSION2
NX_FEATURES_OK = 0x0
VOL_FEATURES_OK = 0x1 | 0x2 | 0x4 | 0x8 | 0x10   # defrag-pre, hardlink map, defrag, strictatime, volgrp ino space
VOL_INCOMPAT_OK = 0x1 | 0x8   # case-insensitive, normalization-insensitive (no sealed/restore/pfk/prealloc)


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


# ---------------------------------------------------------------- offline

def parse_nx(block0):
    """Container superblock fields needed for the checks and sparse writes."""
    if len(block0) < BLOCK or block0[32:36] != b'NXSB':
        raise ValueError('block 0 is not an APFS container superblock')
    block_size, block_count, features, ro_compat, incompat = struct.unpack_from('<IQQQQ', block0, 36)
    desc_blocks, data_blocks, desc_base, data_base = struct.unpack_from('<IIQQ', block0, 104)
    if block_size != BLOCK:
        raise ValueError('APFS block size must be 4096')
    if desc_blocks & 0x80000000:
        raise ValueError('non-contiguous checkpoint descriptor area is not supported')
    return {'block_size': block_size, 'block_count': block_count, 'features': features,
            'ro_compat': ro_compat, 'incompat': incompat, 'xp_desc_base': desc_base,
            'xp_desc_blocks': desc_blocks, 'xp_data_base': data_base,
            'xp_data_blocks': data_blocks & 0x7fffffff}


def scan_volumes(read_block, block_count):
    """Latest APSB per fs_index by a linear scan (images are freshly made)."""
    volumes = {}
    for index in range(block_count):
        b = read_block(index)
        if b is None or b[32:36] != b'APSB':
            continue
        xid, = struct.unpack_from('<Q', b, 16)
        fs_index, = struct.unpack_from('<I', b, 36)
        features, ro_compat, incompat = struct.unpack_from('<QQQ', b, 40)
        role, = struct.unpack_from('<H', b, 964)
        name = b[704:960].split(b'\0')[0].decode(errors='replace')
        if fs_index not in volumes or volumes[fs_index]['xid'] < xid:
            volumes[fs_index] = {'xid': xid, 'features': features, 'ro_compat': ro_compat,
                                 'incompat': incompat, 'role': role, 'name': name}
    return [volumes[k] for k in sorted(volumes)]


def check_compat(nx, volumes, data_role):
    if nx['incompat'] & ~NX_INCOMPAT_OK or nx['features'] & ~NX_FEATURES_OK or nx['ro_compat']:
        raise ValueError('container features outside the iOS 16 allowlist')
    for v in volumes:
        if v['features'] & ~VOL_FEATURES_OK or v['incompat'] & ~VOL_INCOMPAT_OK or v['ro_compat']:
            raise ValueError(f'volume {v["name"]!r} features outside the iOS 16 allowlist')
        if v['incompat'] & 0x1:
            raise ValueError(f'volume {v["name"]!r} is case-insensitive; iOS volumes are case-sensitive')
    roles = sorted(v['role'] for v in volumes)
    expected = sorted([ROLE_SYSTEM] + ([ROLE_DATA] if data_role else []))
    if roles != expected:
        raise ValueError(f'volume roles {roles} != expected {expected}')


def chunk_plan(path, size):
    """(sha256 of the whole image, sorted chunk offsets to write)."""
    h = hashlib.sha256()
    chunks = set()
    zero = bytes(CHUNK)
    with open(path, 'rb') as f:
        for offset in range(0, size, CHUNK):
            data = f.read(min(CHUNK, size - offset))
            h.update(data)
            if data != zero[:len(data)]:
                chunks.add(offset)
        f.seek(0)
        nx = parse_nx(f.read(BLOCK))
    if nx['block_count'] * BLOCK != size:
        raise ValueError('container block count does not cover the image exactly')
    first = nx['xp_desc_base'] * BLOCK
    last = (nx['xp_desc_base'] + nx['xp_desc_blocks']) * BLOCK
    chunks.update(range(first - first % CHUNK, last, CHUNK))
    chunks.add(0)
    return h.hexdigest(), sorted(chunks), nx


def inspect(path, data_role):
    size = path.stat().st_size
    if size % CHUNK or not 64 << 20 <= size <= 64 << 30:
        raise ValueError('image size must be a 256 KiB multiple in 64 MiB..64 GiB')
    sha, chunks, nx = chunk_plan(path, size)
    with open(path, 'rb') as f:
        limit = min(nx['block_count'], (max(chunks) + CHUNK) // BLOCK)

        def read_block(i):
            f.seek(i * BLOCK)
            return f.read(BLOCK)
        volumes = scan_volumes(read_block, limit)
    check_compat(nx, volumes, data_role)
    return {'schema': 'plj110-apfs-container-image-v1', 'bytes': size, 'sha256': sha,
            'data_role': data_role, 'container': nx, 'volumes': volumes,
            'write_chunks': chunks, 'write_bytes': len(chunks) * CHUNK}


def run(cmd):
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def build_image(out, size_mib, data_role):
    if out.exists():
        raise ValueError('refusing to overwrite an existing image')
    if not 64 <= size_mib <= 65536:
        raise ValueError('size outside 64 MiB..64 GiB')
    if data_role and size_mib < 1024:
        # nx_max_file_systems = container size / 512 MiB: two volumes need 1 GiB.
        raise ValueError('System + Data volumes need at least 1024 MiB')
    out.parent.mkdir(parents=True, exist_ok=True)
    run(['mkfile', '-n', f'{size_mib}m', str(out)])
    attach = run(['hdiutil', 'attach', '-nomount', '-imagekey', 'diskimage-class=CRawDiskImage', str(out)])
    whole = attach.split()[0]
    try:
        run([NEWFS, '-C', whole])
        listing = plistlib.loads(run(['diskutil', 'apfs', 'list', '-plist']).encode())
        stores = [c for c in listing.get('Containers', [])
                  if any(s.get('DeviceIdentifier') == whole.removeprefix('/dev/')
                         for s in c.get('PhysicalStores', []))]
        if len(stores) != 1:
            raise RuntimeError('could not identify the new container')
        container = stores[0]['ContainerReference']
        run(['diskutil', 'apfs', 'addVolume', container, 'Case-sensitive APFS', 'System', '-role', 'S', '-nomount'])
        if data_role:
            run(['diskutil', 'apfs', 'addVolume', container, 'Case-sensitive APFS', 'Data', '-role', 'D', '-nomount'])
    finally:
        subprocess.run(['hdiutil', 'detach', whole], capture_output=True)
    report = inspect(out, data_role)
    report.update({'built': now(), 'host': 'macOS ' + run(['sw_vers', '-productVersion']).strip()})
    save(out.with_suffix(out.suffix + '.json'), report)
    return report


VAR_PREFIX = '/private/var/'
APPSYNC_PREFIX = VAR_PREFIX + 'plj110/jailbreak/20H392'
APPSYNC_REQUIRED = ('lib/UniXNUAppSync.dylib', 'lib/libunixnu-ldid.dylib',
                    'bin/plj110-appinst', 'bin/plj110-jbctl')


def seed_runtime_files(appsync, display):
    files = {}
    if appsync:
        manifest = json.loads(appsync.read_text())
        if (manifest.get('abi'), manifest.get('build'), manifest.get('target'),
                manifest.get('prefix')) != (1, '20H392', 'arm64-apple-ios16.0', APPSYNC_PREFIX):
            raise ValueError('AppSync runtime identity mismatch')
        entries = manifest['files']
        for name in APPSYNC_REQUIRED:
            if APPSYNC_PREFIX + '/' + name not in entries:
                raise ValueError('AppSync runtime is missing ' + name)
        for path, entry in entries.items():
            if path.startswith(APPSYNC_PREFIX + '/'):
                files[path] = (appsync.parent / 'root' / path.lstrip('/'),
                               entry['size'], entry['sha256'], entry['mode'])
    if display:
        manifest = json.loads(display.read_text())
        sha = manifest['sha256']
        path = VAR_PREFIX + f'plj110/display/libx9-statusbar-{sha[:16]}.dylib'
        if manifest.get('ios_build') != '20H392' or manifest.get('ios_path') != path:
            raise ValueError('status bar runtime identity mismatch')
        files[path] = (display.parent / 'libx9-statusbar.dylib', manifest['bytes'], sha, '0644')
    verified = {}
    for path, (source, size, sha, mode) in files.items():
        relative = Path(path.removeprefix(VAR_PREFIX))
        if '..' in relative.parts or relative.is_absolute() or mode not in ('0644', '0755'):
            raise ValueError('invalid Data seed runtime entry: ' + path)
        if source.is_symlink() or not source.is_file():
            raise ValueError('missing Data seed runtime input: ' + str(source))
        contents = source.read_bytes()
        if len(contents) != size or digest(contents) != sha:
            raise ValueError('Data seed runtime hash or size mismatch: ' + path)
        verified[relative] = (contents, int(mode, 8))
    return verified


def install_data_seed_files(target, files):
    keybags = target / 'keybags'
    keybags.mkdir(mode=0o700, exist_ok=True)
    info = keybags.lstat()
    if not stat.S_ISDIR(info.st_mode) or (info.st_uid, info.st_gid) != (0, 0):
        raise ValueError('invalid keybags directory in Data seed')
    keybags.chmod(0o700)
    for relative, (contents, mode) in files.items():
        directory = target
        for component in relative.parts[:-1]:
            directory /= component
            directory.mkdir(mode=0o755, exist_ok=True)
            if directory.is_symlink() or not directory.is_dir():
                raise ValueError('invalid Data seed runtime directory: ' + str(directory))
        destination = target / relative
        with destination.open('xb') as stream:
            os.fchown(stream.fileno(), 0, 0)
            os.fchmod(stream.fileno(), mode)
            stream.write(contents)


def attach_apfs(image):
    attached = plistlib.loads(run(['hdiutil', 'attach', '-plist', '-nomount',
                                   '-imagekey', 'diskimage-class=CRawDiskImage',
                                   str(image)]).encode())
    devices = [entry['dev-entry'] for entry in attached['system-entities']
               if 'dev-entry' in entry]
    try:
        listing = plistlib.loads(run(['diskutil', 'apfs', 'list', '-plist']).encode())
        matches = [(device, container['Volumes']) for container in listing['Containers']
                   for store in container['PhysicalStores'] for device in devices
                   if store['DeviceIdentifier'] == device.removeprefix('/dev/')]
        if len(matches) != 1:
            raise ValueError('could not identify the attached APFS physical store')
        return matches[0]
    except Exception:
        for device in reversed(devices):
            subprocess.run(['hdiutil', 'detach', device], capture_output=True)
        raise


D93_SOURCE_COMPONENTS = ('OS', 'Cryptex1,SystemOS', 'Cryptex1,AppOS')
D93_TUNINGS = Path('Library/Audio/Tunings')
D93_SPATIAL_PRESET = Path('System/Library/Audio/Tunings/D93/AU/d93-aumx-3dem-appl.aupreset')


def check_d93_source_inputs(directory):
    """Compare the wrapped local images to the existing D93 donor manifest."""
    sys.path.insert(0, str(ROOT / 'plj110/xnu/ios27'))
    try:
        from donor import identity
        manifest = identity(directory)
    finally:
        sys.path.pop(0)
    components = []
    for key in D93_SOURCE_COMPONENTS:
        desc = manifest[key]
        name = desc['Info']['Path']
        if (Path(name).name != name or desc['Info']['HashMethod'] != 'sha2-384'
                or len(desc['Digest']) != 48):
            raise ValueError(f'Unexpected D93 {key} member in BuildManifest')
        member = directory / name
        if not member.is_file():
            raise FileNotFoundError(f'Missing local Apple D93 {key} member: {name}')
        components.append((key, member, desc['Digest']))
    for key, member, expected in components:
        with member.open('rb') as stream:
            actual = hashlib.file_digest(stream, 'sha384').digest()
        if actual != expected:
            raise ValueError(f'D93 {key} member digest mismatch: {member.name}')


def readonly_system_source(source):
    source = source.resolve(strict=True)
    info = plistlib.loads(run(['diskutil', 'info', '-plist', str(source)]).encode())
    if info.get('MountPoint') != str(source) or info.get('WritableVolume') is not False:
        raise ValueError('System source must be the root of a read-only mounted volume')
    return source


def check_d93_audio_tree(source):
    """Verify loader-visible layout, not a signature or end-to-end audio check."""
    def asset(rel):
        path = source / rel
        if not path.resolve().is_relative_to(source):
            raise ValueError(f'D93 audio path escapes System root: {rel}')
        return path

    def has_files(rel):
        directory = asset(rel)
        return directory.is_dir() and any(asset(entry.relative_to(source)).is_file() and
                                           entry.stat().st_size > 0
                                           for entry in directory.rglob('*'))

    with asset(Path('System/Library/CoreServices/SystemVersion.plist')).open('rb') as stream:
        version = plistlib.load(stream)
    if version.get('ProductBuildVersion') != '24A446':
        raise ValueError('Expected a 24A446 System root for D93 audio')
    if not has_files(D93_TUNINGS / 'D93/VAD'):
        raise ValueError('Missing or empty Library/Audio/Tunings/D93/VAD; D421/D431 are not substitutes')
    if not any(has_files(D93_TUNINGS / branch) for branch in ('D93/Haptics', 'Generic/Haptics')):
        raise ValueError('No non-empty Haptics resources under Library/Audio/Tunings')
    preset = asset(D93_SPATIAL_PRESET)
    if (not preset.is_file() or not preset.stat().st_size
            or not preset.resolve().is_relative_to(source / D93_SPATIAL_PRESET.parent)):
        raise ValueError(f'Missing D93 audio preset: {D93_SPATIAL_PRESET}')

    # This build uses GraphConfig, not the presence of legacy .austrip
    # files.  A D93 -> D421 alias passes a non-empty-directory check while
    # supplying neither the actuator/speaker entries nor the HAL graph.
    tunings = asset(D93_TUNINGS)
    d93 = tunings / 'D93'
    if d93.resolve() != d93:
        raise ValueError('Expected native D93 tunings, not a model alias')

    def required(rel, root):
        file = asset(rel)
        if (not file.resolve().is_relative_to(root) or not file.is_file()
                or file.stat().st_size == 0):
            raise ValueError(f'Missing or mismatched D93 resource: {rel}')
        return file

    def load_map(file):
        if file.stat().st_size > 8 * 1024 * 1024:
            raise ValueError(f'Unrecognized tuning size: {file.name}')
        try:
            parsed = plistlib.loads(file.read_bytes())
        except (ValueError, plistlib.InvalidFileException, OverflowError, struct.error, ExpatError) as err:
            raise ValueError(f'Invalid tuning plist: {file.name}') from err
        if not isinstance(parsed, dict):
            raise ValueError(f'Expected tuning dictionary: {file.name}')
        return parsed

    graph = load_map(required(D93_TUNINGS / 'D93/VAD/graph_configurations.plist', d93))
    config, common = graph.get('Configurations'), graph.get('CommonData')
    if not isinstance(config, dict) or not isinstance(common, dict):
        raise ValueError('Invalid 24A446 graph configuration map')
    for key in ('actuator_general', 'speaker_general'):
        if not isinstance(config.get(key), dict) or not config[key]:
            raise ValueError(f'Missing D93 virtual audio graph entry: {key}')

    # AID8016 is the runtime path. During preparation it may not have been
    # linked to D93 yet. An existing, broken or mismatched alias is not
    # repaired by the setup code, so never fall back around it.
    aid = tunings / 'AID8016'
    if aid.is_symlink() and aid.resolve() != d93:
        raise ValueError('AID8016 does not point at D93')
    board = aid if aid.exists() else d93
    required((board / 'HAL/speaker_hal.dspg').relative_to(source), board.resolve())
    prefix = common.get('tuningFilePrefix', '')
    if (not isinstance(prefix, str) or '/' in prefix or '\x00' in prefix
            or '..' in prefix or prefix.lower().startswith(('d42', 'd43'))):
        raise ValueError('Unsupported D93 DSP tuning prefix')
    directory = common.get('tuningPath')
    if directory not in ('/Library/Audio/Tunings/D93/VAD', '/Library/Audio/Tunings/AID8016/VAD'):
        raise ValueError('Graph configuration targets another tuning directory')
    root = d93 if directory.endswith('/D93/VAD') else board
    for entry in config.values():
        if not isinstance(entry, dict):
            raise ValueError('Invalid D93 graph entry')
        if 'graph' not in entry:
            continue
        name = entry['graph']
        if (not isinstance(name, str) or not name or '/' in name or '..' in name
                or '\x00' in name):
            raise ValueError('Unsafe D93 graph reference')
        # Match the actual concatenation logged by 24A446; do not invent
        # a separator even if an alternative filename exists.
        required((root / 'VAD' / (prefix + name + '.dspg')).relative_to(source), root.resolve())

    haptics = d93 / 'Haptics/hapticengineconfig.plist'
    if haptics.exists() or haptics.is_symlink():
        hp = required(haptics.relative_to(source), d93)
    else:
        hp = required(D93_TUNINGS / 'Generic/Haptics/Config/hapticengineconfig.plist',
                      tunings / 'Generic')
    if not load_map(hp):
        raise ValueError('Empty haptic engine configuration')


def d93_audio_board_evidence(adt_path):
    """Report metadata presence only; no calibration bytes or authenticity claims."""
    from base.adt import parse
    if not adt_path.is_file() or not 8 <= adt_path.stat().st_size <= 4 * 1024 * 1024:
        raise ValueError('Expected a bounded raw PLJ110 ADT')
    data = adt_path.read_bytes()
    try:
        tree, end = parse(data)
    except (IndexError, RecursionError, struct.error, UnicodeError) as err:
        raise ValueError('Malformed raw PLJ110 ADT') from err
    if end != len(data):
        raise ValueError('Expected one complete raw PLJ110 ADT')

    def single_child(parent, name):
        children = [node for node in parent.children if node.name == name]
        if len(children) != 1:
            raise ValueError(f'Expected exactly one {name} node in board ADT')
        return children[0]

    audio = single_child(single_child(tree, 'product'), 'audio')
    if audio.prop('acoustic-id') != struct.pack('<I', 8016):
        raise ValueError('ADT does not describe AID8016')
    props = {key: (flags, value) for key, flags, value in audio.props}
    if len(props) != len(audio.props):
        raise ValueError('Duplicate ADT audio fields')
    count = props.get('speaker-thiele-small-key-cnt')
    part = props.get('speaker-thiele-small-0')
    if not part or not part[1]:
        return 'absent'
    if part[0] or part[1].startswith(b'syscfg/'):
        return 'placeholder'
    if count != (0, struct.pack('<I', 1)):
        return 'unexpected layout'
    return 'present, board identity and calibration unverified'


def seed_system(image, source, bootstrap_var=None, *, d93_audio_input=None):
    if os.geteuid() != 0:
        raise ValueError('seed-system must run as root to preserve owners')
    sidecar = image.with_suffix(image.suffix + '.json')
    report = json.loads(sidecar.read_text())
    seeded = report.get('system_seeded')
    if seeded and (not bootstrap_var or seeded.get('bootstrap_var')):
        raise ValueError('System volume is already seeded')
    source = readonly_system_source(source)
    if d93_audio_input is not None:
        if seeded:
            raise ValueError('D93 audio seeding requires a fresh System volume, not in-place replacement')
        check_d93_audio_tree(source)
        check_d93_source_inputs(d93_audio_input)
    required = ('sbin/launchd', 'usr/lib/dyld', 'private/preboot/Cryptexes/OS',
                'private/preboot/Cryptexes/App')
    if any(not (source / name).exists() for name in required):
        raise ValueError('System source is missing launchd, dyld or Cryptexes')
    if bootstrap_var:
        bootstrap_var = bootstrap_var.resolve()
        mount_point = run(['df', '-P', str(bootstrap_var)]).splitlines()[-1].split(None, 5)[5]
        info = plistlib.loads(run(['diskutil', 'info', '-plist', mount_point]).encode())
        if info.get('WritableVolume') != False or (bootstrap_var / 'mobile').stat().st_uid != 501:
            raise ValueError('bootstrap var must come from a read-only volume with visible ownership')
    whole, attached_volumes = attach_apfs(image)
    import tempfile
    try:
        volumes = [volume for volume in attached_volumes if 'System' in volume['Roles']]
        if len(volumes) != 1:
            raise ValueError('expected exactly one System-role volume in the image')
        device = volumes[0]['DeviceIdentifier']
        volume_uuid = volumes[0]['APFSVolumeUUID']
        with tempfile.TemporaryDirectory(prefix='plj110system-') as directory:
            target = Path(directory)
            mount = ['diskutil', 'mount', '-mountOptions', 'nobrowse',
                     '-mountPoint', directory, device]
            run(mount)
            try:
                run(['diskutil', 'enableOwnership', device])
                run(['diskutil', 'unmount', device])
                run(mount)
                var = target / 'private/var'
                if seeded:
                    if seeded['uuid'] != volume_uuid:
                        raise ValueError('System UUID differs from the seeded image')
                else:
                    if any(path.name != '.fseventsd' for path in target.iterdir()):
                        raise ValueError('System volume is not empty')
                    (target / '.fseventsd').mkdir(exist_ok=True)
                    (target / '.fseventsd/no_log').touch()
                    with subprocess.Popen(['/usr/bin/tar', '--exclude', './private/var',
                                           '-cf', '-', '-C', str(source), '.'],
                                          stdout=subprocess.PIPE) as archive:
                        try:
                            subprocess.run(['/usr/bin/tar', '-xpf', '-', '-C', directory],
                                           stdin=archive.stdout, check=True)
                        finally:
                            archive.stdout.close()
                        if archive.wait():
                            raise RuntimeError('System archive copy failed')
                    var.mkdir(mode=0o755)
                if bootstrap_var:
                    if var.is_symlink() or any(var.iterdir()):
                        raise ValueError('System bootstrap var is not empty')
                    run(['ditto', '--rsrc', '--extattr', '--acl', str(bootstrap_var), str(var)])
                    if (var / 'mobile').stat().st_uid != 501:
                        raise ValueError('System bootstrap var lost ownership')
                for name in required:
                    if not (target / name).exists():
                        raise ValueError('System copy missing ' + name)
                if d93_audio_input is not None:
                    check_d93_audio_tree(target.resolve(strict=True))
                if (target / 'sbin/launchd').stat().st_uid != 0:
                    raise ValueError('System copy lost launchd ownership')
            finally:
                run(['diskutil', 'unmount', device])
    finally:
        run(['hdiutil', 'detach', whole])
    result = inspect(image, report['data_role'])
    result.update({key: report[key] for key in ('built', 'host', 'seeded') if key in report})
    result['system_seeded'] = {'uuid': volume_uuid, 'at': now(), 'bootstrap_var': bool(bootstrap_var)}
    if d93_audio_input is not None:
        result['system_seeded']['d93_audio_host_preflight'] = '24A446'
    save(sidecar, result)
    if 'SUDO_UID' in os.environ:
        os.chown(sidecar, int(os.environ['SUDO_UID']), int(os.environ['SUDO_GID']))
    return result


def seed_mobile_preferences(target, skip_migration, skip_setup):
    directory = target
    for component in ('mobile', 'Library', 'Preferences'):
        directory /= component
        if directory.is_symlink() or not directory.is_dir():
            raise ValueError('invalid mobile preferences directory: ' + str(directory))
    preferences = {}
    if skip_migration:
        preferences['com.apple.migration.plist'] = {
            'LastSystemVersion': '20H392',
            'DMLastMigrationResults': {'success': True, 'buildVersion': '20H392'},
        }
    if skip_setup:
        preferences.update({
            'com.apple.purplebuddy.plist': {
                'SetupDone': True, 'SetupFinishedAllSteps': True,
                'SetupVersion': 11, 'daemonizeNeedsToRun': False,
            },
            'com.apple.purplebuddy.notbackedup.plist': {
                'ShouldRunDiagnosticsMiniBuddy': False,
                'ShouldRunHSA2MiniBuddy': False,
                'ShouldRunKeychainSyncMiniBuddy': False,
                'ShouldRunMesaMiniBuddy': False,
                'ShouldRunPaymentMiniBuddy': False,
                'ShouldRunStandardMiniBuddy': False,
                'SilentICDPUpgrade': False,
            },
            'com.apple.managedconfiguration.notbackedup.plist': {
                'LockdownActivationIndicatesCloudConfigurationAvailable': False,
            },
        })
    for name, values in preferences.items():
        with (directory / name).open('xb') as stream:
            os.fchown(stream.fileno(), 501, 501)
            os.fchmod(stream.fileno(), 0o600)
            plistlib.dump(values, stream)


def seed_data(image, source, appsync=None, display=None, *, skip_migration=False, skip_setup=False):
    """Stage B, option (a): copy the stock /private/var seed (OS.dmg's
    private/var, what restore lays into the Data volume) into the image's
    Data-role volume with owners/modes/xattrs/ACLs preserved. Needs root."""
    if os.geteuid() != 0:
        raise ValueError('seed must run as root (sudo) to preserve owners')
    report = json.loads(Path(str(image) + '.json').read_text())
    if not report.get('data_role') or report.get('seeded'):
        raise ValueError('image needs an unseeded Data-role volume')
    runtime_files = seed_runtime_files(appsync, display)
    source = source.resolve()
    # diskutil info wants the volume (mount point), not a directory inside it
    volume = run(['df', '-P', str(source)]).splitlines()[-1].split(None, 5)[5]
    info = plistlib.loads(run(['diskutil', 'info', '-plist', volume]).encode())
    src_dev = info['DeviceIdentifier']
    if info.get('WritableVolume'):
        raise ValueError('seed source must be a read-only mount')
    run(['diskutil', 'enableOwnership', src_dev])
    if os.stat(source / 'mobile').st_uid != 501:
        # ownership is only honoured after a remount
        mp = info['MountPoint']
        run(['diskutil', 'unmount', src_dev])
        run(['diskutil', 'mount', 'readOnly', '-mountPoint', mp, src_dev])
        if os.stat(source / 'mobile').st_uid != 501:
            raise ValueError('source ownership not visible (mobile is not uid 501)')
    whole, attached_volumes = attach_apfs(image)
    target = Path(run(['mktemp', '-d', '/tmp/plj110data.XXXX']).strip())
    data_dev = None
    try:
        vols = [volume for volume in attached_volumes if 'Data' in volume['Roles']]
        if len(vols) != 1:
            raise RuntimeError('could not identify the Data-role volume')
        data_dev = vols[0]['DeviceIdentifier']
        mount = ['diskutil', 'mount', '-mountOptions', 'nobrowse', '-mountPoint', str(target), data_dev]
        run(mount)
        # enableOwnership needs a mounted volume and only takes effect on remount
        run(['diskutil', 'enableOwnership', data_dev])
        probe = target / '.plj110-owner-probe'

        def owners_ok():
            probe.touch()
            os.chown(probe, 501, 501)
            ok = os.stat(probe).st_uid == 501
            probe.unlink()
            return ok
        if not owners_ok():
            run(['diskutil', 'unmount', data_dev])
            run(mount)
            if not owners_ok():
                raise ValueError('Data volume ignores ownership after enableOwnership')
        extra = [p.name for p in target.iterdir() if p.name not in ('.fseventsd',)]
        if extra:
            raise ValueError('Data volume is not empty: ' + ', '.join(extra[:5]))
        (target / '.fseventsd').mkdir(exist_ok=True)
        (target / '.fseventsd' / 'no_log').touch()
        run(['ditto', '--rsrc', '--extattr', '--acl', str(source), str(target)])
        if os.stat(target / 'mobile').st_uid != 501:
            raise ValueError('copied tree lost ownership')
        install_data_seed_files(target, runtime_files)
        if skip_migration or skip_setup:
            seed_mobile_preferences(target, skip_migration, skip_setup)
        entries = sum(1 for _ in target.rglob('*'))
        for junk in ('.fseventsd', '.Spotlight-V100', '.Trashes', '.DS_Store'):
            subprocess.run(['rm', '-rf', str(target / junk)], check=True)
    finally:
        if data_dev:
            subprocess.run(['diskutil', 'unmount', data_dev], capture_output=True)
        subprocess.run(['hdiutil', 'detach', whole], capture_output=True)
        subprocess.run(['rmdir', str(target)], capture_output=True)
    new = inspect(image, True)
    new.update({'built': report['built'], 'host': report['host'],
                'seeded': {'source': 'OS.dmg private/var (20H392 restore seed)',
                           'source_device': src_dev, 'entries': entries, 'at': now(),
                           'runtime_files': len(runtime_files),
                           'migration_marked_complete': skip_migration,
                           'setup_marked_complete': skip_setup}})
    if 'system_seeded' in report:
        new['system_seeded'] = report['system_seeded']
    out = Path(str(image) + '.json')
    save(out, new)
    uid, gid = int(os.environ.get('SUDO_UID', 0)), int(os.environ.get('SUDO_GID', 0))
    if uid:
        for p in (image, out):
            os.chown(p, uid, gid)
    return new


# ---------------------------------------------------------------- device

class Device:
    def __init__(self, manifest, serial, state_dir):
        from ufs_manifest import extents
        self.extents = extents
        self.m, self.serial, self.state_dir = manifest, serial, state_dir
        self.q = shlex.quote
        self.tool = str(Path(manifest['device_file']).parent / 'pinfile')
        self.audit = (state_dir / 'operations.jsonl').open('a')

    def record(self, value):
        self.audit.write(json.dumps({'time': now(), **value}) + '\n')
        self.audit.flush()

    def adb(self, command, data=None, timeout=120):
        p = subprocess.run(['adb', '-s', self.serial] + (['exec-out'] if data is None else ['shell', '-T']) +
                           ['su', '-c', command], input=data, capture_output=True, timeout=timeout)
        self.record({'command': command, 'input_bytes': 0 if data is None else len(data),
                     'returncode': p.returncode, 'stdout_bytes': len(p.stdout)})
        if p.returncode:
            raise RuntimeError('adb operation failed: ' + p.stderr[-800:].decode(errors='replace'))
        return p.stdout

    def preflight(self, manifest, name):
        p = subprocess.run([sys.executable, '-I', str(ROOT / 'plj110/tools/check_plaintext_root.py'),
                            '--manifest', str(manifest), '--serial', self.serial],
                           capture_output=True, timeout=600)
        (self.state_dir / name).write_bytes(p.stdout + p.stderr)
        self.record({'preflight': name, 'returncode': p.returncode})
        if p.returncode:
            raise RuntimeError('root preflight failed; see private ' + name)

    def capture(self, file):
        q = self.q
        status = self.adb('stat -c "%i %s %f" ' + q(file) + ' && lsattr ' + q(file) +
                          ' && ' + q(self.tool) + ' status ' + q(file)).decode().splitlines()
        inode, size, mode_bits = status[0].split()
        if (int(mode_bits, 16) & 0o170000) != 0o100000:
            raise ValueError('not a regular pinned file')
        if 'i' not in status[1].split()[0] or ': pinned (GC move failures 0)' not in status[2]:
            raise ValueError('pin/immutable protection missing or GC move failures present')
        table = json.loads(self.adb(q(self.tool) + ' extents ' + q(file) + ' --json'))
        return {'device_file': file, 'inode': int(inode), 'bytes': int(size), 'android_extents': table,
                'extents': self.extents(table, self.m['partition_blocks'])['extents']}

    def root_header(self):
        header = self.adb(self.q(self.tool) + ' rawreadat ' + self.q(self.m['device_file']) + ' ' + DEVICE +
                          ' 0 65536 2>/dev/null')
        if len(header) != 65536:
            raise ValueError('short root header read')
        return digest(header)

    def existing_files(self):
        plugins = json.loads((ROOT / 'plj110/mailbox/mailbox-manifest.json').read_text())
        files = [self.m['device_file']] + [f['file'] for f in plugins['files']]
        for key in ('log_policy', 'firmware_policy', 'extension_policy'):
            if self.m.get(key):
                files.append(self.m[key]['device_file'])
        return list(dict.fromkeys(files))

    def free_kib(self, directory):
        lines = self.adb('df -k ' + self.q(directory)).decode().splitlines()
        return int(lines[-1].split()[3])

    def write_chunks(self, path, identity, image, chunks, size):
        q = self.q

        def write_at(offset, data):
            if offset % BLOCK or not data or len(data) % BLOCK or len(data) > CHUNK or offset + len(data) > size:
                raise ValueError('raw write exceeds this file-only operation')
            old = self.adb(q(self.tool) + ' rawreadat ' + q(path) + ' ' + DEVICE +
                           f' {offset} {len(data)} 2>/dev/null')
            if len(old) != len(data):
                raise ValueError('short old-range read; refusing write')
            if old != data:
                reply = self.adb(q(self.tool) + ' rawwriteat ' + q(path) + ' ' + DEVICE +
                                 f' {offset} {digest(old)} --yes', data).decode()
                if f'wrote {len(data)} bytes' not in reply or 'sha256 read back: ' + digest(data) not in reply:
                    raise ValueError('raw write/readback mismatch')
            self.record({'range_offset': offset, 'range_bytes': len(data), 'old_sha256': digest(old),
                         'new_sha256': digest(data), 'written': old != data})

        def chunk(offset):
            with open(image, 'rb') as f:
                f.seek(offset)
                return f.read(min(CHUNK, size - offset))

        if self.capture(path) != identity:
            raise ValueError('APFS file identity/protection/map changed before write')
        write_at(0, bytes(BLOCK))          # no valid container while staging
        for n, offset in enumerate(c for c in chunks if c):
            write_at(offset, chunk(offset))
            if n % 16 == 15:
                if self.capture(path) != identity:
                    raise ValueError('APFS file identity changed during staging')
                print(f'APFS staged {n + 1}/{len(chunks) - 1} chunks', flush=True)
        write_at(0, chunk(0))
        if self.capture(path) != identity:
            raise ValueError('APFS file identity changed during staging')


def uncovered(start, count, covers):
    left = [(start, start + count)]
    for e in covers:
        p, end = e['partition_block'], e['partition_block'] + e['blocks']
        left = [seg for x, y in left for seg in
                ([(x, y)] if y <= p or end <= x else [(x, min(y, p))] * (x < p) + [(max(x, end), y)] * (end < y))]
        if not left:
            break
    return left


def reclassify(protected, own):
    """Remove exactly the blocks of `own` from `protected`; the union of the
    old exclusions must stay covered by protected_after + own."""
    after = [{'partition_block': x, 'blocks': y - x} for e in protected
             for x, y in uncovered(e['partition_block'], e['blocks'], own)]
    if any(uncovered(e['partition_block'], e['blocks'], after + own) for e in protected):
        raise ValueError('reclassification would lose an existing exclusion')
    return after


def adb_serial(serial):
    if serial:
        return serial
    out = subprocess.run(['adb', 'devices'], check=True, capture_output=True, text=True).stdout
    found = [l.split()[0] for l in out.splitlines()[1:] if len(l.split()) >= 2 and l.split()[1] == 'device']
    if len(found) != 1:
        raise ValueError('select one adb device with --serial')
    return found[0]


def provision(a, rewrite=False, adopt=False):
    """adopt: the container file was created and written on the device by
    apfs_device_install.sh; only capture, verify (raw hash) and publish."""
    from ufs_root_manifest import load, validate
    if not a.yes:
        raise ValueError('explicit user approval and --yes are required')
    os.umask(0o077)
    state_dir = a.state_dir.resolve()
    if not state_dir.is_relative_to((ROOT / '.local').resolve()):
        raise ValueError('private state must be inside the gitignored .local directory')
    report = json.loads(Path(str(a.image) + '.json').read_text())
    if inspect(a.image, report['data_role']) != {k: report[k] for k in report if k not in ('built', 'host', 'seeded', 'system_seeded')}:
        raise ValueError('image no longer matches its sidecar report')
    size, chunks = report['bytes'], report['write_chunks']
    state_file = state_dir / 'provisioning.json'
    if rewrite:
        state = json.loads(state_file.read_text())
        # 'allocated-unvalidated': allocation done, nothing written yet
        # (resume after a pre-write validation stop).
        if state.get('phase') not in ('complete', 'allocated-unvalidated'):
            raise ValueError('rewrite needs an allocated or completed provisioning state')
        m = load(state['root_manifest'], native=True)
        if m.get('apfs_policy') or digest(Path(state['root_manifest']).read_bytes()) != state['binding']['root_manifest_sha256']:
            raise ValueError('rewrite base manifest changed')
        serial = adb_serial(a.serial or state['binding']['adb_serial'])
    else:
        m = load(a.root_manifest, native=True)
        if m.get('runtime') != 'native-ufs-root' or not m.get('write_policy') or m.get('apfs_policy'):
            raise ValueError('requires the native mutable-root manifest without an APFS window')
        serial = adb_serial(a.serial)
        state_dir.mkdir(parents=True, exist_ok=False)
        state = {'binding': {'root_manifest_sha256': digest(a.root_manifest.read_bytes()),
                             'adb_serial': serial, 'bytes': size},
                 'root_manifest': str(a.root_manifest.resolve()), 'started': now(), 'phase': 'preflight'}
        save(state_file, state)
    if size != state['binding']['bytes']:
        raise ValueError('image size differs from the allocated file')
    dev = Device(m, serial, state_dir)
    system_seed = report.get('system_seeded')
    if system_seed and not system_seed.get('bootstrap_var'):
        raise ValueError('System image requires a bootstrap var seed before device staging')
    directory = Path(m['device_file']).parent
    path = str(directory / (SYSTEM_NAME if system_seed else NAME))
    q = dev.q
    try:
        dev.preflight(Path(state['root_manifest']), 'preflight-before.log')
        root_before = dev.root_header()
        existing = dev.existing_files()
        old = str(directory / NAME)
        if system_seed and dev.adb('test -e ' + q(old) + ' && echo yes || true').strip() == b'yes':
            existing.append(old)
        before = {f: dev.capture(f) for f in existing}
        save(state_dir / ('existing-files-before' + ('-rewrite' if rewrite else '') + '.json'), before)
        if rewrite:
            identity = state['identity']
        elif adopt:
            identity = dev.capture(path)
            if identity['bytes'] != size:
                raise ValueError('device container size differs from the image')
            state.update({'identity': identity, 'phase': 'adopted-unverified'})
            save(state_file, state)
        else:
            directory = str(Path(path).parent)
            if dev.free_kib(directory) < size // 1024 + 4 * 1024 * 1024:
                raise ValueError('userdata needs the container size plus 4 GiB free')
            dev.adb('test ! -e ' + q(path) + ' && test ! -L ' + q(path))
            state['phase'] = 'allocating'
            save(state_file, state)
            print(f'Allocating {size >> 20} MiB pinned file...', flush=True)
            dev.adb(q(dev.tool) + ' create ' + q(path) + ' ' + str(size >> 20), timeout=3600)
            dev.adb('chattr +i ' + q(path))
            identity = dev.capture(path)
            state.update({'identity': identity, 'phase': 'allocated-unvalidated'})
            save(state_file, state)
            if identity['bytes'] != size:
                raise ValueError('new allocation size mismatch')
        policy = {'version': 1, 'kind': 'dedicated-apfs-container', 'pinned': True, 'immutable': True,
                  **identity, 'image_sha256': report['sha256'], 'data_role': report['data_role'],
                  'initial_content_verified': True}
        if 'system_seeded' in report:
            policy['system_volume_uuid'] = report['system_seeded']['uuid']
        if rewrite and dev.capture(path) != identity:
            raise ValueError('allocated APFS file identity changed')
        result = copy.deepcopy(m)
        result['apfs_policy'] = policy
        # Historical reservations (owners undocumented) may cover blocks f2fs
        # handed to this newly created, immutable file. Allocation to a live
        # file we own proves no live owner remains for exactly those blocks;
        # only that intersection leaves protected_extents (adt_protected adds
        # the APFS extents back). User-approved 2026-11-28.
        protected = m['write_policy']['protected_extents']
        protected_after = reclassify(protected, identity['extents'])
        moved = sum(e['blocks'] for e in protected) - sum(e['blocks'] for e in protected_after)
        result['write_policy']['protected_extents'] = protected_after
        save(state_dir / ('reservation-reclassification' + ('-rewrite' if rewrite else '') + '.json'),
             {'proof': 'blocks allocated by f2fs to the newly created immutable container file',
              'container_inode': identity.get('inode'), 'reclassified_blocks': moved,
              'protected_before': len(protected), 'protected_after': len(protected_after),
              'old_exclusion_union_preserved': True})
        validate(result, native=True)   # overlap/bounds BEFORE any write
        reserved = [e for f in before.values() for e in f['extents']]
        for e in identity['extents']:
            for o in reserved:
                if e['partition_block'] < o['partition_block'] + o['blocks'] and o['partition_block'] < e['partition_block'] + e['blocks']:
                    raise ValueError('APFS file overlaps a live root/plugin/log/firmware file')
        if adopt:
            print('Verifying raw content on device (pinfile rawhash)...', flush=True)
            got = dev.adb(q(dev.tool) + ' rawhash ' + q(path) + ' ' + DEVICE, timeout=3600).decode()
            # pinfile prints its layout-check lines before the hash line
            if not any(line.startswith(report['sha256'] + '  ') and line.endswith(f'first {size} bytes')
                       for line in got.splitlines()):
                raise ValueError('device raw content does not match the image: ' + got.strip())
            if dev.capture(path) != identity:
                raise ValueError('APFS file identity changed during verification')
        else:
            state['phase'] = 'staging'
            save(state_file, state)
            dev.write_chunks(path, identity, a.image, chunks, size)
        after = {f: dev.capture(f) for f in before}
        if after != before or dev.root_header() != root_before:
            raise ValueError('existing identity/map or root header changed during staging')
        manifest = state_dir / ('root-manifest' + ('-rewrite' if rewrite else '') + '.json')
        save(manifest, result)
        dev.preflight(manifest, 'preflight-after.log')
        state.update({'phase': 'complete', 'completed': now(), 'published_manifest': str(manifest),
                      'image_sha256': report['sha256'], 'chunks_written': 0 if adopt else len(chunks),
                      **({'adopted': 'apfs_device_install.sh'} if adopt else {})})
        save(state_file, state)
        print(f'APFS container staged: {size >> 20} MiB file, {len(identity["extents"])} extents, '
              f'{len(chunks)} chunks; Android files unchanged.', flush=True)
        print('Private manifest:', manifest, flush=True)
    finally:
        dev.audit.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('image')
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--size-mib', type=int, default=8192)
    p.add_argument('--data-role', action='store_true', help='also create the Data-role volume (stage B)')
    p = sub.add_parser('inspect')
    p.add_argument('image', type=Path)
    p.add_argument('--data-role', action='store_true')
    p = sub.add_parser('seed', help='sudo: copy the stock var seed into the Data volume')
    p.add_argument('image', type=Path)
    p.add_argument('--source', type=Path, required=True, help="mounted OS.dmg's private/var")
    p.add_argument('--appsync-runtime', type=Path, help='matching AppSync runtime.json')
    p.add_argument('--display-build', type=Path, help='matching display-build.json')
    p.add_argument('--skip-migration', action='store_true',
                   help='seed the 20H392 migration-complete preference on Data')
    p.add_argument('--skip-setup', action='store_true',
                   help='seed the existing 20H392 Setup Assistant preferences on Data')
    p = sub.add_parser('seed-system', help='sudo: populate the APFS System volume from a read-only root')
    p.add_argument('image', type=Path)
    p.add_argument('--source', type=Path, required=True)
    p.add_argument('--bootstrap-var', type=Path, help='stock var tree for pre-mount PID 1 preparation')
    p.add_argument('--d93-audio-input', type=Path,
                   help='require the D93 24A446 Apple inputs and audio layout before seeding a fresh System volume')
    p = sub.add_parser('check-d93-audio', help='offline check of local D93 Apple inputs and mounted audio resources')
    p.add_argument('--apple-input', type=Path, required=True, help='local D93 BuildManifest and Apple image members')
    p.add_argument('--source', type=Path, help='read-only mount of the matched System root')
    p.add_argument('--plj110-adt', type=Path, help='report AID8016 calibration metadata presence only')
    for name in ('provision', 'rewrite', 'adopt'):
        p = sub.add_parser(name, help='adopt: verify + publish a container written on-device by '
                           'apfs_device_install.sh' if name == 'adopt' else None)
        if name != 'rewrite':
            p.add_argument('--root-manifest', type=Path, required=True)
        p.add_argument('--state-dir', type=Path, required=True)
        p.add_argument('--image', type=Path, required=True)
        p.add_argument('--serial')
        p.add_argument('--yes', action='store_true')
    a = ap.parse_args()
    if a.cmd == 'image':
        r = build_image(a.out, a.size_mib, a.data_role)
    elif a.cmd == 'inspect':
        r = inspect(a.image, a.data_role)
    elif a.cmd == 'seed':
        r = seed_data(a.image, a.source, a.appsync_runtime, a.display_build,
                      skip_migration=a.skip_migration, skip_setup=a.skip_setup)
    elif a.cmd == 'check-d93-audio':
        try:
            if a.plj110_adt is not None:
                print('PLJ110 speaker Thiele-Small metadata: ' + d93_audio_board_evidence(a.plj110_adt) +
                      '; this does not authorize playback or verify protection.', flush=True)
            check_d93_source_inputs(a.apple_input)
            if a.source is not None:
                check_d93_audio_tree(readonly_system_source(a.source))
        except (OSError, KeyError, ValueError, subprocess.CalledProcessError) as error:
            ap.error(str(error))
        print('D93 24A446 local members match the manifest; ' +
              ('mounted audio layout checked (no device verification).'
               if a.source is not None else 'mounted audio layout not checked.'))
        return
    elif a.cmd == 'seed-system':
        r = seed_system(a.image, a.source, a.bootstrap_var, d93_audio_input=a.d93_audio_input)
    else:
        provision(a, rewrite=a.cmd == 'rewrite', adopt=a.cmd == 'adopt')
        return
    print(json.dumps({k: v for k, v in r.items() if k != 'write_chunks'}, indent=1))
    print('write chunks:', len(r['write_chunks']), f'({r["write_bytes"] >> 10} KiB)')


if __name__ == '__main__':
    main()

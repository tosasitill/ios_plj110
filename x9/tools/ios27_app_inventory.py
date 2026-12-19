#!/usr/bin/env python3
"""Offline D93 24A446 app-state evidence. Counts only; never opens a device.

Use --archive R.logarchive on macOS; --usb R-usb.txt is optional and separate.
Use --earlier-d22-archive to compare r47 IDs without joining boot clocks.
A copied --snapshot tree can compare Apple-namespace records with bundle metadata.
Neither absence in a partial snapshot nor an icon proves installation or deletion.
"""
import argparse
from collections import Counter
import json
from pathlib import Path
import plistlib
import re
import stat
import sys

if __name__ == '__main__':
    sys.path.insert(0, str(Path(__file__).resolve().parent))
from ios27_poster_report import _records, scan_archive


# Exact shared-cache format slots on this D93 build. Never match arbitrary
# "placeholder" text: e.g. widget and render-cache placeholders are unrelated.
PROGRESS = 0x06FD0291     # Subscribing to progress for app
OFFLOADED = 0xACCCE739    # ATXAppDirectoryOrderingProvider: Ignoring offloaded app for recents
INCOMPLETE = 0x06FD39D1   # Placeholder detected - Flagging bundle incomplete
FAILED = 0x06FE1F8B       # Installation failed for
RECOVERY = 0x06FD4FDF     # recovery file found, creation of a new empty store
WILL_REMOVE = 0x06FE2115  # WillUninstall is not a did-uninstall event
REBUILT = 0x06FD0F89      # databaseWasRebuilt observer (not number of rebuilds)
EVENTS = {
    INCOMPLETE: 'placeholder_flagged_incomplete',
    FAILED: 'installation_failure',
    RECOVERY: 'recovery_empty_store',
    REBUILT: 'rebuild_observer',
    0x06FDFD95: 'registration_placeholder_downgrade',
    0x06FD13A4: 'mobile_installation_enumeration_begin',
    WILL_REMOVE: 'applications_will_uninstall_notice',
    0x27D91576: 'application_added',
    0x27D915B8: 'placeholder_added',
    PROGRESS: 'progress_subscription',
    OFFLOADED: 'offloaded_in_recents',
    0x06FD343F: 'missing_bundle_executable_field',
}
APPLE_ID = re.compile(rb'com\.apple\.[A-Za-z0-9_-]+(?:\.[A-Za-z0-9_-]+)*\x00')
UUID = re.compile(r'[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}')
MISSING = re.compile(
    r"Missing executable detected\. Job: 'com\.apple\.(?:WebBookmarks\.)?\w+' "
    r"Executable: '/System/Cryptexes/App/usr/libexec/(webinspectord|webbookmarksd)'$")


def _identifier(key, flags, payload):
    # Only the two observed single, inline non-private object layouts.
    # Ignore private descriptors, extra objects, inconsistent lengths, paths
    # and unfamiliar identifiers. Never include any ID or payload in results.
    if key in (PROGRESS, INCOMPLETE, FAILED) and flags == 0x604:
        start = 7
    elif key == OFFLOADED and flags == 0x224:
        start = 8
    else:
        return None
    if payload[start:start+6] != b'\x22\x01\x40\x04\0\0':
        return None
    size = int.from_bytes(payload[start+6:start+8], 'little')
    raw = payload[start+8:]
    if len(raw) == size <= 256 and APPLE_ID.fullmatch(raw):
        return raw[:-1].decode('ascii')
    return None


EXEC = re.compile(r'^\[\s*[0-9]+\.[0-9]+\] PLJ110 exec: pid=[0-9]+ ppid=1 '
                  r'(com\.apple\.datamigrator|migrationpluginwrapper|installcoordinationd|installd)$')


def usb_evidence(lines):
    """Independent observations only; no joins to the archive's boot or time."""
    result = Counter()
    for line in lines:
        if match := EXEC.fullmatch(line.rstrip()):
            result[match[1].removeprefix('com.apple.') + '_exec'] += 1
        if line.rstrip().endswith('] PLJ110 Setup: 24A446 preferences before SystemOS errno=0'):
            # The setup helper can return zero solely from a prior marker.
            # Never interpret this as app migration having been performed.
            result['setup_preferences_returned_zero'] += 1
        if ' mount-complete volume Rave24A446.D93OS,' in line:
            result['os_mount_completed'] += 1
        if ' mount-complete volume Rave24A446.D93SystemCryptex,' in line:
            result['system_cryptex_mount_completed'] += 1
        if match := MISSING.search(line.rstrip()):
            result['app_cryptex_missing_' + match[1]] += 1
    return dict(result)


# Explicitly supplied *offline copies* of just these trees; skip symlinks and
# unsupported layouts, including archived installer packages and partial trees.
LAYERS = {
    'placeholder': 'System/Library/AppPlaceholders',
    'staged': 'private/var/staged_system_apps',
    'bundle_container': 'private/var/containers/Bundle/Application',
    'system': 'Applications',
    'app_cryptex': 'System/Cryptexes/App/Applications',
}


def _directory(root, relative):
    path = root
    for part in relative.split('/'):
        path = path / part
        if path.is_symlink() or not path.is_dir():
            return None
    return path


def _bundles(folder, containers):
    for child in folder.iterdir():
        if child.is_symlink() or not child.is_dir():
            continue
        if containers and UUID.fullmatch(child.name):
            yield from _bundles(child, False)
        elif child.suffix == '.app':
            yield child


def _info(bundle):
    meta = bundle / 'Info.plist'
    info = meta.lstat()
    if not stat.S_ISREG(info.st_mode) or not 0 < info.st_size <= 4 << 20:
        raise ValueError('not a regular, bounded Info.plist')
    with meta.open('rb') as f:
        props = plistlib.load(f)
    if not isinstance(props, dict) or not isinstance(props.get('CFBundleIdentifier'), str):
        raise ValueError('no bundle identifier')
    return props


def _has_payload(bundle, props):
    leaf = props.get('CFBundleExecutable')
    if not isinstance(leaf, str) or not leaf or '/' in leaf or leaf in ('.', '..'):
        return False
    try:
        item = (bundle / leaf).lstat()
    except FileNotFoundError:
        return False
    return stat.S_ISREG(item.st_mode) and item.st_size > 0


def compare_snapshot(root, ids):
    if root.is_symlink() or not root.is_dir() or root.resolve() == Path('/'):
        raise ValueError('expected a copied tree, not a live root or alias')
    layers = {}
    for layer, path in LAYERS.items():
        folder = _directory(root, path)
        if folder is None:
            layers[layer] = {'status': 'unobserved'}
            continue
        hits, populated, unreadable = set(), set(), 0
        for bundle in _bundles(folder, layer == 'bundle_container'):
            try:
                props = _info(bundle)
                key = props['CFBundleIdentifier']
                if key in ids:
                    hits.add(key)
                    if _has_payload(bundle, props):
                        populated.add(key)
            except (OSError, ValueError, plistlib.InvalidFileException, OverflowError):
                unreadable += 1
        layers[layer] = dict(status='sampled', matching_public_apple_ids=len(hits),
                             with_nonempty_executable_file=len(populated),
                             unreadable_bundle_records=unreadable)
    return layers


def _scan(archive, decode, board):
    counts, first = Counter(), {}
    ids = {k: {} for k in (OFFLOADED, PROGRESS, INCOMPLETE, FAILED)}

    def visit(batch):
        for key, seconds, _level, flags, payload in _records(batch, EVENTS):
            counts[EVENTS[key]] += 1
            first[EVENTS[key]] = min(first.get(EVENTS[key], seconds), seconds)
            if key in ids and (value := _identifier(key, flags, payload)):
                ids[key][value] = min(seconds, ids[key].get(value, seconds))

    files, batches = scan_archive(archive, visit, decode, board=board)
    report = dict(files=files, chunksets=batches, events=counts, first_archive_s=first,
                  distinct_inline_apple_ids={EVENTS[k]: len(ids[k]) for k in (OFFLOADED, PROGRESS)},
                  common_inline_apple_ids=len(ids[PROGRESS].keys() & ids[OFFLOADED].keys()),
                  cause='unverified', installation='unverified')
    return report, ids


def summarize(archive, snapshot=None, decode=None, *, earlier_d22=None):
    report, ids = _scan(archive, decode, b'D93AP\0')
    if earlier_d22 is not None:
        # Explicitly select the pre-r65 board identity. Both runs must still
        # match the pinned 24A446 shared cache. Do not combine their clocks.
        earlier, old = _scan(earlier_d22, decode, b'D22AP\0')
        common = ids[OFFLOADED].keys() & old[PROGRESS].keys()
        also_incomplete = common & old[INCOMPLETE].keys()
        t = earlier['first_archive_s']
        result = dict(
            earlier_progress_and_current_offload=len(common),
            also_flagged_incomplete=len(also_incomplete),
            earlier_progress_then_install_failure=sum(
                old[PROGRESS][k] < old[FAILED][k] for k in common & old[FAILED].keys()),
        )
        # A pair of markers is a timing bracket, not proof of which
        # transaction caused a particular notification.
        if EVENTS[WILL_REMOVE] in t:
            result['progress_before_first_will_uninstall_notice'] = sum(
                old[PROGRESS][k] < t[EVENTS[WILL_REMOVE]] for k in common)
        if EVENTS[RECOVERY] in t and EVENTS[REBUILT] in t:
            start, end = t[EVENTS[RECOVERY]], t[EVENTS[REBUILT]]
            if start < end:
                result.update(
                    progress_before_first_store_recovery=sum(
                        old[PROGRESS][k] < start for k in common),
                    first_incomplete_between_recovery_and_rebuild_notice=sum(
                        start < old[INCOMPLETE][k] < end for k in also_incomplete))
        report['earlier_d22_archive'] = earlier
        report['cross_boot_counts'] = result
    if snapshot is not None:
        report['snapshot_offloaded_comparison'] = compare_snapshot(snapshot, ids[OFFLOADED])
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--archive', type=Path)
    parser.add_argument('--earlier-d22-archive', type=Path,
                        help='optional D22AP 24A446 evidence; requires a D93AP archive')
    parser.add_argument('--usb', type=Path, action='append', default=[])
    parser.add_argument('--snapshot', type=Path, help='optional copied bundle tree; requires --archive')
    args = parser.parse_args()
    if not args.archive and (not args.usb or args.snapshot or args.earlier_d22_archive):
        parser.error('supply --archive for comparison; otherwise supply --archive or --usb')
    report = {}
    try:
        if args.archive:
            report['archive'] = summarize(args.archive, args.snapshot, earlier_d22=args.earlier_d22_archive)
        if args.usb:
            captures = report['usb_independent_captures'] = []
            for path in args.usb:
                with path.open(errors='replace') as stream:
                    captures.append(usb_evidence(stream))
    except (ValueError, OSError):
        parser.error('cannot read the supplied 24A446 offline evidence; check board, build and cache')
    print(json.dumps(report, indent=2, sort_keys=True))


if __name__ == '__main__':
    main()

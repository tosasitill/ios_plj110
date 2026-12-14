#!/usr/bin/env python3
"""Offline D93 24A446 app-state evidence. Counts only; never opens a device.

Use --archive R.logarchive on macOS; --usb R-usb.txt is optional and separate.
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
EVENTS = {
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
    start = {(PROGRESS, 0x604): 7, (OFFLOADED, 0x224): 8}.get((key, flags))
    if start is None or payload[start:start+6] != b'\x22\x01\x40\x04\0\0':
        return None
    size = int.from_bytes(payload[start+6:start+8], 'little')
    raw = payload[start+8:]
    if len(raw) == size <= 256 and APPLE_ID.fullmatch(raw):
        return raw[:-1].decode('ascii')
    return None


def usb_evidence(lines):
    """Independent observations only; no joins to the archive's boot or time."""
    result = Counter()
    for line in lines:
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


def summarize(archive, snapshot=None, decode=None):
    counts, first = Counter(), {}
    ids = {OFFLOADED: set(), PROGRESS: set()}

    def visit(batch):
        for key, seconds, _level, flags, payload in _records(batch, EVENTS):
            counts[EVENTS[key]] += 1
            first[EVENTS[key]] = min(first.get(EVENTS[key], seconds), seconds)
            if key in ids and (value := _identifier(key, flags, payload)):
                ids[key].add(value)

    files, batches = scan_archive(archive, visit, decode)
    report = dict(files=files, chunksets=batches, events=counts, first_archive_s=first,
                  distinct_inline_apple_ids={EVENTS[k]: len(v) for k, v in ids.items()},
                  common_inline_apple_ids=len(ids[PROGRESS] & ids[OFFLOADED]),
                  cause='unverified', installation='unverified')
    if snapshot is not None:
        report['snapshot_offloaded_comparison'] = compare_snapshot(snapshot, ids[OFFLOADED])
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--archive', type=Path)
    parser.add_argument('--usb', type=Path, action='append', default=[])
    parser.add_argument('--snapshot', type=Path, help='optional copied bundle tree; requires --archive')
    args = parser.parse_args()
    if not args.archive and (not args.usb or args.snapshot):
        parser.error('supply --archive or --usb; --snapshot requires --archive')
    report = {}
    try:
        if args.archive:
            report['archive'] = summarize(args.archive, args.snapshot)
        if args.usb:
            captures = report['usb_independent_captures'] = []
            for path in args.usb:
                with path.open(errors='replace') as stream:
                    captures.append(usb_evidence(stream))
    except (ValueError, OSError):
        parser.error('cannot read the supplied D93 24A446 offline evidence')
    print(json.dumps(report, indent=2, sort_keys=True))


if __name__ == '__main__':
    main()

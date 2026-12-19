#!/usr/bin/env python3
"""Read-only WebKit checks for two separate 24A446 inputs and decoded logs.

python3 -I plj110/tools/ios27_webkit_preflight.py --systemos SYS --os-root OS --jsonl out.jsonl

SYS holds the actual extensions; OS holds links, not a mounted runtime view.
A log group is one boot, NOT one Safari tab. We report process observations,
not successful launch, registration, display or connectivity. Paths, UUIDs,
messages and arbitrary plist values are never printed. No device access.
Exit: 1 incomplete/mismatched layout; 2 invalid input; 3 logged lookup failure;
4 skipped candidates or Safari not observed in a supplied log. Zero is not
device validation.
"""
import argparse
import json
import os
from pathlib import Path
import plistlib
import re
import stat
import uuid
from xml.parsers.expat import ExpatError


LIB = 'System/Library'
EXT = LIB + '/ExtensionKit/Extensions'
# bundle stem: (WebKit suffix, browser engine extension point, error prefix)
ROLES = {
    'WebContent': ('WebContent', 'webcontent', 'WebContentProcess'),
    'Networking': ('Networking', 'networking', 'NetworkingProcess'),
    'GPU': ('GPU', 'rendering', 'RenderingProcess'),
    'WebContentCaptivePortal': ('WebContent.CaptivePortal', 'webcontent', 'WebContentProcess'),
    'WebContentEnhancedSecurity': ('WebContent.EnhancedSecurity', 'webcontent', 'WebContentProcess'),
}
IDS = {name: 'com.apple.WebKit.' + role[0] for name, role in ROLES.items()}
ERRORS = {
    name: re.compile(re.escape(f'{role[2]}: A LaunchServices error occurred while looking up '
                               f'appex record for bundleIdentifier "{IDS[name]}": '
                               'Error Domain=NSOSStatusErrorDomain Code=-10814') + r'(?:\s|$)')
    for name, role in ROLES.items()
}
PATHS = {f'{prefix}/{EXT}/{name}Extension.appex/{key}': name
         for prefix in ('', '/System/Cryptexes/OS', '/private/preboot/Cryptexes/OS')
         for name, key in IDS.items()}


def entry(root, relative):
    """Check fixed paths in an offline copy, never traverse directory aliases."""
    path = root
    for part in relative.split('/'):
        if not stat.S_ISDIR(path.lstat().st_mode):
            raise ValueError('not a directory')
        path /= part
    return path


def plist(root, relative):
    path = entry(root, relative)
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or not 0 < info.st_size <= 4 << 20:
        raise ValueError('not a bounded plist')
    value = plistlib.loads(path.read_bytes())
    if not isinstance(value, dict):
        raise ValueError('unexpected plist type')
    return value


def asset(root, name):
    folder = f'{EXT}/{name}Extension.appex/'
    props = plist(root, folder + 'Info.plist')
    attrs = props.get('EXAppExtensionAttributes')
    if props.get('CFBundleIdentifier') != IDS[name]:
        return 'wrong_id'
    if not isinstance(attrs, dict) or attrs.get('EXExtensionPointIdentifier') != (
            'com.apple.web-browser-engine.' + ROLES[name][1]):
        return 'wrong_extension_point'
    if props.get('CFBundleExecutable') != IDS[name]:
        return 'wrong_executable'
    info = entry(root, folder + IDS[name]).lstat()
    if not stat.S_ISREG(info.st_mode) or not info.st_size or not info.st_mode & 0o111:
        return 'invalid_payload'
    return 'present'


def inspect(root, links=False):
    result = {}
    for name in ['build', *ROLES] + (['OS_link'] if links else []):
        try:
            if name == 'build':
                version = plist(root, LIB + '/CoreServices/SystemVersion.plist')
                result[name] = '24A446' if version.get('ProductBuildVersion') == '24A446' else 'mismatch'
            elif links:
                if name == 'OS_link':
                    path, target = 'System/Cryptexes/OS', '../../private/preboot/Cryptexes/OS'
                else:
                    path = f'{EXT}/{name}Extension.appex'
                    target = '../../../../System/Cryptexes/OS/' + path
                result[name] = 'expected_link' if os.readlink(entry(root, path)) == target else 'wrong_link'
            else:
                result[name] = asset(root, name)
        except FileNotFoundError:
            result[name] = 'absent_in_copy'
        except (OSError, ValueError, OverflowError, ExpatError, RecursionError, plistlib.InvalidFileException):
            result[name] = 'invalid_or_unreadable'
    return result


def observations(stream):
    """Stream decoded JSONL; only parse candidate rows, retaining no raw values."""
    groups = {}
    ignored = 0
    for raw in stream:
        if b'MobileSafari' not in raw and b'Extension.appex' not in raw:
            continue
        try:
            row = json.loads(raw)
        except (ValueError, RecursionError):
            ignored += 1
            continue
        if not isinstance(row, dict) or row.get('event_type') != 'Log':
            continue
        process = row.get('process')
        if not isinstance(process, str):
            continue
        safari = process.endswith('/MobileSafari.app/MobileSafari')
        role = PATHS.get(process)
        if not (safari or role):
            continue
        try:
            boot = uuid.UUID(str(row.get('boot_uuid')))
            if not boot.int:
                raise ValueError
        except ValueError:
            ignored += 1
            continue
        if boot not in groups:
            groups[boot] = dict(safari_observed=False, lookup_failures_10814={},
                                process_observed=[], page_render='unverified')
        group = groups[boot]
        if role and role not in group['process_observed']:
            group['process_observed'].append(role)
        if not safari:
            continue
        group['safari_observed'] = True
        msg = row.get('message')
        if row.get('subsystem') == 'com.apple.browserEngineKit' and isinstance(msg, str):
            for name, pattern in ERRORS.items():
                if pattern.match(msg):
                    counts = group['lookup_failures_10814']
                    counts[name] = counts.get(name, 0) + 1
    return dict(boots=list(groups.values()), ignored_candidates=ignored)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--systemos', type=Path, required=True, help='offline SystemOS root')
    parser.add_argument('--os-root', type=Path, help='separate offline OS root')
    parser.add_argument('--jsonl', type=Path, help='decoded disk log; boot groups counted separately')
    args = parser.parse_args()
    report = dict(systemos=inspect(args.systemos), device_path='unverified')
    if args.os_root:
        report['os'] = inspect(args.os_root, links=True)
    if args.jsonl:
        try:
            if not stat.S_ISREG(args.jsonl.lstat().st_mode):
                raise ValueError
            with args.jsonl.open('rb') as stream:
                report['log'] = observations(stream)
        except (OSError, ValueError):
            parser.error('expected a readable regular JSONL file')
    print(json.dumps(report, indent=2, sort_keys=True))
    if any(status not in ('24A446', 'present', 'expected_link')
           for key in ('systemos', 'os') for status in report.get(key, {}).values()):
        return 1
    if 'log' in report:
        groups = report['log']['boots']
        if any(group['lookup_failures_10814'] for group in groups):
            return 3
        if report['log']['ignored_candidates'] or not any(g['safari_observed'] for g in groups):
            return 4
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

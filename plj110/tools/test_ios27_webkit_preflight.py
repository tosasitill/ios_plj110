"""Synthetic metadata and JSONL only; no mounted inputs or device required."""
import json
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import unittest

from ios27_webkit_preflight import EXT, inspect, observations


class Metadata(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.bundle = self.root / EXT / 'WebContentExtension.appex'
        self.bundle.mkdir(parents=True)
        self.exe = self.bundle / 'com.apple.WebKit.WebContent'
        self.exe.write_bytes(b'fixture')
        self.exe.chmod(0o755)
        self.info = self.bundle / 'Info.plist'
        props = dict(CFBundleExecutable=self.exe.name, CFBundleIdentifier=self.exe.name,
                     EXAppExtensionAttributes=dict(
                         EXExtensionPointIdentifier='com.apple.web-browser-engine.webcontent'))
        self.info.write_bytes(plistlib.dumps(props))

    def test_cli_exit_codes_and_privacy(self):
        from ios27_webkit_preflight import IDS, ROLES
        version = self.root / 'System/Library/CoreServices/SystemVersion.plist'
        version.parent.mkdir()
        version.write_bytes(plistlib.dumps(dict(ProductBuildVersion='24A446')))
        for name, key in IDS.items():
            folder = self.bundle.parent / f'{name}Extension.appex'
            folder.mkdir(exist_ok=True)
            props = dict(CFBundleExecutable=key, CFBundleIdentifier=key, EXAppExtensionAttributes={
                'EXExtensionPointIdentifier': 'com.apple.web-browser-engine.' + ROLES[name][1]})
            (folder / 'Info.plist').write_bytes(plistlib.dumps(props))
            (folder / key).write_bytes(b'fixture')
            (folder / key).chmod(0o755)
        log = self.root / 'records.jsonl'
        script = Path(__file__).with_name('ios27_webkit_preflight.py')
        for line, expected in [(record(), 3), (b'', 4), (record(message='other'), 0)]:
            log.write_bytes(line)
            result = subprocess.run([sys.executable, '-I', '-B', script, '--jsonl', log,
                                     '--systemos', self.root], capture_output=True)
            self.assertEqual(result.returncode, expected, result.stderr)
            self.assertNotIn(b'private-sentinel', result.stdout)
            self.assertEqual(json.loads(result.stdout)['device_path'], 'unverified')

    def test_partial_copy(self):
        report = inspect(self.root)
        self.assertEqual(report['WebContent'], 'present')
        self.assertEqual(report['GPU'], 'absent_in_copy')
        self.assertEqual(report['build'], 'absent_in_copy')

    def test_payload(self):
        self.exe.chmod(0o644)
        self.assertEqual(inspect(self.root)['WebContent'], 'invalid_payload')
        self.exe.chmod(0o755)
        self.exe.write_bytes(b'')
        self.assertEqual(inspect(self.root)['WebContent'], 'invalid_payload')
        self.exe.unlink()
        self.exe.symlink_to(self.info)
        self.assertEqual(inspect(self.root)['WebContent'], 'invalid_payload')

    def test_wrong_metadata(self):
        original = plistlib.loads(self.info.read_bytes())
        for field, error in [('CFBundleExecutable', 'wrong_executable'), ('CFBundleIdentifier', 'wrong_id'),
                             ('EXAppExtensionAttributes', 'wrong_extension_point')]:
            self.info.write_bytes(plistlib.dumps({**original, field: '../untrusted'}))
            self.assertEqual(inspect(self.root)['WebContent'], error)
        self.info.write_bytes(b'<plist>')
        self.assertEqual(inspect(self.root)['WebContent'], 'invalid_or_unreadable')

    def test_expected_dangling_link_is_not_payload(self):
        self.bundle.rename(self.bundle.parent / 'elsewhere')
        self.bundle.symlink_to('../../../../System/Cryptexes/OS/' + EXT + '/' + self.bundle.name)
        self.assertEqual(inspect(self.root, links=True)['WebContent'], 'expected_link')
        self.assertEqual(inspect(self.root)['WebContent'], 'invalid_or_unreadable')
        self.bundle.unlink()
        self.bundle.symlink_to('elsewhere')
        self.assertEqual(inspect(self.root, links=True)['WebContent'], 'wrong_link')
        self.assertEqual(inspect(self.root)['WebContent'], 'invalid_or_unreadable')


BOOT = '00000000-0000-0000-0000-000000000001'
FAIL = ('WebContentProcess: A LaunchServices error occurred while looking up appex record for '
        'bundleIdentifier "com.apple.WebKit.WebContent": Error Domain=NSOSStatusErrorDomain '
        'Code=-10814 "private-sentinel"')
WEB = '/System/Library/ExtensionKit/Extensions/WebContentExtension.appex/com.apple.WebKit.WebContent'


def record(**fields):
    row = dict(event_type='Log', process='/private-sentinel/MobileSafari.app/MobileSafari',
               subsystem='com.apple.browserEngineKit', message=FAIL, boot_uuid=BOOT)
    row.update(fields)
    return json.dumps(row).encode()


class Logs(unittest.TestCase):
    def test_no_join_or_private_data(self):
        report = observations([record(), record(), record(process=WEB, boot_uuid=BOOT[:-1]+'2')])
        a, b = report['boots']
        self.assertEqual(a['lookup_failures_10814'], {'WebContent': 2})
        self.assertEqual(a['process_observed'], [])
        self.assertEqual(b['process_observed'], ['WebContent'])
        self.assertFalse(b['safari_observed'])
        self.assertFalse(b['lookup_failures_10814'])
        self.assertNotIn(BOOT, json.dumps(report))
        self.assertNotIn('private-sentinel', json.dumps(report))

    def test_never_equate_launch_with_render_or_ignore_failures(self):
        report = observations([record(), record(process='/System/Cryptexes/OS'+WEB),
                               record(process='/private/preboot/Cryptexes/OS'+WEB)])
        group, = report['boots']
        self.assertEqual(group['process_observed'], ['WebContent'])
        self.assertEqual(group['lookup_failures_10814'], {'WebContent': 1})
        self.assertEqual(group['page_render'], 'unverified')

    def test_reject_ambiguous_records(self):
        report = observations([b'broken MobileSafari', record(boot_uuid=None), record(boot_uuid='0'*32),
                               record(process='/bin/MobileSafari'), record(event_type='Backtrace'),
                               record(subsystem='unrelated'), record(message=FAIL.replace('10814', '108140')),
                               record(message=FAIL.replace('WebContentProcess', 'NetworkingProcess'))])
        self.assertEqual(report['ignored_candidates'], 3)
        group, = report['boots']
        self.assertFalse(group['lookup_failures_10814'])
        self.assertFalse(observations([])['boots'])


if __name__ == '__main__':
    unittest.main()

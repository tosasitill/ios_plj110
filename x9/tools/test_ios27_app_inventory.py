"""Public test fixtures only. No Apple binaries, mounted volumes or device access."""
import json
from pathlib import Path
import plistlib
import struct
import tempfile
import unittest

from ios27_app_inventory import OFFLOADED, PROGRESS, summarize, usb_evidence
from test_ios27_poster_report import entry, trace


def obj(key, name=b'com.apple.synthetic-example', *, delta=0, flags=None, private=False):
    # Emit only the two layouts observed in their respective shared-cache slots.
    raw = name + b'\0'
    mode = b'\x23\x01\x41' if private else b'\x22\x01\x40'
    args = mode + b'\x04\0\0' + struct.pack('<H', len(raw)+delta) + raw
    if key == PROGRESS:
        args = b'\x02' + args
    return entry(key, args, flags=flags if flags is not None else (0x604 if key == PROGRESS else 0x204))


class InventoryTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.archive = self.root / 'fixture'
        self.file = self.archive / 'Persist/0123456789abcdef.tracev3'
        self.file.parent.mkdir(parents=True)

    def check(self, public, snapshot=None):
        original = trace(public, private=obj(OFFLOADED, b'com.apple.private-sentinel'))
        self.file.write_bytes(original)
        r = summarize(self.archive, snapshot, decode=lambda data: data)
        self.assertEqual(self.file.read_bytes(), original)
        self.assertNotIn('com.apple.', json.dumps(r))
        self.assertNotIn('sentinel', json.dumps(r))
        self.assertEqual((r['cause'], r['installation']), ('unverified', 'unverified'))
        return r

    def test_distinct_inline_intersection_and_separate_event_counts(self):
        public = (obj(OFFLOADED)*2 + obj(PROGRESS) + obj(PROGRESS, b'com.apple.Other') +
                  entry(0x27d91576) + entry(0x27d915b8) + entry(0x6fd343f))
        r = self.check(public)
        self.assertEqual(r['events'], dict(offloaded_in_recents=2, progress_subscription=2,
                                          application_added=1, placeholder_added=1,
                                          missing_bundle_executable_field=1))
        self.assertEqual(r['distinct_inline_apple_ids'],
                         dict(offloaded_in_recents=1, progress_subscription=2))
        self.assertEqual(r['common_inline_apple_ids'], 1)

    def test_private_wrong_layout_or_nonapple_id_never_used_for_join(self):
        public = (obj(PROGRESS) + obj(OFFLOADED, private=True) + obj(OFFLOADED, delta=-1)
                  + obj(OFFLOADED, flags=0x244) + obj(OFFLOADED, b'com.apple.fake\0com.apple.more')
                  + obj(OFFLOADED, b'com.apple.fake/path') + obj(OFFLOADED, b'org.other.app')
                  + obj(OFFLOADED, b'com.apple.') + entry(OFFLOADED))
        r = self.check(public)
        self.assertEqual(r['common_inline_apple_ids'], 0)
        self.assertEqual(r['distinct_inline_apple_ids']['offloaded_in_recents'], 0)
        self.assertEqual(r['events']['offloaded_in_recents'], 8)

    def test_silence_unrelated_and_bad_record_type(self):
        r = self.check(entry(0xab500d50) + entry(OFFLOADED, kind=6)
                       + entry(OFFLOADED, flags=0x202) + entry(0x2ccce739))
        self.assertFalse(r['events'])
        self.assertEqual(r['common_inline_apple_ids'], 0)

    def test_wrong_cache_and_mixed_boot(self):
        self.file.write_bytes(trace(obj(OFFLOADED), cache=bytes(16)))
        with self.assertRaises(ValueError):
            summarize(self.archive, decode=lambda d: d)
        self.file.with_name('0000000000000002.tracev3').write_bytes(trace(obj(PROGRESS), boot=5))
        with self.assertRaises(ValueError):
            self.check(obj(OFFLOADED))

    def test_snapshot_does_not_assume_registration_or_follow_aliases(self):
        root = self.root / 'copied'
        template = dict(CFBundleIdentifier='com.apple.synthetic-example', CFBundleExecutable='Payload')

        def build(relative, leaf):
            folder = root / relative
            folder.mkdir(parents=True)
            (folder / 'Info.plist').write_bytes(plistlib.dumps(dict(template, CFBundleExecutable=leaf)))
            return folder

        stage = build('private/var/staged_system_apps/a.app', 'Payload')
        (stage / 'Payload').write_bytes(b'fake')
        build('System/Library/AppPlaceholders/p.app', '../../Payload')
        app = build('private/var/containers/Bundle/Application/00000000-1111-2222-3333-444444444444/y.app',
                    'Payload')
        (app / 'Payload').symlink_to(stage / 'Payload')
        (root / 'Applications').symlink_to(stage.parent)
        (stage.parent / 'broken.app').mkdir()
        r = self.check(obj(OFFLOADED), snapshot=root)['snapshot_offloaded_comparison']
        self.assertEqual(r['staged']['matching_public_apple_ids'], 1)
        self.assertEqual(r['staged']['with_nonempty_executable_file'], 1)
        self.assertEqual(r['staged']['unreadable_bundle_records'], 1)
        for k in ('placeholder', 'bundle_container'):
            self.assertEqual(r[k]['matching_public_apple_ids'], 1)
            self.assertEqual(r[k]['with_nonempty_executable_file'], 0)
        for k in ('system', 'app_cryptex'):
            self.assertEqual(r[k], dict(status='unobserved'))
        with self.assertRaises(ValueError):
            self.check(obj(OFFLOADED), snapshot=Path('/'))

    def test_usb_signatures_exclude_unrelated_lookup_failure(self):
        missing = ("[ 1.0] Missing executable detected. Job: 'com.apple.webinspectord' "
                   "Executable: '/System/Cryptexes/App/usr/libexec/webinspectord'")
        r = usb_evidence(['[1] ... mount-complete volume Rave24A446.D93OS, requested by: test',
                          '[2] ... mount-complete volume Rave24A446.D93SystemCryptex, requested by: test',
                          missing, missing.replace('/App/', '/OS/'),
                          missing.replace('webinspectord', 'other'),
                          'X9 lookup: lsd errno=2 /var/containers/private-sentinel'])
        self.assertEqual(r, dict(os_mount_completed=1, system_cryptex_mount_completed=1,
                                 app_cryptex_missing_webinspectord=1))
        self.assertEqual(usb_evidence([]), {})


if __name__ == '__main__':
    unittest.main()

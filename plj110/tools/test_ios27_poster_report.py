"""Synthetic D93 trace fixture, no device data or libcompression needed."""
import json
from pathlib import Path
import struct
import tempfile
import unittest

from ios27_boot_report import read_log
from ios27_poster_report import ASSERTION, CACHE, MIGRATION, SETTINGS, summarize_archive


def chunk(tag, data, sub=17):
    return struct.pack('<IIQ', tag, sub, len(data)) + data + bytes(-len(data) % 8)


def entry(offset, args=b'', flags=0x204, level=0, kind=4, ns=0):
    if offset & 0x80000000:
        flags |= 0x20
    fixed = ((8 if flags & 1 else 0) + (4 if flags & 0x40 else 0) + 4
             + (2 if flags & 0x20 else 0) + (2 if flags & 0x200 else 0))
    size = fixed + len(args)
    record = struct.pack('<BBHIQQ', kind, level, flags, offset & 0x7fffffff, 1, size << 48 | ns)
    return record + bytes(fixed) + args + bytes(-size % 8)


def trace(public, boot=3, cache=CACHE, build=b'24A446', private=b''):
    h = bytearray(208)
    struct.pack_into('<II', h, 0, 1, 1)
    h[72:78], h[88:93] = build, b'D93AP'
    struct.pack_into('<II16s', h, 120, 0x6102, 24, bytes([boot]) * 16)
    catalog = struct.pack('<H', 16) + bytes(22) + cache
    page = bytes(16) + struct.pack('<H6xQ', len(public) + 16, 4_000_000_000) + public + private
    return chunk(0x1000, h) + chunk(0x600b, catalog) + chunk(0x600d, chunk(0x6001, page, sub=0))


class PosterReportTest(unittest.TestCase):
    def setUp(self):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        self.archive = Path(d.name)
        folder = self.archive / 'Persist'
        folder.mkdir()
        self.path = folder / '0000000000000001.tracev3'

    def read(self, data):
        self.path.write_bytes(data)
        report = summarize_archive(self.archive, decode=lambda src: src)
        self.assertEqual(data, self.path.read_bytes())
        self.assertNotIn('private-sentinel', json.dumps(report))
        return report

    def test_migration_order_ignores_generic_setup_success(self):
        args = b'\x23\x03\x00\x08' + struct.pack('<Q', 61) + b'\0\x08' + struct.pack('<Q', 59)
        public = b''.join(entry(MIGRATION, args + b'private-sentinel', flags, ns=ns)
                          for flags, ns in ((0x204, 8), (0x205, 4), (0x244, 5), (0x245, 2)))
        public += entry(0xa115364a) + entry(0xa115f158, b'private-sentinel', level=16)
        r = self.read(trace(public))
        self.assertEqual(r['migration_failures'], {'59->61': 4})
        self.assertEqual(r['first_archive_s']['store_migration_failed'], 4.000000002)
        self.assertEqual(r['blockers'], ['store_migration_failed', 'publisher_store_init_failed'])
        self.assertEqual(r['store_status'], 'blocked')

    def test_settings_and_modal_are_not_generic_assertions(self):
        assertion = (b'initWithScene:dataStore:\0PBFModalRootViewController.m\0'
                     b'Invalid condition not satisfying: _bs_assert_object != nil\0')
        client = (b'PRSWallpaperPublisher\0com.apple.Preferences:1:'
                  b'Wallpaper Settings Transition Observer:private-sentinel')
        public = (entry(ASSERTION, assertion, level=16) + entry(ASSERTION, b'other', level=16)
                  + entry(SETTINGS, client) + entry(SETTINGS, b'com.apple.Preferences:'))
        r = self.read(trace(public))
        self.assertEqual(r['counts'], {'modal_store_init_nil_assert': 1, 'settings_observer': 1})

    def test_no_poster_pass_from_a_clock_error_private_record_or_silence(self):
        public = (entry(0x33c296fa, level=16) + entry(0x33c295f5, level=16)
                  + entry(MIGRATION, kind=6) + entry(MIGRATION, flags=0x202)
                  + entry(0x211535ea))
        r = self.read(trace(public, private=entry(MIGRATION, b'private-sentinel')))
        self.assertEqual(r['counts'], {'clock_label_off_center': 1, 'clock_view_off_center': 1})
        self.assertEqual(r['store_status'], 'unverified')
        self.assertEqual(self.read(trace(b''))['store_status'], 'unverified')

    def test_unreadable_version_still_blocks_without_guessing(self):
        r = self.read(trace(entry(MIGRATION, b'private-sentinel')))
        self.assertEqual(r['store_status'], 'blocked')
        self.assertFalse(r['migration_failures'])

    def test_wrong_cache_different_boot_and_truncation_are_rejected(self):
        for bad in (trace(b'', cache=bytes(16)), trace(b'', build=b'24A000'),
                    trace(entry(MIGRATION))[:-8], trace(b'\x04'), b''):
            with self.assertRaises(ValueError):
                self.read(bad)
        self.path.with_name('0000000000000002.tracev3').write_bytes(trace(b'', boot=4))
        with self.assertRaises(ValueError):
            self.read(trace(b'', boot=3))

    def test_usb_capability_warning_separate_from_migration_and_boot(self):
        warning = 'mount point (/private/var) does not support Data Protection'
        a, b = read_log(['[ 2.966] ' + warning + '_unsecure_cache=1 private-sentinel',
                         '[ 0.000] Darwin Kernel Version 25.5.0:',
                         '[ 2.123] STR ' + warning, '[ 3.500] PLJ110 exec: pid=42 ppid=1 PosterBoard',
                         '[ 4.001] PLJ110 exec: pid=48 ppid=1 fontservicesd'])
        self.assertEqual([v['kind'] for v in a['events']], ['var_data_protection_unsupported'])
        self.assertNotIn('private-sentinel', json.dumps(a))
        self.assertFalse(a['crashes'])
        self.assertEqual([v['kind'] for v in b['events']], ['posterboard_exec', 'fontservicesd_exec'])


if __name__ == '__main__':
    unittest.main()

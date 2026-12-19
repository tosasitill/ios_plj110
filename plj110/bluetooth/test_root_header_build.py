#!/usr/bin/env python3
"""Host-only check that root_header accepts a 24A446 payload and keeps the 20H392 rule; no device access."""
import hashlib, json, tempfile, unittest
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
import root_header as r

def payload(directory, build, files, commit=None):
    entries = []
    for path, data in files:
        src = directory / ('f' + hashlib.sha256(path.encode()).hexdigest()[:8])
        src.write_bytes(data)
        entries.append({'path': path, 'source': src.name, 'size': len(data), 'sha256': hashlib.sha256(data).hexdigest(),
                        'mode': '0755', 'uid': 0, 'gid': 0, 'precondition': {'absent': True}})
    meta = {'kind': 'plj110-bluetooth-native-root-payload', 'ios_build': build, 'bluetoothd_sha256': hashlib.sha256(b'bt').hexdigest(),
            'files': entries, 'install_order': [e['path'] for e in entries], 'original_jobs': [], 'original_launchd_cache': None}
    if commit:
        meta['commit_file'] = commit
    (directory / 'root-payload.json').write_text(json.dumps(meta))

class RootHeaderBuildTest(unittest.TestCase):
    def originals(self, directory):
        apple = directory / 'apple'; apple.mkdir()
        (apple / 'bluetoothd').write_bytes(b'bt'); (apple / 'BlueTool').write_bytes(b'tool')
        return apple
    def test_24a446_needs_named_last_commit_file(self):
        files = [('/usr/lib/PLJ110H4Transport.dylib', b'bridge'), ('/usr/libexec/PLJ110BlueTool', b'tool2')]
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); apple = self.originals(d)
            payload(d, '24A446', files, commit='/usr/libexec/PLJ110BlueTool')
            entries, requires = r.load(d, apple)
            self.assertEqual([e[0] for e in entries], [f[0] for f in files])
            self.assertEqual([x[0] for x in requires], ['/usr/sbin/bluetoothd', '/usr/sbin/BlueTool'])
            payload(d, '24A446', files, commit='/usr/lib/PLJ110H4Transport.dylib')
            with self.assertRaises(ValueError): r.load(d, apple)
            payload(d, '24A446', files)
            with self.assertRaises(ValueError): r.load(d, apple)
    def test_20h392_still_requires_launchd_cache_last(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); apple = self.originals(d)
            payload(d, '20H392', [('/usr/lib/PLJ110H4Transport.dylib', b'bridge')])
            with self.assertRaises(ValueError): r.load(d, apple)
    def test_unknown_build_rejected(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); apple = self.originals(d)
            payload(d, '21A000', [('/usr/lib/PLJ110H4Transport.dylib', b'bridge')])
            with self.assertRaises(ValueError): r.load(d, apple)

if __name__ == '__main__': unittest.main()

"""Offline tests of the host packet format and immutable Android names."""
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import update
from ios27_root_manifest import provisioned_pinfile


class MailboxTests(unittest.TestCase):
    def test_commit_does_not_resize_last_block(self):
        with tempfile.TemporaryDirectory() as tmp:
            pkg = Path(tmp)
            data = b'a' * 4096
            (pkg / 'file').write_bytes(data)
            files = [dict(source='file', offset=4096, bytes=len(data),
                          sha256=hashlib.sha256(data).hexdigest())]
            identity = hashlib.sha256(json.dumps(
                files, sort_keys=True, separators=(',', ':')).encode()).hexdigest()
            desc = dict(identity=identity, files=files, payload_end=8192)
            packet = update.build_packet(pkg, desc, 8192)
            self.assertEqual(len(packet), 8192)
            self.assertEqual(packet[:8], b'PLJ110UP')
            self.assertEqual(packet[8:40].hex(), identity)
            self.assertEqual(packet[40:4096], bytes(4096 - 40))
            self.assertEqual(packet[4096:], data)
            with self.assertRaisesRegex(ValueError, 'identity'):
                update.build_packet(pkg, dict(desc, identity='00' * 32), 8192)
            (pkg / 'file').write_bytes(b'b' * 4096)
            with self.assertRaisesRegex(ValueError, 'input mismatch'):
                update.build_packet(pkg, desc, 8192)

    def test_paths_follow_provisioned_firmware_directory(self):
        name = '/data/local/tmp/plj110-metal-update-20261029/mailbox.bin'
        item = dict(file=name, android_extents=dict(file=name))
        manifest = dict(files=[item])
        for prefix in ('board1', 'plj110'):
            directory = f'/data/local/tmp/{prefix}-ios-pan92-20261027-1215'
            tool = provisioned_pinfile(dict(firmware_policy=dict(
                device_file=directory + '/firmware.pack')))
            self.assertEqual(tool, directory + '/pinfile')
            paths = update.mailbox_paths(manifest, tool)
            self.assertEqual(paths[name], name.replace('plj110', prefix))
            self.assertEqual(item['android_extents']['file'], name)
        item['android_extents']['file'] = name + '.other'
        with self.assertRaisesRegex(ValueError, 'FIEMAP path'):
            update.mailbox_paths(manifest, tool)


if __name__ == '__main__':
    unittest.main()

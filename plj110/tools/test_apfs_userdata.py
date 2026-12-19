"""Offline checks of apfs_userdata: superblock parsing, iOS 16 allowlist, sparse plan."""
import hashlib
import json
import plistlib
import struct
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import apfs_userdata as au


def nxsb(blocks, desc_base=1, desc_blocks=8, incompat=2, features=0, block_size=4096):
    b = bytearray(4096)
    b[32:36] = b'NXSB'
    struct.pack_into('<IQQQQ', b, 36, block_size, blocks, features, 0, incompat)
    struct.pack_into('<IIQQ', b, 104, desc_blocks, 332, desc_base, desc_base + desc_blocks)
    return bytes(b)


def apsb(index, role, name, xid=2, features=0x12, incompat=0x8):
    b = bytearray(4096)
    b[32:36] = b'APSB'
    struct.pack_into('<Q', b, 16, xid)
    struct.pack_into('<I', b, 36, index)
    struct.pack_into('<QQQ', b, 40, features, 0, incompat)
    struct.pack_into('<H', b, 964, role)
    b[704:704 + len(name)] = name.encode()
    return bytes(b)


class ApfsUserdataTests(unittest.TestCase):
    def image(self, blocks, writes):
        tmp = tempfile.NamedTemporaryFile(delete=False)
        tmp.truncate(blocks * 4096)
        for block, data in writes:
            tmp.seek(block * 4096)
            tmp.write(data)
        tmp.close()
        self.addCleanup(Path(tmp.name).unlink)
        return Path(tmp.name)

    def test_superblock_parse_and_rejections(self):
        nx = au.parse_nx(nxsb(16384))
        self.assertEqual((nx['block_count'], nx['xp_desc_base'], nx['xp_desc_blocks']), (16384, 1, 8))
        for bad in [bytes(4096), nxsb(16384, block_size=16384), nxsb(16384, desc_blocks=0x80000008)]:
            with self.assertRaises(ValueError):
                au.parse_nx(bad)

    def test_allowlist_and_roles(self):
        nx = au.parse_nx(nxsb(16384))
        system = {'role': 1, 'name': 'System', 'features': 0x12, 'ro_compat': 0, 'incompat': 0x8}
        data = dict(system, role=0x40, name='Data', features=0x2)
        au.check_compat(nx, [system], False)
        au.check_compat(nx, [system, data], True)
        for volumes, data_role in [([system], True), ([system, data], False), ([data], False),
                                   ([dict(system, incompat=0x28)], False),     # sealed
                                   ([dict(system, incompat=0x9)], False),      # case-insensitive
                                   ([dict(system, ro_compat=1)], False),
                                   ([dict(system, features=0x40)], False)]:
            with self.assertRaises(ValueError):
                au.check_compat(nx, volumes, data_role)
        for bad_nx in [dict(nx, incompat=0x102), dict(nx, features=1), dict(nx, ro_compat=1)]:
            with self.assertRaises(ValueError):
                au.check_compat(bad_nx, [system], False)

    def test_sparse_plan_covers_block0_desc_ring_and_nonzero_chunks(self):
        blocks = 16384   # 64 MiB
        # Descriptor ring at blocks 70..77 (chunk 1); data at block 9000 (chunk 140).
        path = self.image(blocks, [(0, nxsb(blocks, desc_base=70)), (9000, apsb(0, 1, 'System'))])
        sha, chunks, nx = au.chunk_plan(path, blocks * 4096)
        self.assertEqual(chunks, [0, 256 * 1024, 9000 * 4096 // au.CHUNK * au.CHUNK])
        self.assertEqual(len(sha), 64)
        report = au.inspect(path, False)
        self.assertEqual([v['name'] for v in report['volumes']], ['System'])
        self.assertEqual(report['write_bytes'], 3 * au.CHUNK)

    def test_block_count_must_cover_image(self):
        path = self.image(16384, [(0, nxsb(8192))])
        with self.assertRaises(ValueError):
            au.chunk_plan(path, 16384 * 4096)

    def test_latest_volume_superblock_wins(self):
        blocks = {3: apsb(0, 1, 'System', xid=2), 4: apsb(0, 0x40, 'Renamed', xid=5)}
        vols = au.scan_volumes(lambda i: blocks.get(i, bytes(4096)), 8)
        self.assertEqual([(v['role'], v['name']) for v in vols], [(0x40, 'Renamed')])

    def test_d93_source_requires_exact_identity_and_wrapped_members(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            manifest = {}
            for i, key in enumerate(au.D93_SOURCE_COMPONENTS):
                member = f'part-{i}.dmg.aea'
                body = bytes((i,))
                manifest[key] = {'Info': {'Path': member, 'HashMethod': 'sha2-384'},
                                 'Digest': hashlib.sha384(body).digest()}
                (root / member).write_bytes(body)
            body = dict(ProductBuildVersion='24A446', ProductVersion='27.0.1',
                        SupportedProductTypes=['iPhone17,1'],
                        BuildIdentities=[{'Info': dict(DeviceClass='d93ap', RestoreBehavior='Erase',
                                                       Variant='Customer Erase Install (IPSW)'),
                                          'ApChipID': '0x8140', 'ApBoardID': '0x0C',
                                          'Manifest': manifest}])
            path = root / 'BuildManifest.plist'
            path.write_bytes(plistlib.dumps(body))
            au.check_d93_source_inputs(root)
            (root / 'part-1.dmg.aea').write_bytes(b'tampered')
            with self.assertRaisesRegex(ValueError, 'digest mismatch'):
                au.check_d93_source_inputs(root)
            (root / 'part-0.dmg.aea').unlink()
            with self.assertRaisesRegex(FileNotFoundError, 'Missing local Apple D93 OS member'):
                au.check_d93_source_inputs(root)
            body['SupportedProductTypes'] = ['iPhone12,3', 'iPhone12,5']
            path.write_bytes(plistlib.dumps(body))
            with self.assertRaisesRegex(ValueError, 'Expected iPhone17,1'):
                au.check_d93_source_inputs(root)

    def test_d93_audio_tree_requires_model_specific_vad_and_preset(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp).resolve()

            def write(rel, data=b'fixture'):
                path = source / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(data)
                return path

            version = 'System/Library/CoreServices/SystemVersion.plist'
            write(version, plistlib.dumps({'ProductBuildVersion': '24A446'}))
            write(au.D93_TUNINGS / 'D421/VAD/d42_actuator.austrip')
            write(au.D93_TUNINGS / 'Generic/Haptics/fixture')
            with self.assertRaisesRegex(ValueError, 'D421/D431 are not substitutes'):
                au.check_d93_audio_tree(source)
            write(au.D93_TUNINGS / 'D93/VAD/empty', b'')
            with self.assertRaisesRegex(ValueError, 'Missing or empty'):
                au.check_d93_audio_tree(source)
            write(au.D93_TUNINGS / 'D93/VAD/fixture')
            with self.assertRaisesRegex(ValueError, 'Missing D93 audio preset'):
                au.check_d93_audio_tree(source)
            write(au.D93_SPATIAL_PRESET)
            with self.assertRaisesRegex(ValueError, 'graph_configurations'):
                au.check_d93_audio_tree(source)
            self.write_layout(source)
            au.check_d93_audio_tree(source)
            write(version, plistlib.dumps({'ProductBuildVersion': 'wrong'}))
            with self.assertRaisesRegex(ValueError, '24A446'):
                au.check_d93_audio_tree(source)

    @staticmethod
    def write_layout(source):
        def put(rel, body):
            path = source / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(body)
        put('System/Library/CoreServices/SystemVersion.plist',
            plistlib.dumps(dict(ProductBuildVersion='24A446')))
        put(au.D93_SPATIAL_PRESET, b'fixture')
        board = au.D93_TUNINGS / 'D93'
        put(board / 'Haptics/hapticengineconfig.plist', plistlib.dumps(dict(Events=[{}])))
        put(board / 'HAL/speaker_hal.dspg', b'fixture')
        put(board / 'VAD/d93_front_mic_general.dspg', b'fixture')
        put(board / 'VAD/graph_configurations.plist', plistlib.dumps(dict(
            CommonData=dict(tuningPath='/Library/Audio/Tunings/D93/VAD', tuningFilePrefix='d93_'),
            Configurations=dict(speaker_general=dict(chainType='fixture'),
                                actuator_general=dict(chainType='fixture'),
                                front_mic_general=dict(graph='front_mic_general')))))

    def test_model_alias_cannot_satisfy_identity(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp).resolve()
            self.write_layout(source)
            root = source / au.D93_TUNINGS
            (root / 'D93').rename(root / 'D421')
            (root / 'D93').symlink_to('D421')
            with self.assertRaisesRegex(ValueError, 'model alias'):
                au.check_d93_audio_tree(source)

    def test_existing_aid_alias_must_resolve_to_board(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp).resolve()
            self.write_layout(source)
            aid = source / au.D93_TUNINGS / 'AID8016'
            aid.symlink_to('D421')
            with self.assertRaisesRegex(ValueError, 'AID8016'):
                au.check_d93_audio_tree(source)
            aid.unlink()
            aid.symlink_to('D93')
            au.check_d93_audio_tree(source)
            (aid / 'HAL/speaker_hal.dspg').write_bytes(b'')
            with self.assertRaisesRegex(ValueError, 'speaker_hal'):
                au.check_d93_audio_tree(source)

    def test_protection_tuning_and_haptic_engine_are_required(self):
        for rel in ('HAL/speaker_hal.dspg', 'Haptics/hapticengineconfig.plist'):
            with self.subTest(rel=rel), tempfile.TemporaryDirectory() as tmp:
                source = Path(tmp).resolve()
                self.write_layout(source)
                path = source / au.D93_TUNINGS / 'D93' / rel
                path.unlink()
                with self.assertRaises(ValueError):
                    au.check_d93_audio_tree(source)
                path.symlink_to(source / au.D93_SPATIAL_PRESET)
                with self.assertRaises(ValueError):
                    au.check_d93_audio_tree(source)

    def test_mismatched_graph_map_rejected(self):
        for case in ('speaker_general', 'actuator_general', 'wrong_prefix',
                     'wrong_directory', 'traversal', 'invalid'):
            with self.subTest(case=case), tempfile.TemporaryDirectory() as tmp:
                source = Path(tmp).resolve()
                self.write_layout(source)
                graph = source / au.D93_TUNINGS / 'D93/VAD/graph_configurations.plist'
                mapping = plistlib.loads(graph.read_bytes())
                if case == 'wrong_prefix':
                    mapping['CommonData']['tuningFilePrefix'] = 'd93'
                elif case == 'wrong_directory':
                    mapping['CommonData']['tuningPath'] = '/Library/Audio/Tunings/D421/VAD'
                elif case == 'traversal':
                    mapping['Configurations']['front_mic_general']['graph'] = '../../other'
                elif case != 'invalid':
                    del mapping['Configurations'][case]
                graph.write_bytes(b'invalid' if case == 'invalid' else plistlib.dumps(mapping))
                with self.assertRaises(ValueError):
                    au.check_d93_audio_tree(source)

    def test_adt_metadata_presence_is_not_playback_or_calibration_validation(self):
        from base.adt import Node, serialize
        tree, product, audio = Node(), Node(), Node()
        tree.children.append(product)
        product.props.append(('name', 0, b'product'))
        product.children.append(audio)
        audio.props = [('name', 0, b'audio'), ('acoustic-id', 0, struct.pack('<I', 8016))]
        with tempfile.TemporaryDirectory() as tmp:
            adt = Path(tmp) / 'fixture.adt'

            def observe():
                adt.write_bytes(serialize(tree))
                return au.d93_audio_board_evidence(adt)

            self.assertEqual('absent', observe())
            audio.props.append(('speaker-thiele-small-0', 1, b'syscfg/placeholder'))
            self.assertEqual('placeholder', observe())
            audio.props[-1] = ('speaker-thiele-small-0', 0, b'not-real-calibration')
            self.assertEqual('unexpected layout', observe())
            audio.props.append(('speaker-thiele-small-key-cnt', 0, struct.pack('<I', 1)))
            self.assertIn('unverified', observe())
            audio.props.append(audio.props[-1])
            with self.assertRaises(ValueError):
                observe()
            adt.write_bytes(b'truncated')
            with self.assertRaises(ValueError):
                au.d93_audio_board_evidence(adt)

    def test_d93_locked_seed_rejects_wrong_source_before_attach(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            image = root / 'unused.img'
            image.with_suffix('.img.json').write_text(json.dumps({'data_role': True}))
            with patch.object(au.os, 'geteuid', return_value=0), \
                 patch.object(au, 'readonly_system_source', return_value=root), \
                 patch.object(au, 'check_d93_audio_tree', side_effect=ValueError('wrong System source')), \
                 patch.object(au, 'attach_apfs') as attach:
                with self.assertRaisesRegex(ValueError, 'wrong System source'):
                    au.seed_system(image, root, d93_audio_input=root)
                attach.assert_not_called()

    def test_reclassify_removes_only_own_blocks(self):
        r = lambda p, n: {'partition_block': p, 'blocks': n}
        protected = [r(100, 50), r(300, 10), r(500, 20)]
        own = [r(120, 10), r(300, 10), r(1000, 5)]
        after = au.reclassify(protected, own)
        self.assertEqual(after, [r(100, 20), r(130, 20), r(500, 20)])
        self.assertEqual(au.reclassify(protected, []), protected)


if __name__ == '__main__':
    unittest.main()

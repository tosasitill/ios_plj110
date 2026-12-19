"""Offline checks only. No USB subprocess is allowed."""
from pathlib import Path
import runpy
import tempfile
import unittest
from threading import Event
from unittest.mock import Mock


class Safety(unittest.TestCase):
    def setUp(self):
        self.api = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'plj110'))['flash'].__globals__
        self.api.update(serial='target', fb=['fastboot', '-s', 'target'],
                        step=Mock(), query=Mock(), rows=Mock(), state={})

    def test_compile_boot_refreshes_arm64e_mic_before_private_fallbacks(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            generated = root / 'plj110/kernel/generated'
            generated.mkdir(parents=True)
            (generated / 'plj110_camera_sensor_tables.inc').write_text('PLJ110_HHMAIN_INIT_COUNT 1u')
            fallback = root / '.local/plj110/ios27/generated'
            fallback.mkdir(parents=True)
            mic = generated / 'plj110_microphone_hal.inc'
            (fallback / mic.name).write_text('stale arm64')
            (fallback / 'plj110_baseband_mav24.inc').write_text('PLJ110_BBFW24_PRESENT 1')
            # Cover both a fresh worktree and a worktree with the stale header.
            for previous in (None, 'stale arm64'):
                if previous is not None:
                    mic.write_text(previous)
                work = root / 'work'
                work.mkdir(exist_ok=True)
                img = root / 'plj110/out/ios27-plj110-fileset-plj110-work-r1-boot-r1/boot.img'

                def step(label, *args):
                    if label == 'microphone':
                        self.assertEqual(args, ('python3.13', '-I', 'plj110/audio/build-microphone.py',
                                                '--developer-dir', '/xcode', '--out', work / label,
                                                '--arch', 'arm64e'))
                        mic.write_text('fresh arm64e')
                    elif label == 'kernel':
                        self.assertEqual(mic.read_text(), 'fresh arm64e')
                        img.parent.mkdir(parents=True, exist_ok=True)
                        img.write_bytes(b'boot')

                run_step = Mock(side_effect=step)
                self.api.update(ROOT=root, OUT=root / 'plj110/out', HEADER=generated / 'render.h',
                                work=work, cfg={'developer_dir': '/xcode', 'camera_vendor_root': '/vendor'},
                                step=run_step, revision=lambda: 1, ensure_appsync=Mock(), verify_appsync_packaged=Mock(),
                                package=lambda: (None, 'id'))
                self.assertEqual(self.api['compile_boot']('id'), img)
                self.assertEqual([call.args[0] for call in run_step.call_args_list],
                                 ['audio', 'microphone', 'haptic', 'torch', 'camera', 'camera27', 'bluetool27', 'vendor27', 'safariasset', 'kernel'])

    def test_build_overlaps_update_and_joins_before_test(self):
        started, staged = Event(), Event()
        def build(identity):
            started.set()
            self.assertTrue(staged.wait(3))
            return Path(__file__)

        def update():
            self.assertTrue(started.wait(3))
            staged.set()

        self.api.update(mailbox=Mock(), compile_boot=build, update=update, save=Mock(),
                        package=lambda: (None, 'id'), test=Mock())
        self.api['cycle']()
        self.assertEqual(self.api['state']['built'], 'id')
        self.api['test'].assert_called_once()

    def test_failed_update_never_publishes_or_flashes(self):
        self.api.update(mailbox=Mock(), compile_boot=Mock(return_value=Path(__file__)),
                        update=Mock(side_effect=SystemExit(1)), save=Mock(),
                        package=lambda: (None, 'id'), test=Mock(), state={'image': 'old'})
        with self.assertRaises(SystemExit):
            self.api['cycle']()
        self.assertNotIn('image', self.api['state'])
        self.api['test'].assert_not_called()

    def test_failed_restore_does_not_stage(self):
        self.api.update(mailbox=Mock(), restore=Mock(side_effect=SystemExit(1)), boot=Mock(), test=Mock())
        with self.assertRaises(SystemExit):
            self.api['cycle'](True)
        self.api['boot'].assert_not_called()
        self.api['test'].assert_not_called()

    def test_wrong_slot_or_size(self):
        for answers in [['no', 'a'], ['no', 'b', 'k6993v1_64', '2000000']]:
            self.api['rows'].side_effect = [[['target', 'fastboot']], []]
            keys = ['is-userspace', 'current-slot', 'product', 'partition-size:boot_b']
            self.api['query'].side_effect = [f'{k}: {v}' for k, v in zip(keys, answers)]
            with self.assertRaises(SystemExit):
                self.api['flash']('boot.img')
            self.api['step'].assert_not_called()

    def test_ambiguous_device(self):
        self.api['rows'].return_value = [['target', 'fastboot'], ['other', 'fastboot']]
        with self.assertRaises(SystemExit):
            self.api['enter']()
        self.api['step'].assert_not_called()

    def test_no_reboot_after_failed_flash(self):
        self.api['verify'] = Mock()
        self.api['step'].side_effect = SystemExit(1)
        with self.assertRaises(SystemExit):
            self.api['flash']('boot.img')
        self.api['step'].assert_called_once_with('ios-flash', 'fastboot', '-s', 'target',
                                                 'flash', 'boot_b', 'boot.img')

    def test_mismatch_stops_before_usb(self):
        self.api.update(package=lambda: (None, 'new'), state=dict(image='boot.img', built='old', staged='new'))
        with self.assertRaises(SystemExit):
            self.api['test']()
        self.api['rows'].assert_not_called()

    def test_helper_failure_no_retry(self):
        self.api['rows'].return_value = []
        self.api['step'].side_effect = SystemExit(1)
        with self.assertRaises(SystemExit):
            self.api['enter']()
        self.api['step'].assert_called_once_with('ios-fb', 'python3', '-u', 'plj110/tools/ios-reboot-bootloader-usb', '--apple-mux')


    def test_appsync_stale_when_source_newer_than_runtime(self):
        import os
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            runtime = root / 'out/appsync/runtime.json'
            runtime.parent.mkdir(parents=True)
            runtime.write_text('{}')
            src = root / 'plj110/appsync/jbctl.m'
            src.parent.mkdir(parents=True)
            src.write_text('// old')
            os.utime(src, ns=(1, 1))
            self.api.update(ROOT=root, APPSYNC=runtime.parent)
            self.assertFalse(self.api['appsync_stale']())
            os.utime(src, ns=(runtime.stat().st_mtime_ns + 10**9,) * 2)
            self.assertTrue(self.api['appsync_stale']())
            runtime.unlink()
            self.assertTrue(self.api['appsync_stale']())

if __name__ == '__main__':
    unittest.main()

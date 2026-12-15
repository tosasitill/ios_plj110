"""Offline checks only. No USB subprocess is allowed."""
from pathlib import Path
import runpy
import unittest
from threading import Event
from unittest.mock import Mock


class Safety(unittest.TestCase):
    def setUp(self):
        self.api = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'plj'))['flash'].__globals__
        self.api.update(serial='target', fb=['fastboot', '-s', 'target'],
                        step=Mock(), query=Mock(), rows=Mock(), state={})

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
        self.api['step'].assert_called_once_with('ios-fb', 'python3', '-u', 'x9/tools/ios-reboot-bootloader-usb')


if __name__ == '__main__':
    unittest.main()

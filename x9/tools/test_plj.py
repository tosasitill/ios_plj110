"""Offline checks only. No USB subprocess is allowed."""
from pathlib import Path
import runpy
import unittest
from unittest.mock import Mock


class Safety(unittest.TestCase):
    def setUp(self):
        self.api = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'plj'))['flash'].__globals__
        self.api.update(serial='target', fb=['fastboot', '-s', 'target'],
                        step=Mock(), query=Mock(), rows=Mock(), state={})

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

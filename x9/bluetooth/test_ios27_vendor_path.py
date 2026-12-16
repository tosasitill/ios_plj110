#!/usr/bin/env python3
"""Synthetic guards for the offline vendor-path diagnostic."""
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_ios27_vendor_path import (
    BCM, BAD_SIZE, BOOTING, PREFIXES, REPLY, RESTART, STACK,
    STOCK, STOCK_UUID, TIMEOUT, analyze, controller_signatures,
)


COMMANDS = bytes(range(64))
LE = bytes(range(64, 72))
BOOT_A = '0' * 32
BOOT_B = '1' * 32
VSC = 'status  STATUS 701, opcode 0x0000FCE2, subOpcode 000000FF, myopcode 000000E2'
USER_VALUE = 'an-accessory-name-that-must-never-be-echoed'
INFO = f'GetControllerInfo: {USER_VALUE}, BlSt Unknown, DcsS Off, Chip BCM_4399, FrmV v0, PID: 0x7807, VID: 0x004C, VIDS: Bluetooth, HCIT UART, InqS Off, LMPv 0 (Unknown),'
MESSAGES = [BOOTING, INFO, REPLY, PREFIXES[0] + ' ' + COMMANDS.hex(' '),
            PREFIXES[1] + ' ' + LE.hex(' '), STACK, BCM, VSC, VSC,
            BAD_SIZE, TIMEOUT, RESTART]


def btsnoop(time, manufacturer=0x46, commands=COMMANDS):
    data = bytearray(b'btsnoop\0' + struct.pack('>II', 1, 1002))
    ver = struct.pack('<BHBHH', 14, 4375, 14, manufacturer, 9736)
    for code, result in ((0x0C03, b''), (0x1001, ver),
                         (0x1002, commands), (0x2003, LE)):
        label = code.to_bytes(2, 'little')
        tx = b'\x01' + label + b'\0'
        rx = b'\x04\x0e' + bytes([len(result) + 4]) + b'\x01' + label + b'\0' + result
        for flags, packet in ((2, tx), (3, rx)):
            data.extend(struct.pack('>IIIIQ', len(packet), len(packet), flags, 0, time))
            data.extend(packet)
            time += 1
    return bytes(data)


def records(messages=MESSAGES):
    return [dict(time=i + 1, pid=42, boot_uuid=BOOT_A, process=STOCK,
                 process_uuid=STOCK_UUID[STOCK], message=m) for i, m in enumerate(messages)]


class VendorPath(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def analyze(self, rows):
        path = self.root / 'log'
        path.write_text(''.join(json.dumps(x) + '\n' for x in rows))
        return analyze(path, (COMMANDS, LE))

    def test_real_controller_on_wrong_backend_is_not_radio_failure(self):
        status = self.analyze(records())
        self.assertEqual(status['vendor_path'], 'incompatible_vendor_selected')
        self.assertEqual(status['counts']['mt6653_hci_bcm_vendor_restart'], 1)
        self.assertEqual(status['counts']['bcm_observed_before_boot_reply'], 1)
        self.assertIs(status['system_scan_pairing_audio_verified'], False)
        self.assertNotIn(USER_VALUE, str(status))

    def test_wrong_image_or_pid_does_not_complete_chain(self):
        for change in (dict(process_uuid='8' * 32), dict(pid=43), dict(process='/usr/local/sbin/bluetoothd')):
            rows = records()
            rows[-1].update(change)
            self.assertEqual(self.analyze(rows)['vendor_path'], 'not_established')

    def test_mixed_boots_rejected_even_with_same_pid(self):
        rows = records()
        rows[-1]['boot_uuid'] = BOOT_B
        with self.assertRaisesRegex(ValueError, 'more than one boot'):
            self.analyze(rows)

    def test_does_not_join_missing_out_of_order_or_duplicate_events(self):
        rows = records()
        for bad in (rows[:-3] + rows[-2:], rows[:2] + rows[3:4] + rows[5:],
                    rows[:6] + rows[7:], rows[:-1] + rows[-2:-1],
                    rows[:-2] + [{**rows[-2], 'time': 99}, rows[-1]],
                    rows[:-4] + [{**rows[-4], 'pid': 43}] + rows[-3:]):
            self.assertEqual(self.analyze(bad)['vendor_path'], 'not_established')

    def test_review_doesnt_equate_matching_hci_to_system_ready(self):
        status = self.analyze(records()[:6])
        self.assertEqual(status['counts']['standard_hci_matches_mt6653'], 1)
        self.assertEqual(status['vendor_path'], 'not_established')
        self.assertIs(status['system_scan_pairing_audio_verified'], False)

    def test_archive_interleaving_does_not_scramble_event_timestamps(self):
        rows = records()
        status = self.analyze(rows[:-2] + rows[-2:][::-1])
        self.assertEqual(status['counts']['mt6653_hci_bcm_vendor_restart'], 1)

    def test_hci_matching_checks_every_byte(self):
        rows = records()
        rows[3]['message'] = PREFIXES[0] + ' ' + (COMMANDS[:-1] + b'\xff').hex(' ')
        self.assertEqual(self.analyze(rows)['vendor_path'], 'not_established')
        rows = records()
        rows[4]['message'] = PREFIXES[1] + ' ' + LE[:-1].hex(' ')
        self.assertEqual(self.analyze(rows)['vendor_path'], 'not_established')

    def test_independent_paired_hci_baselines(self):
        path1, path2 = (self.root / name for name in ('one', 'two'))
        path1.write_bytes(btsnoop(1))
        path2.write_bytes(btsnoop(99))
        self.assertEqual(controller_signatures([path1, path2]), (COMMANDS, LE))
        path2.write_bytes(btsnoop(1))
        with self.assertRaisesRegex(ValueError, 'duplicate'):
            controller_signatures([path1, path2])
        path2.write_bytes(btsnoop(99, manufacturer=0x4c))
        with self.assertRaisesRegex(ValueError, 'lacks successful'):
            controller_signatures([path1, path2])
        path2.write_bytes(btsnoop(99, commands=bytes([1]) * 64))
        with self.assertRaisesRegex(ValueError, 'baselines disagree'):
            controller_signatures([path1, path2])


if __name__ == '__main__':
    unittest.main()

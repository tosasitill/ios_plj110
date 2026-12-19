#!/usr/bin/env python3
"""D93 address: ordered, same-board private input, no hardware or address logs."""
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

PLJ110 = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(PLJ110 / 'tools'))
import bluetooth_vendor as vendor
import mkadt
from shared import adt


def node(tree, name):
    return next(n for n in tree.children if n.name == name)


def bluetooth():
    tree = mkadt.build(seed=bytes(256), d93=True, bluetooth=True)
    return node(node(adt.parse(adt.serialize(tree))[0], 'arm-io'), 'bluetooth')


class TestAddress(unittest.TestCase):
    def fixture(self, packets, stale=False):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            header = root / 'plj110/kernel/generated/plj110_bt_vendor.inc'
            header.parent.mkdir(parents=True)
            header.write_text(vendor.emit([] if stale else packets))
            for name in vendor.INPUT_NAMES:
                (root / name).touch()
            with patch.object(vendor, 'ROOT', root), patch.object(vendor, 'SOURCE', root), \
                    patch.object(vendor, 'construct', return_value=packets):
                return bluetooth()

    def test_wire_order_and_transport(self):
        address = bytes(range(1, 7))
        device = self.fixture([(1, vendor.h4(0xfc1a, address[::-1]))])
        self.assertEqual(device.prop('local-mac-address'), address)
        self.assertEqual(device.prop('transport-encoding'), mkadt.u32(1))
        self.assertEqual(device.prop('transport-speed'), mkadt.u32(24000000))

    def test_reject_incomplete_or_stale_input(self):
        good = (1, vendor.h4(0xfc1a, bytes(range(6))))
        for packets in ([], [good, good], [(1, vendor.h4(0xfc1a, bytes(6)))],
                        [(1, vendor.h4(0xfc1a, b'\xff' * 6))], [(1, good[1][:-1])]):
            with self.assertRaises(ValueError):
                self.fixture(packets)
        with self.assertRaisesRegex(ValueError, 'differs'):
            self.fixture([good], stale=True)

    def test_disabled_and_legacy_builds_do_not_access_private_inputs(self):
        with patch.object(mkadt, 'd93_local_address', side_effect=AssertionError):
            mkadt.build(seed=bytes(256), d93=True)
            mkadt.build(seed=bytes(256), bluetooth=True)

    @unittest.skipUnless((PLJ110 / 'kernel/generated/plj110_bt_vendor.inc').is_file()
                         and all((vendor.SOURCE / i).is_file() for i in vendor.INPUT_NAMES),
                         'no private MT6653 board inputs')
    def test_current_board(self):
        expected = (vendor.SOURCE / 'btinit.bin').read_bytes()[0x10:0x16]
        self.assertTrue(bluetooth().prop('local-mac-address') == expected,
                        'D93 ADT does not match the board')


if __name__ == '__main__':
    unittest.main()

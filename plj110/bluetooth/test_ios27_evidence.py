#!/usr/bin/env python3
"""Synthetic cases for bounded diagnostics; no hardware, services or real peers."""
from pathlib import Path
import json
import os
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from check_ios27_evidence import report, RECORD_LIMIT, STOCK_UUID
import build_ios27 as packaging


def case(usb, unified=()):
    with tempfile.TemporaryDirectory() as tmp:
        u, d = (Path(tmp) / n for n in ('usb.txt', 'disk.jsonl'))
        u.write_text('\n'.join(usb) + '\n')
        d.write_text(''.join(json.dumps(r) + '\n' for r in unified))
        return report(u, d)


FW = 'PLJ110 BT: complete firmware session chip=6653 baud=24000000 driver-own verified'
CH = 'PLJ110 BT: UART.SK channel ready=1'
RX = 'PLJ110 BT: UART.SK first RX published generation=1 bytes=7'
TX = 'PLJ110 BT EVIDENCE g=1 kind=tx-command code=0c03 status=00'
CC = 'PLJ110 BT EVIDENCE g=1 kind=reset-complete code=0c03 status=00'


class Evidence(unittest.TestCase):
    def test_actual_stock_log_shape_and_wrong_image(self):
        # Real 23:10 capture yields exactly these messages (no private lines).
        p = '/usr/sbin/bluetoothd'
        u = dict(process=p, process_uuid=STOCK_UUID[p], message='BlueTool timed out running boot script!')
        other = dict(u, process_uuid='wrong', message='BlueTool finished running boot script')
        self.assertEqual(case([FW], (u, other))['first_unverified'], 'stock_boot_script')

    def test_drained_before_reset_same_session(self):
        for tx, cc in ((TX, CC.replace('g=1', 'g=2')),
                       (CC, TX), (TX, CC.replace('status=00', 'status=01'))):
            self.assertEqual(case([FW, CH, tx, cc, RX])['first_unverified'],
                             'drained_tx_and_matching_rx')
        self.assertEqual(case([FW, CH, TX, CC])['first_unverified'], 'rx_publication')
        self.assertEqual(case([FW, CH, TX, CC, RX])['first_unverified'], 'supervised_device_acceptance')

    def test_publication_and_reset_must_share_current_channel(self):
        stale = RX.replace('generation=1', 'generation=4')
        for records in ([RX, CH, TX, CC], [CH, TX, CC, stale],
                        [CH, TX, CC, RX.replace('bytes=7', 'bytes=0')],
                        [CH, TX, CC, RX, CH, TX, CC]):
            self.assertEqual(case([FW, *records])['first_unverified'], 'rx_publication')
        for records in ([CH, TX, CH, CC, RX], [CH, TX, CC, RX, CH],
                        [CH, TX, CC, RX, TX],
                        [CH, TX, CC, RX, TX, CC.replace('status=00', 'status=01')],
                        [CH, TX, CC.replace('status=00', 'status=01'), CC, RX],
                        [CH, TX, TX.replace('tx-command', 'command-status').replace(
                            'status=00', 'status=01'), CC, RX]):
            self.assertEqual(case([FW, *records])['first_unverified'], 'drained_tx_and_matching_rx')
        r = case([FW, CH, TX, CC, CC, RX])
        self.assertEqual(r['channel_evidence'][0]['reset_round_trip'], 1)

    def test_stock_vendor_restart_is_not_an_hci_status_guess(self):
        p = '/usr/sbin/bluetoothd'
        def record(message):
            return dict(process=p, process_uuid=STOCK_UUID[p], message=message)
        command = 'BD_VSC_OLYMPIC_SET_DIAG_DEBUG_EVENT_BEHAVIOR'
        why = record('Bluetooth error - restarting { build=release, reason=3602, '
                     f'context="{command}" }}')
        timeout = record(command + ' timedout waiting for controller')
        bcm = record('BCM_4399 supports the following VSCs')
        records = [FW, CH, TX, CC, RX, 'PLJ110 HCI RX len=7 event=0f']
        for wrong in (dict(why, process_uuid='wrong'),
                      record(why['message'].replace(command, 'UNRELATED'))):
            r = case(records, (bcm, wrong))
            self.assertEqual(r['first_unverified'], 'supervised_device_acceptance')
        r = case(records, (bcm, timeout, why))
        self.assertEqual(r['counts']['stock_bcm4399_selection'], 1)
        self.assertEqual(r['counts']['stock_diag_vsc_timeout'], 1)
        self.assertEqual(r['counts']['stock_diag_vsc_restart'], 1)
        self.assertEqual(r['first_unverified'], 'stock_vendor_initialization')
        self.assertNotIn(command, str(r))
        # Optional extra HCI evidence was off on the affected device.
        self.assertEqual(case([FW, CH, RX], (why,))['first_unverified'],
                         'stock_vendor_initialization')

    def test_dynamic_reload_failure_overrides_successful_reset(self):
        r = case([FW, CH, TX, CC, RX,
                  'PLJ110 BT: dynamic FW section 2 failed errno=60 bytes=1978 ready=0'])
        self.assertEqual(r['first_unverified'], 'dynamic_firmware_reload')

    def test_never_claims_bond_or_audio(self):
        records = [FW, CH, TX, CC, RX,
                   'PLJ110 BT EVIDENCE g=1 kind=tx-command code=200c status=00',
                   'PLJ110 BT EVIDENCE g=1 kind=classic-key-event code=0018 status=00',
                   'PLJ110 BT EVIDENCE g=1 kind=rx-data code=0003 status=00',
                   'PLJ110 BT EVIDENCE limit reached']
        r = case(records)
        self.assertEqual(r['channel_evidence'], [
            {'tx_reset': 1, 'reset_round_trip': 1, 'classic-key-event': 1, 'rx-data-sco': 1}
        ])
        self.assertEqual(r['counts']['trace_limit'], 1)
        self.assertEqual(len(r['acceptance_requires_supervised_test']), 4)
        self.assertNotIn('le-report', str(r))

    def test_overlong_and_multiple_boots(self):
        r = case([FW, 'x'*RECORD_LIMIT + TX, FW, CH, CC, RX])
        self.assertEqual(r['first_unverified'], 'firmware_not_established_or_multiple_boots')
        self.assertEqual(r['counts']['oversize_record'], 1)

    def test_review_bundle_fails_closed(self):
        packaging.OUT.mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=packaging.OUT) as tmp:
            with patch.object(packaging, 'OUT', Path(tmp)):
                output = packaging.build()
                packaging.verify_bundle(output)
                (output / 'launchd.plist').write_text('unexpected job')
                with self.assertRaisesRegex(ValueError, 'unexpected'):
                    packaging.verify_bundle(output)
                (output / 'launchd.plist').unlink()
                path = output / 'PLJ110BTAppEvidence.o'
                path.write_bytes(path.read_bytes() + b'test')
                with self.assertRaisesRegex(ValueError, 'mismatch'):
                    packaging.verify_bundle(output)

    def test_route_masks_and_cross_compile(self):
        src = r'''
#include <assert.h>
#include "PLJ110BTAppEvidence.h"
int main(void) {
    assert(plj110_bt_classify_route(0)==PLJ110_BT_APP_ROUTE_EMPTY);
    assert(plj110_bt_classify_route(PLJ110_BT_ROUTE_OTHER_OUT)==PLJ110_BT_APP_ROUTE_OTHER);
    assert(plj110_bt_classify_route(PLJ110_BT_ROUTE_A2DP_OUT|PLJ110_BT_ROUTE_OTHER_IN)==PLJ110_BT_APP_ROUTE_A2DP);
    assert(plj110_bt_classify_route(PLJ110_BT_ROUTE_A2DP_OUT|PLJ110_BT_ROUTE_OTHER_OUT)==PLJ110_BT_APP_ROUTE_LE_OR_MIXED);
    assert(plj110_bt_classify_route(PLJ110_BT_ROUTE_HFP_IN)==PLJ110_BT_APP_ROUTE_LE_OR_MIXED);
    assert(plj110_bt_classify_route(PLJ110_BT_ROUTE_HFP_IN|PLJ110_BT_ROUTE_HFP_OUT)==PLJ110_BT_APP_ROUTE_HFP);
    assert(plj110_bt_classify_route(PLJ110_BT_ROUTE_LE_OUT)==PLJ110_BT_APP_ROUTE_LE_OR_MIXED);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / 'routes.c').write_text(src)
            env = os.environ.copy()
            env.pop('SDKROOT', None)
            cc = ['xcrun', '--sdk', 'macosx', 'clang']
            subprocess.run([*cc, '-Wall', '-Wextra', '-Werror', '-I', HERE,
                            t / 'routes.c', '-o', t / 'routes'], check=True, env=env)
            subprocess.run([t / 'routes'], check=True)
            sdk = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'],
                                          text=True, env=env).strip()
            subprocess.run(['xcrun', '--sdk', 'iphoneos', 'clang', '-target', 'arm64-apple-ios17.0',
                            '-isysroot', sdk, '-fobjc-arc', '-Wall', '-Wextra', '-Werror', '-c',
                            HERE / 'PLJ110BTAppEvidence.m', '-o', t / 'app-evidence.o'], check=True, env=env)


if __name__ == '__main__':
    unittest.main()

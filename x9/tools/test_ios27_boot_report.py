"""Offline boot boundaries and transport evidence; no host/device access."""
import json
import unittest

from ios27_boot_report import read_log


def kinds(record):
    return [e['kind'] for e in record['events']]


class USBReportTest(unittest.TestCase):
    def test_logger_and_exec_do_not_imply_mux(self):
        record, = read_log([
            '[     0.204] X9 USB LOG polling active; batch4096 poll1ms',
            '[     3.249] X9 exec: pid=85 ppid=1 lockdownd',
            '[     8.394] SWEET AKS: lockdownd sel 0 arg0 0 in 0/0 out 0/0 -> 0x0',
            '[   287.412] X9 BOOTLOADER: USB request received (log worker)',
        ])
        self.assertEqual(kinds(record), ['usb_ep0_log_worker', 'lockdownd_exec'])
        self.assertEqual(record['events'][1]['time_s'], 3.249)
        self.assertEqual(record['events'][1]['line'], 2)

    def test_shared_worker_banner_does_not_prove_ethernet(self):
        record, = read_log([
            '[ 0.540] X9 USB: MTU3 USB2 ECM ready, GIC INTID533 polled',
            '[ 0.541] X9 USB MUX: usbmux profile armed (x9_usb=3); no ue0',
        ])
        self.assertEqual(kinds(record), ['usb_mux_armed'])

    def test_ecm_interface_and_link_are_separate(self):
        record, = read_log([
            '[ 0.540] X9 USB: native BSD ue0 attached, static IPv4 err=0; no Apple mux/lockdown emulation',
            '[ 0.541] X9 USB: MTU3 USB2 ECM+private bulk ready, GIC INTID533 polled',
            '[ 1.510] X9 USB: ue0 link up (real configuration/alt/filter)',
            '[ 7.440] X9 USB: ue0 link down (real configuration/alt/filter)',
        ])
        self.assertEqual(kinds(record), ['usb_ecm_attached', 'usb_ecm_link_up', 'usb_ecm_link_down'])
        self.assertEqual(record['events'][0]['static_ipv4_errno'], 0)

    def test_ecm_address_error_is_not_link_up(self):
        record, = read_log([
            '[ 0.540] X9 USB: native BSD ue0 attached, static IPv4 err=49; no Apple mux/lockdown emulation',
        ])
        self.assertEqual(kinds(record), ['usb_ecm_attached'])
        self.assertEqual(record['events'][0]['static_ipv4_errno'], 49)

    def test_transport_only(self):
        record, = read_log([
            '[ 8.322] X9 USB MUX: lockdownd listener reached before USB attach (7438 ms)',
            '[ 8.400] X9 USB MUX: usbmux profile armed (x9_usb=3); private-sentinel',
            '[ 8.607] X9 USB MUX: Apple usbmux profile configured (details); EP0 log retained',
            '[ 8.690] X9 USB MUX: first host mux traffic (20 bytes); engine live',
            '[ 8.692] X9 USB MUX: first loopback service connection (port 62078)',
        ])
        self.assertEqual(kinds(record), ['usb_local_listener_ready', 'usb_mux_armed',
                                         'usb_mux_configured', 'usb_mux_host_traffic',
                                         'usb_mux_lockdown_socket'])
        self.assertNotIn('private-sentinel', json.dumps(record))

    def test_truncated_no_implicit_stages(self):
        record, = read_log([
            '[ 20.300] X9 USB MUX: lockdownd listener wait expired; enabling USB for diagnostics',
            '[ 21.000] X9 USB MUX: first loopback service connection (port 1234)',
            '[ 22.000] X9 exec: pid=81 ppid=1 lockdownd_helper',
            '[ 23.000] other: X9 USB LOG polling active; batch4096 poll1ms',
        ])
        self.assertEqual(kinds(record), ['usb_local_listener_timeout'])

    def test_shim_prefix_starts_new_boot(self):
        for prefix in ('', 'lk50:0:000000003293004c:', 'lk50:0:000000003296004'):
            with self.subTest(prefix=prefix):
                first, second = read_log([
                    '[ 8.690] X9 USB MUX: first host mux traffic (20 bytes); engine live',
                    prefix + '[ 0.000] Darwin Kernel Version 25.5.0:',
                    '[ 0.204] X9 USB LOG polling active; batch4096 poll1ms',
                ])
                self.assertEqual(kinds(first), ['usb_mux_host_traffic'])
                self.assertEqual(second['kernel_line'], 2)
                self.assertEqual(kinds(second), ['usb_ep0_log_worker'])


class CellularReportTest(unittest.TestCase):
    PORT = ('COACHZ baseband: 60 s: 10 QMI services, 1 clients, dropped 0/0; '
            'sahara state 0, 0 executes, 0 requests; board calls 127 (0 unsupported); '
            'data port step 0, 0 endpoints named, 0 activations')
    PBL = ('COACHZ baseband: pbl: user clients 16 methods 0x23 opens 16, in 0 frames 0 bytes, '
           'out 0 frames 0 bytes, dropped 0, queued 0, reads waiting 0')
    START = ('X9 WDS: Start msg 0x0020 SIM1 mux 1 family 6 APN length 8 native-ready 1 session-ready 1')

    def test_r92_control_plane_does_not_imply_bearer(self):
        record, = read_log([
            '[ 21.141] X9 DDS: 020e result 0 target SIM1 same-card-epoch 1 current-known 1 late 0',
            '[ 27.720] X9 WDS: EIF5 SIM1 ccmni1 incremental v6 MTU present 1; coalesced GET refresh',
            '[ 27.724] X9 WDS: MD SIM1 EIF/IFST ccmni1 command 0 (payload private)',
            '[ 80.217] ' + self.PORT, '[ 80.217] ' + self.PBL,
            '[ 80.217] X9 CELL RX: totals accepted 0 descriptor-drop 0 route 4 no-receiver 0 private-sentinel',
        ])
        cell = record['cellular']
        self.assertEqual(cell['last_port'], dict(line=4, step=0, endpoints=0, activations=0))
        self.assertEqual(cell['last_pbl'], dict(line=5, opens=16, in_frames=0, out_frames=0))
        self.assertEqual(cell['last_rx'], dict(line=6, accepted=0, route_drops=4))
        self.assertEqual(cell['wds_start_lines'], 0)
        self.assertNotIn("private-sentinel", json.dumps(record))

    def test_wds_seen_is_not_activation_and_snapshots_are_not_summed(self):
        record, = read_log([
            '[ 0.100] ' + self.PORT, '[ 1.500] ' + self.START,
            '[ 1.700] ' + self.START + ' private-sentinel',
            '[ 2.200] ' + self.PORT.replace('step 0, 0 endpoints', 'step 3, 4 endpoints'),
        ])
        cell = record['cellular']
        self.assertEqual(cell['last_port'], dict(line=4, step=3, endpoints=4, activations=0))
        self.assertEqual(cell['wds_start_lines'], 2)
        self.assertIsNone(cell['last_rx'])
        self.assertNotIn("private-sentinel", json.dumps(record))

    def test_cell_only_tail_does_not_cross_boot_boundary(self):
        for tail in (self.PBL, self.PORT, self.START):
            with self.subTest(tail=tail):
                a, b = read_log(['[ 6.000] ' + tail, '[ 0.000] Darwin Kernel Version 25.5.0:'])
                self.assertNotEqual(a['cellular'], b['cellular'])
                self.assertEqual(b['cellular'], dict(last_port=None, last_pbl=None,
                                                     last_rx=None, wds_start_lines=0))

    def test_truncated_or_quoted_stage_is_not_evidence(self):
        record, = read_log(['[ 5.110] another process: ' + self.START,
                            '[ 5.120] ' + self.PORT[:-4], '[ 5.150] X9 WDS: Start msg 0x0020'])
        self.assertIsNone(record['cellular']['last_port'])
        self.assertEqual(record['cellular']['wds_start_lines'], 0)



class RecoveryCaptureTest(unittest.TestCase):
    BOARD = ('COACHZ baseband: board #23 selector {} scalar-in 1 scalar-out 0/0 struct-in 0 '
             'struct-out 0 -> 0x0 state-input 1 value {} manager 1 baseband 5 power 1 resets {}')
    MEDIA = 'X9 CAMERA BRIDGE: X9 CAMERA MEDIA: '

    def test_first_observed_order_and_release_sampling(self):
        record, = read_log([
            '[ 16.655] COACHZ baseband: sahara finished, image 1 of 1 (id 0x15)',
            '[ 24.503] ' + self.BOARD.format(27, 5, 0),
            '[ 24.506] X9 QMI AT: DMS 0x002e set operating mode 4',
            '[ 25.817] ' + self.BOARD.format(0, 0, 1),
            '[ 25.858] COACHZ baseband: sahara finished, image 1 of 1 (id 0x15)',
            '[ 25.875] X9 BB: DEL_CLIENT port 0x412c',
            '[ 25.910] X9 BB: DEL_CLIENT port 0x412c total 32',
            '[ 29.120] X9 BB: DEL_CLIENT port 0x412d total 64',
            '[ 30.100] X9 BB: 20 s: client releases 123',
            '[ 55.322] COACHZ baseband: handshake 40 s: protocol queries 13319 accepted 1402; power 1 resets 174',
        ])
        counts = record['cellular']['recovery']
        self.assertEqual(counts['sahara_finished'], dict(first=dict(line=1, time_s=16.655), lines=2))
        self.assertEqual([counts[k]['first']['time_s'] for k in ('state_5', 'dms_mode_4', 'board_reset')],
                         [24.503, 24.506, 25.817])
        self.assertEqual(counts['del_client']['lines'], 3)
        self.assertEqual(counts['last_release_total'], dict(line=9, time_s=30.1, value=123))
        self.assertNotIn('0x412c', json.dumps(record))
        self.assertEqual(record['last_handshake']['resets'], 174)
        self.assertEqual(record['last_handshake']['time_s'], 55.322)

    def test_creation_and_release_do_not_imply_graph_or_frame(self):
        first, second = read_log([
            '[ 5.486] ' + self.MEDIA + 'entry27: ISPCaptureDeviceCreate status=0 out=private-sentinel',
            '[ 5.546] ' + self.MEDIA + 'stream reserved: camera=1 (no hardware until graph Start)',
            '[ 5.657] ' + self.MEDIA + 'stream reserved: camera=2 (no hardware until graph Start)',
            '[ 7.664] ' + self.MEDIA + 'stream reservation released: camera=1 (never started, no hardware)',
            '[ 7.664] ' + self.MEDIA + 'stream reservation released: camera=2 (never started, no hardware)',
            '[ 0.000] Darwin Kernel Version 25.5.0:',
            '[ 3.123] ' + self.MEDIA + 'stream begin requested: graph=1 self=private-sentinel',
            '[ 3.125] ' + self.MEDIA + 'stream: physical frames begin (format 3, graph=1)',
            '[ 3.199] ' + self.MEDIA + 'frames of 100x100 from the kernel (the private-sentinel)',
        ])
        self.assertEqual(set(first['camera_capture']),
                         {'create_ok', 'reserved_1', 'reserved_2', 'released_idle_1', 'released_idle_2'})
        self.assertEqual(set(second['camera_capture']), {'graph_requested', 'worker_began', 'kernel_header'})
        self.assertNotIn('private-sentinel', json.dumps([first, second]))

    def test_no_quoted_failed_or_truncated_recovery(self):
        first, second = read_log([
            '[ 8.990] X9 BB: DEL_CLIENT port 0x412c',
            '[ 0.000] Darwin Kernel Version 25.5.0:',
            '[ 1.100] another process: X9 BB: DEL_CLIENT port 0x412c',
            '[ 1.101] X9 BB: DEL_CLIENT port 0x412c total ',
            '[ 1.102] ' + self.BOARD.format(0, 0, 0).replace('-> 0x0', '-> 0xe00002c2'),
            '[ 1.103] ' + self.BOARD.format(27, 3, 0),
            '[ 1.104] another process: ' + self.MEDIA + 'stream begin requested: graph=1',
            '[ 1.105] ' + self.MEDIA + 'entry27: ISPCaptureDeviceCreate status=-1',
        ])
        self.assertNotIn('last_release_total', first['cellular']['recovery'])
        self.assertNotIn('recovery', second['cellular'])
        self.assertNotIn('camera_capture', second)


if __name__ == '__main__':
    unittest.main()

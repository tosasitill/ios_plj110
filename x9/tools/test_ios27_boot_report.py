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


if __name__ == '__main__':
    unittest.main()

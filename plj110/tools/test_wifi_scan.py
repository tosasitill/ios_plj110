"""Host regression for the PLJ110 Apple80211 discovery requests, no radio required.

Use the current macOS CLT, not the historical XNU compiler's sanitizer runtime:
DEVELOPER_DIR=/Library/Developer/CommandLineTools python3 plj110/tools/test_wifi_scan.py
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

DRIVER = Path(__file__).resolve().parents[1] / 'kernel/src/iokit/Kernel/PLJ110WifiNet.inc'


def host_source():
    # Use the driver's actual wire types and switch arms. Only the platform
    # copyout and the station cache are doubles; no kernel headers are required.
    src = DRIVER.read_text()

    def section(start, end):
        p = src.index(start)
        return src[p:src.index(end, p)]

    return r'''
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#ifdef __APPLE__
#include <sys/types.h>
#else
using user_addr_t = uintptr_t;
#endif
static int copy_error;
static void (*during_copy)();
static int copyout(const void *src, user_addr_t dest, size_t n) {
    if (copy_error) return copy_error;
    if (during_copy) during_copy();
    memcpy(reinterpret_cast<void *>(dest), src, n);
    return 0;
}
static void log(const char *, ...) {}
''' + section('struct bss_info {', 'enum { STA_OFF') + section(
        'struct apple80211req {', 'struct assoc_request {') + section(
        'static_assert(sizeof(scan_result)', 'static_assert(sizeof(assoc_request)') + section(
        'static_assert(sizeof(channels_list)', 'static_assert(sizeof(link_event)') + section(
        'struct scan_cursor {', 'uint32_t gLogged[') + section(
        'void fill_channel(', 'int answer_value(') + section('union Out {', 'int apple80211(') + r'''
static bss_info cache[2];
static int sta_bss_count() { return 2; }
static int sta_bss_get(int idx, bss_info *b) {
    if (idx < 0 || idx >= sta_bss_count()) return EIO;
    *b = cache[idx];
    return 0;
}
static int query(int type, void *data, uint32_t length) {
    apple80211req rq = {};
    rq.req_type = type;
    rq.req_data = reinterpret_cast<user_addr_t>(data);
    rq.req_len = length;
    Out out = {};
    switch (type) {
''' + section('    case kScanCacheClear:', '    case kLocale:') + section(
        '  case kSupportedChannels:', '  case kCurrentNetwork:') + r'''
    default: return EOPNOTSUPP;
    }
}
int main() {
    channel zero = {};
    fill_channel(zero, 0);
    assert(zero.version == 1 && zero.channel == 0 && zero.flags == 0);

    channels_list supported = {};
    channels_info info;
    memset(&info, 0xcc, sizeof info);
    assert(query(254, &supported, sizeof supported) == 0);
    assert(query(207, &info, 10016) == 0);
    assert(info.version == 1 && info.count == 20 && info.count == supported.count);
    assert(info.ch_num[0] == 1 && info.ch_num[11] == 36 && info.ch_num[19] == 165);
    for (unsigned i = 0; i < info.count; ++i) {
        assert(info.ch_num[i] == supported.list[i].channel);
        assert(info.ch_bitmap[i] == supported.list[i].flags);
    }
    assert(info.ch_num[20] == 0 && info.ch_bitmap[20] == 0 && info.is_6g[0] == 0);
    assert(info.pad4[sizeof info.pad4 - 1] == 0);
    cache[0].freq_mhz = 2412;
    cache[1].freq_mhz = 5180;
    cache[0].ssid_len = 3;
    memcpy(cache[0].ssid, "one", 3);
    cache[0].ie_len = sizeof cache[0].ie;
    memset(cache[0].ie, 0x55, sizeof cache[0].ie);
    scan_result reply;
    memset(&reply, 0xcc, sizeof reply);
    assert(query(11, &reply, 2280) == 0 && reply.ch.channel == 1);
    assert(reply.ssid_length == 3 && memcmp(reply.ssid, "one", 3) == 0);
    assert(reply.elements_length == 384 && reply.elements[383] == 0x55 && reply.elements[384] == 0);
    assert(reply.tail[sizeof reply.tail - 1] == 0);
    assert(query(390, &reply, 2280) == 0 && reply.ch.channel == 1);
    assert(query(11, &reply, 2280) == 0 && reply.ch.channel == 36);
    assert(query(11, &reply, 2280) == EIO);
    assert(query(390, &reply, 2280) == 0 && reply.ch.channel == 36);
    assert(query(390, &reply, 2280) == EIO);
    assert(query(390, &reply, 2280) == 0 && reply.ch.channel == 1);
    memset(&reply, 0xcc, sizeof reply);
    assert(query(11, &reply, 1164) == 0 && reply.ch.channel == 1);
    assert(reinterpret_cast<const uint8_t *>(&reply)[1164] == 0xcc);
    assert(query(90, nullptr, 0) == 0);
    assert(query(11, &reply, 2280) == 0 && reply.ch.channel == 1);
    assert(query(390, &reply, 2280) == 0 && reply.ch.channel == 1);
    assert(query(207, nullptr, 10016) == EINVAL);

    // A rejected or failed read must not consume the pending network.
    const int kinds[] = {11, 390};
    for (int kind : kinds) {
        assert(query(90, nullptr, 0) == 0);
        assert(query(kind, &reply, 0) == EINVAL);
        assert(query(kind, &reply, 2280) == 0 && reply.ch.channel == 1);
        copy_error = EFAULT;
        assert(query(kind, &reply, 2280) == EFAULT);
        copy_error = 0;
        assert(query(kind, &reply, 2280) == 0 && reply.ch.channel == 36);

        // Simulate completion/reset while the previous copyout is in flight.
        assert(query(90, nullptr, 0) == 0);
        during_copy = [] { assert(query(90, nullptr, 0) == 0); };
        assert(query(kind, &reply, 2280) == EAGAIN);
        during_copy = nullptr;
        assert(query(kind, &reply, 2280) == 0 && reply.ch.channel == 1);
    }
}
'''


@unittest.skipUnless(shutil.which('clang++'), 'requires clang++')
class WifiScanTests(unittest.TestCase):
    def test_discovery(self):
        env = os.environ.copy()
        # XNU builds use a pinned SDK. Select a host sanitizer for this test
        # only, leaving any explicitly selected developer directory intact.
        clt = Path('/Library/Developer/CommandLineTools')
        if (clt / 'usr/bin/clang++').exists():
            env.setdefault('DEVELOPER_DIR', str(clt))
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / 'wifi-scan'
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-x', 'c++', '-', '-o', str(exe)], input=host_source(), text=True,
                           env=env, check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()

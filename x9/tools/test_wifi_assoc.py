"""Compile the actual association ABI parser against a bounded synthetic copyin."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

DRIVER = Path(__file__).resolve().parents[1] / 'kernel/src/iokit/Kernel/PLJ110WifiNet.inc'


def host_source():
    src = DRIVER.read_text()

    def section(start, end):
        i = src.index(start)
        return src[i:src.index(end, i)]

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

static size_t available;
static unsigned copies;
static int fail_copy;
static int copyin(user_addr_t src, void *dst, size_t len) {
    ++copies;
    assert(len <= available);
    if (fail_copy) return fail_copy;
    memcpy(dst, reinterpret_cast<const void *>(src), len);
    return 0;
}
''' + section('struct apple80211req {', 'enum {\n  kSsid') + section(
        'struct assoc_request {', 'struct link_event {') + section(
        'static_assert(sizeof(assoc_request)', 'static_assert(sizeof(channels_list)') + section(
        'int copy_in(', 'void country(') + r'''
static uint8_t wire[657];

static void field(size_t off, uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) wire[off + i] = (v >> (i * 8)) & 255u;
}

static int read(size_t len, assoc_request &result) {
    apple80211req rq{};
    available = len;
    rq.req_len = static_cast<uint32_t>(len);
    rq.req_data = reinterpret_cast<user_addr_t>(wire);
    result = {};
    return read_assoc_request(rq, result);
}

int main() {
    assoc_request out{};
    field(0x10, 3);
    memcpy(wire + 0x14, "abc", 3);
    wire[0x34] = 2;
    field(0x40, 8);
    memcpy(wire + 0x4c, "test-only", 8);
    wire[0xd0] = 20; wire[0xd2] = 48; wire[0xd3] = 18;
    assert(read(656, out) == 0);
    assert(out.ssid_length == 3 && memcmp(out.ssid, "abc", 3) == 0 && out.bssid[0] == 2);
    assert(out.key_length == 8 && memcmp(out.key, "test-only", 8) == 0 && out.key[8] == 0);
    assert(out.rest[0] == 48 && out.rest[1] == 18 && out.rest[20] == 0);

    unsigned before = copies;
    const size_t rejected[] = {0, 591, 593, 655, 657};
    for (size_t n : rejected) {
        assert(read(n, out) == EINVAL);
        assert(copies == before);
    }
    fail_copy = EFAULT;
    assert(read(656, out) == EFAULT && !out.ssid_length);
    fail_copy = 0;

    field(0x10, 33);
    assert(read(656, out) == EINVAL && !out.ssid_length);
    field(0x10, 32); field(0x40, 65);
    assert(read(656, out) == EINVAL && !out.key_length);
    field(0x40, 64);
    assert(read(656, out) == 0 && out.ssid_length == 32 && out.key_length == 64);
    wire[0xd0] = 19;
    assert(read(656, out) == EINVAL);
    wire[0xd0] = 21;
    assert(read(656, out) == EINVAL);
    wire[0xd0] = 20;
    field(0x1d8, 32);
    assert(read(656, out) == EOPNOTSUPP);
    field(0x1d8, 0); field(0x44, 10);
    assert(read(656, out) == EOPNOTSUPP);

    memset(wire, 0, sizeof wire);
    field(0x0c, 2);
    memcpy(wire + 0x10, "xy", 2);
    wire[0x30] = 4;
    assert(read(592, out) == 0 && out.ssid_length == 2 &&
           memcmp(out.ssid, "xy", 2) == 0 && out.bssid[0] == 4);
    field(0x3c, 65);
    assert(read(592, out) == EINVAL);
}
'''


class AssociationAbiTest(unittest.TestCase):
    def test_exact_lengths_and_bounded_fields(self):
        env = os.environ.copy()
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'assoc'
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-x', 'c++', '-', '-o', str(exe)], input=host_source(), text=True,
                           env=env, check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()

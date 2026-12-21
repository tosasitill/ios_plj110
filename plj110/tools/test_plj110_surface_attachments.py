"""Run the two IOSurface metadata selectors from the tracked XNU overlay on the host."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "plj110/kernel/src/iokit/Kernel/arm/PLJ110Surface.cpp"


def selector_code():
    source = SOURCE.read_text()
    defines = [line for line in source.splitlines() if line.startswith("#define PLJ110_SURFACE_")]
    parts = []
    for start in ("static void\nput32(", "static void\nput64(",
                  "static uint64_t\nplj110_surface_output_capacity(",
                  "static IOReturn\nplj110_struct_out(", "static uint8_t *\nplj110_struct_in(",
                  "IOReturn\nIOSurfaceRootUserClient::bulkAttachments("):
        i = source.index(start)
        parts.append(source[i:source.index("\n}", i) + 2])
    i = source.index("case kPLJ110SurfaceLimits:")
    j = source.index("case kPLJ110SurfaceCreate:", i)
    parts.append("static IOReturn limits(IOExternalMethodArguments *args) {\n"
                 "    constexpr unsigned selector = 13;\n"
                 + source[source.index("{", i):j] + "\n}")
    return "\n".join(defines + parts)


STUBS = r"""
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>

using IOReturn = int;
using IOByteCount = size_t;
enum { kIOReturnSuccess, kIOReturnNoSpace, kIOReturnUnderrun,
       kIOReturnBadArgument, kIOReturnNotFound };
struct IOMemoryDescriptor {
    uint8_t *data;
    uint32_t length;
    bool busy = false;
    uint32_t getLength() const { return length; }
    int prepare() { assert(!busy); busy = true; return 0; }
    int complete() { assert(busy); busy = false; return 0; }
    size_t writeBytes(size_t start, const void *p, size_t n) {
        assert(busy && start + n <= length); memcpy(data + start, p, n); return n;
    }
    size_t readBytes(size_t start, void *p, size_t n) {
        assert(busy && start + n <= length); memcpy(p, data + start, n); return n;
    }
};
struct IOExternalMethodArguments {
    uint8_t *structureInput, *structureOutput;
    uint32_t structureInputSize, structureOutputSize, structureOutputDescriptorSize;
    IOMemoryDescriptor *structureInputDescriptor, *structureOutputDescriptor;
};
struct State {
    uint8_t bytes[0x100];
    uint8_t *getBytesNoCopy() { return bytes; }
} state;
struct PLJ110Surface {
    State *state;
    int refs;
    void release() { assert(refs == 1); --refs; }
} surface{&state, 0};
struct IOSurfaceRootUserClient { IOReturn bulkAttachments(IOExternalMethodArguments *); };
static PLJ110Surface *plj110_surface_copy(uint32_t id) {
    if (id != 42) return nullptr;
    ++surface.refs;
    return &surface;
}
static void plj110_surf_log_once(const char *, unsigned) {}
static unsigned allocations;
static void *IOMallocData(size_t n) { ++allocations; return malloc(n); }
static void IOFreeData(void *ptr, size_t) { --allocations; free(ptr); }
static bool plj110_surface_lock;
static void IOLockLock(bool &b) { assert(!b); b = true; }
static void IOLockUnlock(bool &b) { assert(b); b = false; }
"""

TESTS = r"""
static void check_limits(bool modern, bool descriptor) {
    uint8_t out[0x30], want[0x30];
    memset(out, 0xcd, sizeof(out));
    memset(want, 0xcd, sizeof(want));
    uint32_t len = modern ? 0x28 : 0x18;
    memset(want, 0, len);
    put32(want, 0, 63); put32(want, 4, 63);
    put32(want, 8, 262144);
    put32(want, modern ? 0x10 : 0x0c, 16384);
    put32(want, modern ? 0x18 : 0x10, 16384);
    want[modern ? 0x22 : 0x16] = 1;
    IOExternalMethodArguments args{};
    IOMemoryDescriptor output{out, len};
    if (descriptor) args.structureOutputDescriptor = &output;
    else { args.structureOutput = out; args.structureOutputSize = len; }
    assert(limits(&args) == kIOReturnSuccess);
    assert(!output.busy);
    assert((descriptor ? args.structureOutputDescriptorSize : args.structureOutputSize) == len);
    assert(!memcmp(want, out, sizeof(out)));
}

static void check_bulk(bool modern, bool descriptor) {
    const uint8_t ranges[][2] = {
        {0,32}, {32,48}, {48,56}, {56,57}, {57,58}, {58,59}, {59,60},
        {60,61}, {61,62}, {62,63}, {63,64}, {64,88}, {88,92}, {92,100},
        {100,101}, {104,112}, {112,116}, {101,102}, {102,103}, {116,128},
        {128,130}, {130,132}
    };
    const unsigned count = modern ? 22 : 15;
    const uint32_t header = modern ? 0x88 : 0x70, offset = modern ? 0x34 : 0x30;
    const uint32_t cap = modern ? 0x84 : 0x70;
    uint8_t packet[0xa0], want[sizeof(state.bytes)];
    for (unsigned i = 0; i < sizeof(packet); ++i) packet[i] = i + 1;
    IOExternalMethodArguments args{};
    IOMemoryDescriptor input{packet, header + 0x18};
    if (descriptor) args.structureInputDescriptor = &input;
    else { args.structureInput = packet; args.structureInputSize = input.length; }
    IOSurfaceRootUserClient client;
    auto call = [&](uint64_t n, uint64_t mask, uint32_t id, int status) {
        put64(packet, header, n); put64(packet, header + 8, mask); put32(packet, header + 16, id);
        assert(client.bulkAttachments(&args) == status);
        assert(!input.busy && !plj110_surface_lock && !surface.refs && !allocations);
        assert(!memcmp(want, state.bytes, sizeof(want)));
    };
    memset(want, 0xde, sizeof(want));
    memcpy(state.bytes, want, sizeof(want));
    call(cap + 1, ~0ULL, 42, kIOReturnBadArgument);
    call(cap, ~0ULL, 43, kIOReturnNotFound);
    call(cap, ~0ULL << count, 42, kIOReturnSuccess);
    for (unsigned bit = 0; bit < count; ++bit) {
        const unsigned start = ranges[bit][0], end = ranges[bit][1];
        call(end - 1, 1ULL << bit, 42, kIOReturnSuccess);
        memcpy(want + offset + start, packet + start, end - start);
        call(end, 1ULL << bit, 42, kIOReturnSuccess);
    }
}

int main() {
    for (unsigned mode = 0; mode < 4; ++mode) {
        check_limits(mode & 1, mode & 2);
        check_bulk(mode & 1, mode & 2);
    }
}
"""


class SurfaceAttachmentsTests(unittest.TestCase):
    def test_limits_and_bulk(self):
        with tempfile.TemporaryDirectory() as tmp:
            unit = Path(tmp) / "selectors.cpp"
            exe = Path(tmp) / "selectors"
            unit.write_text(STUBS + selector_code() + TESTS)
            subprocess.run([*shlex.split(os.environ.get("CXX", "clang++")),
                            "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            str(unit), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()

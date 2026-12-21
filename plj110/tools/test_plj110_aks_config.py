"""Host test for selector 31 (aks_get_configuration) DER + OOL output.

Extracts plj110_aks_struct_out / der helpers / plj110_aks_configuration
verbatim from PLJ110KeyStore.cpp, stubs only identity-derived uuids, and
checks the DER dict libaks decodes: upstream AppleKeyStoreState 5b99277
full config (etp/epp/mua/cf/bd/gp/cpg; 73 bytes without uuids, 127 with
guuid/uuuid; bd=0 here vs upstream macOS 5), short buffers, and OOL
descriptor prepare/complete + short-write handling.
"""
import subprocess, tempfile, unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "plj110/kernel/src/iokit/Kernel/arm/PLJ110KeyStore.cpp"

def function(s, needle):
    a = s.index(needle); i = s.index("{", a) + 1; d = 1
    while d:
        if s[i] == "{": d += 1
        if s[i] == "}": d -= 1
        i += 1
    return s[a:i]

class AKSConfigTests(unittest.TestCase):
    def test_config_der_and_ool_output(self):
        s = SOURCE.read_text()
        helpers = "\n".join(function(s, x) for x in [
            "static IOReturn\nplj110_aks_struct_out(",
            "static uint32_t\nplj110_aks_der_pair(",
            "static uint32_t\nplj110_aks_der_pair_u32(",
            "static uint32_t\nplj110_aks_der_pair_octet(",
            "static IOReturn\nplj110_aks_configuration(",
        ])
        prefix = r'''
#include <cstdint>
#include <cstring>
#include <cassert>
#include <map>
#include <string>
using IOReturn = int;
using IOByteCount = unsigned long;
#define kIOReturnNoSpace -1
#define kIOReturnSuccess 0
#define kIOReturnUnderrun -2
#define kIOReturnVMError -3
struct IOMemoryDescriptor {
    unsigned len; uint8_t *out;
    int wire = 0; unsigned prepares = 0, completes = 0;
    IOReturn prepareResult = 0; unsigned maxWrite = 4096;
    unsigned getLength() { return len; }
    IOReturn prepare() { if (prepareResult) return prepareResult; ++wire; ++prepares; return 0; }
    IOReturn complete() { assert(wire > 0); --wire; ++completes; return 0; }
    IOByteCount writeBytes(unsigned off, const void *p, unsigned n) {
        assert(wire > 0);
        unsigned take = n < maxWrite ? n : maxWrite;
        assert(off + take <= len); memcpy(out + off, p, take); return take;
    }
};
struct IOExternalMethodArguments {
    const uint64_t *scalarInput; uint32_t scalarInputCount;
    uint64_t *scalarOutput; uint32_t scalarOutputCount;
    IOMemoryDescriptor *structureOutputDescriptor; uint32_t structureOutputDescriptorSize;
    void *structureOutput; uint32_t structureOutputSize;
};
static bool g_have_uuids = false;
static bool plj110_aks_config_uuids(uint8_t guuid[16], uint8_t uuuid[16]) {
    if (!g_have_uuids) return false;
    for (int i = 0; i < 16; ++i) { guuid[i] = 0xa0 + i; uuuid[i] = 0xb0 + i; }
    return true;
}
static bool decode(const uint8_t *p, size_t n,
                   std::map<std::string, int64_t> &ints,
                   std::map<std::string, std::string> &octs) {
    size_t i = 0;
    auto len = [&](size_t &l) {
        if (i >= n) return false;
        uint8_t b = p[i++];
        if (b < 0x80) { l = b; return true; }
        if (b != 0x81 || i >= n) return false;
        l = p[i++]; return true;
    };
    if (n < 2 || p[i++] != 0x31) return false;
    size_t total; if (!len(total) || i + total != n) return false;
    size_t endAll = i + total;
    while (i < endAll) {
        if (p[i++] != 0x30) return false;
        size_t body; if (!len(body)) return false;
        size_t end = i + body;
        if (end > endAll || p[i++] != 0x0c) return false;
        size_t kl; if (!len(kl) || i + kl > end) return false;
        std::string key((const char *)p + i, kl); i += kl;
        uint8_t tag = p[i++];
        size_t vl; if (!len(vl) || i + vl != end) return false;
        if (tag == 0x02) {
            int64_t v = (int8_t)p[i];
            for (size_t k = 1; k < vl; ++k) v = (v << 8) | p[i + k];
            ints[key] = v;
        } else if (tag == 0x04) {
            octs[key] = std::string((const char *)p + i, vl);
        } else return false;
        i = end;
    }
    return true;
}
'''
        main = r'''
int main() {
    uint8_t output[256] = {};
    uint64_t bag = (uint64_t)-3;
    IOExternalMethodArguments a{&bag, 1, nullptr, 0, nullptr, 0, output, sizeof(output)};
    assert(plj110_aks_configuration(&a) == 0);
    assert(a.structureOutputSize == 73);
    std::map<std::string, int64_t> ints;
    std::map<std::string, std::string> octs;
    assert(decode(output, a.structureOutputSize, ints, octs));
    assert(ints.size() == 7 && octs.empty());
    assert(ints["etp"] == 172800 && ints["epp"] == 604800 && ints["mua"] == 10 &&
           ints["cf"] == 1 && ints["bd"] == 0 && ints["gp"] == 0 && ints["cpg"] == 0);
    a.structureOutputSize = 3;
    assert(plj110_aks_configuration(&a) == kIOReturnNoSpace);
    g_have_uuids = true;
    a.structureOutputSize = sizeof(output);
    assert(plj110_aks_configuration(&a) == 0);
    assert(a.structureOutputSize == 127);
    ints.clear(); octs.clear();
    assert(decode(output, a.structureOutputSize, ints, octs));
    assert(ints.size() == 7 && octs.size() == 2);
    assert(octs["guuid"].size() == 16 && (uint8_t)octs["guuid"][0] == 0xa0);
    assert(octs["uuuid"].size() == 16 && (uint8_t)octs["uuuid"][0] == 0xb0);
    IOMemoryDescriptor d{sizeof(output), output};
    a.structureOutputDescriptor = &d;
    assert(plj110_aks_configuration(&a) == 0);
    assert(a.structureOutputDescriptorSize == 127);
    assert(d.prepares == 1 && d.completes == 1 && d.wire == 0);
    IOMemoryDescriptor tiny{10, output};
    a.structureOutputDescriptor = &tiny;
    assert(plj110_aks_configuration(&a) == kIOReturnNoSpace);
    assert(tiny.prepares == 0 && tiny.completes == 0 && tiny.wire == 0);
    IOMemoryDescriptor pf{sizeof(output), output};
    pf.prepareResult = kIOReturnVMError;
    a.structureOutputDescriptor = &pf;
    assert(plj110_aks_configuration(&a) == kIOReturnVMError);
    assert(pf.prepares == 0 && pf.completes == 0 && pf.wire == 0);
    IOMemoryDescriptor sw{sizeof(output), output};
    sw.maxWrite = 16;
    a.structureOutputDescriptor = &sw;
    assert(plj110_aks_configuration(&a) == kIOReturnUnderrun);
    assert(sw.prepares == 1 && sw.completes == 1 && sw.wire == 0);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as td:
            p = Path(td)
            (p / "aks.cpp").write_text(prefix + helpers + main)
            clang = "/opt/homebrew/opt/llvm/bin/clang++"
            if not Path(clang).exists():
                clang = "clang++"
            cmd = [clang, "-std=c++17", "-fsanitize=address,undefined"]
            # CLT MacOSX27.x SDK tapi breaks host linking in non-login
            # shells (unknown architecture); pin the 26.5 SDK when present.
            sdk = "/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk"
            if Path(sdk).exists():
                cmd += ["-isysroot", sdk]
            cmd += [str(p / "aks.cpp"), "-o", str(p / "aks")]
            subprocess.run(cmd, check=True)
            subprocess.run([str(p / "aks")], check=True)

if __name__ == "__main__":
    unittest.main()

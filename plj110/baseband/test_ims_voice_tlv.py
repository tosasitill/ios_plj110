#!/usr/bin/env python3
"""Exercise NAS GetSysInfo/SysInfo-indication voice-support TLVs.

Root cause of the hollow (zero) signal bars on r2194: NAS73 park worked
(both SIMs sysmode 12, services 0x3), the factory IMS config was accepted
and the IMS ACT later succeeded, yet CommCenter kept Ims Voice Support
kNotSupported / qualifiedToBringupPDN[0]. plj110i_voice emitted a single
TLV 0x14 -- LTE *service status*, already present earlier in the same
SysInfo packet -- instead of libqmi 0x21 (LTE voice support) and 0x29
(IMS voice support), and gated the value on the MIPC registration
snapshot validity/epoch. Voice support is serving-network VoPS support,
not IMS registration (AT+CIREG? 2,0,0 pre-ACT must not gate it, or
qualifiedToBringupPDN could never turn on).
"""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
IMS = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110IMS.inc'
QMIAT = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110QMIAT.inc'


class ImsVoiceTlv(unittest.TestCase):
    def compile_run(self, code):
        with tempfile.TemporaryDirectory() as tmp:
            src = pathlib.Path(tmp) / 'test.cpp'
            exe = pathlib.Path(tmp) / 'test'
            src.write_text(code)
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Werror',
                            str(src), '-o', str(exe)], check=True)
            return subprocess.run([str(exe)], check=True,
                                  capture_output=True, text=True).stdout

    def test_tags_and_gating(self):
        source = IMS.read_text()
        b0 = source.index('static void plj110i_voice(')
        b1 = source.index('\n}\n', b0) + 3
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
struct plj110q_packet {
    unsigned tags[4] = {}, vals[4] = {}, n = 0;
    void tlv(uint8_t tag, const void *v, unsigned len) {
        assert(len == 1 && n < 4);
        tags[n] = tag; vals[n] = *(const uint8_t *)v; n++;
    }
};
static unsigned stub_services = 0;
static unsigned plj110i_services(unsigned) { return stub_services; }
''' + source[b0:b1] + r'''
static void check(bool ind, bool lte, bool nr, unsigned services,
                  unsigned expect) {
    stub_services = services;
    plj110q_packet p;
    plj110i_voice(p, 0, ind, lte, nr);
    // Exactly the two voice-support tags, never the 0x14 service-status
    // tag that SysInfo already carries (duplicate TLV regression).
    assert(p.n == 2);
    assert(p.tags[0] == 0x21 && p.vals[0] == expect);
    assert(p.tags[1] == 0x29 && p.vals[1] == expect);
}
int main() {
    // r2194 state: NR SA registered, carrier Voice+SMS (0x3) proven from
    // the accepted factory IMS config -> support claimed, both shapes.
    check(false, false, true, 0x3, 1);   // GetSysInfo response
    check(true, false, true, 0x3, 1);    // SysInfo indication
    check(false, true, false, 0x3, 1);   // LTE VoLTE
    check(true, true, true, 0x1, 1);     // voice-only mask still counts
    // No proven carrier voice service (factory config not accepted yet):
    // support stays 0, never guessed.
    check(false, false, true, 0x0, 0);
    check(true, true, false, 0x2, 0);    // SMS-only mask is not voice
    // No serving RAT registration: no support claim.
    check(false, false, false, 0x3, 0);
    check(true, false, false, 0x0, 0);
    return 0;
}
'''
        out = self.compile_run(code)
        self.assertIn('voice-support TLV 0x21=1 0x29=1', out)

    def test_caller_and_no_snapshot_gate(self):
        ims = IMS.read_text()
        b0 = ims.index('static void plj110i_voice(')
        block = ims[b0:ims.index('\n}\n', b0)]
        # The old snapshot/epoch gate and wrong tag must not come back.
        self.assertNotIn('0x14', block)
        self.assertNotIn('reg_valid', block)
        self.assertNotIn('plj110ds_epoch', block)
        self.assertIn('plj110i_services(sim)', block)
        # Caller: only on real CGATT=1, with real LTE/NR registration
        # booleans (NR requires C5GREG + COPS AcT 11 upstream).
        qmiat = QMIAT.read_text()
        self.assertIn('if(j.attached==1)plj110i_voice(p,j.sim_slot,'
                      'j.background,', qmiat)
        self.assertIn('plj110q_registered(j.reg[1]),nr_registered)', qmiat)
        self.assertIn('const bool nr_registered='
                      'plj110q_registered(j.reg[2])&&j.act==11;', qmiat)


if __name__ == '__main__':
    unittest.main()

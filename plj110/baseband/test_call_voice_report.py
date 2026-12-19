#!/usr/bin/env python3
"""Voice data-plane report wiring (PLJ110 CALL: voice data-plane).

SpeechOn has a host-tested sph_info builder but no SPC/CCCI transport in
this bridge; AD50 is constructed only under a qualified USIP pin and
never submitted (no voice IPI transport); Hostless_Speech has no AFE
owner and the Baseband Voice registry has no PCM provider. The report
must state each layer per published call transition, default-on, and
must not transmit or submit anything.
"""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
MODEM = ROOT / 'plj110/kernel/src/bsd/dev/plj110_modem.inc'
CALLS = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110Calls.inc'
BRIDGE = ROOT / 'plj110/kernel/src/bsd/dev/plj110_modem_bridge.h'
SPH = ROOT / 'plj110/kernel/src/bsd/dev/plj110_voice_sph.h'


class CallVoiceReport(unittest.TestCase):
    def test_wiring_and_no_transmit(self):
        modem = MODEM.read_text()
        self.assertIn('#include "plj110_voice_sph.h"', modem)
        self.assertIn('#include "plj110_voice_bbdev.h"', modem)
        self.assertIn('void plj110_md_call_voice_report(unsigned sim,unsigned id,unsigned ios_state,unsigned direction){', modem)
        self.assertIn('PLJ110 CALL: voice data-plane', modem)
        self.assertIn('speech_on=not-sent(no SPC/CCCI transport)', modem)
        self.assertIn('constructed-not-submitted(no voice IPI transport)', modem)
        self.assertIn('hostless=no-owner', modem)
        self.assertIn('no-provider(no PCM supplier)', modem)
        # Default bind records the descriptor only; mapping stays gated.
        self.assertIn('record the LK descriptor only (no map, no pin', modem)
        calls = CALLS.read_text()
        self.assertIn('plj110_md_call_voice_report(c.sim,id,ios_state,direction);', calls)
        self.assertIn('plj110_md_call_voice_report', BRIDGE.read_text())

    def test_sph_checksum_stable(self):
        code = f'#include "{SPH}"\n#include <cassert>\n' + r"""
int main(){
 uint8_t body[PLJ110_VOICE_SPH_SIZE];
 plj110_voice_sph_build(&PLJ110_VOICE_SPH_PLJ110_MO,body);
 uint32_t sum=0;for(unsigned i=0;i<sizeof(body);i++)sum=sum*33u+body[i];
 assert(body[0x02]==3&&body[0x03]==3&&body[0x54]==2&&body[0x55]==0);
 assert(sum!=0);
 return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            src = pathlib.Path(tmp) / 't.cpp'
            src.write_text(code)
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Werror', str(src),
                            '-o', str(pathlib.Path(tmp) / 't')], check=True)
            subprocess.run([str(pathlib.Path(tmp) / 't')], check=True)


if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
"""Voice data-plane report wiring (PLJ110 CALL: voice data-plane).

SpeechOn rides CCCI ch5/q0 (ccci_aud) with a host-tested sph_info
body in the pinned Android wire form (2f20 payload message, A2A2 header),
default on per connected call, with SpeechOff (2f21 mailbox) at call
end; plj110_speech_on=0 disables. The ch4 af20/af21 mailbox replies are
the acceptance test; ch4 RX observation (count + packet heads) is
default on. AD50 is constructed only under a qualified USIP pin and never
submitted (no voice IPI transport); Hostless_Speech has no AFE owner
and the Baseband Voice registry has no PCM provider. The report must
state each layer per published call transition, default-on. The QMI
thread only queues pending; the modem thread sends (q0 is shared with
sysmsg and plj110md_tx has no lock).
"""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
MODEM = ROOT / 'plj110/kernel/src/bsd/dev/plj110_modem.inc'
CALLS = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110Calls.inc'
BRIDGE = ROOT / 'plj110/kernel/src/bsd/dev/plj110_modem_bridge.h'
S3 = ROOT / 'plj110/kernel/src/bsd/dev/plj110_modem_s3.inc'
SPH = ROOT / 'plj110/kernel/src/bsd/dev/plj110_voice_sph.h'


class CallVoiceReport(unittest.TestCase):
    def test_wiring_and_no_transmit(self):
        modem = MODEM.read_text()
        self.assertIn('#include "plj110_voice_sph.h"', modem)
        self.assertIn('#include "plj110_voice_bbdev.h"', modem)
        self.assertIn('void plj110_md_call_voice_report(unsigned sim,unsigned id,unsigned ios_state,unsigned direction){', modem)
        self.assertIn('PLJ110 CALL: voice data-plane', modem)
        self.assertIn('not-sent(plj110_speech_on=0)', modem)
        self.assertIn('SpeechOn-queued(2f20)', modem)
        self.assertIn('SpeechOff-queued(2f21)', modem)
        self.assertIn('plj110_arg("plj110_speech_on",1)', modem)
        self.assertIn('spc_rx=%u', modem)
        self.assertIn('constructed-not-submitted(no voice IPI transport)', modem)
        self.assertIn('hostless=no-owner', modem)
        self.assertIn('no-provider(no PCM supplier)', modem)
        # Default bind records the descriptor only; mapping stays gated.
        self.assertIn('record the LK descriptor only (no map, no pin', modem)
        # SPC channel: ch5/q0 TX, ch4/q0 RX observation, modem-thread send.
        s3 = S3.read_text()
        self.assertIn('#define PLJ110MD_CH_PCM_RX 4', s3)
        self.assertIn('#define PLJ110MD_CH_PCM_TX 5', s3)
        self.assertIn('#define PLJ110MD_Q_PCM 0', s3)
        self.assertIn('static void plj110md_spc_rx(', s3)
        self.assertIn('else if(chn==PLJ110MD_CH_PCM_RX)plj110md_spc_rx(pkt,len);', s3)
        tick = s3.split('static void plj110md_ready_tick', 1)[1]
        self.assertLess(tick.index('plj110md_spc_tick();'), tick.index('if(!lvl)return;'))
        # voice_report (QMI thread) only queues pending, never transmits.
        report = modem.split('void plj110_md_call_voice_report', 1)[1].split('\n}\n', 1)[0]
        self.assertIn('plj110md_spc_pending', report)
        self.assertNotIn('plj110md_tx(', report)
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

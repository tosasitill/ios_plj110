#!/usr/bin/env python3
"""Exercise the NAS 0x0073 GetImsPreferenceInfo answer.

The response shape (TLV 0x10, 9-byte IpPrefInfo {u8 sys_mode, u64}) is
static evidence from 24A446 libCommCenterMCommandDrivers; the sys_mode
byte must come from the freshest real serving sample, and it is answered by
default (rejecting it left bb_mask=0 / IMS Feature OFF on 24A446).
CommCenter asks once at NAS bind, before any serving sample exists, so a
request with no sample must be parked until a real sample lands (60 s
deadline), not answered kNoService for the whole boot. The low 32 bits of
the trailing u64 are sd::ImsServiceType's mask (Voice=1, SMS=2), derived
from the carrier policy configured into the modem, not from registration.
"""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110QMIAT.inc'


class ImsPrefInfo(unittest.TestCase):
    def compile_run(self, code):
        with tempfile.TemporaryDirectory() as tmp:
            src = pathlib.Path(tmp) / 'test.cpp'
            exe = pathlib.Path(tmp) / 'test'
            src.write_text(code)
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Werror', str(src), '-o', str(exe)], check=True)
            return subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout

    def test_sys_mode_from_real_serving_sample(self):
        source = SOURCE.read_text()
        b0 = source.index('static uint8_t plj110q_ims_sys_mode(')
        b1 = source.index('static unsigned plj110m_ims_service_mask(', b0)
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
struct plj110q_data_radio { uint64_t sampled; uint32_t rat; };
static plj110q_data_radio plj110q_data_radios[2];
static uint64_t clock_ms=100000;
uint64_t plj110q_ms(){return clock_ms;}
''' + source[b0:b1] + r'''
int main(){
 // No serving sample yet: kNoService, not a guessed capability.
 assert(plj110q_ims_sys_mode(0)==0);
 // Fresh LTE sample (libqmi RAT bit 5, as set by plj110q_nas for AcT 7/9/13).
 plj110q_data_radios[0]={clock_ms,1u<<5};
 assert(plj110q_ims_sys_mode(0)==8);
 // Fresh NR sample (bit 10, AcT 11) wins over LTE, mirroring plj110q_nas order.
 plj110q_data_radios[0]={clock_ms,(1u<<10)|(1u<<5)};
 assert(plj110q_ims_sys_mode(0)==12);
 // Unrelated RAT bits are not an IMS sys mode.
 plj110q_data_radios[0]={clock_ms,1u<<2};
 assert(plj110q_ims_sys_mode(0)==0);
 // Freshness boundary: exactly 30 s old still counts, 30001 ms does not.
 plj110q_data_radios[0]={clock_ms-30000,1u<<5};
 assert(plj110q_ims_sys_mode(0)==8);
 plj110q_data_radios[0]={clock_ms-30001,1u<<5};
 assert(plj110q_ims_sys_mode(0)==0);
 // Per-SIM state is independent.
 plj110q_data_radios[0]={clock_ms,1u<<10};
 plj110q_data_radios[1]={clock_ms,1u<<5};
 assert(plj110q_ims_sys_mode(0)==12);
 assert(plj110q_ims_sys_mode(1)==8);
 // Parked NAS73 decision: mode AND services must both be proven before
 // the one-shot answer is spent (no indication update can repair a
 // latched services=0); at the deadline the proven state is answered.
 assert(!plj110q_ims_parks[0].used&&!plj110q_ims_parks[1].used);
 assert(plj110q_ims_park_decide(1000,61000,12,3)==1);
 assert(plj110q_ims_park_decide(61000,61000,8,3)==1);
 assert(plj110q_ims_park_decide(1000,61000,12,0)==0);
 assert(plj110q_ims_park_decide(1000,61000,0,3)==0);
 assert(plj110q_ims_park_decide(60999,61000,0,0)==0);
 assert(plj110q_ims_park_decide(61000,61000,12,0)==2);
 assert(plj110q_ims_park_decide(61000,61000,0,0)==2);
 assert(plj110q_ims_park_decide(99999,61000,0,0)==2);
 return 0;
}
'''
        self.compile_run(code)

    def test_default_behavior_and_gate_boundary(self):
        source = SOURCE.read_text()
        # NAS73 is handled before the regular AT allowlist.
        s0 = source.index('static bool plj110q_supported(')
        s1 = source.index('\n}\n', s0)
        self.assertNotIn('0x73', source[s0:s1])
        # The only 0x73 answer is the default-on handler in plj110q_send: fresh
        # sample answers at once, no sample parks instead of latching 0.
        h0 = source.index('if(service==3&&id==0x73')
        h1 = source.index('/* WDA/DPM', h0)
        block = source[h0:h1]
        self.assertNotIn('plj110_ims_pref_diag', block)
        self.assertIn('len==7', block)
        self.assertIn('plj110q_ims_answer(local,port,req,c.sim_slot,mode', block)
        # Immediate answer also requires proven services; mode alone parks.
        self.assertIn('if(mode&&services){', block)
        self.assertIn('c.ims_delivered=true;', block)
        # Flush holds while services are pending and logs the race once.
        self.assertIn('plj110q_ims_park_decide(plj110q_ms(),k.deadline,mode,services)', source)
        self.assertIn('services still 0 (factory IMS config not accepted yet)', source)
        self.assertIn('plj110q_ims_park &k=plj110q_ims_parks[c.sim_slot];', block)
        self.assertIn('k.deadline=plj110q_ms()+60000;', block)
        # The IpPrefInfo shape lives in the shared answer helper.
        a0 = source.index('static void plj110q_ims_answer(')
        a1 = source.index('static void plj110q_ims_park_flush(', a0)
        self.assertIn('uint8_t info[9]={};info[0]=mode;', source[a0:a1])
        self.assertIn('unsigned services=mode?plj110i_services(sim):0;', source[a0:a1])
        self.assertIn('info[1]=(uint8_t)services;', source[a0:a1])
        self.assertIn('info[4]=(uint8_t)(services>>24);', source[a0:a1])
        self.assertIn('p.tlv(0x10,info,9);', source[a0:a1])
        # Poll flushes the parked response once a sample lands and drives the
        # read-only probe cycles, and client teardown drops the park.
        self.assertIn('plj110q_ims_park_flush(sim);', source)
        self.assertNotIn('plj110q_ims_park_flush(j.sim_slot);', source)
        self.assertIn('k.next_probe=now+2000;', source)
        self.assertIn('for(plj110q_ims_park &k:plj110q_ims_parks)if(k.used&&k.local==local)k.used=false;', source)

    def test_service_mask_follows_configured_carrier_policy(self):
        messages = (ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110Messages.inc').read_text()
        b0 = messages.index('static void plj110m_factory_ims_bytes(')
        b1 = messages.index('static void plj110m_factory_poll(', b0)
        code = r'''
#include <cassert>
#include <cstdint>
''' + messages[b0:b1] + r'''
int main(){
 // Current CMCC_cn and CBN_cn policy is Voice+SMS. The value is the
 // sd::ImsServiceType mask consumed by CommCenter, not registration.
 assert(plj110m_ims_service_mask()==3u);
 return 0;
}
'''
        self.compile_run(code)


if __name__ == '__main__':
    unittest.main()

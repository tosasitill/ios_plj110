#!/usr/bin/env python3
"""NAS 0x0033 TLV 0x33=2 (WithVoLTE) acknowledgement gate.

CommCenter sends NAS33/TLV33=2 once per SIM at NAS bind; it was
rejected UNSUPPORTED(94) every boot by a dead stub. The modem already
carries the same policy from the factory 0a00 replay (byte0 =
VoLTE|VoNR, accepted before CommCenter asks), so the exact observed
shape is ACKed only while that accepted config proves voice service.
All other NAS33 variants and NAS010b keep the native reject.
"""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110IMS.inc'
QMIAT = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110QMIAT.inc'


class ImsNas33(unittest.TestCase):
    def test_ack_only_proven_withvolte_shape(self):
        source = SOURCE.read_text()
        b0 = source.index('static bool plj110i_request(')
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#define CBQ_PORT_BASE 0x4000u
#define PLJ110BB_PORT_BASE 0x4100u
struct plj110q_view {const uint8_t *p;unsigned n;};
static uint16_t plj110q_u16(const uint8_t *p){return p[0]|(p[1]<<8);}
static plj110q_view plj110q_tlv(const uint8_t *p,unsigned n,uint8_t tag){
 for(unsigned i=7;i+3<=n;){unsigned k=plj110q_u16(p+i+1);
  if(k>n-i-3)break; if(p[i]==tag)return {p+i+3,k}; i+=3+k;}
 return {nullptr,0};
}
static unsigned sent_local,sent_port,sent_err,sent_n;
struct plj110q_packet {
 plj110q_packet(const uint8_t *,uint16_t error=0){sent_err=error;}
 void send(uint32_t local,uint32_t port){sent_local=local;sent_port=port;sent_n++;}
};
struct plj110q_client {uint8_t sim_slot;};
static plj110q_client plj110q_clients[4];
static bool factory_on=true;
static bool plj110m_factory_enabled(){return factory_on;}
struct plj110m_sim {unsigned fx_stage;};
static plj110m_sim plj110m_sims[2];
static unsigned services_mask=3;
static unsigned plj110i_services(unsigned){return services_mask;}
''' + source[b0:] + r'''
int main(){
 // Observed wire shape: flags/txn/msg 0x0033/tlvlen, TLV 0x33/1=2.
 uint8_t req[11]={0,2,0,0x33,0,4,0,0x33,1,0,2};
 plj110q_clients[1].sim_slot=1;
 plj110m_sims[1].fx_stage=4;
 assert(plj110i_request(1,req,sizeof(req)));
 assert(sent_n==1&&sent_err==0&&sent_local==CBQ_PORT_BASE+1&&
        sent_port==PLJ110BB_PORT_BASE+3);
 // Factory config not yet accepted: no ACK on spec.
 plj110m_sims[1].fx_stage=3;
 assert(!plj110i_request(1,req,sizeof(req))&&sent_n==1);
 plj110m_sims[1].fx_stage=6;
 // Factory replay disabled, or no voice service proven: no ACK.
 factory_on=false;
 assert(!plj110i_request(1,req,sizeof(req))&&sent_n==1);
 factory_on=true;services_mask=2;
 assert(!plj110i_request(1,req,sizeof(req))&&sent_n==1);
 services_mask=3;
 // Other preference values and shapes keep the native reject.
 req[10]=1;assert(!plj110i_request(1,req,sizeof(req)));
 req[10]=0;assert(!plj110i_request(1,req,sizeof(req)));
 req[10]=2;req[7]=0x32;assert(!plj110i_request(1,req,sizeof(req)));
 req[7]=0x33;req[3]=0x0b;req[4]=0x01;
 assert(!plj110i_request(1,req,sizeof(req)));
 assert(sent_n==1);
 return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = pathlib.Path(tmp) / 'test.cpp'
            exe = pathlib.Path(tmp) / 'test'
            src.write_text(code)
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Werror',
                            str(src), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_dispatch_and_no_modem_write(self):
        qmiat = QMIAT.read_text()
        self.assertIn('if(service==3&&plj110i_request(slot,req,len))return;',
                      qmiat)
        source = SOURCE.read_text()
        b0 = source.index('static bool plj110i_request(')
        block = source[b0:]
        self.assertIn('fx_stage<4', block)
        self.assertNotIn('submit', block)
        self.assertNotIn('0x10b', block.split('*/')[0].split('NAS010b')[0])


if __name__ == '__main__':
    unittest.main()

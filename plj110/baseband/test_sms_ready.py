#!/usr/bin/env python3
"""WMS 0x5c ready query parking + 0x5d ready IND resend (PLJ110Messages.inc).

CommCenter asks 0x5c once before the real host-ready CNF and latches the
0 for the boot. While init is in progress the query must park per client
slot, answer 0x11=1 on ready+online, 0 at the 10 s deadline, and die
with its client (plj110m_del). The 0x5d IND carries the value under TLV
0x01/0x10/0x11 and repeats every 15 s while ready.
"""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110Messages.inc'


class SmsReady(unittest.TestCase):
    def compile_run(self, code):
        with tempfile.TemporaryDirectory() as tmp:
            src = pathlib.Path(tmp) / 'test.cpp'
            exe = pathlib.Path(tmp) / 'test'
            src.write_text(code)
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Werror', str(src), '-o', str(exe)], check=True)
            return subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout

    def test_park_and_ind(self):
        source = SOURCE.read_text()
        b0 = source.index('/* WMS 0x5c GetReadyStatus')
        b1 = source.index('static void plj110m_md_ready(', b0)
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>
enum { CBQ_MAX_CLIENTS=8, CBQ_PORT_BASE=100, PLJ110BB_PORT_BASE=200 };
enum { PLJ110M_CFG_IND=0, PLJ110M_READY_QUERY, PLJ110M_WAIT_READY, PLJ110M_HOST_READY, PLJ110M_FACTORY_CFG, PLJ110M_INIT_DONE };
struct plj110m_client { bool ready_ind=false; };
plj110m_client plj110m_clients[CBQ_MAX_CLIENTS];
struct plj110q_client { unsigned sim_slot=0; uint64_t generation=1; };
plj110q_client plj110q_clients[CBQ_MAX_CLIENTS];
struct plj110m_sim { bool ready=false, init_hold=false; unsigned init=0; uint64_t ready_ind_next=0; };
plj110m_sim plj110m_sims[2];
bool plj110m_init_hold=false, plj110w_control_ready=true, msg_online=true;
uint64_t clock_ms=1000;
uint64_t plj110q_ms(){return clock_ms;}
bool plj110_md_mipc_message_online(){return msg_online;}
unsigned plj110_md_sim_count(){return 2;}
unsigned plj110q_u16(const uint8_t *p){return p[0]|(p[1]<<8);}
bool plj110m_live(unsigned slot,uint64_t generation){
 return slot<CBQ_MAX_CLIENTS&&plj110q_clients[slot].generation==generation;}
struct Send { unsigned local=0,port=0,id=0,txn=0,nt=0; bool ind=false;
 struct Tlv { unsigned tag=0,v=0,n=0; } tlvs[8]; };
Send sends[64]; unsigned nsends=0;
struct plj110q_packet {
 uint8_t req[7]; Send::Tlv tlvs[8]; unsigned nt=0;
 plj110q_packet(const uint8_t *r){memcpy(req,r,7);}
 void tlv(unsigned tag,const void *v,unsigned n){const uint8_t *b=(const uint8_t*)v;
  unsigned val=0; for(unsigned i=0;i<n;i++)val|=b[i]<<(8*i);
  tlvs[nt++]={tag,val,n};}
 void send(unsigned local,unsigned port,bool ind=false,unsigned id=0){
  Send &s=sends[nsends++]; s.local=local; s.port=port; s.ind=ind; s.id=id;
  s.txn=plj110q_u16(req+1); s.nt=nt; memcpy(s.tlvs,tlvs,sizeof(tlvs));}
};
static void plj110m_number(plj110q_packet &p,uint8_t tag,uint32_t value,unsigned bytes=4){
 uint8_t v[4]={(uint8_t)value,(uint8_t)(value>>8),(uint8_t)(value>>16),(uint8_t)(value>>24)};
 p.tlv(tag,v,bytes);
}
''' + source[b0:b1] + r'''
static unsigned tlv_v(const Send &s,unsigned tag){
 for(unsigned i=0;i<s.nt;i++)if(s.tlvs[i].tag==tag){assert(s.tlvs[i].n==1);return s.tlvs[i].v;}
 assert(!"tlv missing"); return 99;}
static void reset(){
 nsends=0; clock_ms=1000; plj110m_init_hold=false; plj110w_control_ready=true; msg_online=true;
 for(auto &c:plj110m_clients)c=plj110m_client{};
 for(auto &c:plj110q_clients)c=plj110q_client{};
 for(auto &s:plj110m_sims)s=plj110m_sim{};
 for(auto &k:plj110m_ready_parks)k=plj110m_ready_park{};
}
static void query(unsigned slot,unsigned sim,unsigned txn){
 uint8_t req[7]={0,(uint8_t)txn,(uint8_t)(txn>>8),0x5c,0,0,0};
 plj110m_ready_query(slot,sim,req);
}
int main(){
 /* pure decision: ready answers at once, else wait for the deadline */
 assert(plj110m_ready_park_decide(1000,11000,true)==1);
 assert(plj110m_ready_park_decide(11000,11000,true)==1);
 assert(plj110m_ready_park_decide(10999,11000,false)==0);
 assert(plj110m_ready_park_decide(11000,11000,false)==2);

 /* ready+online answers 0x11=1 immediately, nothing parked */
 reset(); plj110m_sims[0].ready=true; plj110m_sims[0].init=PLJ110M_INIT_DONE;
 query(2,0,7); assert(nsends==1&&!plj110m_ready_parks[2].used);
 assert(sends[0].local==CBQ_PORT_BASE+2&&sends[0].port==PLJ110BB_PORT_BASE+5);
 assert(sends[0].txn==7&&tlv_v(sends[0],0x11)==1);

 /* not ready but init in progress: park, flush 1 on ready+online */
 reset(); plj110m_sims[0].init=PLJ110M_WAIT_READY;
 query(2,0,8); assert(nsends==0&&plj110m_ready_parks[2].used);
 assert(plj110m_ready_parks[2].deadline==11000);
 query(2,0,8); assert(nsends==0&&plj110m_ready_parks[2].deadline==11000); /* retransmit */
 clock_ms=5000; plj110m_ready_poll(); assert(nsends==0);
 plj110m_sims[0].ready=true; msg_online=false; plj110m_ready_poll(); assert(nsends==0);
 msg_online=true; plj110m_ready_poll();
 assert(nsends==1&&sends[0].txn==8&&tlv_v(sends[0],0x11)==1);
 assert(!plj110m_ready_parks[2].used);

 /* parked query answers 0 at the 10 s deadline */
 reset(); plj110m_sims[1].init=PLJ110M_HOST_READY; plj110q_clients[3].sim_slot=1;
 query(3,1,9); assert(nsends==0&&plj110m_ready_parks[3].used);
 clock_ms=10999; plj110m_ready_poll(); assert(nsends==0);
 clock_ms=11000; plj110m_ready_poll();
 assert(nsends==1&&sends[0].txn==9&&tlv_v(sends[0],0x11)==0);

 /* init held / done without ready answers 0 at once, never parks */
 reset(); plj110m_sims[0].init=PLJ110M_WAIT_READY; plj110m_sims[0].init_hold=true;
 query(1,0,10); assert(nsends==1&&tlv_v(sends[0],0x11)==0&&!plj110m_ready_parks[1].used);
 reset(); plj110m_sims[0].init=PLJ110M_INIT_DONE;
 query(1,0,11); assert(nsends==1&&tlv_v(sends[0],0x11)==0&&!plj110m_ready_parks[1].used);
 reset(); plj110m_sims[0].init=PLJ110M_CFG_IND; plj110m_init_hold=true;
 query(1,0,12); assert(nsends==1&&tlv_v(sends[0],0x11)==0&&!plj110m_ready_parks[1].used);

 /* a newer query supersedes the park; the old txn still gets its 0 */
 reset(); plj110m_sims[0].init=PLJ110M_READY_QUERY;
 query(4,0,20); assert(nsends==0);
 query(4,0,21); assert(nsends==1&&sends[0].txn==20&&tlv_v(sends[0],0x11)==0);
 assert(plj110m_ready_parks[4].used);
 plj110m_sims[0].ready=true; plj110m_ready_poll();
 assert(nsends==2&&sends[1].txn==21&&tlv_v(sends[1],0x11)==1);

 /* client loss / SIM rebind cancels the park silently */
 reset(); plj110m_sims[0].init=PLJ110M_WAIT_READY;
 query(5,0,30); plj110q_clients[5].generation++;
 plj110m_sims[0].ready=true; plj110m_ready_poll();
 assert(nsends==0&&!plj110m_ready_parks[5].used);
 reset(); plj110m_sims[0].init=PLJ110M_WAIT_READY;
 query(5,0,31); plj110q_clients[5].sim_slot=1;
 plj110m_sims[0].ready=true; plj110m_ready_poll();
 assert(nsends==0&&!plj110m_ready_parks[5].used);

 /* 0x5d IND: TLV 0x01/0x10/0x11, subscribed matching-SIM clients only,
  * re-sent every 15 s while ready+online, stopped by not-ready */
 reset(); plj110m_sims[0].ready=true;
 plj110m_clients[1].ready_ind=true; plj110q_clients[1].sim_slot=0;
 plj110m_clients[2].ready_ind=true; plj110q_clients[2].sim_slot=1;
 plj110m_ready_ind(0);
 assert(nsends==1&&sends[0].ind&&sends[0].id==0x5d);
 assert(sends[0].local==CBQ_PORT_BASE+1&&sends[0].port==PLJ110BB_PORT_BASE+5);
 assert(tlv_v(sends[0],0x01)==1&&tlv_v(sends[0],0x10)==1&&tlv_v(sends[0],0x11)==1);
 assert(plj110m_sims[0].ready_ind_next==16000);
 clock_ms=15999; plj110m_ready_poll(); assert(nsends==1);
 clock_ms=16000; msg_online=false; plj110m_ready_poll(); assert(nsends==1);
 msg_online=true; plj110m_ready_poll(); assert(nsends==2&&tlv_v(sends[1],0x01)==1);
 assert(plj110m_sims[0].ready_ind_next==31000);
 plj110m_sims[0].ready=false; plj110m_ready_ind(0);
 assert(nsends==3&&tlv_v(sends[2],0x01)==0&&tlv_v(sends[2],0x11)==0);
 assert(plj110m_sims[0].ready_ind_next==0);
 clock_ms=99999; plj110m_ready_poll(); assert(nsends==3);
 printf("sms-ready ok\n");
}
'''
        out = self.compile_run(code)
        self.assertIn('sms-ready ok', out)

    def test_wiring_source(self):
        source = SOURCE.read_text()
        # 0x5c branch delegates to the parking query, 10 s deadline inside.
        self.assertIn('plj110m_ready_query(slot,sim,req);return true;', source)
        self.assertIn('k.deadline=plj110q_ms()+10000;', source)
        self.assertIn('plj110m_number(p,0x01,v,1);plj110m_number(p,0x10,v,1);plj110m_number(p,0x11,v,1);', source)
        self.assertIn('plj110m_sims[sim].ready_ind_next=v?plj110q_ms()+15000:0;', source)
        # plj110m_del cancels the park; poll flushes after the init poll.
        d0 = source.index('static void plj110m_del(unsigned slot){')
        self.assertIn('plj110m_ready_parks[slot].used=false;', source[d0:d0 + 200])
        self.assertLess(source.index('plj110m_init_poll(p,sizeof(p));'),
                        source.index('plj110m_ready_poll();'))


if __name__ == '__main__':
    unittest.main()

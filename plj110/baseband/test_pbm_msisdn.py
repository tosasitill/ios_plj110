"""Replay the 24A446 PBM own-number path using synthetic SIM records only."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
ARM = ROOT / 'plj110/kernel/src/iokit/Kernel/arm'
QCOM = ROOT / 'plj110/baseband/qcom/baseband'


class Phonebook(unittest.TestCase):
    def test_dual_sim(self):
        src = (ARM / 'PLJ110QMIAT.inc').read_text()

        def part(begin, end):
            a = src.index(begin)
            return src[a:src.index(end, a)]

        self.assertIn('{ 0x0c, "PBM" }', (ARM / 'PLJ110Baseband.cpp').read_text())
        self.assertIn('iokit/Kernel/arm/PLJ110Phonebook.inc',
                      (ROOT / 'plj110/xnu/ios27/plj110-overlay.list').read_text())
        for call in ['plj110pbm_request(local,port,req,len)', 'plj110pbm_decode(j,r)',
                     'if(j.stage==7){plj110pbm_flush(j);return;}',
                     'bzero(&plj110pbm_clients[slot]', 'j.file=0x6f40']:
            self.assertIn(call, src)
        code = r"""
#include <cassert>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include "coachz_bb_qmux.h"
constexpr unsigned PLJ110BB_NODE=1,PLJ110BB_PORT_BASE=0x2000,PLJ110_AT_COMMAND_MAX=128;
static uint64_t now=30,plj110ds_epoch=3;
static bool plj110ds_pair=true,plj110ds_mapped_apps=true;
static unsigned plj110_md_sim_count(){return 2;}
static uint64_t plj110q_ms(){return now;}
static cbq_bridge bb_qmux;
constexpr unsigned BB_QUEUE=2,CBH_QMUX1=0,CBH_QMUX2=1;
struct Frame {unsigned len;uint8_t *p;};
struct bb_channel {Frame frames[2];unsigned head,count,frames_out,bytes_out,reads_waiting;};
static bb_channel bb_ch[2];
static int lock;static int *bb_lock=&lock;
static void *bb_complete_call=nullptr;
static unsigned wakeups,allocs,fail,error;
static void IOLockLock(int *){assert(!lock);lock++;}
static void IOLockUnlock(int *){assert(lock==1);lock--;}
static void IOLockWakeup(int *,bb_channel *,bool){assert(lock);wakeups++;}
static void thread_call_enter(void *){}
static void *IOMallocData(unsigned n){
 assert(!lock);if(fail&&!--fail)return nullptr;allocs++;return malloc(n);
}
static void IOFreeData(void *p,unsigned){assert(!lock&&allocs);allocs--;free(p);}
static unsigned reply[2];static uint8_t mask[2];
static void coachz_baseband_qrtr(unsigned local,unsigned node,unsigned port,const uint8_t *p,unsigned n){
 unsigned slot=local-CBQ_PORT_BASE;
 assert(slot<2&&node==1&&port==0x200c&&p[0]==2&&n>=14);
 reply[slot]=p[3];error=p[12];
 if(p[3]==1&&!error){assert(n==21&&p[14]==0x10);mask[slot]=p[17];}
}
static void plj110q_reject(unsigned,unsigned,const uint8_t *,unsigned,uint16_t err){error=err;}
""" + part('constexpr unsigned PLJ110Q_JOBS', 'static uint64_t plj110q_ms') + part(
            'struct plj110q_view', '#include "PLJ110NASRegistration.inc"') + part(
            'struct plj110q_job {', 'static void plj110q_cancel(') + part(
            'static bool plj110q_line(', 'static bool plj110q_acl_translate(') + part(
            'static bool plj110q_fcp(', 'static bool plj110q_dir(') + part(
            'static void plj110q_sim_command(', '/* 160.txt:') + part(
            'static bool plj110q_enqueue(', '#include "PLJ110WDS.inc"') + r"""
static void plj110q_error(plj110q_job &j,uint16_t err){
 error=err;bzero(&j,sizeof(j));plj110q_active=-1;
}
#include "PLJ110QMIReceipt.inc"
#include "PLJ110Phonebook.inc"
static void req(unsigned slot,unsigned id,const uint8_t *v,unsigned n){
 uint8_t wire[24]={0,8,1,(uint8_t)id,0,(uint8_t)(n+3),0,1,(uint8_t)n,0};
 memcpy(wire+10,v,n);assert(plj110q_valid(wire,n+10));error=0;
 plj110pbm_request(CBQ_PORT_BASE+slot,0x200c,wire,n+10);
}
static void release(unsigned slot){
 auto &ch=bb_ch[slot];
 for(unsigned i=0;i<ch.count;i++)IOFreeData(ch.frames[i].p,ch.frames[i].len);
 ch.count=0;assert(!allocs);
}
static void feed(plj110q_job &j,const char *hex){
 char s[640];snprintf(s,sizeof(s),"+CRSM: 144,0,\"%s\"\r\nOK\r\n",hex);
 plj110pbm_decode(j,s);
}
int main(){
 assert(cbq_server_new(&bb_qmux,0x0c,1,1,0x200c));
 const char *fcp="620F82054221000E0283026F408002001C"; // two 14-byte records
 const char *one="04912143F5FFFFFFFFFFFFFFFFFF",*zero="FFFFFFFFFFFFFFFFFFFFFFFFFFFF";
 for(uint8_t slot=0;slot<2;slot++){
  assert(cbq_client_alloc(&bb_qmux,slot,0x0c)==slot);
  uint8_t reg[]={7,0,0,0},session=(uint8_t)(2*slot);
  uint8_t read[]={session,4,0,1,0,2,0};
  req(slot,0x11,read,3);assert(error==PLJ110Q_NOT_READY);
  req(slot,0x1a,&slot,1);assert(!error&&reply[slot]==0x1a);
  req(slot,1,reg,4);assert(!error&&mask[slot]==2);
  read[0]^=2;req(slot,0x11,read,3);assert(error==PLJ110Q_ARG);read[0]^=2;
  read[1]=1;req(slot,0x11,read,3);assert(error==PLJ110Q_UNSUPPORTED);read[1]=4;
  req(slot,5,read,3);assert(error==PLJ110Q_UNSUPPORTED);
  req(slot,0x22,read,6);assert(error==PLJ110Q_ARG);
  plj110ds_mapped_apps=false;req(slot,0x11,read,3);assert(error==PLJ110Q_NOT_READY);plj110ds_mapped_apps=true;
  auto &j=plj110q_jobs[0];auto &ch=bb_ch[slot];
  auto start=[&](unsigned id){req(slot,id,read,id==0x22?7:3);
   assert(!error&&j.used&&j.sim_slot==slot&&plj110pbm_live(j));j.stage=5;};
  start(0x11);feed(j,fcp);assert(!j.used&&ch.count==2&&ch.frames[0].p[9]==0x11);
  assert(ch.frames[0].p[23]==session&&ch.frames[0].p[26]==0);
  assert(ch.frames[1].p[6]==4&&ch.frames[1].p[9]==0xb&&ch.frames[1].p[16]==session);
  release(slot);
  start(0x11);feed(j,fcp);assert(ch.count==1);release(slot);
  start(2);feed(j,fcp);assert(j.stage==6&&strstr(j.command,"178,28480,1,4,14"));
  feed(j,one);feed(j,zero);assert(ch.count==1&&ch.frames[0].len==32);
  auto p=ch.frames[0].p+23;
  assert(p[0]==session&&p[1]==4&&p[3]==1&&p[5]==2&&p[7]==20&&p[8]==0);release(slot);
  start(0x22);feed(j,fcp);feed(j,one);
  uint8_t other=slot^1;req(slot,0x1a,&other,1);assert(error==PLJ110Q_BUSY);
  ch.count=1;feed(j,zero);assert(j.stage==7&&ch.count==1&&!allocs);
  ch.count=0;fail=2;plj110pbm_flush(j);assert(j.used&&!ch.count&&!allocs);
  plj110pbm_flush(j);assert(!j.used&&ch.count==2);
  assert(ch.frames[0].p[23]==1&&ch.frames[0].p[9]==0x22&&ch.frames[1].p[9]==0x22);
  p=ch.frames[1].p+CBQ_HDR;
  assert(p[0]==4&&p[1]==0&&p[7]==1&&p[10]==1&&p[12]==session&&p[13]==4&&p[15]==1);
  assert(p[16]==1&&p[17]==0&&p[18]==1&&p[19]==1&&p[20]==5&&!memcmp(p+21,"12345",5)&&p[26]==0);
  release(slot);
  start(0x22);feed(j,fcp);feed(j,zero);feed(j,zero);
  assert(ch.count==1&&ch.frames[0].p[23]==0);release(slot);
  start(0x22);feed(j,fcp);plj110ds_epoch++;feed(j,one);assert(!j.used&&error&&!ch.count);
  start(0x22);feed(j,fcp);feed(j,"04912143A5FFFFFFFFFFFFFFFFFF");assert(!j.used&&error&&!ch.count);
  start(0x22);feed(j,fcp);feed(j,"04912143F5FFFFFFFFFFFFFFFF01");assert(!j.used&&error&&!ch.count);
  start(0x22);feed(j,fcp);plj110pbm_decode(j,"+CRSM: 106,130");assert(!j.used&&error&&!ch.count);
  start(0x22);feed(j,"620F82054221000E0283026F3A8002001C");assert(!j.used&&error&&!ch.count);
  start(0x22);feed(j,fcp);feed(j,one);bb_qmux.client[slot].generation++;
  feed(j,zero);assert(!j.used&&error&&!ch.count);
 }
 assert(wakeups==10&&!allocs&&!lock);
}
"""
        with tempfile.TemporaryDirectory() as d:
            target = Path(d) / 'pbm'
            subprocess.run([os.getenv('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra',
                            '-Werror', '-Wno-unused-function', '-Wno-unused-const-variable', '-I', str(QCOM), '-I', str(ARM),
                            '-x', 'c++', '-', '-o', str(target)], input=code, text=True, check=True)
            subprocess.run([str(target)], check=True)


if __name__ == '__main__':
    unittest.main()

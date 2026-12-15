"""Synthetic DDS read-only host queue pressure. No device, subscriber data or network."""
from pathlib import Path
import subprocess
import tempfile
import unittest

X9 = Path(__file__).resolve().parents[1]
BB = X9 / 'baseband/qcom/baseband'
ARM = X9 / 'kernel/src/iokit/Kernel/arm'


def part(s,a,b):
    i=s.index(a)
    return s[i:s.index(b,i)]


def source():
    bb=(BB/'coachz_baseband.cpp').read_text()
    at=(ARM/'X9QMIAT.inc').read_text()
    return r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "coachz_bb_qmux.h"
constexpr unsigned X9BB_NODE=1, X9BB_PORT_BASE=0x2000, PORT=X9BB_PORT_BASE+0x2a;
constexpr unsigned BB_QUEUE=2,CBH_QMUX1=0,CBH_QMUX2=1,BB_FRAME_MAX=65536;
static bool held,oom;
static int lock,*bb_lock=&lock,bb_complete_call=1;
static uint64_t now;
static unsigned allocs,frees,attempts,wakes,notifies,traces,reject;
static void (*hook)();
static void IOLockLock(int *){assert(!held);held=true;}
static void IOLockUnlock(int *){assert(held);held=false;}
static void IOLockWakeup(int *,void *,bool){assert(held);wakes++;}
static bool thread_call_enter(int){assert(held);notifies++;return false;}
static void clock_get_uptime(uint64_t *v){*v=now*1000000;}
static uint64_t mach_absolute_time(){return now*1000000;}
static void absolutetime_to_nanoseconds(uint64_t a,uint64_t *v){*v=a;}
static void *IOMallocData(unsigned n){
 attempts++;if(hook)hook();if(oom)return nullptr;allocs++;return malloc(n);
}
static void IOFreeData(void *p,unsigned){frees++;free(p);}
static void bb_trace_frame(const char *,unsigned,const uint8_t *,unsigned){traces++;}
using OSAsyncReference64=uint64_t[8];
struct IOMemoryDescriptor {};
constexpr unsigned BB_READS=1;
""" + part(bb,'struct bb_frame {','struct bb_tx {') + r"""
static bb_channel bb_ch[2];
static cbq_bridge bb_qmux;
""" + part(bb,'static bool bb_push(','static bb_frame bb_pop(') + r"""
// Legacy path: reports a recognized QRTR port whether or not bb_push took the item.
static int coachz_baseband_qrtr(uint32_t local,uint32_t node,uint32_t,const void *body,unsigned n){
 uint8_t buf[128]={};
 IOLockLock(bb_lock);
 auto r=cbq_from_modem(&bb_qmux,local,node,static_cast<const uint8_t *>(body),n,buf,sizeof(buf));
 if(r.kind==CBQ_TO_HOST)bb_push(r.channel,buf,r.len);
 IOLockUnlock(bb_lock);return 1;
}
""" + (part(bb,'struct bb_dds_owner {','// NAS03/45') if 'struct bb_dds_owner {' in bb else '') + part(at,'constexpr unsigned X9Q_JOBS','#include "X9NASRegistration.inc"') + r"""
static unsigned x9_md_sim_count(){return 2;}
static bool online=true,x9w_session_ready=false;
static bool x9_md_mipc_online(){return online;}
static void x9a_cards_changed(){abort();}
static bool x9a_busy(){abort();}
static bool x9q_enqueue(...){abort();}
static void x9q_reject(uint32_t,uint32_t,const uint8_t *,unsigned,uint16_t err){reject=err;}
constexpr unsigned CBP_INTERFACES=4,X9_MIPC_FRAME_MAX=128;
struct x9w_bearer{bool used,abandoned;};static x9w_bearer x9w_bearers[CBP_INTERFACES];
static void x9w_disconnect(...){abort();}
static void x9w_error(...){abort();}
static bool x9w_accounting_pending(){abort();}
static bool x9w_wire(...){abort();}
static bool x9w_word(...){abort();}
static void PE_parse_boot_argn(...){abort();}
static int x9_md_mipc_take(...){abort();}
struct x9w_frame{x9w_frame(unsigned,unsigned){abort();}uint64_t submit(){abort();}};
#include "X9DSDS.inc"
static void reset(unsigned channel=0){
 assert(!held && allocs==frees); now=100;oom=false;hook=nullptr;online=true;
 allocs=frees=attempts=wakes=notifies=traces=reject=0;
 bzero(bb_ch,sizeof(bb_ch));bb_ch[channel].reads_waiting=1;bb_ch[channel].head=1;
 cbq_init(&bb_qmux);assert(cbq_server_new(&bb_qmux,0x2a,1,X9BB_NODE,PORT));
 assert(cbq_client_alloc(&bb_qmux,channel,0x2a)==0);
 bzero(x9ds_clients,sizeof(x9ds_clients));bzero(x9q_clients,sizeof(x9q_clients));x9ds_op={};
 x9ds_pair=x9ds_known=x9ds_boot_attempted=true;x9ds_current=0;x9ds_epoch=4;
}
static void ask(unsigned txn=0x51ab,unsigned slot=0){
 uint8_t req[7]={};cbq_wr16(req+1,txn);req[3]=0x4f;
 x9ds_request(CBQ_PORT_BASE+slot,PORT,req,7);
}
static void check(unsigned selected=1,unsigned channel=0,unsigned txn=0x51ab){
 auto &ch=bb_ch[channel];
 assert(ch.count==1 && ch.frames_out==1);
 auto &f=ch.frames[ch.head];assert(f.len==CBQ_HDR+(selected?21:14));
 const uint8_t *p=f.data+CBQ_HDR;assert(f.data[4]==0x2a&&f.data[5]==1);
 assert(p[0]==2&&cbq_rd16(p+1)==txn&&cbq_rd16(p+3)==0x4f);
 assert(cbq_rd16(p+5)==f.len-CBQ_HDR-7&&cbq_rd16(p+10)==(selected?0:1));
 assert(cbq_rd16(p+12)==(selected?0:X9Q_NOT_READY));
 if(selected)assert(p[14]==0x10&&cbq_rd16(p+15)==4&&x9q_u32(p+17)==selected);
 IOFreeData(f.data,f.len);ch.count=0;
}
int main(){
 reset();bb_ch[0].count=BB_QUEUE;ask();x9ds_poll();assert(wakes==0);
 bb_ch[0].count=0;now+=10;x9ds_poll();check();
 assert(wakes==1&&notifies==1);now+=100;x9ds_poll();assert(wakes==1);
 reset(1);x9ds_current=1;oom=true;ask();x9ds_poll();assert(wakes==0);
 ask();assert(!reject);ask(52);assert(reject==X9Q_BUSY);
 oom=false;now+=9;x9ds_poll();assert(!wakes);now++;x9ds_poll();check(2,1);
 reset();x9ds_known=false;ask();x9ds_poll();assert(!attempts);
 x9ds_known=true;now+=500;x9ds_poll();check();
 reset();x9ds_known=false;ask();now+=180000;x9ds_poll();check(0);
 reset();ask();hook=[](){now+=180000;hook=nullptr;};x9ds_poll();assert(!wakes);x9ds_poll();check(0);
 for(unsigned i=0;i<8;i++){
  reset();ask();oom=true;x9ds_poll();oom=false;
  if(i==0)bb_ch[0].session++;
  if(i==1)bb_qmux.client[0].generation++;
  if(i==2)x9q_clients[0].generation++;
  if(i==3)cbq_client_free(&bb_qmux,0);
  if(i==4)x9ds_del(0);
  if(i==5)bb_qmux.client[0].channel=1;
  if(i==6)bb_qmux.client[0].cid++;
  if(i==7)cbq_server_del(&bb_qmux,0x2a,X9BB_NODE,PORT);
  now+=10;x9ds_poll();now+=200000;x9ds_poll();assert(!wakes);
 }
 reset();ask();hook=[](){bb_ch[0].session++;hook=nullptr;};x9ds_poll();assert(!wakes);
 for(unsigned i=0;i<3;i++){
  reset();ask();oom=true;x9ds_poll();oom=false;
  if(i==0)x9ds_epoch++;
  if(i==1)x9ds_current=1;
  if(i==2)online=false;
  now+=10;x9ds_poll();check(0);
 }
 reset();ask();oom=true;for(unsigned i=0;i<30;i++){x9ds_poll();now+=1000;}
 assert(attempts==8&&!wakes);oom=false;x9ds_poll();assert(!wakes);
 reset();assert(cbq_client_alloc(&bb_qmux,1,0x2a)==1);bb_ch[0].count=BB_QUEUE;
 ask(11);ask(12,1);x9ds_poll();check(1,1,12);bb_ch[0].count=0;now+=10;x9ds_poll();check(1,0,11);
 reset();oom=true;ask();x9ds_poll();x9ds_op.used=true;
 // Simulate only the already-running mutation flag; do not call its owner.
 x9ds_query_poll(0);x9ds_op={};oom=false;now+=10;x9ds_poll();check(0);
 assert(allocs==frees&&!held);puts("DDS read receipt vectors OK");
}
"""


class DdsReceipt(unittest.TestCase):
    def test_host_receipt(self):
        with tempfile.TemporaryDirectory() as d:
            src=Path(d)/'check.cpp'
            src.write_text(source())
            exe=src.with_suffix('')
            subprocess.run(['clang++','-std=c++17','-Wall','-Wextra','-Werror',
                            '-Wno-unused-function','-Wno-format','-Wno-unused-const-variable',
                            '-fsanitize=address,undefined','-fno-sanitize-recover=all',
                            '-I',str(BB),'-I',str(ARM),str(src),'-o',str(exe)],check=True)
            subprocess.run([str(exe)],check=True)


if __name__=='__main__':
    unittest.main()

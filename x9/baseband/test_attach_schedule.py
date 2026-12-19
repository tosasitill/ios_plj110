"""Exercise the production attach scheduler with synthetic clients and no device IO."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile
import unittest

ARM = Path(__file__).resolve().parents[1] / "kernel/src/iokit/Kernel/arm"


def section(source, start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


def fixture():
    q = (ARM / "PLJ110QMIAT.inc").read_text()
    w = (ARM / "PLJ110WDS.inc").read_text()
    return r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
constexpr unsigned CBQ_MAX_CLIENTS=4,CBQ_PORT_BASE=10,PLJ110BB_PORT_BASE=20,PLJ110BB_NODE=1;
constexpr unsigned PLJ110_MIPC_FRAME_MAX=4096;
static uint64_t now;
static uint64_t plj110q_ms(){return now;}
""" + section(q, 'constexpr unsigned PLJ110Q_JOBS', 'static uint64_t plj110q_ms') + r"""
static unsigned replies[8],errors[8];
static void coachz_baseband_qrtr(unsigned local,unsigned,unsigned,const uint8_t *p,unsigned n){
 assert(local>=10&&local<14&&n==14&&p[0]==2&&p[3]==0xc8);
 unsigned txn=plj110q_u16(p+1);assert(txn<8);
 ++replies[txn];errors[txn]=plj110q_u16(p+12);
}
""" + section(q, 'struct plj110q_view', '#include "PLJ110NASRegistration.inc"') + r"""
static void plj110bb_reply_error(unsigned local,unsigned port,const uint8_t *p,unsigned,uint16_t e){
 plj110q_packet(p,e).send(local,port);
}
static struct {unsigned sim_slot;} plj110w_clients[4];
static struct plj110w_bearer {bool used;} plj110w_bearers[2];
static char plj110w_last_dnn[2][101];
static bool online=true,plj110w_control_ready=true,dds;
static unsigned sends,masks[4],result;
static bool ready,wrong,expire_during_take;
static unsigned plj110_md_sim_count(){return 2;}
static bool plj110_md_mipc_online(){return online;}
static bool plj110ds_mutating(){return dds;}
static uint64_t plj110_md_mipc_submit(const uint8_t *p,unsigned n){
 assert(sends<4&&n>=24&&plj110q_u16(p+10)==0x101);
 masks[sends]=p[8];return ++sends;
}
""" + section(w, 'struct plj110w_frame {', '/* P-CSCF lists') + section(
        w, 'static bool plj110w_apn(', '#include "PLJ110AttachAPN.inc"') + r"""
static int plj110_md_mipc_take(uint64_t token,uint8_t *out,unsigned room,unsigned *n){
 if(!ready)return 0;
 assert(token==sends&&room>=24);
 plj110w_frame response(wrong?0x103:0x102);response.word(0,result);response.p[14]=8;
 memcpy(out,response.p,24);*n=24;ready=false;
 if(expire_during_take)now=300000;
 return 1;
}
#include "PLJ110AttachAPN.inc"
static void request(unsigned slot,unsigned txn,unsigned action=1,bool empty=false){
 uint8_t q[]={0,(uint8_t)txn,0,0xc8,0,0,0,
  0x11,1,0,3,0x14,4,0,'t','e','s','t',0x1f,1,0,0,0x90,1,0,0,
  0x91,4,0,(uint8_t)action,0,0,0,0xdd,8,0,1,0,0,0,0,0,0,0};
 unsigned n=sizeof(q);
 if(empty){q[12]=0;memmove(q+14,q+18,n-18);n-=4;}
 q[5]=n-7;assert(plj110q_valid(q,n));
 plj110a_request(CBQ_PORT_BASE+slot,PLJ110BB_PORT_BASE+1,q,n);
}
static unsigned encode(unsigned option,unsigned length,unsigned action,bool empty,plj110w_frame &f){
 uint8_t q[]={0,1,0,0xc8,0,0,0,
  0x11,1,0,3,0x14,4,0,'t','e','s','t',0x1f,1,0,0,0x90,1,0,0,
  0x91,4,0,(uint8_t)action,0,0,0,0xdd,8,0,1,0,0,0,0,0,0,0,
  0x41,4,0,2,0,0,0,0x48,(uint8_t)length,0,(uint8_t)option,0};
 unsigned n=sizeof(q)-2+length;
 if(option==256)n-=length+3;
 if(empty){q[12]=0;memmove(q+14,q+18,n-18);n-=4;}
 q[5]=n-7;assert(plj110q_valid(q,n));const char *why=nullptr;
 return plj110a_args(q,n,f,why);
}
static void poll(bool complete){
 uint8_t response[64]={};ready=complete;plj110a_poll(response,sizeof(response));
}
int main(int argc,char **argv){
 assert(argc==2);const char *scenario=argv[1];plj110w_clients[1].sim_slot=1;
 if(!strcmp(scenario,"option")){
  plj110w_frame old(0x101),added(0x101),old_empty(0x101),added_empty(0x101);
  assert(!encode(256,1,1,false,old)&&!encode(0,1,1,false,added));
  assert(old.n==added.n&&!memcmp(old.p,added.p,old.n)&&!sends);
  assert(!encode(256,1,1,true,old_empty)&&!encode(0,1,1,true,added_empty));
  assert(old_empty.n==added_empty.n&&!memcmp(old_empty.p,added_empty.p,old_empty.n)&&!sends);
  return 0;
 }
 if(!strcmp(scenario,"reject_option")){
  plj110w_frame f(0x101);
  assert(encode(1,1,1,false,f)==PLJ110Q_UNSUPPORTED);
  assert(encode(1,1,1,true,f)==PLJ110Q_UNSUPPORTED);
  assert(encode(0,1,2,false,f)==PLJ110Q_UNSUPPORTED);
  assert(encode(0,1,2,true,f)==PLJ110Q_UNSUPPORTED);
  assert(encode(0,2,1,false,f)==PLJ110Q_ARG&&f.n==16&&!sends);
  return 0;
 }
 request(0,1);assert(sends==1&&masks[0]==1&&!replies[1]);
 if(!strcmp(scenario,"empty")){
  request(1,2,1,true);assert(replies[2]==1&&errors[2]==PLJ110Q_BUSY&&!plj110a_client_busy(1));return 0;
 }
 if(!strcmp(scenario,"detach")){
  request(1,2,2);assert(replies[2]==1&&errors[2]==PLJ110Q_BUSY&&!plj110a_client_busy(1));return 0;
 }
 now=10;request(1,2);assert(sends==1&&!replies[2]&&plj110a_client_busy(1));
 if(!strcmp(scenario,"serial")){
  request(0,3);request(1,4);request(1,2);poll(false);
  assert(sends==1&&!replies[1]&&!replies[2]&&!replies[3]&&!replies[4]);
  poll(true);assert(sends==2&&masks[1]==2&&replies[1]==1&&replies[3]==1&&!errors[1]&&!errors[3]);
  assert(!replies[2]&&!replies[4]&&plj110a_busy()&&!plj110a_client_busy(0));
  result=2;poll(true);assert(!plj110a_busy()&&replies[2]==1&&replies[4]==1);
  assert(errors[2]==PLJ110Q_NOT_READY&&errors[4]==PLJ110Q_NOT_READY&&sends==2);return 0;
 }
 if(!strcmp(scenario,"card"))plj110a_cards_changed();
 else if(!strcmp(scenario,"lost")){plj110a_del(1);plj110q_clients[1].generation++;}
 else if(!strcmp(scenario,"route"))plj110w_clients[1].sim_slot=0;
 else if(!strcmp(scenario,"offline")){online=false;poll(false);online=true;}
 else if(!strcmp(scenario,"control")){plj110w_control_ready=false;poll(false);plj110w_control_ready=true;}
 else if(!strcmp(scenario,"late"))now=300000;
 else if(!strcmp(scenario,"sleep"))expire_during_take=true;
 else if(!strcmp(scenario,"busy"))plj110w_bearers[0].used=true;
 else if(!strcmp(scenario,"dds"))dds=true;
 else if(!strcmp(scenario,"malformed"))wrong=true;
 else return 2;
 poll(true);assert(sends==1&&!plj110a_client_busy(1));
 if(!strcmp(scenario,"lost"))assert(!replies[2]);
 else assert(replies[2]==1&&errors[2]);
 if(expire_during_take||now==300000)assert(replies[1]==1&&errors[1]==PLJ110Q_NOT_READY);
 return 0;
}
"""


class AttachSchedule(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        src = Path(tmp.name) / "schedule.cpp"
        src.write_text(fixture())
        cls.exe = src.with_suffix("")
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        subprocess.run(compiler + ["-std=c++17", "-O1", "-fsanitize=address,undefined",
                                   "-fno-sanitize-recover=all", "-I", ARM, src, "-o", cls.exe],
                       check=True)

    def run_case(self, case):
        result = subprocess.run([self.exe, case], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


for case in ("option", "reject_option", "serial", "empty", "detach", "card", "lost", "route", "offline", "control", "late",
             "sleep", "busy", "dds", "malformed"):
    setattr(AttachSchedule, "test_" + case, lambda self, case=case: self.run_case(case))


if __name__ == "__main__":
    unittest.main()

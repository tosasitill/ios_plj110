"""Exercise real EIF ingestion, GET matching and forward publication offline.

Only the data-plane, clock and external calls are stubbed. Synthetic interface
events are emitted via the same frame builder the modem bridge uses.
"""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile
import unittest

ARM = Path(__file__).resolve().parents[1] / "kernel/src/iokit/Kernel/arm"


def section(source, first, following):
    i = source.index(first)
    return source[i:source.index(following, i)]


def fixture():
    w = (ARM / "PLJ110WDS.inc").read_text()
    q = (ARM / "PLJ110QMIAT.inc").read_text()
    return r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>
constexpr unsigned PLJ110_MIPC_FRAME_MAX=4096,CBQ_MAX_CLIENTS=4,CBP_INTERFACES=4,PLJ110D_TX_SIZE=3072;
constexpr unsigned PLJ110BB_NODE=1,PLJ110WP_PUBLISH=4,PLJ110W_INTERNAL_IPV4_DISALLOWED=208,PLJ110W_INTERNAL_IPV6_DISALLOWED=210;
static uint64_t plj110q_ms(){return 10;}
static uint64_t plj110_md_mipc_submit(const uint8_t *,unsigned){assert(false);return 0;}
static void coachz_baseband_qrtr(unsigned,unsigned,unsigned,const uint8_t *,unsigned){assert(false);}
struct plj110d_stats {};
static bool cbp_mux_ok(unsigned mux){return mux&&mux<=CBP_INTERFACES;}
static unsigned cbp_family_bit(unsigned f){return f==4?1:f==6?2:0;}
""" + section(q, 'constexpr unsigned PLJ110Q_JOBS', 'static uint64_t plj110q_ms') + section(
        q, 'struct plj110q_view', '#include "PLJ110NASRegistration.inc"') + section(
        w, 'struct plj110w_client {', 'static bool plj110w_retiring_client') + section(
        w, 'static uint64_t plj110w_if_serial', 'static bool plj110w_retry_same') + section(
        w, 'static bool plj110w_netagent_req;', 'static void plj110w_init_poll') + r"""
static uint64_t plj110a_epoch=5;
static unsigned binds,closed,errors;
static bool plj110d_bind(unsigned mux,unsigned channel,unsigned families,unsigned,unsigned,uint64_t &){
 assert(mux==1&&channel==3&&families==2);++binds;return true;
}
static void plj110w_disconnect(plj110w_bearer &b,unsigned){b.active=false;++closed;}
static bool plj110w_sync_route(plj110w_bearer &,unsigned){return true;}
static void plj110w_host_expire(plj110w_bearer &,unsigned,uint64_t){}
static void plj110w_error(plj110w_bearer &,unsigned){++errors;}
static void plj110w_probe(const plj110w_bearer &,unsigned,const char*,int,const plj110wr_settings * =nullptr){}
static void plj110w_check(plj110w_bearer &){assert(false);}
static void plj110w_deactivate(plj110w_bearer &,unsigned){++closed;}
static void plj110w_lease_fail(unsigned,unsigned){++errors;}
static void plj110w_ifst(unsigned,unsigned,unsigned,unsigned,const uint8_t * =nullptr){assert(false);}
static void plj110w_stats(bool){assert(false);}
static void plj110w_ril_post_act(unsigned,unsigned){}
""" + section(w, 'static bool plj110w_live(', 'static bool plj110w_sync_route(') + section(
        w, 'static void plj110w_publish(', '// Android datacycle:') + section(
        w, 'static void plj110w_dirty(', 'static bool plj110w_family_equal(') + section(
        w, 'static bool plj110w_interface_event(', 'static bool plj110w_modified_event(') + section(
        w, 'static void plj110w_diag(', 'static void plj110w_poll(') + r"""
static void setup(unsigned index,unsigned trans,bool active){
 auto &b=plj110w_bearers[index];
 b.used=b.owned=true;b.active=active;b.result_epoch=plj110a_epoch;b.generation=index+1;
 b.channel=trans%100;b.cid=index+1;b.trans_id=trans;
 auto &c=plj110w_clients[index];c.mux=index+1;c.family=6;c.lease_pending=!active;
 c.lease_active=active;c.lease_generation=b.generation;
 auto &g=b.get_result;
 g.identity={b.generation,b.result_epoch,b.if_floor,b.sim_slot,b.cid,0,3};
 g.channel=b.channel;g.trans_id=trans;g.modem_pdp=2;
 g.v6.address_present=true;g.v6.address[0]=0xfe;g.v6.address[1]=0x80;g.v6.address[15]=1;
 g.v6.mtu_present=true;g.v6.mtu=1500;b.runtime.v6=g.v6;
}
static void event(unsigned trans,unsigned cmd,unsigned sim=0,bool diag=false){
 plj110w_frame f(0x4302,1u<<sim);f.word(0x100,trans);f.byte(0x101,cmd);
 if(cmd!=1){
  uint8_t addr[24]={0xaa,0x05,0,0,0xfe,0x80};addr[19]=1;
  f.byte(0x106,1);f.tlv(0x8107,addr,sizeof(addr));
  if(diag){
   f.byte(0x108,1);
   // MIPC zero-length descriptors occupy 16 bytes, NOT 4 or 8.
   f.p[f.n]=0x0a;f.p[f.n+1]=0x81;f.p[f.n+8]=0xde;f.p[f.n+9]=0xad;f.n+=16;
   f.byte(0x109,1);
  }
 }
 f.p[14]=f.n-16;assert(f.good&&plj110w_wire(f.p,f.n));
 if(diag)plj110w_diag(f.p,f.n);
 assert(plj110w_interface_event(f.p,f.n,sim));
}
int main(int argc,char **argv){
 assert(argc==2);const char *scenario=argv[1];auto &b=plj110w_bearers[0];
 if(!strcmp(scenario,"diag")){event(101,5,0,true);return 0;}
 if(!strcmp(scenario,"early_other")){
  event(101,0);setup(0,103,false);plj110w_publish(b,1);
  assert(!binds&&!errors&&!closed&&!b.active&&plj110w_interfaces[0][1].valid);
  event(103,0);plj110w_publish(b,1);assert(binds==1&&b.active);return 0;
 }
 if(!strcmp(scenario,"early_exact")){
  event(103,0);setup(0,103,false);plj110w_publish(b,1);assert(binds==1&&b.active);return 0;
 }
 if(!strcmp(scenario,"other_up")){
  setup(0,103,false);event(101,0);plj110w_publish(b,1);
  assert(!binds&&!errors&&!closed&&!b.active&&plj110w_interfaces[0][1].valid);
  event(103,0);plj110w_publish(b,1);assert(binds==1&&b.active);return 0;
 }
 if(!strcmp(scenario,"stale")){
  event(103,0);setup(0,103,false);b.if_floor=plj110w_if_serial;
  b.get_result.identity.if_floor=b.if_floor;plj110w_publish(b,1);assert(!binds&&!b.active);return 0;
 }
 setup(0,103,true);
 if(!strcmp(scenario,"other_down")){event(101,1);assert(!closed&&!errors&&b.active&&!b.md_down);return 0;}
 if(!strcmp(scenario,"exact_down")){event(103,1);assert(closed==1&&errors==1&&!b.active&&b.md_down);return 0;}
 if(!strcmp(scenario,"other_sim")){event(103,1,1);assert(!closed&&!errors&&b.active&&!b.md_down);return 0;}
 if(!strcmp(scenario,"other_mtu")){event(101,5);assert(b.runtime.v6.mtu==1500&&!b.change_serial);return 0;}
 if(!strcmp(scenario,"held")){b.hold=true;event(103,5);assert(b.runtime.v6.mtu==1500&&!b.change_serial);return 0;}
 if(!strcmp(scenario,"abandoned")){b.abandoned=true;event(103,5);assert(b.runtime.v6.mtu==1500&&!b.change_serial);return 0;}
 if(!strcmp(scenario,"old_epoch")){++plj110a_epoch;event(103,1);assert(!closed&&!b.md_down);return 0;}
 if(!strcmp(scenario,"exact_mtu")){event(103,5);assert(b.runtime.v6.mtu==1450&&b.change_serial);return 0;}
 if(!strcmp(scenario,"siblings")){
  setup(1,104,true);event(104,1);
  assert(b.active&&!b.md_down&&!plj110w_bearers[1].active&&plj110w_bearers[1].md_down&&closed==1);
  return 0;
 }
 return 2;
}
"""


class WdsInterfaceOwner(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        src = Path(tmp.name) / "owner.cpp"
        src.write_text(fixture())
        cls.exe = src.with_suffix("")
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        subprocess.run(compiler + ["-std=c++17", "-O1", "-fsanitize=address,undefined",
                                   "-fno-sanitize-recover=all", "-I", ARM, src, "-o", cls.exe],
                       check=True)

    def run_case(self, case):
        result = subprocess.run([self.exe, case], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        if case == "diag":
            return result.stdout

    def test_diag(self):
        text = self.run_case("diag")
        self.assertIn("tlvs 100/4 101/1 106/1 8107/24 108/1 810a/0 109/1", text)
        self.assertNotIn("v6head", text)
        self.assertNotIn("adde", text)
        self.assertIn("matched 0", text)


for case in ("early_other", "early_exact", "other_up", "stale", "other_down", "exact_down",
             "other_sim", "other_mtu", "exact_mtu", "siblings", "held", "abandoned", "old_epoch"):
    setattr(WdsInterfaceOwner, "test_" + case, lambda self, case=case: self.run_case(case))


if __name__ == "__main__":
    unittest.main()

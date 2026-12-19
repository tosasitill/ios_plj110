"""Malformed control retries must pass through the real QMI entry fence, not only plj110c_request."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class VoiceEntry(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = (ROOT / "plj110/kernel/src/iokit/Kernel/arm/PLJ110QMIAT.inc").read_text()

        def part(begin, end):
            first = source.index(begin)
            return source[first:source.index(end, first)]

        # Keep the complete pre-validation path, including generic reject. Non-VOICE
        # owners cannot own this service. Valid fixtures go to the real CALL handler.
        code = r"""
#define main original_call_main
#include "call_bridge_host.cpp"
#undef main
constexpr unsigned PLJ110Q_REQ=1024,PLJ110Q_BAD=1;
static bool plj110m_read_repeated_wire(...){return false;}
static bool plj110m_ack_repeated(...){return false;}
static bool plj110m_send_repeated_wire(...){return false;}
static bool plj110m_storage_repeated_wire(...){return false;}
static bool plj110r_repeated(...){return false;}
static void plj110bb_reply_error(uint32_t,uint32_t,const uint8_t *,unsigned,uint16_t error){
 qmi_replies++;qmi_error=error;
}
""" + part("static uint16_t plj110q_u16(", "static uint32_t plj110q_u32(") + \
            part("static bool plj110q_valid(", "static plj110q_view plj110q_tlv(") + \
            part("static void plj110q_reject(uint32_t local,", "/* NAS 0x0073") + \
            part("static void plj110q_send(", " plj110q_client &c=plj110q_clients[slot];") + r"""
 assert(service==9&&id);assert(plj110c_request(local,port,req,len));
}
int main(int argc,char **argv){
 assert(argc==2);plj110c_cmd_init.held=true;plj110c_init[0].held=plj110c_init[1].held=true;plj110mi_online(1);
 bind_voice();
 unsigned id=atoi(argv[1]);uint8_t q[]={0,78,0,(uint8_t)id,0,4,0,1,1,0,7};
 auto submit=[&](){plj110q_send(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+9,q,sizeof(q));};
 if(id==3){
  register_begin();q[1]=90;
 }else if(id==0x22){
  uint8_t p[704];incoming(p);plj110cw_scalar(p+16,0x100,7,4);plj110mi_rx(p,64);
  identity_progress(p,0,7,20,1,"456",1);plj110mi_rx(p,512);
  submit();assert(plj110c_answer_job.stage==1&&plj110c_answer_job.token);
 }else{
  rx_progress(130,7,0);rx_progress(132);
  if(id==0x31){
   q[10]=8;publish_outbound_list();
  }
  submit();assert(plj110c_end_job.stage==1&&plj110c_end_job.token);
 }
 assert(!writes&&!qmi_replies);
 q[8]=2;assert(!plj110q_valid(q,sizeof(q))); // truncated TLV, not just missing operation data
 // No policy expansion: foreign node, another client, or recycled QMUX
 // generation must still reach the normal reject path.
 plj110q_send(CBQ_PORT_BASE,PLJ110BB_NODE+1,PLJ110BB_PORT_BASE+9,q,sizeof(q));
 plj110q_send(CBQ_PORT_BASE+1,PLJ110BB_NODE,PLJ110BB_PORT_BASE+9,q,sizeof(q));
 call_bridge_generation[0]++;submit();call_bridge_generation[0]--;
 assert(!writes&&qmi_replies==3&&qmi_error==PLJ110Q_BAD);qmi_replies=0;
 call_batch_accept=false;submit();submit();
 assert(!writes&&!qmi_replies);
 if(id==3){
  assert(plj110c_reg_wait[0][0].answered);
  call_batch_accept=true;plj110c_response_poll();
  assert(qmi_replies==1&&qmi_error==PLJ110Q_ARG&&!plj110c_clients[0].registered);
  qmi_replies=0;
 }else{
  auto &j=plj110c_end_job;
  assert(id==0x22?plj110c_answer_job.id==7&&plj110c_answer_job.token:j.id==7&&j.token);
  uint64_t lease=id==0x22?plj110c_answer_job.reply:j.reply;
  plj110c_response_decide(lease,PLJ110Q_NOT_READY);plj110c_response_poll();
  plj110c_end_job.used=false;plj110c_answer_job.used=false;
  submit();assert(!writes&&!qmi_replies); // response still owns transaction
  call_batch_accept=true;plj110c_response_poll();assert(qmi_replies==1&&qmi_error==PLJ110Q_NOT_READY);
  qmi_replies=0;
 }
 q[1]++;submit();assert(!writes&&qmi_replies==1&&qmi_error==PLJ110Q_BAD);
}
"""
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        src = Path(tmp.name) / "voice.cpp"
        cls.exe = Path(tmp.name) / "voice"
        src.write_text(code)
        subprocess.run(["c++", "-std=c++17", "-O1", "-fsanitize=address,undefined",
                        "-I", str(ROOT / "plj110/tools/tests"), str(src), "-o", str(cls.exe)], check=True)

    def test_reuse(self):
        for operation in (3, 0x21, 0x22, 0x31):
            with self.subTest(operation=hex(operation)):
                p = subprocess.run([str(self.exe), str(operation)], capture_output=True, text=True)
                self.assertEqual(p.returncode, 0, p.stdout + p.stderr)


if __name__ == "__main__":
    unittest.main()

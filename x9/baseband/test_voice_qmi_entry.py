"""Malformed control retries must pass through the real QMI entry fence, not only x9c_request."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class VoiceEntry(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = (ROOT / "x9/kernel/src/iokit/Kernel/arm/X9QMIAT.inc").read_text()

        def part(begin, end):
            first = source.index(begin)
            return source[first:source.index(end, first)]

        # Keep the complete pre-validation path, including generic reject. Non-VOICE
        # owners cannot own this service. Valid fixtures go to the real CALL handler.
        code = r"""
#define main original_call_main
#include "call_bridge_host.cpp"
#undef main
constexpr unsigned X9Q_REQ=1024,X9Q_BAD=1;
static bool x9m_read_repeated_wire(...){return false;}
static bool x9m_ack_repeated(...){return false;}
static bool x9m_send_repeated_wire(...){return false;}
static bool x9m_storage_repeated_wire(...){return false;}
static bool x9r_repeated(...){return false;}
static void x9bb_reply_error(uint32_t,uint32_t,const uint8_t *,unsigned,uint16_t error){
 qmi_replies++;qmi_error=error;
}
""" + part("static uint16_t x9q_u16(", "static uint32_t x9q_u32(") + \
            part("static bool x9q_valid(", "static x9q_view x9q_tlv(") + \
            part("static void x9q_reject(uint32_t local,", "/* NAS 0x0073") + \
            part("static void x9q_send(", " x9q_client &c=x9q_clients[slot];") + r"""
 assert(service==9&&id);assert(x9c_request(local,port,req,len));
}
int main(int argc,char **argv){
 assert(argc==2);x9c_cmd_init.held=true;x9c_init[0].held=x9c_init[1].held=true;x9mi_online(1);
 bind_voice();
 unsigned id=atoi(argv[1]);uint8_t q[]={0,78,0,(uint8_t)id,0,4,0,1,1,0,7};
 auto submit=[&](){x9q_send(CBQ_PORT_BASE,X9BB_NODE,X9BB_PORT_BASE+9,q,sizeof(q));};
 if(id==3){
  register_begin();q[1]=90;
 }else if(id==0x22){
  uint8_t p[704];incoming(p);x9cw_scalar(p+16,0x100,7,4);x9mi_rx(p,64);
  identity_progress(p,0,7,20,1,"456",1);x9mi_rx(p,512);
  submit();assert(x9c_answer_job.stage==1&&x9c_answer_job.token);
 }else{
  rx_progress(130,7,0);rx_progress(132);
  if(id==0x31){
   q[10]=8;auto &c=x9c_clients[0];c.calllist_valid=true;
   c.calllist_epoch=x9_mc_outbound.epoch;c.calllist_id=7;
  }
  submit();assert(x9c_end_job.stage==1&&x9c_end_job.token);
 }
 assert(!writes&&!qmi_replies);
 q[8]=2;assert(!x9q_valid(q,sizeof(q))); // truncated TLV, not just missing operation data
 // No policy expansion: foreign node, another client, or recycled QMUX
 // generation must still reach the normal reject path.
 x9q_send(CBQ_PORT_BASE,X9BB_NODE+1,X9BB_PORT_BASE+9,q,sizeof(q));
 x9q_send(CBQ_PORT_BASE+1,X9BB_NODE,X9BB_PORT_BASE+9,q,sizeof(q));
 call_bridge_generation[0]++;submit();call_bridge_generation[0]--;
 assert(!writes&&qmi_replies==3&&qmi_error==X9Q_BAD);qmi_replies=0;
 call_batch_accept=false;submit();submit();
 assert(!writes&&!qmi_replies);
 if(id==3){
  assert(x9c_reg_wait[0][0].answered);
  call_batch_accept=true;x9c_response_poll();
  assert(qmi_replies==1&&qmi_error==X9Q_ARG&&!x9c_clients[0].registered);
  qmi_replies=0;
 }else{
  auto &j=x9c_end_job;
  assert(id==0x22?x9c_answer_job.id==7&&x9c_answer_job.token:j.id==7&&j.token);
  uint64_t lease=id==0x22?x9c_answer_job.reply:j.reply;
  x9c_response_decide(lease,X9Q_NOT_READY);x9c_response_poll();
  x9c_end_job.used=false;x9c_answer_job.used=false;
  submit();assert(!writes&&!qmi_replies); // response still owns transaction
  call_batch_accept=true;x9c_response_poll();assert(qmi_replies==1&&qmi_error==X9Q_NOT_READY);
  qmi_replies=0;
 }
 q[1]++;submit();assert(!writes&&qmi_replies==1&&qmi_error==X9Q_BAD);
}
"""
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        src = Path(tmp.name) / "voice.cpp"
        cls.exe = Path(tmp.name) / "voice"
        src.write_text(code)
        subprocess.run(["c++", "-std=c++17", "-O1", "-fsanitize=address,undefined",
                        "-I", str(ROOT / "x9/tools/tests"), str(src), "-o", str(cls.exe)], check=True)

    def test_reuse(self):
        for operation in (3, 0x21, 0x22, 0x31):
            with self.subTest(operation=hex(operation)):
                p = subprocess.run([str(self.exe), str(operation)], capture_output=True, text=True)
                self.assertEqual(p.returncode, 0, p.stdout + p.stderr)


if __name__ == "__main__":
    unittest.main()

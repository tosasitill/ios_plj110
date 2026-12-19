"""WMS34/IMSA20: compile production admission and QMUX framing with only IOKit stubbed."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
QCOM = ROOT / "plj110/baseband/qcom/baseband"


class ReadReceipt(unittest.TestCase):
    def test_transfer(self):
        source = (QCOM / "coachz_baseband.cpp").read_text()
        start = source.index("static uint64_t bb_plj110_read_identity(")
        end = source.index("// Capture the actual QMUX allocation separately", start)
        code = r"""
#include <cassert>
#include <cstring>
#include "coachz_bb_qmux.h"
#include "plj110_sms_receipt.h"
#define BB_FRAME_MAX 65536
#define BB_QUEUE 2
#define CBH_QMUX1 0
#define CBH_QMUX2 1
static cbq_bridge bb_qmux;
struct Frame {unsigned len; uint8_t *p;};
struct bb_channel {Frame frames[2]; unsigned head,count,frames_out,bytes_out,frames_dropped,reads_waiting;};
static bb_channel bb_ch[2]; static int lock; static int *bb_lock=&lock; static void *bb_complete_call=nullptr;
static unsigned wakeups; static uint64_t now=1;
static void IOLockLock(int *){assert(!lock);lock++;}
static void IOLockUnlock(int *){assert(lock==1);lock--;}
static void IOLockWakeup(int *,bb_channel *,bool){assert(lock);wakeups++;}
static void thread_call_enter(void *){}
static void clock_get_uptime(uint64_t *t){assert(lock);*t=now;}
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *ns){*ns=t*1000000;}
""" + source[start:end] + r"""
int main(){
  assert(cbq_server_new(&bb_qmux,5,1,300,205)&&cbq_server_new(&bb_qmux,0x21,1,300,233));
  assert(cbq_client_alloc(&bb_qmux,0,5)==0&&cbq_client_alloc(&bb_qmux,1,0x21)==1);
  uint8_t smsc[23]={2,6,0,0x34,0,16,0,2,4,0,0,0,0,0,1,6,0,'1','4','5',2,'0','1'};
  uint8_t ims[21]={2,7,0,0x20,0,14,0,2,4,0,0,0,0,0,0x12,4,0,2,0,0,0};
  uint8_t error[14]={2,8,0,0x20,0,7,0,2,4,0,1,0,16,0},buffers[3][64]={};
  auto send=[&](unsigned slot,unsigned service,const uint8_t *p,unsigned n,unsigned index=0){
    return bb_plj110_read_result(CBQ_PORT_BASE+slot,300,service,1,p,n,buffers[index],CBQ_HDR+n,10);
  };
  assert(!bb_plj110_read_identity(CBQ_PORT_BASE,301,5));
  assert(!bb_plj110_read_identity(CBQ_PORT_BASE,300,0x21));
  assert(bb_plj110_read_identity(CBQ_PORT_BASE+1,300,0x21)==1);
  assert(!send(0,0x21,ims,21)&&!send(0,5,ims,21)&&!send(1,0x21,smsc,23));
  smsc[20]=3;assert(!send(0,5,smsc,23));smsc[20]=2;
  smsc[22]='x';assert(!send(0,5,smsc,23));smsc[22]='1';
  ims[17]=1;assert(!send(1,0x21,ims,21));ims[17]=2;
  ims[14]=0x11;assert(!send(1,0x21,ims,21));ims[14]=0x12;
  bb_ch[0].count=2;assert(!send(0,5,smsc,23)&&bb_ch[0].frames_dropped==1&&!wakeups);
  bb_ch[0].count=0;
  bb_qmux.client[1].generation++;assert(!send(1,0x21,ims,21));bb_qmux.client[1].generation--;
  bb_qmux.client[1].release_pending=1;assert(!send(1,0x21,ims,21));bb_qmux.client[1].release_pending=0;
  assert(send(0,5,smsc,23)&&send(1,0x21,ims,21,1));
  assert(bb_ch[0].count==1&&bb_ch[1].count==1&&wakeups==2);
  assert(bb_ch[0].frames[0].p==buffers[0]&&buffers[0][4]==5&&!memcmp(buffers[0]+6,smsc,23));
  assert(bb_ch[1].frames[0].p==buffers[1]&&buffers[1][4]==0x21&&!memcmp(buffers[1]+6,ims,21));
  now=10;assert(!send(1,0x21,ims,21,2)&&!send(0,5,smsc,23,2)&&wakeups==2);
  assert(send(1,0x21,error,14,2)&&bb_ch[1].count==2&&wakeups==3&&!lock);
}
"""
        with tempfile.TemporaryDirectory() as directory:
            src = Path(directory) / "test.cpp"
            exe = Path(directory) / "test"
            src.write_text(code)
            subprocess.run(["c++", "-std=c++17", "-Wall", "-Werror", "-fsanitize=address,undefined",
                            "-I", str(ROOT / "plj110/kernel/src/bsd/dev"), "-I", str(QCOM),
                            str(src), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()

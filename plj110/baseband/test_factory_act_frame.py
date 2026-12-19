#!/usr/bin/env python3
"""Factory IMS ACT (0201) byte-exactness: drive the real plj110m_factory_poll
(PLJ110Messages.inc) with the real plj110w_frame (PLJ110WDS.inc) and captured
transport stubs, and compare the submitted stage-4 frame byte for byte
against the factory DATA_ACT_CALL_REQ for APN ims (radio-baseline.txt
2026-11-15 18:38:15.635, TXID 034c). The baseline logcat dump truncates
at 478 B; the wire frame is 720 B (header payload len 704). Bytes
12..13 (txid) are stamped by the bridge at submit time, so the factory
copy is compared with those two bytes zeroed. The one content byte the
old construction got wrong: URSP descriptor +414 prot_id_next_hdr,
factory 0xff (unspecified), was 0x00 -- the MD answered 0x15000A."""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
MESSAGES = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110Messages.inc'
WDS = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110WDS.inc'
FACTORY_B_HEX = '8419542400000000010001024C03C0020F0104000000000002010400020000000A010100030000000D01A00200030000696D730000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000FF00000000000000000000000000000000000000'


class FactoryActFrame(unittest.TestCase):
    def compile_run(self, code):
        with tempfile.TemporaryDirectory() as tmp:
            src = pathlib.Path(tmp) / 'test.cpp'
            exe = pathlib.Path(tmp) / 'test'
            src.write_text(code)
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Werror', str(src), '-o', str(exe)], check=True)
            return subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout

    def test_source_pins_factory_fill(self):
        self.assertIn('td[414]=0xff', MESSAGES.read_text())

    def test_act_frame_byte_exact(self):
        wds = WDS.read_text()
        w0 = wds.index('struct plj110w_frame {')
        w1 = wds.index('/* P-CSCF lists decoded', w0)
        msg = MESSAGES.read_text()
        m0 = msg.index('static void plj110m_factory_ims_bytes(')
        m1 = msg.index('static bool plj110m_diag_storage_busy(', m0)
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>
static unsigned plj110q_u16(const uint8_t *p){return p[0]|((unsigned)p[1]<<8);}
static uint32_t plj110q_u32(const uint8_t *p){return p[0]|((unsigned)p[1]<<8)|((unsigned)p[2]<<16)|((unsigned)p[3]<<24);}
static const unsigned PLJ110_MIPC_FRAME_MAX=4096;
struct plj110q_view { const uint8_t *p; unsigned n; };
uint64_t plj110_md_mipc_submit(const uint8_t *p,uint32_t n);
''' + wds[w0:w1] + r'''
struct plj110m_sim { unsigned ims_stage=0, fx_stage=0; uint64_t fx_token=0, fx_deadline=0; bool ims_hold=false, fx_hold=false, fx_pre=false, fx_cfg=false, fx_dds=false, fx_data=false; bool fx_act_open=false, fx_barrier_noted=false; uint64_t fx_local_since=0; bool fx_local_noted=false; uint64_t fx_act_next=0, fx_wait_since=0; unsigned fx_act_tries=0; bool fx_wait_noted=false, fx_camp_noted=false, fx_wait_over=false; };
plj110m_sim plj110m_sims[2];
struct plj110w_pcscf_list { uint8_t v4_count=0, v6_count=0; uint8_t v4[4][4]={}; uint8_t v6[4][16]={}; };
plj110w_pcscf_list plj110w_pcscf_lists[2];
void plj110w_pcscf_publish(unsigned, const uint8_t*, unsigned){}
bool plj110w_control_ready=true;
bool plj110m_factory_enabled(){return true;}
bool plj110m_factory_cfg211(){return true;}
bool plj110m_factory_act_barrier(){return false;}
bool act_wait_on=false; bool camped=true;
bool plj110m_factory_act_wait(){return act_wait_on;}
bool plj110c_sim_camped(unsigned,unsigned *r){if(camped)*r=4096;return camped;}
bool plj110m_factory_dds_cfg(){return false;}
bool plj110m_factory_data_act_first(){return false;}
bool plj110m_fx_dds_pending(const plj110m_sim&,unsigned){return false;}
static char plj110w_last_dnn[2][101];
bool plj110w_apn(const uint8_t*,unsigned){return true;}
unsigned plj110_md_sim_count(){return 2;}
bool plj110_md_mipc_online(){return true;}
uint64_t plj110q_ms(){return 1000;}
static uint64_t next_tok=100;
static unsigned sub_id[256], sub_mask[256];
static uint8_t act_frame[3][1024]; static unsigned act_n[3];
static uint8_t pre_frame[3][64]; static unsigned pre_n[3];
static uint8_t cfg_frame[3][64]; static unsigned cfg_n[3];
static unsigned ord_id[128], ord_mask[128], ord_count;
uint64_t plj110_md_mipc_submit(const uint8_t *p,uint32_t n){
 uint64_t t=next_tok++;
 unsigned id=plj110q_u16(p+10);
 sub_id[t]=id; sub_mask[t]=p[8];
 if(id==0x201){memcpy(act_frame[p[8]],p,n);act_n[p[8]]=n;}
 if(id==0x21b){memcpy(pre_frame[p[8]],p,n);pre_n[p[8]]=n;}
 if(id==0x211){memcpy(cfg_frame[p[8]],p,n);cfg_n[p[8]]=n;}
 ord_id[ord_count]=id;ord_mask[ord_count]=p[8];ord_count++;
 return t;
}
int plj110_md_mipc_take(uint64_t token, uint8_t *p, unsigned room, unsigned *n){
 unsigned id=sub_id[token], mask=sub_mask[token], cnf=id+1;
 uint8_t b[64]; memset(b,0,sizeof(b));
 b[0]=0x84;b[1]=0x19;b[2]=0x54;b[3]=0x24;b[8]=(uint8_t)mask;
 b[10]=(uint8_t)cnf;b[11]=(uint8_t)(cnf>>8);
 unsigned at=16;
 b[at]=0;b[at+1]=0;b[at+2]=4;b[at+3]=0; at+=8;
 if(cnf==0xa03){ static const uint8_t cache[6]={3,3,0,0,1,1};
  b[at]=0x00;b[at+1]=0x01;b[at+2]=6;b[at+3]=0; memcpy(b+at+4,cache,6); at+=16; }
 b[14]=(uint8_t)(at-16); b[15]=(uint8_t)((at-16)>>8);
 memcpy(p,b,at); *n=at; (void)room; return 1;
}
''' + msg[m0:m1] + r'''
static int hexval(char c){return c<='9'?c-'0':c<='F'?c-'A'+10:c-'a'+10;}
int main(){
 static const char *hex=FACTORY_B_HEX_PLACEHOLDER;
 uint8_t want[478];
 for(unsigned i=0;i<478;i++)want[i]=(uint8_t)(hexval(hex[2*i])*16+hexval(hex[2*i+1]));
 want[12]=0; want[13]=0;
 static uint8_t p[2048];
 unsigned unused_v=0; (void)plj110w_byte(p,0,0,unused_v);
 plj110m_sims[0].ims_stage=4; plj110m_sims[1].ims_stage=4;
 for(int i=0;i<24;i++)plj110m_factory_poll(p,sizeof(p));
 assert(plj110m_sims[0].fx_stage==6&&plj110m_sims[1].fx_stage==6);
 assert(!plj110m_sims[0].fx_hold&&!plj110m_sims[1].fx_hold);
 for(unsigned mask=1;mask<=2;mask++){
  assert(act_n[mask]==720);
  const uint8_t *f=act_frame[mask];
  assert(f[8]==mask&&plj110q_u16(f+10)==0x201);
  assert((f[14]|(f[15]<<8))==704);
  want[8]=(uint8_t)mask;
  assert(!memcmp(f,want,478));
  for(unsigned i=478;i<720;i++)assert(f[i]==0);
 }
 for(unsigned mask=1;mask<=2;mask++){
  /* 021b DATA_RETRY_TIMER prelude: the real frame must match the WDS
   * MODE=1 construction and the pinned bridge admission shape
   * (n == 24+((k+11)&~7) for APN len k=4, zero padding). */
  assert(pre_n[mask]==32&&pre_n[mask]==24+((4+11)&~7u));
  const uint8_t *f=pre_frame[mask];
  assert(f[0]==0x84&&f[1]==0x19&&f[2]==0x54&&f[3]==0x24&&f[8]==mask&&plj110q_u16(f+10)==0x21b);
  assert((f[14]|(f[15]<<8))==16);
  assert(plj110q_u16(f+16)==0x100&&plj110q_u16(f+18)==1&&f[20]==1&&!f[21]&&!f[22]&&!f[23]);
  assert(plj110q_u16(f+24)==0x101&&plj110q_u16(f+26)==4&&!memcmp(f+28,"ims",4));
 }
 for(unsigned mask=1;mask<=2;mask++){
  /* 0211 DATA_SET_CONFIG: the real frame must match the WDS CONFIG
   * construction and the pinned bridge admission shape (40 B:
   * MOBILE_DATA100 u8 1, DATA_ROAMING101 u8 1, IMS_TEST_MODE103 u8 0,
   * in that order, zero padding). */
  assert(cfg_n[mask]==40);
  const uint8_t *f=cfg_frame[mask];
  assert(f[0]==0x84&&f[1]==0x19&&f[2]==0x54&&f[3]==0x24&&f[8]==mask&&plj110q_u16(f+10)==0x211);
  assert((f[14]|(f[15]<<8))==24);
  assert(plj110q_u16(f+16)==0x100&&plj110q_u16(f+18)==1&&f[20]==1&&!f[21]&&!f[22]&&!f[23]);
  assert(plj110q_u16(f+24)==0x101&&plj110q_u16(f+26)==1&&f[28]==1&&!f[29]&&!f[30]&&!f[31]);
  assert(plj110q_u16(f+32)==0x103&&plj110q_u16(f+34)==1&&!f[36]&&!f[37]&&!f[38]&&!f[39]);
 }
 /* Per-SIM submit order: 0211 -> 021b -> 0201, each immediately
  * preceding the next. */
 for(unsigned mask=1;mask<=2;mask++){
  unsigned prev=0; bool seen=false, seenb=false;
  for(unsigned i=0;i<ord_count;i++)if(ord_mask[i]==mask){
   if(ord_id[i]==0x21b){assert(prev==0x211);seenb=true;}
   if(ord_id[i]==0x201){assert(prev==0x21b);seen=true;}
   prev=ord_id[i];}
  assert(seen&&seenb);
 }
 for(unsigned i=0;i<720;i++)if(i!=8)assert(act_frame[1][i]==act_frame[2][i]);
 printf("factory-act-frame ok\n");}
'''
        code = code.replace('FACTORY_B_HEX_PLACEHOLDER', '"' + FACTORY_B_HEX + '"')
        out = self.compile_run(code)
        self.assertIn('factory-act-frame ok', out)
        self.assertIn('PLJ110 FACTORY: SIM1 IMS data call accepted by modem', out)
        self.assertIn('PLJ110 FACTORY: SIM1 DATA_RETRY_TIMER ims accepted; ACT follows', out)
        self.assertIn('PLJ110 FACTORY: SIM2 DATA_RETRY_TIMER ims accepted; ACT follows', out)
        self.assertIn('PLJ110 FACTORY: SIM2 IMS data call accepted by modem', out)
        self.assertIn('PLJ110 FACTORY: SIM1 DATA_SET_CONFIG accepted; RETRY_TIMER follows', out)
        self.assertIn('PLJ110 FACTORY: SIM2 DATA_SET_CONFIG accepted; RETRY_TIMER follows', out)


if __name__ == '__main__':
    unittest.main()

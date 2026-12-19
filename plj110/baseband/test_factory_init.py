#!/usr/bin/env python3
"""Exercise the factory-init replay (IMS config writer + feature bytes)."""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'plj110/kernel/src/iokit/Kernel/arm/PLJ110Messages.inc'


class FactoryInit(unittest.TestCase):
    def compile_run(self, code):
        with tempfile.TemporaryDirectory() as tmp:
            src = pathlib.Path(tmp) / 'test.cpp'
            exe = pathlib.Path(tmp) / 'test'
            src.write_text(code)
            subprocess.run(['c++', '-std=c++17', '-Wall', '-Werror', str(src), '-o', str(exe)], check=True)
            return subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout

    def test_factory_sequence_bytes_and_hold(self):
        source = SOURCE.read_text()
        b0 = source.index('static void plj110m_factory_ims_bytes(')
        b1 = source.index('static bool plj110m_diag_storage_busy(', b0)
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>
struct plj110m_sim { unsigned ims_stage=0, fx_stage=0; uint64_t fx_token=0, fx_deadline=0; bool ims_hold=false, fx_hold=false, fx_pre=false, fx_cfg=false, fx_dds=false, fx_data=false; bool fx_act_open=false, fx_barrier_noted=false; uint64_t fx_local_since=0; bool fx_local_noted=false; uint64_t fx_act_next=0, fx_wait_since=0; unsigned fx_act_tries=0; bool fx_wait_noted=false, fx_camp_noted=false, fx_wait_over=false; };
plj110m_sim plj110m_sims[2];
struct plj110w_pcscf_list { uint8_t v4_count=0, v6_count=0; uint8_t v4[4][4]={}; uint8_t v6[4][16]={}; };
plj110w_pcscf_list plj110w_pcscf_lists[2];
void plj110w_pcscf_publish(unsigned, const uint8_t*, unsigned){} bool plj110w_control_ready=true; bool factory_on=true; uint64_t clock_ms=1, next_token=1;
bool plj110m_factory_enabled(){return factory_on;}
bool cfg211_on=true; bool barrier_on=false;
bool plj110m_factory_cfg211(){return cfg211_on;}
bool plj110m_factory_act_barrier(){return barrier_on;}
bool act_wait_on=false; bool camped=true;
bool plj110m_factory_act_wait(){return act_wait_on;}
bool plj110c_sim_camped(unsigned,unsigned *r){if(camped)*r=4096;return camped;}
bool plj110m_factory_dds_cfg(){return false;}
bool plj110m_factory_data_act_first(){return false;}
bool plj110m_fx_dds_pending(const plj110m_sim&,unsigned){return false;}
static char plj110w_last_dnn[2][101];
bool plj110w_apn(const uint8_t*,unsigned){return true;}
unsigned plj110_md_sim_count(){return 2;} bool plj110_md_mipc_online(){return true;} uint64_t plj110q_ms(){return clock_ms;}
struct Rec { unsigned id=0, mask=0, tag102[6]={}, has102=0, word100=99, byte100=99, tlv100len=0; unsigned word102=99, byte10a=99, byte101=99, byte103=99, tlv10dlen=0; uint8_t td_head[8]={}; unsigned tlv101len=0; uint8_t apn101[8]={}; };
Rec recs[64]; unsigned count=0; uint64_t tok_req[64]={}; unsigned tok_sim[64]={}; int reject_sim=-1; unsigned reject_id=0; int fail_sim=-1; unsigned fail_id=0; int fail_times=0;
struct plj110w_frame { unsigned id, mask; Rec *r;
 plj110w_frame(unsigned i, unsigned m):id(i),mask(m){r=&recs[count];r->id=i;r->mask=m;}
 void tlv(unsigned tag, const void *v, unsigned len){ if(tag==0x102&&len==6){r->has102=1;memcpy(r->tag102,v,6);} if(tag==0x100)r->tlv100len=len; if(tag==0x101){r->tlv101len=len;memcpy(r->apn101,v,len<8?len:8);} if(tag==0x10d){r->tlv10dlen=len;memcpy(r->td_head,v,8);} }
 void byte(unsigned tag, uint8_t v){ if(tag==0x100)r->byte100=v; if(tag==0x101)r->byte101=v; if(tag==0x103)r->byte103=v; if(tag==0x10a)r->byte10a=v; }
 void word(unsigned tag, uint32_t v){ if(tag==0x100)r->word100=v; if(tag==0x102)r->word102=v; }
 uint64_t submit(){ if(fail_times>0&&fail_sim==(int)((mask==1)?0:1)&&fail_id==id){fail_times--;count++;return 0;} count++; uint64_t t=next_token++; tok_req[t]=id; tok_sim[t]=(mask==1)?0:1; return t; } };
uint8_t answer[64]; unsigned answer_for=0;
int plj110_md_mipc_take(uint64_t token, uint8_t *p, unsigned, unsigned *n){
 unsigned req=tok_req[token]; unsigned sim=tok_sim[token]; memset(answer,0,sizeof(answer));
 answer[8]=(uint8_t)(1u<<sim); unsigned cnf=req+1; answer[10]=(uint8_t)cnf; answer[11]=(uint8_t)(cnf>>8);
 answer[2]=(reject_sim==(int)sim&&reject_id==req)?1:0;
 memcpy(p,answer,32); *n=32; return 1; }
bool plj110w_wire(const uint8_t*, unsigned){return true;}
unsigned plj110q_u16(const uint8_t *p){return p[0]|(p[1]<<8);}
bool plj110w_word(const uint8_t *p, unsigned, unsigned, unsigned &v){v=p[2];return true;}
struct plj110q_view {const uint8_t *p; unsigned n;};
uint8_t cache[6]={3,3,0,0,1,1};
plj110q_view plj110w_tlv(const uint8_t*, unsigned, unsigned tag){return tag==0x100?plj110q_view{cache,6}:plj110q_view{nullptr,0};}
''' + source[b0:b1] + r'''
int main(){uint8_t p[64]={};
 uint8_t out[6]; plj110m_factory_ims_bytes(out); assert(!memcmp(out,"\x03\x03\x00\x00\x01\x01",6));
 factory_on=false; plj110m_factory_poll(p,sizeof(p)); assert(count==0);
 factory_on=true; plj110m_sims[0].ims_stage=4; plj110m_sims[1].ims_stage=4;
 for(int i=0;i<16;i++)plj110m_factory_poll(p,sizeof(p));
 unsigned ids1[8], ids2[8]; unsigned n1=0, n2=0;
 for(unsigned i=0;i<count;i++)(recs[i].mask==1?ids1[n1++]:ids2[n2++])=recs[i].id;
 assert(n1==7&&ids1[0]==0xa1c&&ids1[1]==0xa18&&ids1[2]==0xa00&&ids1[3]==0x211&&ids1[4]==0x21b&&ids1[5]==0x201&&ids1[6]==0xa02);
 assert(n2==6&&ids2[0]==0xa18&&ids2[1]==0xa00&&ids2[2]==0x211&&ids2[3]==0x21b&&ids2[4]==0x201&&ids2[5]==0xa02);
 for(unsigned i=0;i<count;i++)if(recs[i].id==0xa00){assert(recs[i].has102&&!memcmp(recs[i].tag102,"\x03\x03\x00\x00\x01\x01",6));assert(recs[i].word100==0);}
 for(unsigned i=0;i<count;i++)if(recs[i].id==0xa1c)assert(recs[i].tlv100len==64);
assert(plj110m_sims[0].fx_stage==6&&plj110m_sims[1].fx_stage==6);
 for(unsigned i=0;i<count;i++)if(recs[i].id==0x21b){assert(recs[i].byte100==1);assert(recs[i].tlv101len==4);assert(!memcmp(recs[i].apn101,"ims",4));}
 for(unsigned i=0;i<count;i++)if(recs[i].id==0x211){assert(recs[i].byte100==1);assert(recs[i].byte101==1);assert(recs[i].byte103==0);}
 for(unsigned i=0;i<count;i++)if(recs[i].id==0x201){assert(recs[i].word102==2);assert(recs[i].byte10a==3);assert(recs[i].tlv10dlen==672);assert(recs[i].td_head[1]==3&&!memcmp(recs[i].td_head+4,"ims",3));}
 /* Rejection of the config write holds that SIM without retry. */
 count=0; memset(recs,0,sizeof(recs)); memset(tok_req,0,sizeof(tok_req));
 plj110m_sims[0]=plj110m_sim{}; plj110m_sims[1]=plj110m_sim{}; plj110m_sims[0].ims_stage=4; plj110m_sims[1].ims_stage=4;
 reject_sim=1; reject_id=0xa00;
 for(int i=0;i<16;i++)plj110m_factory_poll(p,sizeof(p));
 assert(plj110m_sims[1].fx_hold&&plj110m_sims[1].fx_stage==3);
 assert(plj110m_sims[0].fx_stage==6);
 printf("factory-init ok\n");}
'''
        out = self.compile_run(code)
        self.assertIn('factory-init ok', out)
        self.assertIn('PLJ110 FACTORY: SIM1 IMS config accepted by modem', out)
        self.assertIn('PLJ110 FACTORY: SIM1 DATA_RETRY_TIMER ims accepted; ACT follows', out)
        self.assertIn('PLJ110 FACTORY: SIM2 DATA_RETRY_TIMER ims accepted; ACT follows', out)
        self.assertIn('PLJ110 FACTORY: SIM1 DATA_SET_CONFIG accepted; RETRY_TIMER follows', out)
        self.assertIn('PLJ110 FACTORY: SIM2 DATA_SET_CONFIG accepted; RETRY_TIMER follows', out)
        self.assertIn('feature cache after write raw=030300000101', out)


    def test_local_rejection_retry_and_budget(self):
        source = SOURCE.read_text()
        b0 = source.index('static void plj110m_factory_ims_bytes(')
        b1 = source.index('static bool plj110m_diag_storage_busy(', b0)
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>
struct plj110m_sim { unsigned ims_stage=0, fx_stage=0; uint64_t fx_token=0, fx_deadline=0; bool ims_hold=false, fx_hold=false, fx_pre=false, fx_cfg=false, fx_dds=false, fx_data=false; bool fx_act_open=false, fx_barrier_noted=false; uint64_t fx_local_since=0; bool fx_local_noted=false; uint64_t fx_act_next=0, fx_wait_since=0; unsigned fx_act_tries=0; bool fx_wait_noted=false, fx_camp_noted=false, fx_wait_over=false; };
plj110m_sim plj110m_sims[2];
struct plj110w_pcscf_list { uint8_t v4_count=0, v6_count=0; uint8_t v4[4][4]={}; uint8_t v6[4][16]={}; };
plj110w_pcscf_list plj110w_pcscf_lists[2];
void plj110w_pcscf_publish(unsigned, const uint8_t*, unsigned){} bool plj110w_control_ready=true; bool factory_on=true; uint64_t clock_ms=1, next_token=1;
bool plj110m_factory_enabled(){return factory_on;}
bool cfg211_on=true; bool barrier_on=false;
bool plj110m_factory_cfg211(){return cfg211_on;}
bool plj110m_factory_act_barrier(){return barrier_on;}
bool act_wait_on=false; bool camped=true;
bool plj110m_factory_act_wait(){return act_wait_on;}
bool plj110c_sim_camped(unsigned,unsigned *r){if(camped)*r=4096;return camped;}
bool plj110m_factory_dds_cfg(){return false;}
bool plj110m_factory_data_act_first(){return false;}
bool plj110m_fx_dds_pending(const plj110m_sim&,unsigned){return false;}
static char plj110w_last_dnn[2][101];
bool plj110w_apn(const uint8_t*,unsigned){return true;}
unsigned plj110_md_sim_count(){return 2;} bool plj110_md_mipc_online(){return true;} uint64_t plj110q_ms(){return clock_ms;}
struct Rec { unsigned id=0, mask=0, tag102[6]={}, has102=0, word100=99, byte100=99, tlv100len=0; unsigned word102=99, byte10a=99, byte101=99, byte103=99, tlv10dlen=0; uint8_t td_head[8]={}; unsigned tlv101len=0; uint8_t apn101[8]={}; };
Rec recs[64]; unsigned count=0; uint64_t tok_req[64]={}; unsigned tok_sim[64]={}; int reject_sim=-1; unsigned reject_id=0; int fail_sim=-1; unsigned fail_id=0; int fail_times=0;
struct plj110w_frame { unsigned id, mask; Rec *r;
 plj110w_frame(unsigned i, unsigned m):id(i),mask(m){r=&recs[count];r->id=i;r->mask=m;}
 void tlv(unsigned tag, const void *v, unsigned len){ if(tag==0x102&&len==6){r->has102=1;memcpy(r->tag102,v,6);} if(tag==0x100)r->tlv100len=len; if(tag==0x101){r->tlv101len=len;memcpy(r->apn101,v,len<8?len:8);} if(tag==0x10d){r->tlv10dlen=len;memcpy(r->td_head,v,8);} }
 void byte(unsigned tag, uint8_t v){ if(tag==0x100)r->byte100=v; if(tag==0x101)r->byte101=v; if(tag==0x103)r->byte103=v; if(tag==0x10a)r->byte10a=v; }
 void word(unsigned tag, uint32_t v){ if(tag==0x100)r->word100=v; if(tag==0x102)r->word102=v; }
 uint64_t submit(){ if(fail_times>0&&fail_sim==(int)((mask==1)?0:1)&&fail_id==id){fail_times--;count++;return 0;} count++; uint64_t t=next_token++; tok_req[t]=id; tok_sim[t]=(mask==1)?0:1; return t; } };
uint8_t answer[64]; unsigned answer_for=0;
int plj110_md_mipc_take(uint64_t token, uint8_t *p, unsigned, unsigned *n){
 unsigned req=tok_req[token]; unsigned sim=tok_sim[token]; memset(answer,0,sizeof(answer));
 answer[8]=(uint8_t)(1u<<sim); unsigned cnf=req+1; answer[10]=(uint8_t)cnf; answer[11]=(uint8_t)(cnf>>8);
 answer[2]=(reject_sim==(int)sim&&reject_id==req)?1:0;
 memcpy(p,answer,32); *n=32; return 1; }
bool plj110w_wire(const uint8_t*, unsigned){return true;}
unsigned plj110q_u16(const uint8_t *p){return p[0]|(p[1]<<8);}
bool plj110w_word(const uint8_t *p, unsigned, unsigned, unsigned &v){v=p[2];return true;}
struct plj110q_view {const uint8_t *p; unsigned n;};
uint8_t cache[6]={3,3,0,0,1,1};
plj110q_view plj110w_tlv(const uint8_t*, unsigned, unsigned tag){return tag==0x100?plj110q_view{cache,6}:plj110q_view{nullptr,0};}
''' + source[b0:b1] + r'''
int main(){uint8_t p[64]={};
 plj110m_sims[0].ims_stage=4; plj110m_sims[1].ims_stage=4;
 /* SIM2 stage 2 (0xa18) submit fails twice locally, then succeeds:
  * the stage must be kept and retried, never held. */
 fail_sim=1; fail_id=0xa18; fail_times=2;
 for(int i=0;i<24;i++)plj110m_factory_poll(p,sizeof(p));
 assert(!plj110m_sims[1].fx_hold&&plj110m_sims[1].fx_stage==6);
 assert(plj110m_sims[0].fx_stage==6);
 unsigned att=0; for(unsigned i=0;i<count;i++)if(recs[i].id==0xa18&&recs[i].mask==2)att++;
 assert(att==3);
 printf("retry-then-succeed ok\n");
 /* Budget: SIM1 stage 1 submit never succeeds; hold only once the
  * 30 s local-retry budget is exhausted, stage unchanged. */
 count=0; memset(recs,0,sizeof(recs)); memset(tok_req,0,sizeof(tok_req)); memset(tok_sim,0,sizeof(tok_sim));
 plj110m_sims[0]=plj110m_sim{}; plj110m_sims[1]=plj110m_sim{}; plj110m_sims[0].ims_stage=4; plj110m_sims[1].ims_stage=4;
 fail_sim=0; fail_id=0xa1c; fail_times=1000;
 clock_ms=1000;
 for(int i=0;i<12;i++)plj110m_factory_poll(p,sizeof(p));
 assert(plj110m_sims[1].fx_stage==6);
 assert(!plj110m_sims[0].fx_hold&&plj110m_sims[0].fx_stage==1);
 count=0; memset(recs,0,sizeof(recs));
 clock_ms=1000+10000; plj110m_factory_poll(p,sizeof(p));
 assert(!plj110m_sims[0].fx_hold&&plj110m_sims[0].fx_stage==1);
 clock_ms=1000+31000; plj110m_factory_poll(p,sizeof(p));
 assert(plj110m_sims[0].fx_hold&&plj110m_sims[0].fx_stage==1);
 printf("budget ok\n");}
'''
        out = self.compile_run(code)
        self.assertIn('retry-then-succeed ok', out)
        self.assertIn('budget ok', out)
        self.assertEqual(out.count('SIM2 stage 2 submit rejected locally; retry continues'), 1)
        self.assertEqual(out.count('SIM1 stage 1 submit rejected locally; retry continues'), 1)
        self.assertIn('PLJ110 FACTORY: SIM1 stage 1 submit retry budget exhausted; held', out)

    def test_retry_timer_rejection_holds(self):
        source = SOURCE.read_text()
        b0 = source.index('static void plj110m_factory_ims_bytes(')
        b1 = source.index('static bool plj110m_diag_storage_busy(', b0)
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>
struct plj110m_sim { unsigned ims_stage=0, fx_stage=0; uint64_t fx_token=0, fx_deadline=0; bool ims_hold=false, fx_hold=false, fx_pre=false, fx_cfg=false, fx_dds=false, fx_data=false; bool fx_act_open=false, fx_barrier_noted=false; uint64_t fx_local_since=0; bool fx_local_noted=false; uint64_t fx_act_next=0, fx_wait_since=0; unsigned fx_act_tries=0; bool fx_wait_noted=false, fx_camp_noted=false, fx_wait_over=false; };
plj110m_sim plj110m_sims[2];
struct plj110w_pcscf_list { uint8_t v4_count=0, v6_count=0; uint8_t v4[4][4]={}; uint8_t v6[4][16]={}; };
plj110w_pcscf_list plj110w_pcscf_lists[2];
void plj110w_pcscf_publish(unsigned, const uint8_t*, unsigned){} bool plj110w_control_ready=true; bool factory_on=true; uint64_t clock_ms=1, next_token=1;
bool plj110m_factory_enabled(){return factory_on;}
bool cfg211_on=true; bool barrier_on=false;
bool plj110m_factory_cfg211(){return cfg211_on;}
bool plj110m_factory_act_barrier(){return barrier_on;}
bool act_wait_on=false; bool camped=true;
bool plj110m_factory_act_wait(){return act_wait_on;}
bool plj110c_sim_camped(unsigned,unsigned *r){if(camped)*r=4096;return camped;}
bool plj110m_factory_dds_cfg(){return false;}
bool plj110m_factory_data_act_first(){return false;}
bool plj110m_fx_dds_pending(const plj110m_sim&,unsigned){return false;}
static char plj110w_last_dnn[2][101];
bool plj110w_apn(const uint8_t*,unsigned){return true;}
unsigned plj110_md_sim_count(){return 2;} bool plj110_md_mipc_online(){return true;} uint64_t plj110q_ms(){return clock_ms;}
struct Rec { unsigned id=0, mask=0, tag102[6]={}, has102=0, word100=99, byte100=99, tlv100len=0; unsigned word102=99, byte10a=99, byte101=99, byte103=99, tlv10dlen=0; uint8_t td_head[8]={}; unsigned tlv101len=0; uint8_t apn101[8]={}; };
Rec recs[64]; unsigned count=0; uint64_t tok_req[64]={}; unsigned tok_sim[64]={}; int reject_sim=-1; unsigned reject_id=0; int fail_sim=-1; unsigned fail_id=0; int fail_times=0;
struct plj110w_frame { unsigned id, mask; Rec *r;
 plj110w_frame(unsigned i, unsigned m):id(i),mask(m){r=&recs[count];r->id=i;r->mask=m;}
 void tlv(unsigned tag, const void *v, unsigned len){ if(tag==0x102&&len==6){r->has102=1;memcpy(r->tag102,v,6);} if(tag==0x100)r->tlv100len=len; if(tag==0x101){r->tlv101len=len;memcpy(r->apn101,v,len<8?len:8);} if(tag==0x10d){r->tlv10dlen=len;memcpy(r->td_head,v,8);} }
 void byte(unsigned tag, uint8_t v){ if(tag==0x100)r->byte100=v; if(tag==0x101)r->byte101=v; if(tag==0x103)r->byte103=v; if(tag==0x10a)r->byte10a=v; }
 void word(unsigned tag, uint32_t v){ if(tag==0x100)r->word100=v; if(tag==0x102)r->word102=v; }
 uint64_t submit(){ if(fail_times>0&&fail_sim==(int)((mask==1)?0:1)&&fail_id==id){fail_times--;count++;return 0;} count++; uint64_t t=next_token++; tok_req[t]=id; tok_sim[t]=(mask==1)?0:1; return t; } };
uint8_t answer[64]; unsigned answer_for=0;
int plj110_md_mipc_take(uint64_t token, uint8_t *p, unsigned, unsigned *n){
 unsigned req=tok_req[token]; unsigned sim=tok_sim[token]; memset(answer,0,sizeof(answer));
 answer[8]=(uint8_t)(1u<<sim); unsigned cnf=req+1; answer[10]=(uint8_t)cnf; answer[11]=(uint8_t)(cnf>>8);
 answer[2]=(reject_sim==(int)sim&&reject_id==req)?1:0;
 memcpy(p,answer,32); *n=32; return 1; }
bool plj110w_wire(const uint8_t*, unsigned){return true;}
unsigned plj110q_u16(const uint8_t *p){return p[0]|(p[1]<<8);}
bool plj110w_word(const uint8_t *p, unsigned, unsigned, unsigned &v){v=p[2];return true;}
struct plj110q_view {const uint8_t *p; unsigned n;};
uint8_t cache[6]={3,3,0,0,1,1};
plj110q_view plj110w_tlv(const uint8_t*, unsigned, unsigned tag){return tag==0x100?plj110q_view{cache,6}:plj110q_view{nullptr,0};}
''' + source[b0:b1] + r'''
int main(){uint8_t p[64]={};
 plj110m_sims[0].ims_stage=4; plj110m_sims[1].ims_stage=4;
 /* A modem CNF rejection of the 021b prelude holds stage 4 as before;
  * the ACT must never be sent for that SIM. */
 reject_sim=0; reject_id=0x21b;
 for(int i=0;i<16;i++)plj110m_factory_poll(p,sizeof(p));
 assert(plj110m_sims[0].fx_hold&&plj110m_sims[0].fx_stage==4);
 for(unsigned i=0;i<count;i++)assert(!(recs[i].id==0x201&&recs[i].mask==1));
 assert(plj110m_sims[1].fx_stage==6);
 printf("retry-timer-reject ok\n");}
'''
        out = self.compile_run(code)
        self.assertIn('retry-timer-reject ok', out)
        self.assertIn('PLJ110 FACTORY: SIM1 stage 4 rejected known 1 result 1; held', out)

    def test_act_waits_for_service_and_retries(self):
        source = SOURCE.read_text()
        b0 = source.index('static void plj110m_factory_ims_bytes(')
        b1 = source.index('static bool plj110m_diag_storage_busy(', b0)
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>
struct plj110m_sim { unsigned ims_stage=0, fx_stage=0; uint64_t fx_token=0, fx_deadline=0; bool ims_hold=false, fx_hold=false, fx_pre=false, fx_cfg=false, fx_dds=false, fx_data=false; bool fx_act_open=false, fx_barrier_noted=false; uint64_t fx_local_since=0; bool fx_local_noted=false; uint64_t fx_act_next=0, fx_wait_since=0; unsigned fx_act_tries=0; bool fx_wait_noted=false, fx_camp_noted=false, fx_wait_over=false; };
plj110m_sim plj110m_sims[2];
struct plj110w_pcscf_list { uint8_t v4_count=0, v6_count=0; uint8_t v4[4][4]={}; uint8_t v6[4][16]={}; };
plj110w_pcscf_list plj110w_pcscf_lists[2];
void plj110w_pcscf_publish(unsigned, const uint8_t*, unsigned){} bool plj110w_control_ready=true; bool factory_on=true; uint64_t clock_ms=1, next_token=1;
bool plj110m_factory_enabled(){return factory_on;}
bool cfg211_on=true; bool barrier_on=false;
bool plj110m_factory_cfg211(){return cfg211_on;}
bool plj110m_factory_act_barrier(){return barrier_on;}
bool act_wait_on=false; bool camped=true;
bool plj110m_factory_act_wait(){return act_wait_on;}
bool plj110c_sim_camped(unsigned,unsigned *r){if(camped)*r=4096;return camped;}
bool plj110m_factory_dds_cfg(){return false;}
bool plj110m_factory_data_act_first(){return false;}
bool plj110m_fx_dds_pending(const plj110m_sim&,unsigned){return false;}
static char plj110w_last_dnn[2][101];
bool plj110w_apn(const uint8_t*,unsigned){return true;}
unsigned plj110_md_sim_count(){return 2;} bool plj110_md_mipc_online(){return true;} uint64_t plj110q_ms(){return clock_ms;}
struct Rec { unsigned id=0, mask=0, tag102[6]={}, has102=0, word100=99, byte100=99, tlv100len=0; unsigned word102=99, byte10a=99, byte101=99, byte103=99, tlv10dlen=0; uint8_t td_head[8]={}; unsigned tlv101len=0; uint8_t apn101[8]={}; };
Rec recs[64]; unsigned count=0; uint64_t tok_req[256]={}; unsigned tok_sim[256]={}; int reject_sim=-1; unsigned reject_id=0; int fail_sim=-1; unsigned fail_id=0; int fail_times=0;
int withhold_sim=-1; unsigned withhold_id=0; int withhold_left=0;
struct plj110w_frame { unsigned id, mask; Rec *r;
 plj110w_frame(unsigned i, unsigned m):id(i),mask(m){r=&recs[count];r->id=i;r->mask=m;}
 void tlv(unsigned tag, const void *v, unsigned len){ if(tag==0x102&&len==6){r->has102=1;memcpy(r->tag102,v,6);} if(tag==0x100)r->tlv100len=len; if(tag==0x101){r->tlv101len=len;memcpy(r->apn101,v,len<8?len:8);} if(tag==0x10d){r->tlv10dlen=len;memcpy(r->td_head,v,8);} }
 void byte(unsigned tag, uint8_t v){ if(tag==0x100)r->byte100=v; if(tag==0x101)r->byte101=v; if(tag==0x103)r->byte103=v; if(tag==0x10a)r->byte10a=v; }
 void word(unsigned tag, uint32_t v){ if(tag==0x100)r->word100=v; if(tag==0x102)r->word102=v; }
 uint64_t submit(){ if(fail_times>0&&fail_sim==(int)((mask==1)?0:1)&&fail_id==id){fail_times--;count++;return 0;} count++; uint64_t t=next_token++; tok_req[t]=id; tok_sim[t]=(mask==1)?0:1; return t; } };
uint8_t answer[64]; unsigned answer_for=0;
int plj110_md_mipc_take(uint64_t token, uint8_t *p, unsigned, unsigned *n){
 unsigned req=tok_req[token]; unsigned sim=tok_sim[token];
 if(withhold_left>0&&withhold_sim==(int)sim&&withhold_id==req){withhold_left--;return 0;}
 memset(answer,0,sizeof(answer));
 answer[8]=(uint8_t)(1u<<sim); unsigned cnf=req+1; answer[10]=(uint8_t)cnf; answer[11]=(uint8_t)(cnf>>8);
 answer[2]=(reject_sim==(int)sim&&reject_id==req)?1:0;
 memcpy(p,answer,32); *n=32; return 1; }
bool plj110w_wire(const uint8_t*, unsigned){return true;}
unsigned plj110q_u16(const uint8_t *p){return p[0]|(p[1]<<8);}
bool plj110w_word(const uint8_t *p, unsigned, unsigned, unsigned &v){v=p[2];return true;}
struct plj110q_view {const uint8_t *p; unsigned n;};
uint8_t cache[6]={3,3,0,0,1,1};
plj110q_view plj110w_tlv(const uint8_t*, unsigned, unsigned tag){return tag==0x100?plj110q_view{cache,6}:plj110q_view{nullptr,0};}
''' + source[b0:b1] + r'''
static void reset_all(){count=0; memset(recs,0,sizeof(recs)); memset(tok_req,0,sizeof(tok_req)); memset(tok_sim,0,sizeof(tok_sim));
 plj110m_sims[0]=plj110m_sim{}; plj110m_sims[1]=plj110m_sim{}; plj110m_sims[0].ims_stage=4; plj110m_sims[1].ims_stage=4;
 reject_sim=-1; reject_id=0; fail_times=0; withhold_sim=-1; withhold_id=0; withhold_left=0;
 cfg211_on=true; barrier_on=false; clock_ms=1; act_wait_on=true; camped=true;}
static unsigned submitted(unsigned id, unsigned mask){unsigned k=0; for(unsigned i=0;i<count;i++)if(recs[i].id==id&&recs[i].mask==mask)k++; return k;}
int main(){uint8_t p[64]={};
 /* A: not in service -> every prelude completes but no ACT is built
  * until the SIM is camped; then exactly one ACT per SIM. */
 reset_all(); camped=false;
 for(int i=0;i<24;i++){clock_ms+=1000;plj110m_factory_poll(p,sizeof(p));}
 assert(submitted(0x201,1)==0&&submitted(0x201,2)==0);
 assert(plj110m_sims[0].fx_pre&&plj110m_sims[1].fx_pre&&!plj110m_sims[0].fx_hold);
 camped=true;
 for(int i=0;i<8;i++){clock_ms+=10;plj110m_factory_poll(p,sizeof(p));}
 assert(submitted(0x201,1)==1&&submitted(0x201,2)==1);
 assert(plj110m_sims[0].fx_stage==6&&plj110m_sims[1].fx_stage==6);
 printf("wait-for-service ok\n");
 /* B: never in service -> after 120 s the ACT is sent anyway. */
 reset_all(); camped=false;
 for(int i=0;i<24;i++){clock_ms+=10;plj110m_factory_poll(p,sizeof(p));}
 assert(submitted(0x201,1)==0&&plj110m_sims[0].fx_wait_since&&plj110m_sims[1].fx_wait_since);
 clock_ms+=121000;
 for(int i=0;i<8;i++){clock_ms+=10;plj110m_factory_poll(p,sizeof(p));}
 assert(submitted(0x201,1)==1&&plj110m_sims[0].fx_stage==6);
 printf("wait-budget ok\n");
 /* C: a modem rejection of the IMS ACT is retried 4 times 15 s apart,
  * never sooner, then holds; the other SIM is unaffected. */
 reset_all(); reject_sim=0; reject_id=0x201;
 for(int i=0;i<16;i++){clock_ms+=10;plj110m_factory_poll(p,sizeof(p));}
 assert(submitted(0x201,1)==1&&!plj110m_sims[0].fx_hold&&plj110m_sims[0].fx_act_tries==1);
 clock_ms+=14000; for(int i=0;i<4;i++)plj110m_factory_poll(p,sizeof(p));
 assert(submitted(0x201,1)==1);
 for(int k=2;k<=5;k++){clock_ms+=15001; for(int i=0;i<4;i++)plj110m_factory_poll(p,sizeof(p));
  assert(submitted(0x201,1)==(unsigned)k);}
 assert(plj110m_sims[0].fx_hold&&plj110m_sims[0].fx_stage==4&&plj110m_sims[0].fx_act_tries==4);
 assert(plj110m_sims[1].fx_stage==6);
 printf("act-retry ok\n");
 /* D: a rejection accepted on retry proceeds to stage 5/6. */
 reset_all(); reject_sim=1; reject_id=0x201;
 for(int i=0;i<16;i++){clock_ms+=10;plj110m_factory_poll(p,sizeof(p));}
 assert(plj110m_sims[1].fx_act_tries==1); reject_sim=-1;
 clock_ms+=15001; for(int i=0;i<8;i++){clock_ms+=10;plj110m_factory_poll(p,sizeof(p));}
 assert(submitted(0x201,2)==2&&plj110m_sims[1].fx_stage==6&&!plj110m_sims[1].fx_hold);
 printf("act-retry-accept ok\n");
 /* E: plj110_factory_act_wait=0 keeps the old send-once-and-hold. */
 reset_all(); act_wait_on=false; camped=false; reject_sim=0; reject_id=0x201;
 for(int i=0;i<16;i++){clock_ms+=10;plj110m_factory_poll(p,sizeof(p));}
 assert(submitted(0x201,1)==1&&plj110m_sims[0].fx_hold);
 printf("optout ok\n");
 return 0;}
'''
        out = self.compile_run(code)
        for tag in ('wait-for-service', 'wait-budget', 'act-retry', 'act-retry-accept', 'optout'):
            self.assertIn(tag + ' ok', out)
        self.assertIn('PLJ110 FACTORY: SIM1 IMS ACT waits for network service (042f voice RAT)', out)
        self.assertIn('PLJ110 FACTORY: SIM1 no network service after 120 s; IMS ACT sent anyway', out)
        self.assertIn('PLJ110 FACTORY: SIM1 IMS ACT rejected result 0x1; retry 4/4 in 15 s', out)

    def test_cfg211_and_act_barrier(self):
        source = SOURCE.read_text()
        b0 = source.index('static void plj110m_factory_ims_bytes(')
        b1 = source.index('static bool plj110m_diag_storage_busy(', b0)
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <strings.h>
struct plj110m_sim { unsigned ims_stage=0, fx_stage=0; uint64_t fx_token=0, fx_deadline=0; bool ims_hold=false, fx_hold=false, fx_pre=false, fx_cfg=false, fx_dds=false, fx_data=false; bool fx_act_open=false, fx_barrier_noted=false; uint64_t fx_local_since=0; bool fx_local_noted=false; uint64_t fx_act_next=0, fx_wait_since=0; unsigned fx_act_tries=0; bool fx_wait_noted=false, fx_camp_noted=false, fx_wait_over=false; };
plj110m_sim plj110m_sims[2];
struct plj110w_pcscf_list { uint8_t v4_count=0, v6_count=0; uint8_t v4[4][4]={}; uint8_t v6[4][16]={}; };
plj110w_pcscf_list plj110w_pcscf_lists[2];
void plj110w_pcscf_publish(unsigned, const uint8_t*, unsigned){} bool plj110w_control_ready=true; bool factory_on=true; uint64_t clock_ms=1, next_token=1;
bool plj110m_factory_enabled(){return factory_on;}
bool cfg211_on=true; bool barrier_on=false;
bool plj110m_factory_cfg211(){return cfg211_on;}
bool plj110m_factory_act_barrier(){return barrier_on;}
bool act_wait_on=false; bool camped=true;
bool plj110m_factory_act_wait(){return act_wait_on;}
bool plj110c_sim_camped(unsigned,unsigned *r){if(camped)*r=4096;return camped;}
bool plj110m_factory_dds_cfg(){return false;}
bool plj110m_factory_data_act_first(){return false;}
bool plj110m_fx_dds_pending(const plj110m_sim&,unsigned){return false;}
static char plj110w_last_dnn[2][101];
bool plj110w_apn(const uint8_t*,unsigned){return true;}
unsigned plj110_md_sim_count(){return 2;} bool plj110_md_mipc_online(){return true;} uint64_t plj110q_ms(){return clock_ms;}
struct Rec { unsigned id=0, mask=0, tag102[6]={}, has102=0, word100=99, byte100=99, tlv100len=0; unsigned word102=99, byte10a=99, byte101=99, byte103=99, tlv10dlen=0; uint8_t td_head[8]={}; unsigned tlv101len=0; uint8_t apn101[8]={}; };
Rec recs[64]; unsigned count=0; uint64_t tok_req[256]={}; unsigned tok_sim[256]={}; int reject_sim=-1; unsigned reject_id=0; int fail_sim=-1; unsigned fail_id=0; int fail_times=0;
int withhold_sim=-1; unsigned withhold_id=0; int withhold_left=0;
struct plj110w_frame { unsigned id, mask; Rec *r;
 plj110w_frame(unsigned i, unsigned m):id(i),mask(m){r=&recs[count];r->id=i;r->mask=m;}
 void tlv(unsigned tag, const void *v, unsigned len){ if(tag==0x102&&len==6){r->has102=1;memcpy(r->tag102,v,6);} if(tag==0x100)r->tlv100len=len; if(tag==0x101){r->tlv101len=len;memcpy(r->apn101,v,len<8?len:8);} if(tag==0x10d){r->tlv10dlen=len;memcpy(r->td_head,v,8);} }
 void byte(unsigned tag, uint8_t v){ if(tag==0x100)r->byte100=v; if(tag==0x101)r->byte101=v; if(tag==0x103)r->byte103=v; if(tag==0x10a)r->byte10a=v; }
 void word(unsigned tag, uint32_t v){ if(tag==0x100)r->word100=v; if(tag==0x102)r->word102=v; }
 uint64_t submit(){ if(fail_times>0&&fail_sim==(int)((mask==1)?0:1)&&fail_id==id){fail_times--;count++;return 0;} count++; uint64_t t=next_token++; tok_req[t]=id; tok_sim[t]=(mask==1)?0:1; return t; } };
uint8_t answer[64]; unsigned answer_for=0;
int plj110_md_mipc_take(uint64_t token, uint8_t *p, unsigned, unsigned *n){
 unsigned req=tok_req[token]; unsigned sim=tok_sim[token];
 if(withhold_left>0&&withhold_sim==(int)sim&&withhold_id==req){withhold_left--;return 0;}
 memset(answer,0,sizeof(answer));
 answer[8]=(uint8_t)(1u<<sim); unsigned cnf=req+1; answer[10]=(uint8_t)cnf; answer[11]=(uint8_t)(cnf>>8);
 answer[2]=(reject_sim==(int)sim&&reject_id==req)?1:0;
 memcpy(p,answer,32); *n=32; return 1; }
bool plj110w_wire(const uint8_t*, unsigned){return true;}
unsigned plj110q_u16(const uint8_t *p){return p[0]|(p[1]<<8);}
bool plj110w_word(const uint8_t *p, unsigned, unsigned, unsigned &v){v=p[2];return true;}
struct plj110q_view {const uint8_t *p; unsigned n;};
uint8_t cache[6]={3,3,0,0,1,1};
plj110q_view plj110w_tlv(const uint8_t*, unsigned, unsigned tag){return tag==0x100?plj110q_view{cache,6}:plj110q_view{nullptr,0};}
''' + source[b0:b1] + r'''
static void reset_all(){count=0; memset(recs,0,sizeof(recs)); memset(tok_req,0,sizeof(tok_req)); memset(tok_sim,0,sizeof(tok_sim));
 plj110m_sims[0]=plj110m_sim{}; plj110m_sims[1]=plj110m_sim{}; plj110m_sims[0].ims_stage=4; plj110m_sims[1].ims_stage=4;
 reject_sim=-1; reject_id=0; fail_times=0; withhold_sim=-1; withhold_id=0; withhold_left=0;
 cfg211_on=true; barrier_on=false; clock_ms=1;}
static unsigned submitted(unsigned id, unsigned mask){unsigned k=0; for(unsigned i=0;i<count;i++)if(recs[i].id==id&&recs[i].mask==mask)k++; return k;}
int main(){uint8_t p[64]={};
 /* A: a modem rejection of the 0211 holds stage 4 before the prelude;
  * neither the 021b nor the ACT is ever sent for that SIM. */
 reset_all(); reject_sim=0; reject_id=0x211;
 for(int i=0;i<16;i++)plj110m_factory_poll(p,sizeof(p));
 assert(plj110m_sims[0].fx_hold&&plj110m_sims[0].fx_stage==4&&!plj110m_sims[0].fx_cfg);
 assert(submitted(0x21b,1)==0&&submitted(0x201,1)==0);
 assert(plj110m_sims[1].fx_stage==6);
 printf("cfg211-reject ok\n");
 /* B: plj110_factory_cfg211=0 restores the pre-0211 sequence exactly. */
 reset_all(); cfg211_on=false;
 for(int i=0;i<16;i++)plj110m_factory_poll(p,sizeof(p));
 assert(plj110m_sims[0].fx_stage==6&&plj110m_sims[1].fx_stage==6);
 assert(submitted(0x211,1)==0&&submitted(0x211,2)==0);
 printf("cfg211-optout ok\n");
 /* C: with the barrier on, SIM2's open ACT blocks SIM1's ACT submit;
  * waiting consumes no submit and no local-retry budget. SIM2 reaches
  * its ACT first (its sequence is one step shorter). */
 reset_all(); barrier_on=true; withhold_sim=1; withhold_id=0x201; withhold_left=8;
 for(int i=0;i<16;i++)plj110m_factory_poll(p,sizeof(p));
 assert(submitted(0x201,2)==1&&submitted(0x201,1)==0);
 assert(plj110m_sims[1].fx_act_open);
 assert(plj110m_sims[0].fx_stage==4&&plj110m_sims[0].fx_cfg&&plj110m_sims[0].fx_pre&&!plj110m_sims[0].fx_act_open);
 assert(plj110m_sims[0].fx_local_since==0&&!plj110m_sims[0].fx_hold);
 printf("barrier-holds ok\n");
 for(int i=0;i<12;i++)plj110m_factory_poll(p,sizeof(p));
 assert(plj110m_sims[0].fx_stage==6&&plj110m_sims[1].fx_stage==6);
 assert(submitted(0x201,1)==1&&submitted(0x201,2)==1);
 printf("barrier-releases ok\n");
 /* D: a peer whose ACT was rejected is held and must not block: the
  * other SIM still submits its ACT and completes. */
 reset_all(); barrier_on=true; reject_sim=1; reject_id=0x201;
 for(int i=0;i<24;i++)plj110m_factory_poll(p,sizeof(p));
 assert(plj110m_sims[1].fx_hold&&plj110m_sims[1].fx_stage==4);
 assert(plj110m_sims[0].fx_stage==6&&submitted(0x201,1)==1);
 printf("barrier-peer-held ok\n");
 /* E: with the barrier off (the default), the second ACT is submitted
  * while the first is still open -- the A/B contrast. */
 reset_all(); withhold_sim=1; withhold_id=0x201; withhold_left=8;
 for(int i=0;i<16;i++)plj110m_factory_poll(p,sizeof(p));
 assert(submitted(0x201,1)==1&&submitted(0x201,2)==1);
 assert(plj110m_sims[1].fx_act_open&&plj110m_sims[0].fx_stage>=5);
 printf("barrier-off-overlap ok\n");}
'''
        out = self.compile_run(code)
        self.assertIn('cfg211-reject ok', out)
        self.assertIn('cfg211-optout ok', out)
        self.assertIn('barrier-holds ok', out)
        self.assertIn('barrier-releases ok', out)
        self.assertIn('barrier-peer-held ok', out)
        self.assertIn('barrier-off-overlap ok', out)
        self.assertEqual(out.count('PLJ110 FACTORY: SIM1 ACT barrier: SIM2 ACT still open; waiting'), 1)
        self.assertIn('PLJ110 FACTORY: SIM1 stage 4 rejected known 1 result 1; held', out)
        self.assertIn('PLJ110 FACTORY: SIM2 DATA_SET_CONFIG accepted; RETRY_TIMER follows', out)



if __name__ == '__main__':
    unittest.main()

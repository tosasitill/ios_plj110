/* Offline synthetic vectors for the actual SMS owner and MD transport.
 * No device PDU, vendor bytes, or network. */
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <strings.h>
#include "../../kernel/src/bsd/dev/plj110_modem_bridge.h"
static int lock_depth;
static void (*during_md_lock)();
#define LCK_GRP_DECLARE(n, s) int n
#define LCK_MTX_DECLARE(n, g) int n
static void lck_mtx_lock(int *){assert(!lock_depth);lock_depth=1;if(during_md_lock)during_md_lock();}
static void lck_mtx_unlock(int *){assert(lock_depth);lock_depth=0;}
static int PE_parse_boot_argn(const char *,void *,int){return 0;}
void plj110_md_call_probe(unsigned,unsigned,unsigned){}
static int plj110_at_enabled(){return 1;}
static bool sms_diag_enabled;
static int plj110_arg(const char *name,int def){
 return !strcmp(name,"plj110_sms_diag")?sms_diag_enabled:!strcmp(name,"plj110_dual_sim")?1:def;
}
static uint64_t fake_ms;
static uint64_t mach_absolute_time(){return fake_ms*1000000;}
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *ns){*ns=t;}
static bool at_online=true;
int plj110_md_at_online(){assert(!lock_depth);return at_online;}
static unsigned writes,last_length;static uint8_t last_frame[PLJ110_MIPC_FRAME_MAX];
static void (*during_write)();
static int plj110md_tx(unsigned a,unsigned b,unsigned c,unsigned d,unsigned e,const uint8_t *p,unsigned n){
 assert(!lock_depth&&a==5&&b==217&&c==0&&d==16+n&&e==0);writes++;last_length=n;memcpy(last_frame,p,n);if(during_write)during_write();return 0;
}
#include "../../kernel/src/bsd/dev/plj110_mipc_bridge.inc"
/* This fixture owns no CALL allocation. Keep the shared transport's END
 * boundary fail-closed; never invoke its commit callback with invented voice
 * identity. This is compile-only infrastructure, not a SMS behavior change. */
extern "C" int coachz_baseband_call_guard(const struct plj110_mipc_call_owner *,
                                         plj110_mipc_call_owner_cb,void *){
 assert(lock_depth==1);return 0;
}
static const unsigned PLJ110BB_PORT_BASE=0x2000,PLJ110BB_NODE=1,CBQ_PORT_BASE=0x4000,CBQ_MAX_CLIENTS=8,PLJ110Q_REQ=1024,CBQ_HDR=6;
static const uint16_t PLJ110Q_INTERNAL=3,PLJ110Q_NOT_READY=16,PLJ110Q_ARG=48,PLJ110Q_BUSY=2,PLJ110Q_UNSUPPORTED=94;
static struct {uint64_t generation;uint8_t sim_slot;} plj110q_clients[CBQ_MAX_CLIENTS];
static bool plj110w_control_ready;
static uint64_t plj110q_ms(){return fake_ms;}
static uint16_t plj110q_u16(const uint8_t *p){return (uint16_t)plj110cw_u16(p);}
static uint32_t plj110q_u32(const uint8_t *p){return plj110cw_u32(p);}
struct plj110q_view {const uint8_t *p;unsigned n;};
static plj110q_view plj110q_tlv(const uint8_t *p,unsigned n,unsigned tag){
 for(unsigned at=7;at+3<=n;){unsigned k=plj110q_u16(p+at+1);if(k>n-at-3)break;
  if(p[at]==tag)return {p+at+3,k};at+=3+k;}return {nullptr,0};
}
static unsigned replies,last_error;
static bool read_queue_accept=true;
static uint8_t last_packet[1536];static unsigned last_packet_len;
struct plj110q_packet {
 uint8_t p[1536];unsigned n;bool good;uint16_t error;
 plj110q_packet(const uint8_t *req,uint16_t e=0):n(14),good(true),error(e){bzero(p,sizeof(p));p[0]=2;memcpy(p+1,req+1,4);
  p[7]=2;p[8]=4;p[10]=(uint8_t)(e!=0);plj110cw_put16(p+12,e);}
 void tlv(unsigned tag,const void *v,unsigned k){assert(k<=sizeof(p)-n-3);p[n]=(uint8_t)tag;plj110cw_put16(p+n+1,k);memcpy(p+n+3,v,k);n+=3+k;}
 void send(uint32_t,uint32_t,bool=false,uint16_t=0){if(!read_queue_accept)return;replies++;last_error=error;memcpy(last_packet,p,n);last_packet_len=n;}
};
struct plj110w_frame {
 uint8_t p[1024];unsigned n;bool good;
 plj110w_frame(unsigned id,unsigned mask=1):n(16),good(true){plj110cw_header(p,sizeof(p),id,mask,0);}
 ~plj110w_frame(){bzero(p,sizeof(p));}
 void tlv(unsigned tag,const void *v,unsigned k){unsigned size=(k+11)&~7u;assert(k&&size<=sizeof(p)-n);
  plj110cw_put16(p+n,tag);plj110cw_put16(p+n+2,k);memcpy(p+n+4,v,k);n+=size;}
 void word(unsigned tag,uint32_t v){uint8_t b[4];plj110cw_put32(b,v);tlv(tag,b,4);}
 void byte(unsigned tag,uint8_t v){tlv(tag,&v,1);}
 uint64_t submit(){plj110cw_put16(p+14,n-16);return plj110_md_mipc_submit(p,n);}
};
static bool plj110w_wire(const uint8_t *p,unsigned n){const uint8_t *v;unsigned k;
 return plj110cw_frame(p,n,plj110cw_u16(p+10))&&plj110cw_tlv(p,n,0,&v,&k);}
static plj110q_view plj110w_tlv(const uint8_t *p,unsigned n,unsigned tag){const uint8_t *v;unsigned k;
 return plj110cw_tlv(p,n,tag,&v,&k)?plj110q_view{v,k}:plj110q_view{nullptr,0};}
static bool plj110w_byte(const uint8_t *p,unsigned n,unsigned tag,unsigned &v){auto t=plj110w_tlv(p,n,tag);if(!t.p||t.n!=1)return false;v=t.p[0];return true;}
static bool plj110w_word(const uint8_t *p,unsigned n,unsigned tag,unsigned &v){auto t=plj110w_tlv(p,n,tag);if(!t.p||t.n!=4)return false;v=plj110cw_u32(t.p);return true;}
static unsigned allocations,frees,queue_calls;
static bool queue_accept=true,allocation_accept=true;
static uint8_t *queued_frame;
static void (*during_allocation)();
static void *IOMallocData(unsigned n){
 assert(!lock_depth);if(during_allocation)during_allocation();
 if(!allocation_accept)return nullptr;allocations++;return malloc(n);
}
static void IOFreeData(void *p,unsigned){assert(!lock_depth);frees++;free(p);}
static bool bb_plj110_sms_event(uint32_t,uint32_t,const uint8_t *,unsigned n,uint8_t *owned,unsigned room){
 assert(lock_depth&&owned&&room==n+CBQ_HDR);queue_calls++;
 if(!queue_accept)return false;assert(!queued_frame);queued_frame=owned;return true;
}
static uint64_t bridge_ack_generation=1;
static bool bridge_ack_live=true;
static unsigned ack_queue_calls;
static uint64_t bb_plj110_sms_ack_identity(uint32_t,uint32_t){assert(!lock_depth);return bridge_ack_live?bridge_ack_generation:0;}
static int bb_plj110_sms_event_depth(uint32_t){assert(!lock_depth);return 0;}
static bool bb_plj110_sms_ack_result(uint32_t,uint32_t,uint64_t generation,const uint8_t *p,unsigned n,uint8_t *owned,unsigned room){
 assert(!lock_depth&&owned&&room==n+CBQ_HDR&&n==14&&p[0]==2&&plj110q_u16(p+3)==0x37);ack_queue_calls++;
 if(!bridge_ack_live||generation!=bridge_ack_generation||!queue_accept)return false;
 assert(!queued_frame);queued_frame=owned;replies++;last_error=plj110q_u16(p+12);memcpy(last_packet,p,n);last_packet_len=n;return true;
}
/* The ACK fixture has no APN, P-CSCF or terminal storage service. */
static char plj110w_last_dnn[2][102];
static bool plj110w_apn(const uint8_t *,unsigned){return false;}
static struct {unsigned v4_count,v6_count;} plj110w_pcscf_lists[2];
static void plj110w_pcscf_publish(unsigned,const uint8_t *,unsigned){}
static bool plj110c_sim_camped(unsigned,unsigned *){return false;}
static bool bb_plj110_sms_terminal_result(uint32_t,uint32_t,uint64_t,const uint8_t *,unsigned,uint8_t *,unsigned){return false;}
#include "../../kernel/src/bsd/dev/plj110_sms_receipt.h"
static uint64_t bb_plj110_read_identity(uint32_t local,uint32_t node,unsigned service){
 assert(!lock_depth&&local>=CBQ_PORT_BASE&&node==PLJ110BB_NODE&&(service==0x21||service==5));
 return bridge_ack_live?bridge_ack_generation:0;
}
static bool bb_plj110_read_result(uint32_t local,uint32_t node,unsigned service,uint64_t generation,
 const uint8_t *p,unsigned n,uint8_t *owned,unsigned room,uint64_t deadline){
 assert(!lock_depth&&owned&&room==n+CBQ_HDR&&plj110sr_read_response(service,p,n));
 if(!read_queue_accept||!generation||generation!=bb_plj110_read_identity(local,node,service)||
    (!plj110q_u16(p+10)&&fake_ms>=deadline))return false;
 replies++;last_error=plj110q_u16(p+12);memcpy(last_packet,p,n);last_packet_len=n;
 IOFreeData(owned,room);return true;
}
#include "../../kernel/src/iokit/Kernel/arm/PLJ110Messages.inc"
static void cnf(uint64_t token,unsigned id,unsigned mask=1,bool host=false){
 uint8_t p[32];unsigned n=host?32:24;plj110cw_header(p,n,id,mask,(unsigned)token);plj110cw_scalar(p+16,0,0,4);
 if(host)plj110cw_scalar(p+24,0x102,1,1);plj110mi_rx(p,n);
}
static uint64_t begin_global(){
 plj110m_sims[0].wanted=true;uint8_t p[PLJ110_MIPC_FRAME_MAX];plj110m_init_poll(p,sizeof(p));
 assert(plj110m_init_token&&plj110m_init_stage==1);plj110mi_tick();return plj110m_init_token;
}
static void global_exact_deadline(){
 uint64_t token=begin_global();fake_ms=plj110m_init_deadline;cnf(token,0x30c,0xff);plj110m_poll();
 assert(plj110m_init_hold&&!plj110m_init_token&&plj110m_init_stage==1&&writes==1&&!plj110m_sims[0].init_token);
}
static void global_late_cnf(){
 uint64_t token=begin_global();fake_ms=plj110m_init_deadline;plj110m_poll();assert(plj110m_init_hold&&plj110m_init_token==token);
 fake_ms++;cnf(token,0x30c,0xff);plj110m_poll();assert(plj110m_init_hold&&!plj110m_init_token&&writes==1&&plj110m_init_stage==1);
}
static uint64_t host_ready_pending(unsigned sim,uint64_t deadline){
 plj110m_init_stage=2;plj110m_sim &s=plj110m_sims[sim];s.wanted=s.md_known=s.md_ready=true;s.init=PLJ110M_HOST_READY;
 s.ready_epoch=s.init_epoch=1;s.init_deadline=deadline;plj110w_frame f(0x601,1u<<sim);f.byte(0x100,0);f.byte(0x105,1);f.byte(0x106,2);
 s.init_token=f.submit();assert(s.init_token);plj110mi_tick();return s.init_token;
}
static void sim_exact_deadline(){
 uint64_t token=host_ready_pending(0,100);fake_ms=100;cnf(token,0x602,1,true);plj110m_poll();
 assert(plj110m_sims[0].init_hold&&plj110m_sims[0].init_timed_out&&!plj110m_sims[0].ready&&!plj110m_sims[0].init_token);
 uint8_t p[32];plj110cw_header(p,32,0x4601,1,0);plj110cw_scalar(p+16,0,0,4);plj110cw_scalar(p+24,0x102,1,1);
 plj110mi_rx(p,32);plj110m_poll();assert(plj110m_sims[0].md_ready&&plj110m_sims[0].init_hold&&!plj110m_sims[0].ready);
}
static void sim_independent_deadlines(){
 uint64_t a=host_ready_pending(0,100),b=host_ready_pending(1,200);fake_ms=100;
 cnf(a,0x602,1,true);cnf(b,0x602,2,true);plj110m_poll();
 assert(plj110m_sims[0].init_hold&&!plj110m_sims[0].ready&&!plj110m_init_hold);
 assert(plj110m_sims[1].ready&&!plj110m_sims[1].init_hold&&!plj110m_sims[1].init_token);
}
static void init_offline_drain(){
 uint64_t token=host_ready_pending(0,100);cnf(token,0x602,1,true);plj110mi_online(0);plj110m_poll();
 assert(plj110m_init_hold&&plj110m_sims[0].init_hold&&!plj110m_sims[0].ready&&!plj110m_sims[0].init_token);
}
static void job_send_deadline(){
 uint8_t req[7]={0,9,0,0x20};auto *j=plj110m_new(PLJ110M_SEND,0,0,req,7);assert(j);
 plj110w_frame f(0x605);const uint8_t raw[]={0,1};f.byte(0x100,0);f.tlv(0x8101,raw,2);f.byte(0x102,1);
 j->token=f.submit();assert(j->token);plj110mi_tick();uint8_t p[32];plj110cw_header(p,32,0x606,1,(unsigned)j->token);
 plj110cw_scalar(p+16,0,0,4);plj110cw_scalar(p+24,0x103,1,1);fake_ms=j->deadline;plj110mi_rx(p,32);plj110m_poll();
 assert(replies==1&&last_error==PLJ110Q_NOT_READY&&!j->op&&writes==1);
}
static void job_ack_deadline(){
 auto &s=plj110_mm_slots[0];s.token=7;s.state=5;s.result=0;s.id=0x8601;
 uint8_t req[7]={0,9,0,0x37};auto *j=plj110m_new(PLJ110M_ACK,0,0,req,7);assert(j);j->token=7;
 plj110m_incoming_sms[0].token=7;plj110m_incoming_sms[0].delivered=plj110m_incoming_sms[0].replying=true;
 fake_ms=j->deadline;plj110m_poll();assert(replies==1&&last_error==PLJ110Q_NOT_READY&&!j->op&&!s.state&&!plj110m_incoming_sms[0].token);
}
static void queued_control_loss(){
 plj110m_init_stage=2;plj110m_sims[0].ready=true;plj110m_sims[0].init=PLJ110M_INIT_DONE;
 uint8_t query[7]={0,9,0,0x34};auto *smsc=plj110m_new(PLJ110M_SMSC,0,0,query,7);assert(smsc);
 uint8_t list[11]={0,10,0,0x31,0,4,0,1,1,0,0};auto *stored=plj110m_new(PLJ110M_LIST,0,0,list,11);assert(stored);
 stored->follow=true;stored->store_order=1;plj110w_control_ready=false;plj110m_poll();
 assert(!writes&&!smsc->token&&!stored->token&&plj110m_init_hold&&plj110m_sims[0].init_hold&&!plj110m_sims[0].ready);
}
/* Native owner itself raises poison: same outstanding CMD identity, changed
 * payload. No hand-set poison flag, real device bytes or test execution. */
static void poison_sms_inbox(){
 uint8_t p[24];plj110cw_header(p,24,0x8601,1,55);plj110cw_scalar(p+16,0x100,3,1);plj110mi_rx(p,24);
 p[20]=4;plj110mi_rx(p,24);
 assert(plj110_mm_poisoned&&plj110_md_mipc_online()&&!plj110_md_mipc_message_online());
 bool retained=false;for(auto &s:plj110_mm_slots)if(s.state&&s.txid==55)retained=true;assert(retained);
}
static uint64_t sms_send_pending(plj110m_job *j){
 plj110w_frame f(0x605);const uint8_t raw[]={0,1};f.byte(0x100,0);f.tlv(0x8101,raw,2);f.byte(0x102,1);
 uint64_t token=f.submit();assert(token);if(j)j->token=token;return token;
}
static void sms_poison_admission_scope(){
 poison_sms_inbox();unsigned next=plj110_mi_next;
 for(unsigned id:{0x8601u,0x8603u}){plj110w_frame f(0x30b,0xff);uint8_t v[2]={(uint8_t)id,(uint8_t)(id>>8)};f.tlv(0x100,v,2);assert(!f.submit());}
 for(unsigned id:{0x4601u,0x4a01u}){plj110w_frame f(0x307);uint8_t v[2]={(uint8_t)id,(uint8_t)(id>>8)};f.tlv(0x100,v,2);assert(!f.submit());}
 {plj110w_frame f(0x601);f.byte(0x100,0);f.byte(0x105,1);f.byte(0x106,2);assert(!f.submit());}
 {plj110w_frame f(0x601);f.byte(0x102,1);assert(!f.submit());}
 {plj110w_frame f(0x605);const uint8_t raw[]={0,1};f.byte(0x100,0);f.tlv(0x8101,raw,2);f.byte(0x102,1);assert(!f.submit());}
 {plj110w_frame f(0x607);f.byte(0x100,3);f.byte(0x101,0);f.byte(0x103,1);f.byte(0x104,0);assert(!f.submit());}
 assert(plj110_mi_next==next&&!writes);
 {plj110w_frame f(0xa04);f.byte(0x100,0);assert(f.submit());}
 {plj110w_frame f(0x30b,0xff);uint8_t v[2]={1,0x89};f.tlv(0x100,v,2);assert(f.submit());}
 {plj110w_frame f(0x307);uint8_t v[2]={1,0x49};f.tlv(0x100,v,2);assert(f.submit());}
 {plj110w_frame f(0x201);assert(f.submit());}
 for(unsigned i=0;i<4;i++)plj110mi_tick();assert(writes==4&&!plj110_mi_poisoned&&!plj110_mc_poisoned);
}
static void sms_poison_global_drain(){
 uint64_t token=begin_global();cnf(token,0x30c,0xff);poison_sms_inbox();plj110m_poll();
 assert(plj110m_init_hold&&!plj110m_init_token&&plj110m_init_stage==1&&writes==1);
}
static void sms_poison_host_ready_drain(){
 uint64_t token=host_ready_pending(0,100);cnf(token,0x602,1,true);poison_sms_inbox();plj110m_poll();
 assert(plj110m_sims[0].init_hold&&!plj110m_sims[0].init_token&&!plj110m_sims[0].ready&&plj110m_sims[0].md_ready);
}
static void sms_poison_global_pre_tx(){
 uint8_t p[PLJ110_MIPC_FRAME_MAX];plj110m_sims[0].wanted=true;plj110m_init_poll(p,sizeof(p));assert(plj110m_init_token);
 poison_sms_inbox();plj110mi_tick();assert(!writes);plj110m_poll();
 assert(plj110m_init_hold&&!plj110m_init_token&&plj110m_init_stage==1&&plj110_mm_poisoned);
}
static void sms_poison_sim_pre_tx(){
 uint8_t p[PLJ110_MIPC_FRAME_MAX];plj110m_init_stage=2;plj110m_sims[0].wanted=true;plj110m_init_poll(p,sizeof(p));assert(plj110m_sims[0].init_token);
 poison_sms_inbox();plj110mi_tick();assert(!writes);plj110m_poll();
 assert(plj110m_sims[0].init_hold&&!plj110m_sims[0].init_token&&!plj110m_sims[0].ready);
}
static void sms_poison_queued_and_ready(){
 plj110m_init_stage=2;plj110m_sims[0].ready=plj110m_sims[0].md_known=plj110m_sims[0].md_ready=true;plj110m_sims[0].init=PLJ110M_INIT_DONE;
 uint8_t query[7]={0,9,0,0x34};auto *smsc=plj110m_new(PLJ110M_SMSC,0,0,query,7);assert(smsc);
 uint8_t list[11]={0,10,0,0x31,0,4,0,1,1,0,0};auto *stored=plj110m_new(PLJ110M_LIST,0,0,list,11);assert(stored);
 stored->follow=true;stored->store_order=1;poison_sms_inbox();
 uint8_t status[7]={0,11,0,0x5c};assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,status,7));
 assert(last_packet_len==18&&last_packet[14]==0x11&&!last_packet[17]);
 status[3]=0x30;assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,status,7)&&last_error==PLJ110Q_NOT_READY);
 query[1]=12;assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,query,7)&&last_error==PLJ110Q_NOT_READY);
 plj110m_poll();assert(!writes&&!smsc->token&&!stored->token&&!plj110m_sims[0].ready&&plj110m_sims[0].md_ready);
}
static void sms_poison_send_pre_tx(){
 uint8_t req[7]={0,9,0,0x20};auto *j=plj110m_new(PLJ110M_SEND,0,0,req,7);assert(j);sms_send_pending(j);
 poison_sms_inbox();plj110mi_tick();assert(!writes);plj110m_poll();assert(replies==1&&last_error==PLJ110Q_NOT_READY&&!j->op);
}
static void sms_poison_tag_pre_tx(unsigned step){
 uint8_t req[15]={0,9,0,0x23,0,8,0,1,5,0,0,1,0,0,0};auto *j=plj110m_new(PLJ110M_TAG,0,0,req,15);assert(j);
 j->step=step;j->token=plj110m_store_submit(*j);assert(j->token);poison_sms_inbox();plj110mi_tick();assert(!writes);plj110m_poll();
 assert(replies==1&&last_error==PLJ110Q_NOT_READY&&!j->token);
 if(step==2)assert(j->op==PLJ110M_TAG&&j->hold);else assert(!j->op);
}
static void sms_poison_tag_before_mutation(){sms_poison_tag_pre_tx(1);}
static void sms_poison_tag_after_mutation(){sms_poison_tag_pre_tx(2);}
static void sms_poison_sent_mo_drain(){
 uint8_t req[7]={0,9,0,0x20};auto *j=plj110m_new(PLJ110M_SEND,0,0,req,7);assert(j);uint64_t token=sms_send_pending(j);plj110mi_tick();
 poison_sms_inbox();uint8_t p[32];plj110cw_header(p,32,0x606,1,(unsigned)token);plj110cw_scalar(p+16,0,0,4);plj110cw_scalar(p+24,0x103,1,1);
 plj110mi_rx(p,32);plj110m_poll();assert(writes==1&&replies==1&&!last_error&&!j->op&&plj110_mm_poisoned);
}
static void sms_poison_selected_ack_drain(){
 uint8_t p[24];plj110cw_header(p,24,0x8601,1,44);plj110cw_scalar(p+16,0x100,3,1);plj110mi_rx(p,24);
 uint32_t n,token;assert(plj110_md_mipc_message_event(p,24,&n,&token)==1&&token);
 assert(plj110_md_mipc_message_reply(token,1,0)==1);
 uint8_t req[7]={0,9,0,0x37};auto *j=plj110m_new(PLJ110M_ACK,0,0,req,7);assert(j);j->token=token;
 plj110m_incoming_sms[0].token=token;plj110m_incoming_sms[0].delivered=plj110m_incoming_sms[0].replying=true;
 sms_send_pending(nullptr);during_write=poison_sms_inbox;plj110mi_tick();during_write=nullptr;
 assert(writes==1&&plj110_mm_poisoned);plj110m_poll();assert(replies==1&&!last_error&&!j->op&&!plj110m_incoming_sms[0].token);
 plj110mi_tick();assert(writes==1); // remaining unsent MO is locally rejected, not transmitted
}
static void sms_poison_unknown_token_retained(){
 plj110m_init_stage=1;plj110m_init_token=55;plj110m_init_deadline=100;poison_sms_inbox();plj110m_poll();
 assert(plj110m_init_hold&&plj110m_init_token==55&&!writes);
}
/* Synthetic CMD8603: these vectors compile the real RX/event/publish gate.
 * Host queue stub records ownership only; allocation/free stay outside MD. */
static uint32_t publication_cmd(unsigned mask=1){
 uint8_t p[24],out[24];plj110cw_header(p,24,0x8603,mask,77);
 const uint8_t pdu[]={0,2,0};plj110cw_put16(p+16,0x8100);plj110cw_put16(p+18,3);memcpy(p+20,pdu,3);
 plj110mi_rx(p,24);uint32_t n=0,token=0;assert(plj110_md_mipc_message_event(out,24,&n,&token)==1&&token&&n==24);
 return token;
}
static void publication_route(unsigned sim=0){
 plj110q_clients[0].generation=9;plj110q_clients[0].sim_slot=(uint8_t)sim;
 auto &c=plj110m_clients[0];c.events=c.routes=c.status_reports=true;c.route_mask=1u<<4;c.route[4]=1;
}
static plj110m_incoming &publication_pending(uint32_t token,unsigned sim=0){
 auto &in=plj110m_incoming_sms[0];in.token=token;in.sim=sim;in.len=3;in.pdu[0]=0;in.pdu[1]=2;in.pdu[2]=0;return in;
}
static void publication_release(){assert(queued_frame);free(queued_frame);queued_frame=nullptr;}
static int publication_receipt(void *context){assert(lock_depth);++*static_cast<unsigned *>(context);return 1;}
static void sms_publish_native_receipt(){
 uint32_t token=publication_cmd();auto original=plj110_mm_slots[0];unsigned called=0;
 assert(plj110_md_mipc_message_publish(token,0,publication_receipt,&called)==1&&called==1&&!writes);
 assert(!memcmp(&original,&plj110_mm_slots[0],sizeof(original))); // no CMD mutation/ACK/retirement
}
static void sms_publish_native_invalid(){
 uint32_t token=publication_cmd();unsigned called=0;
 assert(!plj110_md_mipc_message_publish(token+1,0,publication_receipt,&called));
 assert(!plj110_md_mipc_message_publish(token,1,publication_receipt,&called));
 assert(!plj110_md_mipc_message_publish(token,2,publication_receipt,&called));
 assert(!plj110_md_mipc_message_publish(token,0,nullptr,&called));
 for(unsigned state:{1u,3u,4u,5u,6u}){
  plj110_mm_slots[0].state=state;assert(!plj110_md_mipc_message_publish(token,0,publication_receipt,&called));
 }
 assert(!called&&!writes);
}
static void sms_publish_native_non_cs(){
 uint8_t p[24],out[24];plj110cw_header(p,24,0x8601,1,78);plj110cw_scalar(p+16,0x100,4,1);plj110mi_rx(p,24);
 uint32_t n=0,token=0;assert(plj110_md_mipc_message_event(out,24,&n,&token)==1&&token);unsigned called=0;
 assert(!plj110_md_mipc_message_publish(token,0,publication_receipt,&called)&&!called&&plj110_mm_slots[0].state==2&&!writes);
}
static void publication_changed_cmd(){
 uint8_t p[24];plj110cw_header(p,24,0x8603,1,77);plj110cw_put16(p+16,0x8100);plj110cw_put16(p+18,3);
 p[20]=0;p[21]=2;p[22]=1;plj110mi_rx(p,24);assert(plj110_mm_poisoned);
}
static void sms_publish_event_poison(){
 uint32_t token=publication_cmd();publication_route();auto &in=publication_pending(token);publication_changed_cmd();
 plj110m_deliver(in,2);assert(!queue_calls&&!in.delivered&&in.token==token&&in.pdu[1]==2&&allocations==frees&&plj110_mm_slots[0].state==2);
}
static void sms_publish_allocation_poison(){
 uint32_t token=publication_cmd();publication_route();auto &in=publication_pending(token);during_allocation=publication_changed_cmd;
 plj110m_deliver(in,2);during_allocation=nullptr;
 assert(!queue_calls&&!in.delivered&&in.token==token&&in.pdu[1]==2&&allocations==frees&&plj110_mm_slots[0].state==2);
}
static void sms_publish_control_loss(){
 uint32_t token=publication_cmd();publication_route();auto &in=publication_pending(token);plj110w_control_ready=false;
 plj110m_poll();assert(!queue_calls&&!allocations&&!in.delivered&&in.token==token&&in.pdu[1]==2&&plj110_mm_slots[0].state==2&&!writes);
}
static void sms_publish_transport_loss(){
 uint32_t token=publication_cmd();publication_route();auto &in=publication_pending(token);plj110mi_online(0);
 plj110m_deliver(in,2);assert(!queue_calls&&!in.delivered&&in.token==token&&in.pdu[1]==2&&allocations==frees);
}
static void sms_publish_at_loss(){
 uint32_t token=publication_cmd();publication_route();auto &in=publication_pending(token);at_online=false;
 plj110m_deliver(in,2);assert(!queue_calls&&!in.delivered&&in.token==token&&in.pdu[1]==2&&allocations==frees);
}
static void sms_publish_queue_retry(){
 uint32_t token=publication_cmd();publication_route();auto &in=publication_pending(token);queue_accept=false;plj110m_deliver(in,2);
 assert(queue_calls==1&&!in.delivered&&in.token==token&&in.pdu[1]==2&&allocations==frees);
 fake_ms=in.next_delivery;queue_accept=true;plj110m_deliver(in,2);
 assert(queue_calls==2&&in.delivered&&in.token==token&&in.generation==9&&!in.pdu[1]&&allocations==frees+1&&plj110_mm_slots[0].state==2&&!writes);
 publication_release();
}
static void sms_publish_queue_retry_poison(){
 uint32_t token=publication_cmd();publication_route();auto &in=publication_pending(token);queue_accept=false;plj110m_deliver(in,2);
 fake_ms=in.next_delivery;queue_accept=true;publication_changed_cmd();plj110m_poll();
 assert(queue_calls==1&&!in.delivered&&in.token==token&&in.pdu[1]==2&&allocations==frees&&plj110_mm_slots[0].state==2&&!writes);
}
static void sms_publish_oom(){
 uint32_t token=publication_cmd();publication_route();auto &in=publication_pending(token);allocation_accept=false;plj110m_deliver(in,2);
 assert(!queue_calls&&!allocations&&!frees&&!in.delivered&&in.token==token&&in.pdu[1]==2&&!writes);
}
static void sms_publish_high_mask(){
 uint32_t token=publication_cmd(0x22);publication_route(1);auto &in=publication_pending(token,1);plj110m_deliver(in,2);
 assert(queue_calls==1&&in.delivered&&plj110_mm_slots[0].state==2&&plj110_mm_slots[0].mask==0x22&&!writes);publication_release();
}
static void sms_publish_delivered_poison(){
 uint32_t token=publication_cmd();publication_route();auto &in=publication_pending(token);plj110m_deliver(in,2);assert(in.delivered);
 publication_changed_cmd();plj110m_del(0);publication_route();plj110q_clients[0].generation++;plj110m_poll();
 assert(queue_calls==1&&in.delivered&&in.generation==9&&in.token==token&&plj110_mm_slots[0].state==2&&!writes);
 assert(plj110_md_mipc_message_reply(token,1,0)==0&&plj110_mm_slots[0].state==2);publication_release();
}
/* Full synthetic Apple23 -> native indexed pre-read -> guarded mark-read.
 * No captured PDU. Native record is a bounded unread MT with index1. */
static void tag_record_cnf(uint64_t token,unsigned tag){
 uint8_t p[312];plj110cw_header(p,sizeof(p),0x608,1,(unsigned)token);
 plj110cw_scalar(p+16,0,0,4);plj110cw_scalar(p+24,0x100,3,1);plj110cw_scalar(p+32,0x103,1,2);
 plj110cw_put16(p+40,0x8104);plj110cw_put16(p+42,264);p[44]=1;p[46]=2;p[47]=(uint8_t)tag;
 plj110mi_rx(p,sizeof(p));
}
static plj110m_job &tag_pre_read(){
 plj110m_init_stage=2;plj110m_sims[0].ready=plj110m_sims[0].md_known=plj110m_sims[0].md_ready=true;plj110m_sims[0].init=PLJ110M_INIT_DONE;
 plj110q_clients[0].generation=9;
 const uint8_t req[20]={0,9,0,0x23,0,13,0,1,6,0,0,1,0,0,0,0,0x10,1,0,1};
 struct plj110ms_storage_request decoded={};assert(plj110ms_storage_decode(req,sizeof(req),&decoded)==PLJ110MS_OK&&decoded.modify);
 assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,req,sizeof(req))&&!replies);
 auto &j=plj110m_jobs[0];assert(j.op==PLJ110M_TAG&&j.follow);plj110m_poll();assert(j.token&&j.step==0);
 plj110mi_tick();assert(writes==1);tag_record_cnf(j.token,0);plj110m_poll();
 assert(j.op==PLJ110M_TAG&&j.step==1&&!j.token&&j.follow&&j.stored_len==3&&!j.answered);
 return j;
}
static plj110m_job &tag_mutation_queued(){
 auto &j=tag_pre_read();plj110m_poll();assert(j.token&&j.step==1&&!j.follow&&writes==1);
 const auto &s=plj110_mi_slots[0];assert(s.token==j.token&&s.state==1&&s.sms_guard&&s.sms_owner==j.slot&&s.sms_generation==j.generation);
 assert(s.sms_deadline_ms==j.deadline&&plj110mm_one(s.frame,s.len,0x103,0));return j;
}
static void sms_tag_guard_admission_deadline(){
 auto &j=tag_pre_read();fake_ms=j.deadline;unsigned next=plj110_mi_next;
 assert(!plj110m_store_submit(j)&&plj110_mi_next==next&&writes==1);plj110m_poll();assert(!j.op&&last_error==PLJ110Q_NOT_READY);
}
static void sms_tag_guard_writer_deadline(){
 auto &j=tag_mutation_queued();fake_ms=j.deadline;plj110mi_tick(); // no adapter poll: native writer is decisive
 assert(writes==1&&plj110_mi_slots[0].state==6);plj110m_poll();assert(!j.op&&replies==1&&last_error==PLJ110Q_NOT_READY);
}
static void sms_tag_guard_delete_before_select(){
 auto &j=tag_mutation_queued();plj110m_del(0);assert(j.answered&&plj110_mi_slots[0].state==6);
 plj110q_clients[0].generation++;plj110mi_tick();plj110m_poll();assert(writes==1&&!j.op&&!replies);
}
static void sms_tag_guard_owner_identity(){
 auto &j=tag_mutation_queued();
 plj110_md_mipc_message_mark_read_abandon(j.token+1,j.slot,j.generation);
 plj110_md_mipc_message_mark_read_abandon(j.token,j.slot+1,j.generation);
 plj110_md_mipc_message_mark_read_abandon(j.token,j.slot,j.generation+1);
 assert(plj110_mi_slots[0].state==1);plj110mi_tick();assert(writes==2&&plj110_mi_slots[0].state==2);
}
static void sms_tag_guard_control_loss(){
 auto &j=tag_mutation_queued();plj110w_control_ready=false;plj110m_poll();plj110mi_tick();
 assert(writes==1&&!j.op&&last_error==PLJ110Q_NOT_READY);
}
static void sms_tag_guard_selected_late(){
 auto &j=tag_mutation_queued();uint64_t token=j.token;plj110mi_tick();assert(writes==2&&plj110_mi_slots[0].state==2);
 fake_ms=j.deadline;plj110m_del(0);plj110q_clients[0].generation++;plj110m_poll();
 assert(j.token==token&&j.op==PLJ110M_TAG&&plj110_mi_slots[0].state==2&&!replies);
 tag_record_cnf(token,0);plj110m_poll();assert(j.step==2&&j.follow&&!j.token);
 plj110m_poll();assert(j.op==PLJ110M_TAG&&j.hold&&!j.token&&writes==2); // prior physical mutation remains held
}
static plj110m_job *tag_during_tx;
static void tag_delete_during_tx(){assert(tag_during_tx);fake_ms=tag_during_tx->deadline;plj110m_del(0);}
static void sms_tag_guard_partial_late(){
 auto &j=tag_mutation_queued();uint64_t token=j.token;tag_during_tx=&j;during_write=tag_delete_during_tx;plj110mi_tick();during_write=nullptr;
 assert(writes==2&&plj110_mi_slots[0].state==2&&j.token==token&&j.answered);
 tag_record_cnf(token,0);plj110m_poll();plj110m_poll();assert(j.op==PLJ110M_TAG&&j.step==2&&j.hold&&writes==2);
}
static void sms_tag_guard_followup_irrevocable(){
 auto &j=tag_mutation_queued();plj110mi_tick();tag_record_cnf(j.token,0);plj110m_poll();assert(j.step==2&&!j.token);
 plj110m_poll();uint64_t verification=j.token;assert(verification&&plj110_mi_slots[0].state==1&&!plj110_mi_slots[0].sms_guard);
 fake_ms=j.deadline;plj110m_del(0);plj110m_poll();assert(j.token==verification&&j.op==PLJ110M_TAG);
 plj110mi_tick();assert(writes==3&&plj110_mi_slots[0].state==2); // original readback still drains
 tag_record_cnf(verification,1);plj110m_poll();assert(!j.op&&!replies&&writes==3);
}
static void sms_tag_guard_generic_unaffected(){
 uint8_t p[56];plj110cw_header(p,sizeof(p),0x607,1,0);plj110cw_scalar(p+16,0x100,3,1);plj110cw_scalar(p+24,0x101,5,1);
 plj110cw_scalar(p+32,0x102,1,2);plj110cw_scalar(p+40,0x103,1,1);plj110cw_scalar(p+48,0x104,0,1);
 assert(!plj110_md_mipc_message_mark_read_submit(p,sizeof(p),0,9,100)); // guarded API must not accept a read-only frame
 uint64_t token=plj110_md_mipc_submit(p,sizeof(p));assert(token&&!plj110_mi_slots[0].sms_guard);
 plj110_md_mipc_message_mark_read_abandon(token,0,9);fake_ms=100;plj110mi_tick();assert(writes==1&&plj110_mi_slots[0].state==2);
}
static plj110m_job &ack_result_pending(int result=0){
 auto &s=plj110_mm_slots[0];s.token=7;s.state=5;s.result=result;s.id=0x8601;
 uint8_t req[7]={0,9,0,0x37};auto *j=plj110m_new(PLJ110M_ACK,0,0,req,7);assert(j);j->token=7;
 auto &in=plj110m_incoming_sms[0];in.token=7;in.delivered=in.replying=true;return *j;
}
static void release_ack_receipt(){assert(queued_frame);IOFreeData(queued_frame,20);queued_frame=nullptr;}
static void sms_ind_ack(bool positive){
 auto &in=plj110m_incoming_sms[0];in.ind=true;in.delivered=true;in.generation=plj110q_clients[0].generation;
 in.token=positive?0x80000001u:0x81000002u;
 uint8_t req[16]={0,9,0,0x37,0,9,0,1,6,0};plj110cw_put32(req+10,in.token);req[14]=1;req[15]=positive;
 queue_accept=false;
 assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,req,sizeof(req)));
 auto &j=plj110m_jobs[0];
 assert(!in.token&&j.op==PLJ110M_ACK&&j.ack_done&&j.ack_reply_pending&&!j.answered&&!j.ack_error);
 assert(!writes&&!replies&&ack_queue_calls==1);
 req[15]^=1;assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,req,sizeof(req)));
 assert(!replies&&!plj110m_jobs[1].op);
 queue_accept=true;fake_ms=j.deadline;plj110m_poll();
 assert(!j.op&&replies==1&&!last_error&&!writes&&plj110q_u16(last_packet+1)==9);
 release_ack_receipt();plj110m_poll();assert(replies==1&&!writes);
}
static void sms_ind_ack_positive(){sms_ind_ack(true);}
static void sms_ind_ack_negative(){sms_ind_ack(false);}
static void sms_ind_ack_missing_identity(){
 auto &in=plj110m_incoming_sms[0];in.ind=true;in.delivered=true;in.generation=plj110q_clients[0].generation;
 in.token=0x80000001u;
 uint8_t req[16]={0,9,0,0x37,0,9,0,1,6,0};plj110cw_put32(req+10,in.token);req[14]=req[15]=1;
 bridge_ack_live=false;
 assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,req,sizeof(req)));
 assert(in.token&&!plj110m_jobs[0].op&&!ack_queue_calls&&replies==1&&last_error==PLJ110Q_NOT_READY&&!writes);
 bridge_ack_live=true;
 assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,req,sizeof(req)));
 assert(!in.token&&!plj110m_jobs[0].op&&replies==2&&!last_error&&!writes);
 release_ack_receipt();
}
static void sms_ind_client_loss(){
 auto &a=plj110m_incoming_sms[0];a.token=0x80000001u;a.ind=a.delivered=true;
 auto &b=plj110m_incoming_sms[1];b=a;b.slot=1;
 auto &c=plj110m_incoming_sms[2];c=a;c.delivered=false;
 auto &d=plj110m_incoming_sms[3];d=a;d.ind=false;d.token=7;
 plj110m_del(0);assert(!a.token&&b.token&&c.token&&d.token==7&&!writes&&!replies);
}
static void sms_ack_completion_queue_retry(){
 auto &j=ack_result_pending();queue_accept=false;plj110m_poll();
 assert(j.op==PLJ110M_ACK&&j.ack_done&&j.ack_reply_pending&&!j.answered&&!j.ack_error&&!replies&&!writes);
 assert(!plj110_mm_slots[0].state&&!plj110m_incoming_sms[0].token); // native success retired, pure reply retained
 queue_accept=true;plj110m_poll();assert(!j.op&&replies==1&&!last_error&&!writes);release_ack_receipt();
 plj110m_poll();assert(replies==1&&!writes);
}
static void sms_ack_completion_oom(){
 auto &j=ack_result_pending();allocation_accept=false;plj110m_poll();
 assert(j.ack_done&&j.ack_reply_pending&&!j.answered&&!ack_queue_calls&&!replies&&!writes);
 allocation_accept=true;plj110m_poll();assert(!j.op&&replies==1&&!writes);release_ack_receipt();
}
static void sms_ack_completion_original_result(){
 auto &j=ack_result_pending();queue_accept=false;plj110m_poll();fake_ms=j.deadline;
 queue_accept=true;plj110m_poll();assert(!j.op&&replies==1&&!last_error&&!writes);release_ack_receipt();
}
static void sms_ack_completion_timeout_late(){
 auto &j=ack_result_pending();plj110_mm_slots[0].state=4;fake_ms=j.deadline;queue_accept=false;plj110m_poll();
 assert(!j.ack_done&&j.ack_reply_pending&&j.ack_error==PLJ110Q_NOT_READY&&!replies);
 plj110mm_tx_done(7,0);queue_accept=true;plj110m_poll();
 assert(!j.op&&replies==1&&last_error==PLJ110Q_NOT_READY&&!writes);release_ack_receipt();
}
static uint64_t ack_lock_deadline;
static void ack_cross_deadline(){fake_ms=ack_lock_deadline;during_md_lock=nullptr;}
static void sms_ack_completion_lock_deadline(){
 auto &j=ack_result_pending();ack_lock_deadline=j.deadline;during_md_lock=ack_cross_deadline;plj110m_poll();
 assert(!j.op&&replies==1&&last_error==PLJ110Q_NOT_READY&&!writes);release_ack_receipt();
}
static void sms_ack_completion_delete(){
 auto &j=ack_result_pending();queue_accept=false;plj110m_poll();plj110m_del(0);plj110q_clients[0].generation++;
 queue_accept=true;plj110m_poll();assert(!j.op&&!replies&&!writes&&!queued_frame);
}
static void sms_ack_completion_bridge_reuse(){
 auto &j=ack_result_pending();queue_accept=false;plj110m_poll();bridge_ack_generation++;
 queue_accept=true;plj110m_poll();assert(j.ack_done&&!j.answered&&!replies&&!writes&&!queued_frame);
 plj110m_del(0);plj110m_poll();assert(!j.op&&!replies);
}
static void sms_ack_completion_release_pending(){
 auto &j=ack_result_pending();bridge_ack_live=false;plj110m_poll();
 assert(j.ack_done&&j.ack_reply_pending&&!j.answered&&!replies&&!queued_frame);
 plj110m_del(0);plj110m_poll();assert(!j.op&&!writes&&!replies);
}
static void sms_ack_completion_physical_failure(){
 auto &j=ack_result_pending(PLJ110_AT_OFFLINE);queue_accept=false;plj110m_poll();
 assert(j.ack_done&&j.ack_error==PLJ110Q_NOT_READY&&plj110_mm_slots[0].state==6&&plj110m_incoming_sms[0].held);
 queue_accept=true;plj110m_poll();assert(!j.op&&replies==1&&last_error==PLJ110Q_NOT_READY&&!writes);release_ack_receipt();
 assert(plj110m_incoming_sms[0].token==7&&plj110_mm_slots[0].token==7);
}
static plj110m_job &ack_command_admitted(uint8_t req[16]){
 plj110m_init_stage=2;plj110m_sims[0].init=PLJ110M_INIT_DONE;
 uint8_t p[24],out[24];plj110cw_header(p,24,0x8601,1,44);plj110cw_scalar(p+16,0x100,3,1);plj110mi_rx(p,24);
 uint32_t n=0,token=0;assert(plj110_md_mipc_message_event(out,24,&n,&token)==1&&token);
 auto &in=plj110m_incoming_sms[0];in.token=token;in.delivered=true;in.generation=plj110q_clients[0].generation;
 bzero(req,16);req[1]=9;req[3]=0x37;req[5]=9;req[7]=1;req[8]=6;plj110cw_put32(req+10,token);req[14]=req[15]=1;
 assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,req,16)&&!replies&&!writes);
 auto &j=plj110m_jobs[0];assert(j.op==PLJ110M_ACK&&j.token==token&&plj110_mm_slots[0].state==3&&in.replying);return j;
}
static void sms_ack_retry_before_physical(bool changed){
 uint8_t req[16];auto &j=ack_command_admitted(req);auto original=plj110_mm_slots[0];
 if(changed)req[15]=0;assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,req,16));
 assert(!replies&&!writes&&j.op==PLJ110M_ACK&&!j.ack_done&&!j.ack_reply_pending&&!j.answered);
 assert(!memcmp(&original,&plj110_mm_slots[0],sizeof(original))&&j.req[15]==1&&!plj110m_jobs[1].op);
}
static void sms_ack_retry_before_identical(){sms_ack_retry_before_physical(false);}
static void sms_ack_retry_before_changed(){sms_ack_retry_before_physical(true);}
static void sms_ack_retry_after_physical(bool changed){
 uint8_t req[16];auto &j=ack_command_admitted(req);queue_accept=false;plj110mi_tick();plj110m_poll();
 assert(writes==1&&j.ack_done&&j.ack_reply_pending&&!j.answered&&!plj110m_incoming_sms[0].token&&!plj110_mm_slots[0].state);
 if(changed)req[15]=0;assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,req,16));
 assert(!replies&&writes==1&&j.ack_error==0&&j.req[15]==1&&!plj110m_jobs[1].op);
 queue_accept=true;plj110m_poll();assert(!j.op&&replies==1&&!last_error&&writes==1&&plj110q_u16(last_packet+1)==9);
 release_ack_receipt();plj110mi_tick();assert(writes==1&&replies==1);
}
static void sms_ack_retry_after_identical(){sms_ack_retry_after_physical(false);}
static void sms_ack_retry_after_changed(){sms_ack_retry_after_physical(true);}
static void sms_ack_retry_malformed_before(){
 uint8_t req[16];auto &j=ack_command_admitted(req);uint8_t malformed[20];memcpy(malformed,req,16);
 malformed[5]=13;malformed[16]=1;malformed[17]=1;malformed[18]=0;malformed[19]=0;
 assert(plj110m_ack_repeated(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+5,malformed,sizeof(malformed)));
 assert(!replies&&!writes&&j.op==PLJ110M_ACK&&!j.ack_reply_pending&&j.len==16&&plj110_mm_slots[0].state==3);
}
static void sms_ack_retry_malformed_after(){
 uint8_t req[16];auto &j=ack_command_admitted(req);queue_accept=false;plj110mi_tick();plj110m_poll();req[5]=8;
 assert(plj110m_ack_repeated(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+5,req,sizeof(req)));
 assert(!replies&&writes==1&&j.ack_done&&j.ack_error==0);queue_accept=true;plj110m_poll();
 assert(!j.op&&replies==1&&!last_error&&writes==1);release_ack_receipt();
}
static void sms_ack_retry_entry_scope(){
 uint8_t req[16];auto &j=ack_command_admitted(req);
 assert(!plj110m_ack_repeated(CBQ_PORT_BASE,PLJ110BB_NODE+1,PLJ110BB_PORT_BASE+5,req,16));
 assert(!plj110m_ack_repeated(CBQ_PORT_BASE-1,PLJ110BB_NODE,PLJ110BB_PORT_BASE+5,req,16));
 assert(!plj110m_ack_repeated(CBQ_PORT_BASE+CBQ_MAX_CLIENTS,PLJ110BB_NODE,PLJ110BB_PORT_BASE+5,req,16));
 assert(!plj110m_ack_repeated(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+0x21,req,16));
 assert(!plj110m_ack_repeated(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+5,nullptr,16));
 assert(!plj110m_ack_repeated(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+5,req,6));
 req[0]=2;assert(!plj110m_ack_repeated(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+5,req,16));req[0]=0;
 req[3]=0x20;assert(!plj110m_ack_repeated(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+5,req,16));req[3]=0x37;
 req[1]++;assert(!plj110m_ack_repeated(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+5,req,16));req[1]--;
 plj110q_clients[0].generation++;assert(!plj110m_ack_repeated(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+5,req,16));
 assert(j.op==PLJ110M_ACK&&!replies&&!writes&&plj110_mm_slots[0].state==3);
}
static void sms_diag_ready(unsigned sim){
 plj110m_init_stage=2;auto &s=plj110m_sims[sim];s.wanted=s.ready=s.md_known=s.md_ready=true;s.init=PLJ110M_INIT_DONE;
}
static plj110m_job *sms_diag_job(unsigned sim){
 for(auto &j:plj110m_jobs)if(j.op==PLJ110M_DIAG&&j.sim==sim)return &j;return nullptr;
}
static uint64_t sms_diag_status_cnf(uint64_t token,unsigned result=0){
 uint8_t p[64]={};plj110cw_header(p,sizeof(p),0x60c,1,(unsigned)token);plj110cw_scalar(p+16,0,result,4);
 plj110cw_scalar(p+24,0x100,7,4);plj110cw_scalar(p+32,0x101,11,2);plj110cw_scalar(p+40,0x102,22,2);
 plj110cw_scalar(p+48,0x103,33,2);plj110cw_scalar(p+56,0x104,0,1);plj110cw_put16(p+14,48);plj110mi_rx(p,sizeof(p));return token;
}
static void sms_diag_request_boundary(){
 uint8_t p[24]={};plj110cw_header(p,16,0x60b,1,0);assert(plj110_md_mipc_submit(p,16));
 p[8]=0;assert(!plj110_md_mipc_submit(p,16));p[8]=3;assert(!plj110_md_mipc_submit(p,16));
 p[8]=1;plj110cw_scalar(p+16,0x100,3,1);plj110cw_put16(p+14,8);assert(!plj110_md_mipc_submit(p,24));
 plj110_mm_poisoned=1;plj110cw_header(p,16,0x60b,1,0);assert(!plj110_md_mipc_submit(p,16));
}
static void sms_diag_disabled(){
 sms_diag_ready(0);plj110m_poll();assert(!sms_diag_job(0)&&!writes&&!plj110m_sims[0].diag_stage);
}
static void sms_diag_status_then_cmgr_error(){
 sms_diag_enabled=true;sms_diag_ready(0);plj110m_poll();auto *jp=sms_diag_job(0);assert(jp&&jp->step==0&&jp->follow);
 plj110m_poll();assert(jp->token);plj110mi_tick();assert(writes==1&&last_length==16&&plj110q_u16(last_frame+10)==0x60b);
 uint64_t status=jp->token;sms_diag_status_cnf(status);plj110m_poll();assert(jp->op==PLJ110M_DIAG&&jp->step==1&&jp->follow&&!jp->token);
 plj110m_poll();assert(jp->token);plj110mi_tick();assert(writes==2&&plj110q_u16(last_frame+10)==0x607);
 assert(plj110mm_one(last_frame,last_length,0x100,3)&&plj110mm_one(last_frame,last_length,0x101,5));
 assert(plj110mm_one(last_frame,last_length,0x103,0)&&plj110mm_one(last_frame,last_length,0x104,0));
 auto index=plj110w_tlv(last_frame,last_length,0x102);assert(index.p&&index.n==2&&plj110q_u16(index.p)==1);
 uint8_t p[32];plj110cw_header(p,sizeof(p),0x608,1,(unsigned)jp->token);plj110cw_scalar(p+16,0,0x210000,4);
 plj110cw_scalar(p+24,0x103,0,2);plj110mi_rx(p,sizeof(p));plj110m_poll();
 assert(!jp->op&&plj110m_sims[0].diag_stage==2&&!replies&&writes==2);
}
static void sms_diag_status_then_cmgr_success(){
 sms_diag_enabled=true;sms_diag_ready(0);plj110m_poll();auto *jp=sms_diag_job(0);assert(jp);
 plj110m_poll();assert(jp->token);plj110mi_tick();sms_diag_status_cnf(jp->token);plj110m_poll();
 assert(jp->step==1&&!jp->token);plj110m_poll();assert(jp->token);plj110mi_tick();
 uint8_t p[312]={},record[264]={};record[0]=1;record[3]=0;record[2]=2;
 plj110cw_header(p,sizeof(p),0x608,1,(unsigned)jp->token);plj110cw_scalar(p+16,0,0,4);
 plj110cw_scalar(p+24,0x100,3,1);plj110cw_scalar(p+32,0x103,1,2);plj110cw_put16(p+36,1);
 plj110cw_put16(p+40,0x8104);plj110cw_put16(p+42,264);memcpy(p+44,record,sizeof(record));plj110cw_put16(p+14,296);assert(plj110w_wire(p,sizeof(p)));plj110mi_rx(p,sizeof(p));plj110m_poll();
 assert(!jp->op&&plj110m_sims[0].diag_stage==2&&!replies);
}
static void sms_diag_status_failure(){
 sms_diag_enabled=true;sms_diag_ready(0);plj110m_poll();auto *jp=sms_diag_job(0);assert(jp);
 plj110m_poll();assert(jp->token);plj110mi_tick();assert(writes==1);sms_diag_status_cnf(jp->token,0x210000);plj110m_poll();
 assert(!jp->op&&plj110m_sims[0].diag_stage==2&&!replies&&writes==1);
}
static void bind_wms(unsigned route,unsigned expected){
 const unsigned before=replies,old=plj110q_clients[0].sim_slot;
 uint8_t req[11]={0,7,0,0x4c,0,4,0,1,1,0,(uint8_t)route};
 assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,req,sizeof(req)));
 assert(replies==before+1&&last_error==expected);
 assert(plj110q_clients[0].sim_slot==(expected?old:route));
}
static void sms_rebind_old_job(){
 uint8_t req[7]={0,5,0,0x20};
 auto *old=plj110m_new(PLJ110M_SEND,0,0,req,sizeof(req));assert(old);
 uint64_t token=sms_send_pending(old);plj110mi_tick();assert(writes==1);
 bind_wms(1,PLJ110Q_BUSY);
 plj110m_del(0);plj110q_clients[0].generation++;
 bind_wms(1,0);
 assert(old->op==PLJ110M_SEND&&old->sim==0&&old->answered&&old->token==token);
 assert(!plj110m_send_repeated_wire(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+5,req,sizeof(req)));
 uint8_t p[32];plj110cw_header(p,32,0x606,1,(unsigned)token);
 plj110cw_scalar(p+16,0,0,4);plj110cw_scalar(p+24,0x103,1,1);plj110mi_rx(p,32);
 plj110m_poll();assert(!old->op&&writes==1&&replies==2&&plj110q_clients[0].sim_slot==1);
}
static void sms_rebind_old_mt(){
 auto &in=plj110m_incoming_sms[0];in.token=7;in.delivered=true;in.slot=0;
 in.generation=plj110q_clients[0].generation;
 bind_wms(1,PLJ110Q_BUSY);
 plj110m_del(0);plj110q_clients[0].generation++;
 bind_wms(1,0);bind_wms(0,0);
 // A new allocation returning to the same SIM cannot ACK the previous MT.
 uint8_t req[16]={0,9,0,0x37,0,9,0,1,6,0};plj110cw_put32(req+10,in.token);req[14]=req[15]=1;
 assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,req,sizeof(req)));
 assert(last_error==PLJ110Q_ARG&&in.token==7&&!in.replying&&!writes);
}
static void sms_rebind_diag_not_client(){
 uint8_t req[7]={};auto *j=plj110m_new(PLJ110M_DIAG,0,0,req,sizeof(req),true);assert(j);
 bind_wms(1,0);
 assert(j->sim==0&&j->op==PLJ110M_DIAG&&j->background&&!writes);
}
static uint64_t ims_read_start(){
 uint8_t req[7]={0,10,0,0x20};
 assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+0x21,req,sizeof(req)));
 auto &j=plj110m_jobs[0];assert(j.op==PLJ110M_REG&&j.token);
 plj110mi_tick();assert(plj110q_u16(last_frame+10)==0xa04);
 return j.token;
}
static void ims_cnf(uint64_t t,unsigned reg=2){
 uint8_t p[40];plj110cw_header(p,40,0xa05,1,(unsigned)t);
 plj110cw_scalar(p+16,0,0,4);plj110cw_scalar(p+24,0x100,0,1);plj110cw_scalar(p+32,0x101,reg,1);
 plj110mi_rx(p,sizeof(p));
}
static void ims_read_expiry(){
 uint64_t token=ims_read_start();fake_ms=plj110m_jobs[0].deadline;plj110m_poll();
 assert(!plj110m_jobs[0].op&&replies==1&&last_error==PLJ110Q_NOT_READY);
 assert(!plj110_mi_slots[0].state);
 uint64_t next=ims_read_start();assert(next!=token);
 ims_cnf(token);plj110m_poll();assert(!plj110m_sims[0].reg_valid&&replies==1);
 ims_cnf(next,3);plj110m_poll();
 assert(plj110m_sims[0].reg_valid&&plj110m_sims[0].reg==0&&replies==2&&!last_error);
}
static void ims_read_delete(){
 uint64_t t=ims_read_start();
 plj110m_del(0);plj110q_clients[0].generation++;
 assert(!plj110m_jobs[0].op&&!plj110_mi_slots[0].state);
 ims_cnf(t);plj110m_poll();assert(!plj110m_sims[0].reg_valid&&!replies);
}
static void ims_read_control_loss(){
 uint64_t t=ims_read_start();ims_cnf(t);plj110w_control_ready=false;plj110m_poll();
 assert(!plj110m_sims[0].reg_valid&&!plj110m_jobs[0].op&&last_error==PLJ110Q_NOT_READY&&replies==1);
}
static void ims_read_during_lock(){
 uint64_t t=ims_read_start();ims_cnf(t);
 during_md_lock=[](){fake_ms=plj110m_jobs[0].deadline;during_md_lock=nullptr;};
 plj110m_poll();assert(!plj110m_sims[0].reg_valid&&last_error==PLJ110Q_NOT_READY&&replies==1&&!plj110m_jobs[0].op);
}
static void ims_read_after_take(){
 uint64_t t=ims_read_start();ims_cnf(t);
 uint8_t p[PLJ110_MIPC_FRAME_MAX]={};auto &job=plj110m_jobs[0];
 // Skip preflight online(), then cross the deadline inside native take().
 during_md_lock=[](){during_md_lock=[](){fake_ms=plj110m_jobs[0].deadline;during_md_lock=nullptr;};};
 plj110m_reg_read_poll(job,p,sizeof(p));
 assert(!during_md_lock&&fake_ms==60000&&!plj110m_sims[0].reg_valid&&!job.op);
 assert(replies==1&&last_error==PLJ110Q_NOT_READY&&!plj110_mi_slots[0].state);
}
static void ims_read_boot_after_take(){
 uint8_t p[PLJ110_MIPC_FRAME_MAX]={};auto &s=plj110m_sims[0];s.ims_hold=false;s.ims_stage=2;
 plj110m_ims_poll(p,sizeof(p));assert(s.ims_token&&s.ims_stage==3);
 plj110mi_tick();ims_cnf(s.ims_token);
 during_md_lock=[](){during_md_lock=[](){fake_ms=plj110m_sims[0].ims_deadline;during_md_lock=nullptr;};};
 plj110m_ims_poll(p,sizeof(p));
 assert(!during_md_lock&&fake_ms==60000&&!s.reg_valid&&s.ims_hold&&!s.ims_token&&!replies);
}
static void ims_read_subscription_recovery(){
 plj110m_clients[0].ims_ind=true;plj110m_poll();
 auto &j=plj110m_jobs[0];assert(j.op==PLJ110M_REG&&j.background);plj110mi_tick();
 uint64_t old=j.token;fake_ms=j.deadline;plj110m_poll();
 assert(j.op==PLJ110M_REG&&j.background&&j.token!=old&&j.token&&!replies);
 plj110mi_tick();ims_cnf(j.token);plj110m_poll();
 assert(plj110m_sims[0].reg_valid&&plj110m_sims[0].reg==2&&replies==1);
}
static uint64_t smsc_read_start(unsigned tx=19){
 uint8_t req[7]={0,(uint8_t)tx,0,0x34};plj110m_sims[0].ready=true;
 assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+5,req,sizeof(req)));
 plj110m_poll();plj110mi_tick();assert(plj110q_u16(last_frame+10)==0x601&&plj110mm_one(last_frame,last_length,0x102,1));
 return plj110q_u16(last_frame+12);
}
static void smsc_cnf(uint64_t token){
 uint8_t p[32];plj110cw_header(p,sizeof(p),0x602,1,(unsigned)token);
 plj110cw_scalar(p+16,0,0,4);plj110cw_put16(p+24,0x8101);plj110cw_put16(p+26,3);
 p[28]='0';p[29]='1';p[30]=0;p[31]=0;plj110mi_rx(p,sizeof(p));
}
static void smsc_read_reuse(){
 for(unsigned i=1;i<=PLJ110_MI_SLOTS;i++){
  assert(smsc_read_start(i));plj110m_del(0);plj110q_clients[0].generation++;
 }
 // Lost reads from repeatedly recycled WMS clients must not strand all
 // MIPC slots and prevent unrelated IMS / voice reads from entering.
 uint8_t q[16]={};plj110cw_header(q,sizeof(q),0x42f,2,0);
 assert(plj110_md_mipc_submit(q,sizeof(q)));
 assert(writes==PLJ110_MI_SLOTS&&!replies);
}
static void smsc_read_expiry(){
 uint64_t token=smsc_read_start();fake_ms=20000;plj110m_poll();
 assert(!plj110m_jobs[0].op&&!plj110_mi_slots[0].state&&replies==1&&last_error==PLJ110Q_NOT_READY);
 uint64_t next=smsc_read_start(20);assert(next!=token);
 smsc_cnf(token);plj110m_poll();assert(replies==1&&plj110m_jobs[0].token==next);
 smsc_cnf(next);plj110m_poll();assert(!plj110m_jobs[0].op&&replies==2&&!last_error&&writes==2);
}
static void smsc_read_stale_ready(){
 uint64_t token=smsc_read_start();smsc_cnf(token);
 plj110m_md_ready(0,false);plj110m_md_ready(0,true);plj110m_sims[0].ready=true;
 plj110m_poll();assert(replies==1&&last_error==PLJ110Q_NOT_READY&&!plj110m_jobs[0].op&&!plj110_mi_slots[0].state);
}
static void smsc_read_no_mutation_drop(){
 plj110w_frame host(0x601);host.byte(0x100,0);host.byte(0x105,1);host.byte(0x106,2);
 plj110w_frame cfg(0x601);cfg.byte(0x108,1);
 uint64_t h=host.submit(),c=cfg.submit();assert(h&&c);
 plj110_md_mipc_smsc_query_abandon(h);plj110_md_mipc_smsc_query_abandon(c);
 plj110mi_tick();plj110mi_tick();assert(writes==2);
 cnf(h,0x602);cnf(c,0x602);
 plj110_md_mipc_smsc_query_abandon(h);plj110_md_mipc_smsc_query_abandon(c);
 uint8_t p[40];unsigned n;
 assert(plj110_md_mipc_take(h,p,sizeof(p),&n)==1);
 assert(plj110_md_mipc_take(c,p,sizeof(p),&n)==1);
}
static void smsc_read_take_deadline(){
 uint64_t t=smsc_read_start();smsc_cnf(t);
 auto &j=plj110m_jobs[0];uint8_t p[PLJ110_MIPC_FRAME_MAX]={};
 during_md_lock=[](){during_md_lock=[](){fake_ms=plj110m_jobs[0].deadline;during_md_lock=nullptr;};};
 plj110m_smsc_poll(j,p,sizeof(p));
 assert(!during_md_lock&&fake_ms==20000&&!j.op&&replies==1&&last_error==PLJ110Q_NOT_READY);
 for(uint8_t c:p)assert(!c);
}
static void read_receipt_retry(bool ims,bool oom){
 uint64_t t=ims?ims_read_start():smsc_read_start();
 if(ims)ims_cnf(t);else smsc_cnf(t);
 if(oom)allocation_accept=false;else read_queue_accept=false;
 plj110m_poll();auto &j=plj110m_jobs[0];
 assert(j.answered&&!j.token&&j.receipt_pending&&!replies&&writes==1);
 uint8_t req[7]={};memcpy(req,j.req,7);
 assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+(ims?0x21:5),req,sizeof(req)));
 assert(!plj110m_jobs[1].op);
 allocation_accept=true;read_queue_accept=true;plj110m_poll();
 assert(!j.op&&replies==1&&!last_error&&writes==1);
 assert(plj110q_u16(last_packet+3)==(ims?0x20:0x34)&&plj110q_u16(last_packet+1)==plj110q_u16(req+1));
 assert(last_packet_len==(ims?21u:23u)&&allocations==frees);
 plj110m_poll();assert(replies==1&&writes==1);
}
static void ims_read_receipt_queue(){read_receipt_retry(true,false);}
static void smsc_read_receipt_queue(){read_receipt_retry(false,false);}
static void ims_read_receipt_oom(){read_receipt_retry(true,true);}
static void smsc_read_receipt_oom(){read_receipt_retry(false,true);}
static void ims_read_receipt_stale(){
 uint64_t t=ims_read_start();ims_cnf(t);read_queue_accept=false;plj110m_poll();
 assert(!replies&&plj110m_sims[0].reg_valid&&plj110m_sims[0].reg==2);
 plj110m_sims[0].reg_epoch++;plj110m_reg(0,0);read_queue_accept=true;plj110m_poll();
 assert(replies==1&&last_error==PLJ110Q_NOT_READY&&last_packet_len==14&&!plj110m_jobs[0].op&&writes==1);
}
static void smsc_read_receipt_expired(){
 uint64_t t=smsc_read_start();smsc_cnf(t);read_queue_accept=false;plj110m_poll();
 assert(!replies);fake_ms=20000;read_queue_accept=true;plj110m_poll();
 assert(replies==1&&last_error==PLJ110Q_NOT_READY&&last_packet_len==14&&!plj110m_jobs[0].op&&writes==1);
}
static void ims_read_receipt_generation(){
 uint64_t t=ims_read_start();ims_cnf(t);read_queue_accept=false;plj110m_poll();
 assert(!replies&&plj110m_jobs[0].receipt_pending);
 bridge_ack_generation++;read_queue_accept=true;plj110m_poll();
 assert(!plj110m_jobs[0].op&&!replies&&writes==1&&allocations==frees);
}
static void smsc_read_receipt_delete(){
 uint64_t t=smsc_read_start();smsc_cnf(t);read_queue_accept=false;plj110m_poll();
 assert(!replies&&plj110m_jobs[0].receipt_pending);
 plj110m_del(0);plj110q_clients[0].generation++;read_queue_accept=true;plj110m_poll();
 assert(!plj110m_jobs[0].op&&!replies&&writes==1&&allocations==frees);
}
static void ims_read_receipt_early_error(){
 uint8_t req[7]={0,10,0,0x20};plj110w_control_ready=false;read_queue_accept=false;
 assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+0x21,req,sizeof(req)));
 assert(plj110m_jobs[0].receipt_pending&&!plj110m_jobs[0].token&&!writes&&!replies);
 plj110w_control_ready=true;read_queue_accept=true;plj110m_poll();
 assert(replies==1&&last_error==PLJ110Q_NOT_READY&&!plj110m_jobs[0].op&&!writes);
}
static void smsc_read_receipt_after_alloc(){
 uint64_t t=smsc_read_start();smsc_cnf(t);
 during_allocation=[](){plj110m_sims[0].ready_epoch++;during_allocation=nullptr;};
 plj110m_poll();plj110m_poll();
 assert(replies==1&&last_error==PLJ110Q_NOT_READY&&!plj110m_jobs[0].op&&writes==1&&allocations==frees);
}
static void ims_read_receipt_during_admission(){
 uint64_t t=ims_read_start();ims_cnf(t);
 during_allocation=[](){fake_ms=plj110m_jobs[0].deadline;during_allocation=nullptr;};
 plj110m_poll();plj110m_poll();
 assert(replies==1&&last_error==PLJ110Q_NOT_READY&&!plj110m_jobs[0].op&&writes==1&&allocations==frees);
}
static void ims_read_receipt_reuse(){
 uint64_t t=ims_read_start();uint8_t req[8]={0,10,0,0x20,0,9};
 assert(plj110m_read_repeated_wire(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+0x21,req,sizeof(req)));
 assert(!plj110m_read_repeated_wire(CBQ_PORT_BASE,PLJ110BB_NODE+1,PLJ110BB_PORT_BASE+0x21,req,sizeof(req)));
 assert(!plj110m_read_repeated_wire(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+5,req,sizeof(req)));
 assert(!plj110m_read_repeated_wire(CBQ_PORT_BASE,PLJ110BB_NODE,PLJ110BB_PORT_BASE+0x21,req,6));
 assert(plj110m_request(CBQ_PORT_BASE,PLJ110BB_PORT_BASE+0x21,req,sizeof(req)));
 assert(!plj110m_jobs[1].op&&!replies);
 ims_cnf(t,1);read_queue_accept=false;plj110m_poll();
 assert(!replies&&plj110m_jobs[0].receipt_pending&&!plj110m_sims[0].reg_valid);
 plj110m_sims[0].reg_epoch++;plj110m_reg(0,2);read_queue_accept=true;plj110m_poll();
 assert(replies==1&&last_error==PLJ110Q_NOT_READY&&writes==1&&last_packet_len==14);
}
int main(int argc,char **argv){
 assert(argc==2);plj110mi_online(1);plj110w_control_ready=true;
 /* ACK tests count every native write. Park independent boot traffic
  * so a new 0307 or 0a1c cannot be mistaken for a duplicate physical ACK. */
 if(!strncmp(argv[1],"smsc_read_",10)||!strncmp(argv[1],"ims_read_",9)||!strncmp(argv[1],"sms_ack_",8)||!strncmp(argv[1],"sms_ind_",8)){
  plj110m_init_stage=2;
  for(auto &s:plj110m_sims){s.ims_hold=s.ind_hold=s.mem_hold=s.init_hold=s.fx_hold=true;}
 }
 struct {const char *name;void (*run)();} cases[]={
  {"sms_rebind_old_job",sms_rebind_old_job},{"sms_rebind_old_mt",sms_rebind_old_mt},
  {"sms_rebind_diag_not_client",sms_rebind_diag_not_client},
  {"smsc_read_no_mutation_drop",smsc_read_no_mutation_drop},{"smsc_read_take_deadline",smsc_read_take_deadline},
  {"ims_read_receipt_early_error",ims_read_receipt_early_error},
  {"smsc_read_receipt_after_alloc",smsc_read_receipt_after_alloc},
  {"ims_read_receipt_during_admission",ims_read_receipt_during_admission},
  {"ims_read_receipt_reuse",ims_read_receipt_reuse},
  {"ims_read_receipt_queue",ims_read_receipt_queue},{"smsc_read_receipt_queue",smsc_read_receipt_queue},
  {"ims_read_receipt_oom",ims_read_receipt_oom},{"smsc_read_receipt_oom",smsc_read_receipt_oom},
  {"ims_read_receipt_stale",ims_read_receipt_stale},{"smsc_read_receipt_expired",smsc_read_receipt_expired},
  {"ims_read_receipt_generation",ims_read_receipt_generation},{"smsc_read_receipt_delete",smsc_read_receipt_delete},
  {"smsc_read_reuse",smsc_read_reuse},{"smsc_read_expiry",smsc_read_expiry},{"smsc_read_stale_ready",smsc_read_stale_ready},
  {"ims_read_after_take",ims_read_after_take},{"ims_read_boot_after_take",ims_read_boot_after_take},
  {"ims_read_expiry",ims_read_expiry},{"ims_read_delete",ims_read_delete},{"ims_read_control_loss",ims_read_control_loss},
  {"ims_read_during_lock",ims_read_during_lock},{"ims_read_subscription_recovery",ims_read_subscription_recovery},
  {"global_exact_deadline",global_exact_deadline},{"global_late_cnf",global_late_cnf},
  {"sim_exact_deadline",sim_exact_deadline},{"sim_independent_deadlines",sim_independent_deadlines},
  {"init_offline_drain",init_offline_drain},{"job_send_deadline",job_send_deadline},{"job_ack_deadline",job_ack_deadline},
  {"queued_control_loss",queued_control_loss},{"sms_poison_admission_scope",sms_poison_admission_scope},
  {"sms_poison_global_drain",sms_poison_global_drain},{"sms_poison_host_ready_drain",sms_poison_host_ready_drain},
  {"sms_poison_global_pre_tx",sms_poison_global_pre_tx},{"sms_poison_sim_pre_tx",sms_poison_sim_pre_tx},
  {"sms_poison_queued_and_ready",sms_poison_queued_and_ready},{"sms_poison_send_pre_tx",sms_poison_send_pre_tx},
  {"sms_poison_tag_before_mutation",sms_poison_tag_before_mutation},{"sms_poison_tag_after_mutation",sms_poison_tag_after_mutation},
  {"sms_poison_sent_mo_drain",sms_poison_sent_mo_drain},{"sms_poison_selected_ack_drain",sms_poison_selected_ack_drain},
  {"sms_poison_unknown_token_retained",sms_poison_unknown_token_retained},
  {"sms_publish_native_receipt",sms_publish_native_receipt},{"sms_publish_native_invalid",sms_publish_native_invalid},
  {"sms_publish_native_non_cs",sms_publish_native_non_cs},
  {"sms_publish_event_poison",sms_publish_event_poison},{"sms_publish_allocation_poison",sms_publish_allocation_poison},
  {"sms_publish_control_loss",sms_publish_control_loss},{"sms_publish_transport_loss",sms_publish_transport_loss},
  {"sms_publish_at_loss",sms_publish_at_loss},{"sms_publish_queue_retry",sms_publish_queue_retry},
  {"sms_publish_queue_retry_poison",sms_publish_queue_retry_poison},{"sms_publish_oom",sms_publish_oom},
  {"sms_publish_high_mask",sms_publish_high_mask},{"sms_publish_delivered_poison",sms_publish_delivered_poison},
  {"sms_tag_guard_admission_deadline",sms_tag_guard_admission_deadline},{"sms_tag_guard_writer_deadline",sms_tag_guard_writer_deadline},
  {"sms_tag_guard_delete_before_select",sms_tag_guard_delete_before_select},{"sms_tag_guard_owner_identity",sms_tag_guard_owner_identity},
  {"sms_tag_guard_control_loss",sms_tag_guard_control_loss},{"sms_tag_guard_selected_late",sms_tag_guard_selected_late},
  {"sms_tag_guard_partial_late",sms_tag_guard_partial_late},{"sms_tag_guard_followup_irrevocable",sms_tag_guard_followup_irrevocable},
  {"sms_tag_guard_generic_unaffected",sms_tag_guard_generic_unaffected},
  {"sms_ind_ack_positive",sms_ind_ack_positive},{"sms_ind_ack_negative",sms_ind_ack_negative},
  {"sms_ind_client_loss",sms_ind_client_loss},{"sms_ind_ack_missing_identity",sms_ind_ack_missing_identity},
  {"sms_ack_completion_queue_retry",sms_ack_completion_queue_retry},{"sms_ack_completion_oom",sms_ack_completion_oom},
  {"sms_ack_completion_original_result",sms_ack_completion_original_result},{"sms_ack_completion_timeout_late",sms_ack_completion_timeout_late},
  {"sms_ack_completion_lock_deadline",sms_ack_completion_lock_deadline},
  {"sms_ack_completion_delete",sms_ack_completion_delete},{"sms_ack_completion_bridge_reuse",sms_ack_completion_bridge_reuse},
  {"sms_ack_completion_release_pending",sms_ack_completion_release_pending},{"sms_ack_completion_physical_failure",sms_ack_completion_physical_failure},
  {"sms_ack_retry_before_identical",sms_ack_retry_before_identical},{"sms_ack_retry_before_changed",sms_ack_retry_before_changed},
  {"sms_ack_retry_after_identical",sms_ack_retry_after_identical},{"sms_ack_retry_after_changed",sms_ack_retry_after_changed},
  {"sms_ack_retry_malformed_before",sms_ack_retry_malformed_before},{"sms_ack_retry_malformed_after",sms_ack_retry_malformed_after},
  {"sms_ack_retry_entry_scope",sms_ack_retry_entry_scope},
  {"sms_diag_request_boundary",sms_diag_request_boundary},{"sms_diag_disabled",sms_diag_disabled},{"sms_diag_status_then_cmgr_error",sms_diag_status_then_cmgr_error},
  {"sms_diag_status_then_cmgr_success",sms_diag_status_then_cmgr_success},{"sms_diag_status_failure",sms_diag_status_failure}};
 for(auto &c:cases)if(!strcmp(argv[1],c.name)){c.run();return 0;}return 2;
}

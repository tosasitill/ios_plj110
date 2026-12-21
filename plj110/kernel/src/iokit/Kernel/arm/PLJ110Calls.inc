/* iOS20H392 VOICE bridge staging. Wire translation lives in the shared codec
 * and is tested against the original formatters / MD consumers. No call
 * state is invented here. PLJ110Baseband announces service9; publication does
 * not establish typed call routing, voice audio, or feature acceptance.
 * MD-layer receive now runs at boot, mirroring Android RIL init: once the
 * CALL transport is ready, the Android-derived registration subset (global
 * CMD8901, per-SIM IND4901/4902, owned GET_STATUS baseline) starts without
 * waiting for VOICE03, and a complete CMD8901 in the reconciled SIM2 mode20
 * subset is auto-approved with the live-captured 8902 shape (approve=1, no
 * cause, RIL-converted RSP mask, original txid, echoed id/seq). Approval is
 * the RIL indication acknowledgement, NOT answer; the MD layer never sends
 * ANSWER on its own; this does not establish iOS call UI acceptance.
 * Outside that subset (SIM1, other modes, multi-call, quarantine) approval
 * is withheld fail-closed. Registration/approval are terminal for this boot
 * on timeout or transport loss; no retry.
 * plj110cw_dial still translates ordinary VOICE20 digits to the captured SIM2
 * profile for a bound, registered owner. VOICE09 and CallList are published,
 * but each indication still requires live allocation identity, a measured RAT
 * query and owned call state. No audio/network readiness is inferred.
 * Other VOICE requests get unsupported, never a success bootstrap/readiness stub.
 * Explicit VOICE44 routing, guarded VOICE21 end-current-call (MO epoch or
 * owned MT CONVERSATION identity) and guarded VOICE22 answer (owned MT
 * INCOMING identity, captured empty 0907 -> 0908/result0) keep production
 * dispatch. Bound VOICE03 explicit disables reuse the same
 * Android-derived registration and owned initial snapshot; handover14
 * enables actual, ordered Android SRVCC -> Apple54 events; extra
 * CallEventsNotify13=1 remains unsupported. None of this reports
 * network/call/audio readiness. */
#include "../../../bsd/dev/plj110_call_state.h"
#include "../../../bsd/dev/plj110_call_init.h"
#include "../../../bsd/dev/plj110_call_handover.h"
struct plj110c_dial_job {
 bool used,answered,cnf,held;unsigned slot,sim,len;uint32_t transaction;
 uint64_t generation,deadline,token,reply,binding;struct plj110cw_dial_join join;
 uint8_t req[64];
};
static plj110c_dial_job plj110c_dial_job;
static const struct plj110cw_dial_profile plj110c_measured_dial_profile={1,2,1,0,0,0};
/* SIM1 uses the identical measured ordinary-IMS scalars; only the slot
 * differs. The RIL dial path is per-slot code with slot-independent
 * encoder fields, and both slots carry the same factory IMS config. */
static const struct plj110cw_dial_profile plj110c_sim1_dial_profile={0,2,1,0,0,0};
static struct plj110cw_outbound_state plj110c_outbound;
static struct plj110cw_inbound_state plj110c_inbound;
static bool plj110c_observed;
static bool plj110c_incoming_observed;
/* Boot registration mirrors Android RIL init (RmmCallControlUrcHandler
 * 37c42c..470 registers CMD8901; rodata133a44's first two IND are 4901/4902),
 * not an iOS VOICE03 trigger. Starts once when the CALL transport is ready;
 * timeout/loss stays terminal for this boot, like the VOICE03 owner. */
static bool plj110c_boot_started;
/* Live incoming evidence (android-incoming-20261115-192820): Android sent
 * 8902 87ms after CMD8901, before any user/IMS-framework action: approve
 * 100/u8=1, no cause, RSP mask02 from CMD22 via the proved RIL slot
 * conversion, original txid, id102/seq103 echoed. requestSetCallIndication
 * 382458..382548 builds that RSP from CMD fields only. This owner tracks the
 * delivered CMD identity until the physical RSP result; the CMD bytes (with
 * the number) stay in the MD inbox, never copied here. No retry on failure. */
struct plj110c_approve_owner {
 bool used,replied;uint32_t token;unsigned sim;uint32_t id,sequence;uint16_t txid;uint8_t mask;
};
#define PLJ110_C_APPROVE_OWNERS 8u
static struct plj110c_approve_owner plj110c_approve_owners[PLJ110_C_APPROVE_OWNERS];
/* VOICE binding is independent of NAS/WMS clients and has NO SIM default. */
struct plj110c_client {bool bound,registered,handover;unsigned sim;uint32_t handover_floor;uint64_t generation,bridge_generation,binding;
 struct plj110cw_handover_queue pending;
 bool calllist_valid;uint64_t calllist_epoch,calllist_revision;unsigned calllist_direction,calllist_id,calllist_technology;};
static plj110c_client plj110c_clients[CBQ_MAX_CLIENTS];
static uint64_t plj110c_binding_next;
static bool plj110c_bound_live(unsigned slot,unsigned sim,uint64_t generation,uint64_t binding){
 if(slot>=CBQ_MAX_CLIENTS||!binding)return false;
 const struct plj110c_client &c=plj110c_clients[slot];
 return c.bound&&c.sim==sim&&c.binding==binding&&c.generation==generation&&
  plj110q_clients[slot].generation==generation&&c.bridge_generation&&
  bb_plj110_call_identity(CBQ_PORT_BASE+slot,PLJ110BB_NODE)==c.bridge_generation;
}
/* Reserve a terminal-reply owner BEFORE accepting a request which may touch
 * MD. Jobs may drain/retire independently after deciding their result, but
 * local queue/OOM loss cannot erase that result or repeat the MD command.
 * Lease IDs never alias a reused pool entry; no digits are retained here. */
#define PLJ110_C_RESPONSES 32u
struct plj110c_response {
 bool used,ready,bind,change,was_bound;unsigned slot,sim,len,route;
 uint64_t lease,generation,bridge_generation,deadline,binding;uint8_t sdu[18];
 // Bind44 owns the OLD binding snapshot until queue receipt, including an
 // initial unbound client. Its future lease is reserved, never made active.
 uint64_t baseline_generation,baseline_bridge,next_binding;uint8_t req[11];
};
static struct plj110c_response plj110c_responses[PLJ110_C_RESPONSES];
static struct {bool replay;struct plj110c_response result;} plj110c_bind_completed[CBQ_MAX_CLIENTS];
static uint64_t plj110c_response_next;
static struct plj110c_response *plj110c_response_find(uint64_t lease){
 if(lease)for(struct plj110c_response &r:plj110c_responses)if(r.used&&r.lease==lease)return &r;
 return nullptr;
}
static bool plj110c_response_live(const struct plj110c_response &r){
 if(r.bind){
  if(r.slot>=CBQ_MAX_CLIENTS||plj110q_clients[r.slot].generation!=r.generation||!r.bridge_generation||
     bb_plj110_call_identity(CBQ_PORT_BASE+r.slot,PLJ110BB_NODE)!=r.bridge_generation)return false;
  const struct plj110c_client &c=plj110c_clients[r.slot];
  return c.bound==r.was_bound&&c.sim==r.sim&&c.binding==r.binding&&
   c.generation==r.baseline_generation&&c.bridge_generation==r.baseline_bridge;
 }
 return plj110c_bound_live(r.slot,r.sim,r.generation,r.binding)&&
  plj110c_clients[r.slot].bridge_generation==r.bridge_generation;
}
static bool plj110c_bind_pending(unsigned slot,bool changing_only=false){
 for(const struct plj110c_response &r:plj110c_responses)if(r.used&&r.bind&&r.slot==slot&&
    (!changing_only||(r.change&&!plj110cw_u16(r.sdu+10)))&&plj110c_response_live(r))return true;
 return false;
}
/* Only an existing44 owner/cache may bypass generic validation for a repeat.
 * A changed/malformed request under its txn cannot replace its first result.
 * Message identity is explicit; a03/20/21 txn never consumes a44 response. */
static bool plj110c_bind_repeated(uint32_t local,uint32_t node,uint32_t port,const uint8_t *req,unsigned len){
 const unsigned slot=local-CBQ_PORT_BASE;
 if(node!=PLJ110BB_NODE||port!=PLJ110BB_PORT_BASE+9||local<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||
    !req||len<7||req[0]!=0||plj110cw_u16(req+3)!=0x44)return false;
 for(const struct plj110c_response &r:plj110c_responses)if(r.used&&r.bind&&r.slot==slot&&
    plj110c_response_live(r)&&plj110cw_u16(r.req+1)==plj110cw_u16(req+1))return true;
 auto &cache=plj110c_bind_completed[slot];const struct plj110c_response &r=cache.result;
 if(!r.used||!plj110c_response_live(r)||plj110cw_u16(r.req+1)!=plj110cw_u16(req+1))return false;
 if(len==sizeof(r.req)&&!memcmp(r.req,req,sizeof(r.req)))cache.replay=true;
 return true; // changed completed reuse retains the first result, no mutation
}
static uint64_t plj110c_response_reserve(unsigned slot,const uint8_t *req,uint64_t deadline){
 if(slot>=CBQ_MAX_CLIENTS||!req||!deadline||plj110c_response_next==UINT64_MAX)return 0;
 const struct plj110c_client &c=plj110c_clients[slot];
 if(!plj110c_bound_live(slot,c.sim,c.generation,c.binding))return 0;
 for(struct plj110c_response &r:plj110c_responses)if(!r.used){
  bzero(&r,sizeof(r));r.used=true;r.slot=slot;r.sim=c.sim;r.generation=c.generation;
  r.bridge_generation=c.bridge_generation;r.binding=c.binding;r.deadline=deadline;r.lease=++plj110c_response_next;
  r.sdu[0]=2;memcpy(r.sdu+1,req+1,4);return r.lease;
 }
 return 0;
}
static void plj110c_response_release(uint64_t lease){
 struct plj110c_response *r=plj110c_response_find(lease);if(r)bzero(r,sizeof(*r));
}
static bool plj110c_response_pending(unsigned slot,const uint8_t *req){
 for(const struct plj110c_response &r:plj110c_responses)if(r.used&&r.ready&&r.slot==slot&&
    plj110c_response_live(r)&&!memcmp(r.sdu+1,req+1,4))
  return true; // original txn/result retained, including changed request reuse
 return false;
}
static void plj110c_response_error(struct plj110c_response &r,uint16_t error){
 bzero(r.sdu+5,sizeof(r.sdu)-5);r.len=14;r.sdu[5]=7;r.sdu[7]=2;r.sdu[8]=4;
 r.sdu[10]=(uint8_t)(error!=0);plj110cw_put16(r.sdu+12,error);
}
static void plj110c_response_decide(uint64_t lease,uint16_t error){
 struct plj110c_response *r=plj110c_response_find(lease);if(!r||r->ready)return;
 plj110c_response_error(*r,error);r->ready=true;
}
static void plj110c_response_dial(uint64_t lease,const uint8_t *sdu,unsigned n){
 struct plj110c_response *r=plj110c_response_find(lease);if(!r||r->ready)return;
 if(!sdu||n!=18||memcmp(r->sdu+1,sdu+1,4)){plj110c_response_decide(lease,PLJ110Q_INTERNAL);return;}
 memcpy(r->sdu,sdu,n);r->len=n;r->ready=true;
}
static void plj110c_bind_commit(struct plj110c_response &r);
static bool plj110c_response_transfer(const struct plj110c_response &r,uint64_t deadline){
 const unsigned room=CBQ_HDR+r.len;
 uint8_t *owned=static_cast<uint8_t *>(IOMallocData(room));
 const bool admitted=owned&&plj110c_response_live(r)&&bb_plj110_call_result(CBQ_PORT_BASE+r.slot,PLJ110BB_NODE,
  r.bridge_generation,r.sdu,r.len,owned,room,deadline);
 if(!admitted&&owned){bzero(owned,room);IOFreeData(owned,room);}
 return admitted;
}
static void plj110c_response_poll(){
 for(auto &cache:plj110c_bind_completed){
  if(cache.result.used&&!plj110c_response_live(cache.result)){bzero(&cache,sizeof(cache));continue;}
  // This result ALREADY received a queue receipt. Replay is not a fresh
  // admission grant: never rebind or turn its committed success into timeout.
  // Only this completed44 replay uses the unbounded transfer deadline.
  if(cache.result.used&&cache.replay&&plj110c_response_transfer(cache.result,UINT64_MAX))cache.replay=false;
 }
 for(struct plj110c_response &r:plj110c_responses)if(r.used){
  if(!plj110c_response_live(r)){
   if(plj110cw_u16(r.sdu+3)==0x20)printf("PLJ110 CALL: VOICE20 txn %u response owner lost ready=%u; no queue receipt\n",plj110cw_u16(r.sdu+1),r.ready?1:0);
   bzero(&r,sizeof(r));continue;
  }
  if(!r.ready)continue;
  // Use the owned admission guard, including time waiting for a queue slot:
  // original03/20/21 guard, local policy for44 (see bind_begin).
  // An error already decided is immutable; no late success resurrection.
  if(!plj110cw_u16(r.sdu+10)&&plj110q_ms()>=r.deadline)plj110c_response_error(r,PLJ110Q_NOT_READY);
  if(!plj110c_response_transfer(r,r.deadline))continue;
  if(plj110cw_u16(r.sdu+3)==0x20)printf("PLJ110 CALL: VOICE20 txn %u terminal queued err=%u; not delivery/connection evidence\n",plj110cw_u16(r.sdu+1),plj110cw_u16(r.sdu+12));
  if(r.bind){
   if(!plj110cw_u16(r.sdu+10))plj110c_bind_commit(r);
   auto &cache=plj110c_bind_completed[r.slot];cache.result=r;cache.replay=false;
  }
  bzero(&r,sizeof(r));
 }
}
struct plj110c_end_job {
 bool used,answered;unsigned slot,sim,stage,id,direction;
 uint16_t transaction,operation;
 uint64_t generation,bridge_generation,deadline,token,epoch,reply,binding;
 uint8_t req[11];
};
static plj110c_end_job plj110c_end_job;
static bool plj110c_end_live(const struct plj110c_end_job &j){
 return plj110c_bound_live(j.slot,j.sim,j.generation,j.binding);
}
static void plj110c_end_answer(struct plj110c_end_job &j,uint16_t err){
 if(!j.answered){
  if(plj110c_end_live(j))plj110c_response_decide(j.reply,err);
  else plj110c_response_release(j.reply);
 }
 j.answered=true;bzero(j.req,sizeof(j.req));
}
/* VOICE22 answer job: one guarded 0907 attempt per owned MT epoch. The MD
 * answer lease survives this job; only real END + owned empty retires it.
 * CNF success means ANSWER completed, NOT CONVERSATION (ECPI132/6 owns that). */
struct plj110c_answer_job {
 bool used,answered;unsigned slot,sim,stage,id;
 uint16_t transaction;
 uint64_t generation,bridge_generation,deadline,token,epoch,reply,binding;
 uint8_t req[11];
};
static plj110c_answer_job plj110c_answer_job;
static bool plj110c_answer_live(const struct plj110c_answer_job &j){
 return plj110c_bound_live(j.slot,j.sim,j.generation,j.binding);
}
static void plj110c_answer_answer(struct plj110c_answer_job &j,uint16_t err){
 if(!j.answered){
  if(plj110c_answer_live(j))plj110c_response_decide(j.reply,err);
  else plj110c_response_release(j.reply);
 }
 j.answered=true;bzero(j.req,sizeof(j.req));
}
static uint64_t plj110c_current_submit(unsigned sim){
 uint8_t query[16];plj110cw_header(query,sizeof(query),0x909,1u<<sim,0);
 uint64_t token=plj110_md_mipc_submit(query,sizeof(query));bzero(query,sizeof(query));return token;
}
/* VOICE03 is a real trigger; Bind44 alone never sends a registration.
 * MD subscriptions survive QRTR deletion; host waiters do not. Every SIM
 * owns its stage/token. The Android CMD registry itself is global (ff). */
struct plj110c_reg_wait {
 bool used,answered;unsigned sim,len;uint16_t transaction,result;
 uint64_t generation,deadline,reply,bridge_generation,binding;uint8_t req[15];
 struct plj110cw_voice_register options;uint32_t floor;
 unsigned event_count;uint8_t events[8];
};
/* Apple sends13=0 and14=1 as independent transactions. Do not turn a
 * valid concurrent bootstrap into BUSY; overlapping options are BUSY. */
#define PLJ110_C_REG_WAITS 2u
static struct plj110c_reg_wait plj110c_reg_wait[CBQ_MAX_CLIENTS][PLJ110_C_REG_WAITS];
static void plj110c_bind_commit(struct plj110c_response &r){
 struct plj110c_client &c=plj110c_clients[r.slot];
 // send/del/poll run on the sole QMI thread. The bridge checked allocation
 // and deadline under its mutex before receipt. No fallible post-receipt
 // gate may emit success without committing; no MD owner is touched here.
 if(r.change){
  bzero(&c,sizeof(c));bzero(plj110c_reg_wait[r.slot],sizeof(plj110c_reg_wait[r.slot]));
  c.binding=r.next_binding;
 }
 c.bound=true;c.sim=r.route;c.generation=r.generation;c.bridge_generation=r.bridge_generation;
 // Completed replay must pin the COMMITTED snapshot, not the old lease.
 r.was_bound=c.bound;r.sim=c.sim;r.binding=c.binding;
 r.baseline_generation=c.generation;r.baseline_bridge=c.bridge_generation;
}
static uint16_t plj110c_bind_begin(unsigned slot,const uint8_t *req,unsigned sim,uint64_t bridge){
 if(plj110c_bind_pending(slot))return PLJ110Q_BUSY;
 const struct plj110c_client &c=plj110c_clients[slot];const uint64_t generation=plj110q_clients[slot].generation;
 const bool change=!c.bound||c.sim!=sim||c.generation!=generation||c.bridge_generation!=bridge;
 if(change){
  // Even an answered job/waiter may still have an undelivered old terminal.
  // Refuse a new changing bind until these owners receive their results;
  // pool index order is not a proof that the old response drained first.
  if((plj110c_end_job.used&&plj110c_end_job.slot==slot&&plj110c_end_job.generation==generation)||
     (plj110c_answer_job.used&&plj110c_answer_job.slot==slot&&plj110c_answer_job.generation==generation)||
     (plj110c_dial_job.used&&plj110c_dial_job.slot==slot&&plj110c_dial_job.generation==generation))return PLJ110Q_BUSY;
  for(const struct plj110c_reg_wait &w:plj110c_reg_wait[slot])
   if(w.used&&!w.answered&&w.generation==generation)return PLJ110Q_BUSY;
  for(const struct plj110c_response &r:plj110c_responses)
   if(r.used&&!r.bind&&r.slot==slot&&plj110c_response_live(r))return PLJ110Q_BUSY;
 }
 const uint64_t now=plj110q_ms();
 // Local25s admission guard. Existing evidence does NOT establish the
 // original44 SendProxy timeout; do not mislabel this as an Apple timer.
 if(!bridge||now>UINT64_MAX-25000||plj110c_response_next==UINT64_MAX||
    (change&&plj110c_binding_next==UINT64_MAX))return PLJ110Q_BUSY;
 for(struct plj110c_response &r:plj110c_responses)if(!r.used){
  bzero(&r,sizeof(r));r.used=r.ready=r.bind=true;r.change=change;r.slot=slot;
  r.sim=c.sim;r.was_bound=c.bound;r.binding=c.binding;r.baseline_generation=c.generation;
  r.baseline_bridge=c.bridge_generation;r.generation=generation;r.bridge_generation=bridge;
  r.route=sim;r.deadline=now+25000;r.lease=++plj110c_response_next;
  // Allocate unique leases across clients before admission. Timeout may
  // consume a lease, but retry never advances it or activates the new route.
  r.next_binding=change?++plj110c_binding_next:c.binding;
  memcpy(r.req,req,sizeof(r.req));r.sdu[0]=2;memcpy(r.sdu+1,req+1,4);plj110c_response_error(r,0);
  bzero(&plj110c_bind_completed[slot],sizeof(plj110c_bind_completed[slot]));return 0;
 }
 return PLJ110Q_BUSY;
}
static struct plj110cw_call_init plj110c_init[2];
static struct {uint64_t token,deadline;bool confirmed,held;} plj110c_cmd_init;
/* Voice RAT cache fed by the read-only MIPC 042f query
 * (requestVoiceRegistrationState 0x30f8f0 -> 0430, TLV8100/10B,
 * networkType u16LE@+1). Empty until a response lands; the CallList
 * technology gate stays fail-closed while invalid. Queries start only after
 * CS registration is confirmed. */
static struct {unsigned networkType;bool valid;} plj110c_voice_rat[2];
struct plj110c_rat_job {uint64_t token,deadline,next_ms;unsigned retries;bool done,held,superseded;};
static plj110c_rat_job plj110c_rat_query[2];

static void plj110c_voice_rat_retry(plj110c_rat_job &query,uint64_t now){
 query.next_ms=now+10000;
 if(query.retries<6)query.retries++;
 else query.done=true;
}

static void plj110c_voice_rat_refresh(unsigned sim){
 auto &query=plj110c_rat_query[sim];
 plj110c_voice_rat[sim].valid=false;
 query.done=false;
 query.retries=0;
 if(query.token)query.superseded=true;
}
static bool plj110c_reg_live(unsigned slot,const struct plj110c_reg_wait &w){
 return plj110c_bound_live(slot,w.sim,w.generation,w.binding)&&
  plj110c_clients[slot].bridge_generation==w.bridge_generation;
}
static bool plj110c_event_transport_ready(){
 uint32_t cursor;
 /* A live generic MIPC transport is insufficient when the independent
  * CALL inbox is quarantined. Do not grant/flush a dead subscription. */
 return plj110w_control_ready&&plj110_md_mipc_online()&&plj110_md_mipc_call_cursor(&cursor)==1;
}
struct plj110c_handover_publication {unsigned slot,count,sim;uint64_t generation;bb_plj110_call_frame frames[8];};
static int plj110c_handover_publish_callback(void *context){
 struct plj110c_handover_publication &p=*static_cast<plj110c_handover_publication *>(context);
 const struct plj110c_client &c=plj110c_clients[p.slot];
 if(!plj110w_control_ready||!c.registered||!c.handover||c.pending.blocked||
    !plj110c_bound_live(p.slot,p.sim,p.generation,c.binding))return 0;
 return bb_plj110_call_handover(CBQ_PORT_BASE+p.slot,PLJ110BB_NODE,c.bridge_generation,p.frames,p.count)?1:0;
}
static void plj110c_handover_flush(unsigned slot){
 struct plj110c_client &c=plj110c_clients[slot];
 if(!c.bound||!c.registered||!c.handover||!c.pending.count||c.pending.blocked||
    c.generation!=plj110q_clients[slot].generation||!plj110c_event_transport_ready())return;
 uint8_t sdu[8][11]={};plj110c_handover_publication p={};p.slot=slot;p.sim=c.sim;p.generation=c.generation;
 p.count=c.pending.count;bool allocated=true;
 for(unsigned i=0;i<p.count;i++){
  bb_plj110_call_frame &f=p.frames[i];f.sdu=sdu[i];f.size=11;
  if(plj110cw_handover_indication(sdu[i],11,c.pending.events[i])!=11){allocated=false;break;}
  f.owned=static_cast<uint8_t *>(IOMallocData(CBQ_HDR+11));
  if(!f.owned){allocated=false;break;}
 }
 int rc=allocated?plj110_md_mipc_call_publish(c.handover_floor,plj110c_handover_publish_callback,&p):0;
 for(unsigned i=0;i<p.count;i++)if(p.frames[i].owned&&rc!=1){
  bzero(p.frames[i].owned,CBQ_HDR+11);IOFreeData(p.frames[i].owned,CBQ_HDR+11);
 }
 if(rc==1)plj110cw_handover_queue_published(&c.pending);
 else if(rc<0){c.registered=false;c.handover=false;bzero(&c.pending,sizeof(c.pending));}
 bzero(sdu,sizeof(sdu));
}
struct plj110c_reg_publication {unsigned slot,count;const struct plj110c_reg_wait *wait;bb_plj110_call_frame frames[9];};
static int plj110c_reg_publish_callback(void *context){
 struct plj110c_reg_publication &p=*static_cast<plj110c_reg_publication *>(context);
 if(!plj110w_control_ready||!plj110c_reg_live(p.slot,*p.wait)||plj110q_ms()>=p.wait->deadline)return 0;
 return bb_plj110_call_registration(CBQ_PORT_BASE+p.slot,PLJ110BB_NODE,p.wait->bridge_generation,
  p.frames,p.count,p.wait->deadline)?1:0;
}
/* Retry only local publication on queue/OOM loss. No MD request is repeated.
 * Result and retained events are an all-or-none, allocation-free MD->bb batch. */
static int plj110c_reg_publish(unsigned slot,const struct plj110c_reg_wait &w){
 if(w.event_count>8)return -1;
 uint8_t sdu[9][14]={};plj110c_reg_publication publication={};publication.slot=slot;publication.wait=&w;
 uint8_t *result=sdu[0];result[0]=2;memcpy(result+1,w.req+1,4);
 result[5]=7;result[7]=2;result[8]=4;publication.count=1;
 const struct plj110c_client &c=plj110c_clients[slot];
 if((w.options.present&2)&&w.options.handover&&!c.handover){
  for(unsigned i=0;i<w.event_count;i++){
   if(plj110cw_handover_indication(sdu[publication.count],14,w.events[i])!=11)return -1;
   publication.count++;
  }
 }
 bool allocated=true;
 for(unsigned i=0;i<publication.count;i++){
  bb_plj110_call_frame &f=publication.frames[i];f.sdu=sdu[i];f.size=i?11:14;
  f.owned=static_cast<uint8_t *>(IOMallocData(CBQ_HDR+f.size));
  if(!f.owned){allocated=false;break;}
 }
 int rc=allocated?plj110_md_mipc_call_publish(w.floor,plj110c_reg_publish_callback,&publication):0;
 for(unsigned i=0;i<publication.count;i++){
  bb_plj110_call_frame &f=publication.frames[i];
  if(f.owned&&rc!=1){bzero(f.owned,CBQ_HDR+f.size);IOFreeData(f.owned,CBQ_HDR+f.size);}
 }
 bzero(sdu,sizeof(sdu));return rc;
}
static void plj110c_reg_answer(unsigned slot,unsigned index,uint16_t error){
 struct plj110c_reg_wait &w=plj110c_reg_wait[slot][index];
 if(!error&&!plj110c_event_transport_ready())error=PLJ110Q_NOT_READY;
 /* An enable accepted before live queue overflow cannot clear that owner.
  * Only a successfully published explicit disable retires the blocked batch. */
 if(!error&&(w.options.present&2)&&w.options.handover&&plj110c_clients[slot].pending.blocked)
  error=PLJ110Q_NOT_READY;
 if(!w.answered&&plj110c_reg_live(slot,w)){
  if(!error){
   int rc=plj110c_reg_publish(slot,w);
   if(!rc)return; // retain request/events until admission or original deadline
   if(rc<0)error=PLJ110Q_NOT_READY;
  }
  if(error)plj110c_response_decide(w.reply,error);
  else plj110c_response_release(w.reply); // the successful batch already owns Result03
  struct plj110c_client &c=plj110c_clients[slot];
  if(!error){
   if(!c.registered)c.calllist_valid=false;
   c.registered=true;
   if(w.options.present&2){
    bool enabled=c.handover;c.handover=w.options.handover!=0;
    if(c.handover&&!enabled){
     bzero(&c.pending,sizeof(c.pending));
     c.handover_floor=w.floor;
     /* Result and retained START/COMPLETE are already in one admitted batch. */
    }else if(!c.handover)bzero(&c.pending,sizeof(c.pending)); // explicit successful disable retires local publication
   }
  }
 }else if(!w.answered)plj110c_response_release(w.reply);
 w.result=error;w.answered=true;bzero(w.req,sizeof(w.req));
 bzero(w.events,sizeof(w.events));w.event_count=0;
}
static void plj110c_handover_event(const uint8_t *frame,unsigned n,uint32_t sequence){
 if(!plj110c_event_transport_ready())return;
 struct plj110cw_handover e;if(plj110cw_handover(frame,n,&e)!=1)return;
 for(unsigned slot=0;slot<CBQ_MAX_CLIENTS;slot++){
  struct plj110c_client &c=plj110c_clients[slot];
  if(!c.bound||c.generation!=plj110q_clients[slot].generation||c.sim!=e.sim)continue;
  if(c.registered&&c.handover){
   if(plj110cw_handover_queue_push(&c.pending,c.handover_floor,sequence,e.ios_state)<0){
    c.handover=false; // lost sequence cannot authorize continued partial publication
    printf("PLJ110 CALL: SIM%u handover publication bounded; explicit disable required\n",c.sim+1);
   }
  }else for(unsigned index=0;index<PLJ110_C_REG_WAITS;index++){
   struct plj110c_reg_wait &w=plj110c_reg_wait[slot][index];
   if(!w.used||w.answered||!plj110c_reg_live(slot,w)||!(w.options.present&2)||
      !w.options.handover||sequence<=w.floor)continue;
   if(plj110q_ms()>=w.deadline||w.event_count==sizeof(w.events))plj110c_reg_answer(slot,index,PLJ110Q_NOT_READY);
   else w.events[w.event_count++]=(uint8_t)e.ios_state;
  }
 }
}
static uint64_t plj110c_register_submit(unsigned id,unsigned sim){
 uint8_t frame[24];unsigned n=plj110cw_call_register(frame,sizeof(frame),id,sim,plj110_md_sim_count());
 uint64_t token=n?plj110_md_mipc_submit(frame,n):0;bzero(frame,sizeof(frame));return token;
}
/* Optional SIP observation is independent of call registration readiness.
 * A missing CNF is abandoned once; no indefinite ownership or retry. */
static void plj110c_sip_diag_poll(uint8_t *frame){
 static struct {uint64_t token,deadline;bool done;} s[2];
 if(plj110_arg("plj110_call_sip_diag",0)!=1)return;
 uint64_t now=plj110q_ms();bool online=plj110c_event_transport_ready();
 for(unsigned sim=0;sim<plj110_md_sim_count();sim++){
  if(s[sim].token&&(!online||now>=s[sim].deadline)){
   plj110_md_mipc_sip_registration_abandon(s[sim].token);s[sim].token=0;s[sim].done=true;
  }
  if(s[sim].token){
   uint32_t n=0;int rc=plj110_md_mipc_take(s[sim].token,frame,PLJ110_MIPC_FRAME_MAX,&n);
   if(rc){uint32_t result=1;bool ok=rc==1&&plj110q_ms()<s[sim].deadline&&n>=16&&
     frame[8]==(1u<<sim)&&plj110cw_call_register_cnf(frame,n,0x307,s[sim].token,&result)&&!result;
    printf("PLJ110 CALL: SIM%u optional SIP4904 registration %s\n",sim+1,ok?"confirmed":"unavailable");
    s[sim].token=0;s[sim].done=true;bzero(frame,PLJ110_MIPC_FRAME_MAX);
   }
  }
  if(online&&!s[sim].done&&!s[sim].token&&plj110c_init[sim].stage==PLJ110_CI_DONE){
   s[sim].token=plj110c_register_submit(0x4904,sim);
   if(s[sim].token)s[sim].deadline=now+10000;
  }
 }
}
/* Header-only 042f voice-registration query (libmipc addMipcReq, no addMipcVal);
 * the 0430 CNF is matched generically by id+1/txid and parsed host-side. */
static uint64_t plj110c_voice_rat_submit(unsigned sim){
 uint8_t query[16];plj110cw_header(query,sizeof(query),0x42f,1u<<sim,0);
 uint64_t token=plj110_md_mipc_submit(query,sizeof(query));bzero(query,sizeof(query));return token;
}
static void plj110c_init_poll(uint8_t *frame){
 bool wanted[2]={false,false};uint64_t now=plj110q_ms();
 for(unsigned i=0;i<CBQ_MAX_CLIENTS;i++)for(unsigned index=0;index<PLJ110_C_REG_WAITS;index++){
  struct plj110c_reg_wait &w=plj110c_reg_wait[i][index];if(!w.used||w.answered)continue;
  if(!plj110c_reg_live(i,w)||now>=w.deadline)plj110c_reg_answer(i,index,PLJ110Q_NOT_READY);
  else wanted[w.sim]=true;
 }
 bool online=plj110c_event_transport_ready();
 if(online&&!plj110c_boot_started){
  plj110c_boot_started=true;
  printf("PLJ110 CALL: boot registration start (Android RIL init subset; not voice readiness)\n");
 }
 if(plj110c_boot_started){
  if(!plj110c_cmd_init.confirmed&&!plj110c_cmd_init.held){wanted[0]=true;wanted[1]=true;}
  for(unsigned sim=0;sim<2;sim++)
   if(!plj110c_init[sim].held&&plj110c_init[sim].stage!=PLJ110_CI_DONE)wanted[sim]=true;
 }
 if(!online){
  for(unsigned i=0;i<CBQ_MAX_CLIENTS;i++){plj110c_clients[i].registered=false;plj110c_clients[i].handover=false;
   plj110c_clients[i].calllist_valid=false;bzero(&plj110c_clients[i].pending,sizeof(plj110c_clients[i].pending));}
  for(unsigned i=0;i<CBQ_MAX_CLIENTS;i++)for(unsigned index=0;index<PLJ110_C_REG_WAITS;index++){
   struct plj110c_reg_wait &w=plj110c_reg_wait[i][index];
   if(w.used&&!w.answered)plj110c_reg_answer(i,index,PLJ110Q_NOT_READY);
  }
  if(plj110c_cmd_init.token||plj110c_cmd_init.confirmed)plj110c_cmd_init.held=true;
  for(unsigned sim=0;sim<2;sim++)if(plj110c_init[sim].stage||plj110c_init[sim].token)plj110c_init[sim].held=1;
  for(unsigned sim=0;sim<2;sim++){
   if(plj110c_rat_query[sim].token||plj110c_rat_query[sim].done)plj110c_rat_query[sim].held=true;
   if(plj110c_rat_query[sim].token)plj110_md_mipc_voice_rat_abandon(plj110c_rat_query[sim].token);
   plj110c_rat_query[sim].token=0;plj110c_voice_rat[sim].valid=false;
  }
 }
 if(plj110c_cmd_init.token){
  if(now>=plj110c_cmd_init.deadline)plj110c_cmd_init.held=true;
  uint32_t n=0;int rc=plj110_md_mipc_take(plj110c_cmd_init.token,frame,PLJ110_MIPC_FRAME_MAX,&n);
  if(rc==1){
   uint32_t result=1;bool good=plj110cw_call_register_cnf(frame,n,0x30b,plj110c_cmd_init.token,&result);
   plj110c_cmd_init.token=0;bzero(frame,PLJ110_MIPC_FRAME_MAX);
   if(!good||result)plj110c_cmd_init.held=true;
   if(!plj110c_cmd_init.held){plj110c_cmd_init.confirmed=true;
    printf("PLJ110 CALL: Android CMD8901 registration confirmed; SIM2 incoming auto-approve armed\n");}
  }else if(rc<0)plj110c_cmd_init.held=true; /* keep uncertain physical token */
 }
 if(online&&!plj110c_cmd_init.held&&!plj110c_cmd_init.confirmed&&!plj110c_cmd_init.token&&(wanted[0]||wanted[1])){
  plj110c_cmd_init.token=plj110c_register_submit(0x8901,wanted[0]?0:1);
  if(plj110c_cmd_init.token)plj110c_cmd_init.deadline=now+25000;
 }
 for(unsigned sim=0;sim<plj110_md_sim_count();sim++){
  struct plj110cw_call_init &s=plj110c_init[sim];
  if(s.token){
   if(now>=s.deadline)s.held=1;
   uint32_t n=0;int rc=plj110_md_mipc_take(s.token,frame,PLJ110_MIPC_FRAME_MAX,&n);
   if(rc==1){
    if(s.stage==PLJ110_CI_BASELINE){
     struct plj110cw_current current;struct plj110cw_outbound_state state;
     bool good=n>=16&&plj110cw_u16(frame+12)==s.token&&plj110cw_current(frame,n,&current)&&!current.result;
     s.token=0;
     if(s.held||!good)s.held=1;
     else{
      /* Nonempty is not idle. Only SIM2 has the reconciled reducer; its
       * query must also have survived the MD owner's revision guard. */
      s.baseline_known=!current.count&&(sim==0||
       (plj110_md_mipc_call_snapshot(&state)==1&&!state.blocked&&state.count_known&&!state.native_count));
      s.stage=PLJ110_CI_DONE;
      printf("PLJ110 CALL: SIM%u registrations confirmed, initial count %u idle-baseline %u; audio/profile not ready\n",
       sim+1,current.count,s.baseline_known);
     }
    }else if(plj110cw_call_init_cnf(&s,frame,n,now)==1)
     printf("PLJ110 CALL: SIM%u registration confirmed, next stage %u\n",sim+1,s.stage);
    bzero(frame,PLJ110_MIPC_FRAME_MAX);
   }else if(rc<0)s.held=1;
  }
  if(!online||!wanted[sim]||s.held||plj110c_cmd_init.held||!plj110c_cmd_init.confirmed||s.token||s.stage==PLJ110_CI_DONE)continue;
  if(s.stage==PLJ110_CI_NEW)s.stage=PLJ110_CI_STATUS;
  s.token=s.stage==PLJ110_CI_BASELINE?plj110c_current_submit(sim):
   plj110c_register_submit(s.stage==PLJ110_CI_STATUS?0x4901:0x4902,sim);
  if(s.token)s.deadline=now+25000;
 }
 /* Refresh the read-only voice RAT query after a NAS registration change.
  * The 0430 CNF remains the source for CallList technology. */
 for(unsigned sim=0;sim<plj110_md_sim_count();sim++){
  auto &q=plj110c_rat_query[sim];
  /* A new NAS observation invalidates a pending read even if its old
   * 0430 never arrives. Retire only 042f, keeping next_ms as the existing
   * per-SIM rate limit; losing one reply must not stall the new RAT. */
  if(q.token&&(q.superseded||now>=q.deadline)){
   plj110_md_mipc_voice_rat_abandon(q.token);
   q.token=0;
   if(q.superseded)q.superseded=false;
   else plj110c_voice_rat_retry(q,now);
  }
  if(q.token){
   uint32_t n=0;int rc=plj110_md_mipc_take(q.token,frame,PLJ110_MIPC_FRAME_MAX,&n);
   if(rc==1){
    unsigned networkType=0;
    /* Recheck after the sleepable MD lock, before the RAT can reach
     * CallList or the per-SIM IMS bearer prerequisite. */
    now=plj110q_ms();
    bool good=n>=16&&frame[8]==(1u<<sim)&&plj110cw_u16(frame+12)==q.token&&
     plj110cw_voice_rat(frame,n,&networkType)&&plj110c_event_transport_ready()&&plj110q_ms()<q.deadline;
    q.token=0;
    if(q.superseded)q.superseded=false;
    else if(good){
     plj110c_voice_rat[sim].networkType=networkType;plj110c_voice_rat[sim].valid=true;
     if(networkType==0)plj110c_voice_rat_retry(q,now);
     else q.done=true;
     printf("PLJ110 CALL: SIM%u voice RAT networkType %u cached (042f)\n",sim+1,networkType);
    }
    else{
     plj110c_voice_rat[sim].valid=false;
     plj110c_voice_rat_retry(q,now);
     printf("PLJ110 CALL: SIM%u 042f response unusable; voice RAT cache stays empty\n",sim+1);
    }
    bzero(frame,PLJ110_MIPC_FRAME_MAX);
   }else if(rc<0){
    plj110_md_mipc_voice_rat_abandon(q.token);
    q.token=0;
    if(q.superseded)q.superseded=false;
    else plj110c_voice_rat_retry(q,now);
   }
  }
  if(!online||q.held||q.done||q.token||!plj110c_cmd_init.confirmed||
     (q.next_ms&&now<q.next_ms)||
     plj110c_init[sim].held||plj110c_init[sim].stage!=PLJ110_CI_DONE)continue;
  q.token=plj110c_voice_rat_submit(sim);
  if(q.token){q.deadline=now+25000;q.next_ms=now+10000;}
  else plj110c_voice_rat_retry(q,now);
 }
 for(unsigned i=0;i<CBQ_MAX_CLIENTS;i++)for(unsigned index=0;index<PLJ110_C_REG_WAITS;index++){
  struct plj110c_reg_wait &w=plj110c_reg_wait[i][index];if(!w.used||w.answered)continue;
  const struct plj110cw_call_init &s=plj110c_init[w.sim];
  if(plj110c_cmd_init.held||s.held)plj110c_reg_answer(i,index,PLJ110Q_NOT_READY);
  else if(s.stage==PLJ110_CI_DONE&&s.registered)plj110c_reg_answer(i,index,0);
 }
}
static uint16_t plj110c_reg_begin(unsigned slot,const uint8_t *req,unsigned len){
 struct plj110cw_voice_register r;
 if(!plj110cw_qmi_register(req,len,&r))return PLJ110Q_ARG;
 /* 13=0 and14=1 are the actual independent Apple requests. The latter
  * now has a real4902/SRVCC ->54 consumer, not a readiness success stub.
  * CallEventsNotify13=1 has a different payload contract, still unsupported. */
 if(r.call_events)return PLJ110Q_UNSUPPORTED;
 const struct plj110c_client &c=plj110c_clients[slot];
 if(!c.bound||c.generation!=plj110q_clients[slot].generation)return PLJ110Q_NOT_READY;
 if((r.present&2)&&r.handover&&c.pending.blocked)return PLJ110Q_NOT_READY;
 unsigned index=PLJ110_C_REG_WAITS;
 for(unsigned i=0;i<PLJ110_C_REG_WAITS;i++){
  const struct plj110c_reg_wait &w=plj110c_reg_wait[slot][i];
  if(w.used&&!w.answered){if(w.options.present&r.present)return PLJ110Q_BUSY;}
  else if(index==PLJ110_C_REG_WAITS&&(!w.used||!plj110c_response_find(w.reply)))index=i;
 }
 if(index==PLJ110_C_REG_WAITS)return PLJ110Q_BUSY;
 uint32_t floor;
 if(plj110_md_mipc_call_cursor(&floor)!=1)return PLJ110Q_NOT_READY;
 struct plj110c_reg_wait &w=plj110c_reg_wait[slot][index];
 const uint64_t now=plj110q_ms();if(now>UINT64_MAX-25000)return PLJ110Q_BUSY;
 const uint64_t deadline=now+25000;
 uint64_t reply=plj110c_response_reserve(slot,req,deadline);if(!reply)return PLJ110Q_BUSY;
 bzero(&w,sizeof(w));w.used=true;w.sim=c.sim;w.len=len;w.reply=reply;
 w.bridge_generation=c.bridge_generation;w.binding=c.binding;
 w.generation=c.generation;w.transaction=(uint16_t)plj110cw_u16(req+1);
 w.options=r;w.floor=floor;
 w.deadline=deadline;memcpy(w.req,req,len);return 0;
}
/* This read-only query follows an explicit, bound VOICE21 or End All Calls.
 * No implicit ID/route adoption from a CNF, log prefix or another client.
 * MO targets the observed dial epoch; MT targets the owned CMD identity
 * after ECPI132/6 (CONVERSATION). Ending an still-INCOMING MT call is a
 * different, unobserved Android action and is not admitted here. */
static uint16_t plj110c_end_begin(unsigned slot,const uint8_t *req,unsigned len){
 unsigned op=plj110cw_u16(req+3),id=0;bool specific=false;
 if(op==0x21){if(!plj110cw_qmi_action(req,len,&op,&id)||!id)return PLJ110Q_ARG;}
 else if(op==0x31){
  /* VOICE ManageCalls: sups 8 = End All Calls (len 11); sups 9 =
   * Release Specific Call with TLV 0x10 call id (len 15). 24A446
   * CommCenter hangs up with 9 (r2200: 51.259/56.602 s, call stayed up). */
  if(len<11||req[0]||plj110cw_u16(req+5)+7u!=len||req[7]!=1||plj110cw_u16(req+8)!=1)return PLJ110Q_ARG;
  if(req[10]==8){if(len!=11)return PLJ110Q_ARG;}
  else if(req[10]==9){
   plj110q_view cid=plj110q_tlv(req,len,0x10);
   if(len!=15||!cid.p||cid.n!=1||!cid.p[0])return PLJ110Q_ARG;
   id=cid.p[0];specific=true;
  }else return PLJ110Q_UNSUPPORTED;
 }else return PLJ110Q_ARG;
 const struct plj110c_client &c=plj110c_clients[slot];
 if(!c.bound||c.generation!=plj110q_clients[slot].generation)return PLJ110Q_NOT_READY;
 if(c.sim>1)return PLJ110Q_UNSUPPORTED;
 if(plj110c_end_job.used||plj110c_answer_job.used)return PLJ110Q_BUSY;
 struct plj110cw_outbound_state state;struct plj110cw_inbound_state in;
 unsigned native_id,direction;uint64_t epoch;
 if(plj110_md_mipc_call_snapshot(&state)!=1||plj110_md_mipc_call_incoming_snapshot(&in)!=1)return PLJ110Q_NOT_READY;
 unsigned outbound_id=0,inbound_id=0;
 bool outbound=plj110cw_outbound_id(&state,&outbound_id)&&(state.mode==20||state.mode==0);
 bool inbound=plj110cw_inbound_id(&in,&inbound_id)&&in.ios_state==3&&in.mode==20;
 if(op==0x31){
  if(outbound==inbound||state.blocked||in.blocked||in.pending)return PLJ110Q_NOT_READY;
  const unsigned only=outbound?outbound_id:inbound_id;
  if(specific&&id!=only){
   printf("PLJ110 CALL: VOICE31 release-specific id %u does not match the one live call %u; not ended\n",id,only);
   return PLJ110Q_NOT_READY;
  }
  id=only;
 }
 if(outbound&&outbound_id==id){native_id=outbound_id;direction=0;epoch=state.epoch;}
 else if(inbound&&inbound_id==id){native_id=inbound_id;direction=1;epoch=in.epoch;}
 else return PLJ110Q_NOT_READY;
 if((direction?in.sim:state.sim)!=c.sim)return PLJ110Q_NOT_READY;
 if(op==0x31){
  /* CallList46 stores the published Apple direction (MO=1, MT=2).
   * Never compare that byte to the native reducer (MO=0, MT=1): an
   * earlier MO could otherwise appear to own MT after id/epoch reuse. */
  const unsigned list_direction=direction==0?1u:2u;
  const bool listed=c.registered&&c.calllist_valid&&c.calllist_epoch==epoch&&
                    c.calllist_direction==list_direction&&c.calllist_id==id;
  const struct plj110c_dial_job &dial=plj110c_dial_job;
  unsigned joined_id=0;
  const bool dialed=!direction&&dial.used&&dial.slot==slot&&dial.sim==c.sim&&
                    dial.generation==c.generation&&dial.binding==c.binding&&
                    plj110cw_dial_join_id(&dial.join,&state,&joined_id)==1&&joined_id==id;
  if(!listed&&!dialed)return PLJ110Q_NOT_READY;
 }
 const uint64_t now=plj110q_ms();if(now>UINT64_MAX-25000)return PLJ110Q_BUSY;
 const uint64_t deadline=now+25000;
 uint64_t reply=plj110c_response_reserve(slot,req,deadline);if(!reply)return PLJ110Q_BUSY;
 uint64_t token=plj110c_current_submit(c.sim);if(!token){plj110c_response_release(reply);return PLJ110Q_BUSY;}
 struct plj110c_end_job &j=plj110c_end_job;bzero(&j,sizeof(j));j.used=true;j.slot=slot;j.sim=c.sim;
 j.generation=c.generation;j.bridge_generation=c.bridge_generation;
 j.binding=c.binding;j.epoch=epoch;j.id=id;j.direction=direction;j.stage=1;j.token=token;j.reply=reply;
 /* Apple createEndThisCallReq19a00d4: explicit25000ms request guard. */
 j.deadline=deadline;j.transaction=(uint16_t)plj110cw_u16(req+1);
 j.operation=(uint16_t)op;memcpy(j.req,req,sizeof(j.req));
 if(op==0x31){j.req[3]=0x21;j.req[4]=0;j.req[5]=4;j.req[6]=0;j.req[7]=1;j.req[8]=1;j.req[9]=0;j.req[10]=(uint8_t)native_id;}
 if(op==0x31)printf("PLJ110 CALL: VOICE31 %s admitted -> END id %u sim%u\n",specific?"release-specific":"end-all",native_id,c.sim+1);
 return 0;
}
static void plj110c_end_poll(uint8_t *frame){
 struct plj110c_end_job &j=plj110c_end_job;if(!j.used)return;
 if(!plj110c_end_live(j)||(!j.answered&&plj110q_ms()>=j.deadline)){
  if(j.stage==2)plj110_md_mipc_call_end_abandon(j.token);
  plj110c_end_answer(j,PLJ110Q_NOT_READY);
 }
 if(j.token){
  uint32_t n=0;int rc=plj110_md_mipc_take(j.token,frame,PLJ110_MIPC_FRAME_MAX,&n);
  if(!rc)return;
  if(rc<0){
   plj110c_end_answer(j,PLJ110Q_NOT_READY);
   if(rc==-3){bzero(&j,sizeof(j));return;} /* proven pre-selection rejection */
   return; /* uncertain physical owner retained, no retry */
  }
  uint64_t token=j.token;j.token=0;
  if(j.stage==1){
   struct plj110cw_current current;struct plj110cw_end_target target;
   bool valid=plj110cw_u16(frame+12)==token&&plj110cw_current(frame,n,&current)&&!current.result&&
    plj110_md_mipc_call_end_snapshot(&target)==1&&target.epoch==j.epoch&&target.native_id==j.id&&
    target.sim==j.sim&&target.direction==j.direction;
   bzero(frame,PLJ110_MIPC_FRAME_MAX);
   /* take/snapshot may wait for the MD mutex while the actual QMUX client
    * is released, before this thread can dispatch DEL_CLIENT. Revalidate
    * the read-only stage's owner/deadline before enqueueing a new mutation.
    * Native admission/selection also carries the original actual QMUX
    * allocation and deadline under MD -> bb_lock, not this local counter. */
   if(j.answered||!valid||!plj110c_end_live(j)||plj110q_ms()>=j.deadline){
    plj110c_end_answer(j,PLJ110Q_NOT_READY);bzero(&j,sizeof(j));return;
   }
   uint8_t action[32];unsigned k=plj110cw_action(j.req,sizeof(j.req),action,sizeof(action),j.id,target.native_id,j.sim,1);
   const struct plj110_mipc_call_owner owner={CBQ_PORT_BASE+j.slot,PLJ110BB_NODE,j.bridge_generation,j.deadline};
   j.token=k?plj110_md_mipc_call_end_submit(action,k,&target,&owner):0;bzero(action,sizeof(action));
   if(!j.token){
    plj110c_end_answer(j,!plj110c_end_live(j)||plj110q_ms()>=j.deadline?PLJ110Q_NOT_READY:PLJ110Q_BUSY);
    bzero(&j,sizeof(j));return;
   }
   j.stage=2;return;
  }
  if(j.stage==2){
   uint32_t result;bool valid=plj110cw_end_cnf(frame,n,token,&result);bzero(frame,PLJ110_MIPC_FRAME_MAX);
   plj110c_end_answer(j,valid&&!result?0:PLJ110Q_INTERNAL);j.stage=3;
   /* Do NOT force END, free the epoch, or send CallList from CNF result. */
  }else if(j.stage==4){
   struct plj110cw_current current;
   bool retired=plj110cw_u16(frame+12)==token&&plj110cw_current(frame,n,&current)&&!current.result&&!current.count;
   if(retired&&j.direction){
    struct plj110cw_inbound_state in;
    retired=plj110_md_mipc_call_incoming_snapshot(&in)==1&&!in.blocked&&in.epoch==j.epoch&&in.ended;
   }else if(retired){
    struct plj110cw_outbound_state state;
    retired=plj110_md_mipc_call_snapshot(&state)==1&&!state.blocked&&state.epoch==j.epoch&&state.ended&&
     state.count_known&&!state.native_count;
   }
   bzero(frame,PLJ110_MIPC_FRAME_MAX);
   if(retired){bzero(&j,sizeof(j));return;}
   /* Single cleanup query; a stale/error snapshot holds the owner. No
    * repeated query loop, action retry or inferred idle after END. */
   j.stage=5;return;
  }
 }
 if(j.stage==3){
  bool ended;
  if(j.direction){
   struct plj110cw_inbound_state in;
   ended=plj110_md_mipc_call_incoming_snapshot(&in)==1&&!in.blocked&&in.epoch==j.epoch&&in.ended;
  }else{
   struct plj110cw_outbound_state state;
   ended=plj110_md_mipc_call_snapshot(&state)==1&&!state.blocked&&state.epoch==j.epoch&&state.ended;
  }
  if(ended){j.token=plj110c_current_submit(j.sim);if(j.token)j.stage=4;}
 }
}
/* Bound VOICE22 only. Targets the owned MT identity while INCOMING2 (ECPI0
 * observed). Android capture: ECPI0 -> 0907{} -> 0908/result0; the empty
 * ANSWER cannot target a multi-call set, so the owned snapshot must hold
 * exactly this one call. Apple createAnswerIncomingCallReq 1f1a05da8 stores
 * an explicit 25000ms request guard; mirrored here, not an MD/network timer. */
static uint16_t plj110c_answer_begin(unsigned slot,const uint8_t *req,unsigned len){
 unsigned op,id;
 if(!plj110cw_qmi_action(req,len,&op,&id)||op!=0x22||!id)return PLJ110Q_ARG;
 const struct plj110c_client &c=plj110c_clients[slot];
 if(!c.bound||c.generation!=plj110q_clients[slot].generation)return PLJ110Q_NOT_READY;
 if(c.sim!=1)return PLJ110Q_UNSUPPORTED; /* only the measured SIM2 mode20 subset */
 if(plj110c_answer_job.used||plj110c_end_job.used||plj110c_dial_job.used)return PLJ110Q_BUSY;
 struct plj110cw_inbound_state in;unsigned native_id;
 if(plj110_md_mipc_call_incoming_snapshot(&in)!=1||!plj110cw_inbound_id(&in,&native_id)||
    native_id!=id||in.ios_state!=2||in.mode!=20)return PLJ110Q_NOT_READY;
 const uint64_t now=plj110q_ms();if(now>UINT64_MAX-25000)return PLJ110Q_BUSY;
 const uint64_t deadline=now+25000;
 uint64_t reply=plj110c_response_reserve(slot,req,deadline);if(!reply)return PLJ110Q_BUSY;
 uint64_t token=plj110c_current_submit(c.sim);if(!token){plj110c_response_release(reply);return PLJ110Q_BUSY;}
 struct plj110c_answer_job &j=plj110c_answer_job;bzero(&j,sizeof(j));j.used=true;j.slot=slot;j.sim=c.sim;
 j.generation=c.generation;j.bridge_generation=c.bridge_generation;
 j.binding=c.binding;j.epoch=in.epoch;j.id=id;j.stage=1;j.token=token;j.reply=reply;
 j.deadline=deadline;j.transaction=(uint16_t)plj110cw_u16(req+1);
 memcpy(j.req,req,sizeof(j.req));return 0;
}
static void plj110c_answer_poll(uint8_t *frame){
 struct plj110c_answer_job &j=plj110c_answer_job;if(!j.used)return;
 if(!plj110c_answer_live(j)||(!j.answered&&plj110q_ms()>=j.deadline)){
  if(j.stage==2)plj110_md_mipc_call_answer_abandon(j.token);
  plj110c_answer_answer(j,PLJ110Q_NOT_READY);
 }
 if(j.token){
  uint32_t n=0;int rc=plj110_md_mipc_take(j.token,frame,PLJ110_MIPC_FRAME_MAX,&n);
  if(!rc)return;
  if(rc<0){
   plj110c_answer_answer(j,PLJ110Q_NOT_READY);
   if(rc==-3){bzero(&j,sizeof(j));return;} /* proven pre-selection rejection */
   return; /* uncertain physical owner retained, no retry */
  }
  uint64_t token=j.token;j.token=0;
  if(j.stage==1){
   struct plj110cw_current current;struct plj110cw_end_target target;
   bool valid=plj110cw_u16(frame+12)==token&&plj110cw_current(frame,n,&current)&&!current.result&&
    plj110_md_mipc_call_answer_snapshot(&target)==1&&target.epoch==j.epoch&&target.native_id==j.id&&
    target.sim==j.sim&&target.direction==1;
   bzero(frame,PLJ110_MIPC_FRAME_MAX);
   if(j.answered||!valid||!plj110c_answer_live(j)||plj110q_ms()>=j.deadline){
    plj110c_answer_answer(j,PLJ110Q_NOT_READY);bzero(&j,sizeof(j));return;
   }
   uint8_t action[16];unsigned k=plj110cw_action(j.req,sizeof(j.req),action,sizeof(action),j.id,target.native_id,j.sim,1);
   const struct plj110_mipc_call_owner owner={CBQ_PORT_BASE+j.slot,PLJ110BB_NODE,j.bridge_generation,j.deadline};
   j.token=k?plj110_md_mipc_call_answer_submit(action,k,&target,&owner):0;bzero(action,sizeof(action));
   if(!j.token){
    plj110c_answer_answer(j,!plj110c_answer_live(j)||plj110q_ms()>=j.deadline?PLJ110Q_NOT_READY:PLJ110Q_BUSY);
    bzero(&j,sizeof(j));return;
   }
   j.stage=2;return;
  }
  if(j.stage==2){
   uint32_t result;bool valid=plj110cw_answer_cnf(frame,n,token,&result);bzero(frame,PLJ110_MIPC_FRAME_MAX);
   plj110c_answer_answer(j,valid&&!result?0:PLJ110Q_INTERNAL);
   /* No cleanup query: ANSWER does not end the call. The MD answer lease
    * retires only through real END + owned empty + no busy mutation. */
   bzero(&j,sizeof(j));
  }
 }
}
static bool plj110c_live(const struct plj110c_dial_job &j){
 return plj110c_bound_live(j.slot,j.sim,j.generation,j.binding);
}
/* Called with the owned CMD copy from the MD inbox drain. Only the measured
 * SIM2 ordinary IMS mode20 subset is tracked; SIM1/other shapes keep their
 * MD tombstone without approval (no captured profile). The number is never
 * copied out of the MD owner. */
static void plj110c_incoming_deliver(const uint8_t *frame,unsigned n,uint32_t token){
 struct plj110cw_incoming c;
 if(!plj110cw_incoming(frame,n,&c))return;
 if(c.sim!=1||c.mode!=20||c.evoltesi_flow){
  printf("PLJ110 CALL: incoming CMD id %u outside measured SIM2 mode20 subset; retained, not approved\n",c.call_id);
  return;
 }
 for(struct plj110c_approve_owner &o:plj110c_approve_owners)if(o.used&&o.token==token)return;
 for(struct plj110c_approve_owner &o:plj110c_approve_owners)if(!o.used){
  o.used=true;o.replied=false;o.token=token;o.sim=c.sim;o.id=c.call_id;
  o.sequence=c.sequence;o.txid=c.txid;o.mask=c.mask;
  printf("PLJ110 CALL: SIM2 incoming CMD id %u seq %u owned; auto-approve pending (Android RSP shape)\n",c.call_id,c.sequence);
  return;
 }
 printf("PLJ110 CALL: approve owner pool full; incoming CMD id %u retained, not approved\n",c.call_id);
}
/* Approval gates: live CALL transport, confirmed CMD8901 registration, and
 * the MD-owned inbound identity still matching this CMD (pending or already
 * ECPI0-seen, never ended/blocked). ECPI0 may outrun the lazy boot IND
 * registration; the RSP is built from CMD fields only, so seen is admitted.
 * A lost/ended/blocked identity can never grant approval. rc==0 keeps the
 * owner for the next poll's re-gate; physical failure is terminal, no retry. */
static void plj110c_approve_poll(){
 const bool ready=plj110c_event_transport_ready();
 struct plj110cw_inbound_state in;
 const bool observed=ready&&plj110_md_mipc_call_incoming_snapshot(&in)==1;
 for(struct plj110c_approve_owner &o:plj110c_approve_owners){
  if(!o.used)continue;
  if(!ready){bzero(&o,sizeof(o));continue;}
  if(o.replied){
   int result;int rc=plj110_md_mipc_call_reply_take(o.token,&result);
   if(rc==1){
    printf("PLJ110 CALL: SIM2 incoming id %u approve RSP physical TX %s\n",o.id,result==PLJ110_AT_OK?"ok":"failed");
    bzero(&o,sizeof(o));
   }else if(rc<0)bzero(&o,sizeof(o));
   continue;
  }
  if(!plj110c_cmd_init.confirmed)continue;
  if(!observed||in.blocked||in.ended||(!in.pending&&!in.seen)||
     in.native_id!=o.id||in.sequence!=o.sequence||in.txid!=o.txid||in.mask!=o.mask||in.sim!=o.sim){
   printf("PLJ110 CALL: incoming id %u approve withheld; identity no longer pending\n",o.id);
   bzero(&o,sizeof(o));continue;
  }
  int rc=plj110_md_mipc_call_reply(o.token,1,0,0);
  if(rc==1){
   o.replied=true;
   printf("PLJ110 CALL: SIM2 incoming id %u approve=1 queued (no cause, original txid %u)\n",o.id,(unsigned)o.txid);
  }else if(rc<0)bzero(&o,sizeof(o));
 }
}
/* Observation only: the MD reducer already owns MT state. This log is not
 * a CallList receipt and contains no number. Logged on change so a boot log can verify
 * the incoming signalling chain without a probe image. */
static void plj110c_mt_observe(const struct plj110cw_inbound_state &in){
 static bool valid;static unsigned pending,seen,ended,blocked,state;static uint32_t id;
 if(valid&&pending==in.pending&&seen==in.seen&&ended==in.ended&&blocked==in.blocked&&
    state==in.ios_state&&id==in.native_id)return;
 valid=true;pending=in.pending;seen=in.seen;ended=in.ended;blocked=in.blocked;
 state=in.ios_state;id=in.native_id;
 if(in.blocked){printf("PLJ110 CALL: MT reducer blocked; incoming approval/publication fail-closed\n");return;}
 if(!in.pending&&!in.seen)return;
 const char *s=in.ended?"END":in.ios_state==3?"CONVERSATION":in.ios_state==2?"INCOMING":"pending";
 printf("PLJ110 CALL: SIM%u MT id %u %s (MD observation only; not iOS call UI acceptance)\n",
        in.sim+1,in.native_id,s);
}
/* CallTechnology provenance for the CallList46 item+4 byte. The proven source
 * is the real voice registration RAT: RIL requestVoiceRegistrationState 30f8f0
 * sends a HEADER-ONLY MIPC 042f (timeout 300000ms), response 8100 forced 10B,
 * networkType = u16LE@value+1 (30fa5c), cached per slot in RIL_CS_REG_STATE_CACHE
 * (stride 0x28). plj110cw_calltechnology collapses convertCSNetworkType 2fd710 ->
 * voiceRat -> Apple RAT (语义对应, 推断) -> asWirelessTechnology 1f03304ac ->
 * convertWirelessTechnologyToCallTechnology 1f03921e8 (实测 WT4->CT2/WT8->CT1/
 * WT0x20->CT4/else->CT6; NR->CT6 is the real result, not a placeholder).
 * The kernel 042f read-only query/8100 parse that POPULATES this cache is
 * implemented in plj110c_init_poll (plj110c_voice_rat_submit + plj110cw_voice_rat) and
 * refreshes per SIM after CS registration. While the cache is empty this
 * provider returns no technology.
 * docs 495-506 forbid rat2->LTE4 and Unknown placeholders; a real queried
 * networkType mapped by plj110cw_calltechnology is the only admitted source. */
/* Factory IMS ACT gate (PLJ110Messages.inc plj110m_factory_act_wait): the SIM has
 * a queried, non-zero voice RAT, i.e. it is in service. */
static bool plj110c_sim_camped(unsigned sim,unsigned *networkType){
 if(sim>=2||!plj110c_voice_rat[sim].valid||!plj110c_voice_rat[sim].networkType)return false;
 *networkType=plj110c_voice_rat[sim].networkType;return true;
}
static int plj110c_call_technology(unsigned sim,unsigned *technology){
 if(sim>=2||!plj110c_voice_rat[sim].valid)return 0;
 return plj110cw_calltechnology(plj110c_voice_rat[sim].networkType,technology);
}
/* CallList46 publication owner. plj110c_poll calls this only after VOICE09 is
 * announced by the bridge. Each client must still be bound/registered, own a
 * live QMUX allocation, and have a real 042f-derived CallTechnology. It
 * reconciles ONE owned call from the MD reducers (single-call SIM2 mode20
 * subset), revision-tracked so an unchanged state is not republished, encodes
 * via plj110cw_calllist (no RemoteNumberList), and transfers an IOMallocData-owned
 * frame through the MD->bb batch. No number, no audio, no readiness claim. */
static bool plj110c_calllist_announced=true;
static bool plj110c_calllist_select_state(const struct plj110cw_outbound_state &o,
                                     const struct plj110cw_inbound_state &in,unsigned sim,
                                     unsigned *id,unsigned *ios_state,unsigned *direction,
                                     struct plj110cw_end_reason *reason,uint64_t *epoch,uint64_t *revision){
 if(in.sim==sim&&in.seen&&!in.blocked&&!in.pending&&in.native_id&&in.native_id<=255){
  *id=in.native_id;*ios_state=in.ios_state;*direction=2;*reason=in.end_reason;
  *epoch=in.epoch;*revision=in.revision;return true;
 }
 if(o.seen&&o.sim==sim&&!o.blocked&&o.native_id&&o.native_id<=255){
  *id=o.native_id;*ios_state=o.ios_state;*direction=1;*reason=o.end_reason;
  *epoch=o.epoch;*revision=o.revision;return true;
 }
 return false;
}
static bool plj110c_calllist_select(unsigned sim,unsigned *id,unsigned *ios_state,unsigned *direction,
                               struct plj110cw_end_reason *reason,uint64_t *epoch,uint64_t *revision){
 struct plj110cw_outbound_state o;struct plj110cw_inbound_state in;
 if(plj110_md_mipc_call_snapshot(&o)!=1||plj110_md_mipc_call_incoming_snapshot(&in)!=1)return false;
 return plj110c_calllist_select_state(o,in,sim,id,ios_state,direction,reason,epoch,revision);
}
/* The optional diagnostic pin belongs to one published call, not to
 * any one QMUX slot. A reused numeric id is not the same epoch. All
 * changes run on the QMI owner, outside the MD -> QMUX callback. */
static struct {bool active;unsigned sim,id,direction;uint64_t epoch;} plj110c_probe;
static void plj110c_probe_drop(){
 if(!plj110c_probe.active)return;
 bzero(&plj110c_probe,sizeof(plj110c_probe));plj110_md_call_probe_cancel();
}
static void plj110c_probe_published(unsigned sim,unsigned id,unsigned state,unsigned direction,uint64_t epoch){
 if(plj110_arg("plj110_call_probe",0)<1)return;
 auto &p=plj110c_probe;
 bool same=p.active&&p.sim==sim&&p.id==id&&p.direction==direction&&p.epoch==epoch;
 if(state==9){
  if(same){plj110_md_call_probe(sim,id,state);bzero(&p,sizeof(p));}
  return;
 }
 if(!same){plj110c_probe_drop();p={true,sim,id,direction,epoch};}
 plj110_md_call_probe(sim,id,state);
}
/* Loss of the last published client, MIPC quarantine or a missed END
 * (including queue/OOM loss) cannot leave a probe pin live. Releasing
 * this pin is NOT a CallList publication or authority to end a call. */
static void plj110c_probe_reconcile(){
 const auto &p=plj110c_probe;if(!p.active)return;
 unsigned id,state,direction;uint64_t epoch,revision;struct plj110cw_end_reason reason={};
 if(plj110w_control_ready&&plj110c_calllist_select(p.sim,&id,&state,&direction,&reason,&epoch,&revision)&&
    state!=9&&id==p.id&&direction==p.direction&&epoch==p.epoch){
  for(unsigned slot=0;slot<CBQ_MAX_CLIENTS;slot++){
   const auto &c=plj110c_clients[slot];
   if(c.registered&&c.calllist_valid&&c.calllist_direction==direction&&c.calllist_epoch==epoch&&
      c.calllist_id==id&&plj110c_bound_live(slot,p.sim,c.generation,c.binding))return;
  }
 }
 plj110c_probe_drop();
}
struct plj110c_calllist_publication {
 unsigned slot,sim,id,direction;uint64_t generation,binding,bridge_generation,epoch,revision;
 bb_plj110_call_frame frame;
};
static int plj110c_calllist_publish_callback(void *context,
                                       const struct plj110cw_outbound_state *outbound,
                                       const struct plj110cw_inbound_state *inbound){
 struct plj110c_calllist_publication &p=*static_cast<plj110c_calllist_publication *>(context);
 const struct plj110c_client &c=plj110c_clients[p.slot];
 if(!plj110w_control_ready||!c.registered||c.bridge_generation!=p.bridge_generation||
    !plj110c_bound_live(p.slot,p.sim,p.generation,p.binding))return 0;
 unsigned id,ios_state,direction;struct plj110cw_end_reason reason;uint64_t epoch,revision;
 if(!plj110c_calllist_select_state(*outbound,*inbound,p.sim,&id,&ios_state,&direction,&reason,&epoch,&revision)||
    id!=p.id||direction!=p.direction||epoch!=p.epoch||revision!=p.revision)return 0;
 return bb_plj110_call_calllist(CBQ_PORT_BASE+p.slot,PLJ110BB_NODE,c.bridge_generation,&p.frame,1)?1:0;
}
static void plj110c_calllist_flush(unsigned slot){
 if(!plj110c_calllist_announced||slot>=CBQ_MAX_CLIENTS)return;
 struct plj110c_client &c=plj110c_clients[slot];
 if(!c.bound||!c.registered||c.generation!=plj110q_clients[slot].generation||!plj110c_event_transport_ready())return;
 unsigned id,ios_state,direction;struct plj110cw_end_reason reason={0,0};uint64_t epoch,revision;
 if(!plj110c_calllist_select(c.sim,&id,&ios_state,&direction,&reason,&epoch,&revision))return;
 bool same_call=c.calllist_valid&&c.calllist_epoch==epoch&&
    c.calllist_direction==direction&&c.calllist_id==id;
 unsigned technology;
 if(!plj110c_call_technology(c.sim,&technology)){
  if(ios_state!=9||!same_call)return;
  technology=c.calllist_technology;
 }
 if(same_call&&c.calllist_revision==revision&&(ios_state==9||c.calllist_technology==technology))return;
 uint8_t sdu[25];unsigned size=plj110cw_calllist(sdu,sizeof(sdu),id,ios_state,direction,technology,1,&reason);
 if(!size)return;
 uint32_t floor;
 if(plj110_md_mipc_call_cursor(&floor)!=1)return;
 plj110c_calllist_publication p={};p.slot=slot;p.sim=c.sim;p.id=id;p.direction=direction;
 p.generation=c.generation;p.binding=c.binding;p.bridge_generation=c.bridge_generation;
 p.epoch=epoch;p.revision=revision;
 p.frame.sdu=sdu;p.frame.size=size;
 p.frame.owned=static_cast<uint8_t *>(IOMallocData(CBQ_HDR+size));
 if(!p.frame.owned)return;
 int rc=plj110_md_mipc_call_publish_state(floor,plj110c_calllist_publish_callback,&p);
 if(rc!=1){bzero(p.frame.owned,CBQ_HDR+size);IOFreeData(p.frame.owned,CBQ_HDR+size);}
 else{c.calllist_valid=true;c.calllist_epoch=epoch;c.calllist_revision=revision;
  c.calllist_direction=direction;c.calllist_id=id;c.calllist_technology=technology;
  printf("PLJ110 CALL: CallList46 sim=%u id=%u state=%u dir=%u ct=%u ep=%llu rev=%llu\n",
         c.sim+1,id,ios_state,direction,technology,(unsigned long long)epoch,
         (unsigned long long)revision);
  plj110c_probe_published(c.sim,id,ios_state,direction,epoch);
  plj110_md_call_voice_report(c.sim,id,ios_state,direction);}
 bzero(sdu,sizeof(sdu));
}
static void plj110c_error(struct plj110c_dial_job &j,uint16_t err){
 if(!j.answered&&plj110c_live(j)){
  plj110c_response_decide(j.reply,err);
 }
 if(!j.answered&&!plj110c_live(j))plj110c_response_release(j.reply);
 j.answered=true;bzero(j.req,sizeof(j.req));
}
static struct {uint64_t token,deadline,dial_token;unsigned count,sim;} plj110c_dial_ims_diag;
static void plj110c_dial_ims_submit(uint64_t dial_token,unsigned sim){
 auto &diag=plj110c_dial_ims_diag;
 if(!dial_token||sim>1||diag.token||diag.count>=8||plj110_arg("plj110_call_sip_diag",0)!=1)return;
 diag.sim=sim;
 uint8_t request[24];
 plj110cw_header(request,sizeof(request),0xa04,1u<<sim,0);
 plj110cw_scalar(request+16,0x100,0,1);
 diag.token=plj110_md_mipc_submit(request,sizeof(request));
 if(!diag.token)return;
 diag.deadline=plj110q_ms()+10000;
 diag.dial_token=dial_token;
 diag.count++;
}
static void plj110c_dial_ims_poll(uint8_t *frame){
 auto &diag=plj110c_dial_ims_diag;
 if(!diag.token)return;
 if(plj110q_ms()>=diag.deadline||!plj110_md_mipc_online()){
  plj110_md_mipc_ims_registration_abandon(diag.token);
  printf("PLJ110 CALL: SIM%u dial token %llu IMS query expired or offline\n",
         diag.sim+1,(unsigned long long)diag.dial_token);
  diag.token=0;
  return;
 }
 uint32_t size=0;
 const int ready=plj110_md_mipc_take(diag.token,frame,PLJ110_MIPC_FRAME_MAX,&size);
 if(!ready)return;
 if(ready==1){
  uint32_t result=1;
  const uint8_t *type,*state;
  unsigned type_size,state_size;
  if(plj110q_ms()<diag.deadline&&plj110cw_frame(frame,size,0xa05)&&frame[8]==(1u<<diag.sim)&&
     plj110cw_word(frame,size,0,&result)&&!result&&
     plj110cw_tlv(frame,size,0x100,&type,&type_size)&&type&&type_size==1&&!*type&&
     plj110cw_tlv(frame,size,0x101,&state,&state_size)&&state&&state_size==1&&*state<=4)
   printf("PLJ110 CALL: SIM%u dial token %llu IMS raw state %u\n",
          diag.sim+1,(unsigned long long)diag.dial_token,(unsigned)*state);
  else printf("PLJ110 CALL: SIM%u dial token %llu IMS query unavailable\n",
              diag.sim+1,(unsigned long long)diag.dial_token);
  bzero(frame,size);
 }
 diag.token=0;
}
/* VOICE20 dispatch uses the measured per-SIM ordinary-IMS profiles. The caller
 * must already be bound/registered on a live bridge, have no changing bind or
 * outstanding dial owner, and present an owned empty GET_STATUS baseline. */
static bool plj110c_dial_submit(unsigned slot,const uint8_t *req,unsigned len,
                            const struct plj110cw_dial_profile &profile){
 if(slot>=CBQ_MAX_CLIENTS||!plj110c_clients[slot].bound||plj110c_clients[slot].sim!=profile.sim||
    !plj110c_clients[slot].registered||plj110c_clients[slot].generation!=plj110q_clients[slot].generation||
    !plj110c_event_transport_ready()||plj110c_bind_pending(slot,true)||plj110c_dial_job.used||len>sizeof(plj110c_dial_job.req))return false;
 struct plj110cw_outbound_state state;struct plj110cw_dial_join join={};
 if(plj110_md_mipc_call_snapshot(&state)!=1||!plj110cw_dial_join_begin(&join,&state,&profile))return false;
 uint8_t frame[104];unsigned n=plj110cw_dial(req,len,frame,sizeof(frame),&profile,state.native_count);
 if(!n)return false;
 const uint64_t now=plj110q_ms();
 if(now>UINT64_MAX-60000){bzero(frame,sizeof(frame));return false;}
 const uint64_t deadline=now+60000;
 uint64_t reply=plj110c_response_reserve(slot,req,deadline);
 if(!reply){bzero(frame,sizeof(frame));return false;}
 const struct plj110_mipc_call_owner owner={CBQ_PORT_BASE+slot,PLJ110BB_NODE,plj110c_clients[slot].bridge_generation,deadline};
 uint64_t token=plj110_md_mipc_call_dial_submit(frame,n,&state,&owner);bzero(frame,sizeof(frame));
 if(!token){plj110c_response_release(reply);return false;}
 /* Accepted mutations retain ownership across client deletion/timeouts.
  * No cancellation, automatic hangup, retry, or request-token reuse. */
 struct plj110c_dial_job &j=plj110c_dial_job;bzero(&j,sizeof(j));j.used=true;
 j.slot=slot;j.sim=profile.sim;j.generation=plj110q_clients[slot].generation;
 j.binding=plj110c_clients[slot].binding;j.len=len;j.transaction=plj110cw_u16(req+1);memcpy(j.req,req,len);
 j.join=join;j.token=token;j.deadline=deadline;j.reply=reply;
 printf("PLJ110 CALL: VOICE20 txn %u MD token %llu admitted sim %u\n",
        j.transaction,(unsigned long long)token,j.sim);
 if(!plj110cw_dial_join_sent(&j.join,token)){j.held=true;plj110c_error(j,PLJ110Q_INTERNAL);}
 else plj110c_dial_ims_submit(token,j.sim);
 return true;
}
static void plj110c_del(unsigned slot){
 for(struct plj110c_response &r:plj110c_responses)if(r.used&&r.slot==slot)bzero(&r,sizeof(r));
 if(slot<CBQ_MAX_CLIENTS)bzero(&plj110c_bind_completed[slot],sizeof(plj110c_bind_completed[slot]));
 if(slot<CBQ_MAX_CLIENTS)bzero(plj110c_reg_wait[slot],sizeof(plj110c_reg_wait[slot]));
 if(plj110c_end_job.used&&plj110c_end_job.slot==slot){
  if(plj110c_end_job.stage==2)plj110_md_mipc_call_end_abandon(plj110c_end_job.token);
  plj110c_end_job.answered=true;bzero(plj110c_end_job.req,sizeof(plj110c_end_job.req));
 }
 if(plj110c_answer_job.used&&plj110c_answer_job.slot==slot){
  if(plj110c_answer_job.stage==2)plj110_md_mipc_call_answer_abandon(plj110c_answer_job.token);
  plj110c_answer_job.answered=true;bzero(plj110c_answer_job.req,sizeof(plj110c_answer_job.req));
 }
 if(slot<CBQ_MAX_CLIENTS)bzero(&plj110c_clients[slot],sizeof(plj110c_clients[slot]));
 if(plj110c_dial_job.used&&plj110c_dial_job.slot==slot){plj110c_dial_job.answered=true;bzero(plj110c_dial_job.req,sizeof(plj110c_dial_job.req));}
 plj110c_probe_reconcile();
 /* Keep token/epoch even if this QRTR client slot is reused. */
}
static void plj110c_dial_poll(uint8_t *frame);
static void plj110c_finish_reason_poll(uint8_t *frame){
 static uint64_t token,deadline,sampled_epoch;
 static unsigned samples;
 const uint64_t now=plj110q_ms();
 if(token&&now>=deadline){
  plj110_md_mipc_finish_reason_abandon(token);
  printf("PLJ110 CALL: SIM2 0910 finish reason timed out\n");
  token=0;
 }
 if(token){
  uint32_t size=0;
  const int ready=plj110_md_mipc_take(token,frame,PLJ110_MIPC_FRAME_MAX,&size);
  if(!ready)return;
  if(ready==1){
   uint32_t result=0,cause=0;
   if(plj110q_ms()<deadline&&plj110cw_frame(frame,size,0x910)&&frame[8]==2&&
      plj110cw_word(frame,size,0,&result)&&!result&&plj110cw_word(frame,size,0x100,&cause))
    printf("PLJ110 CALL: SIM2 0910 last finish reason %u (no call ID)\n",cause);
   else printf("PLJ110 CALL: SIM2 0910 finish reason unavailable\n");
   bzero(frame,size);
  }
  token=0;
 }
 if(samples>=8||!plj110c_observed||!plj110c_event_transport_ready()||
    plj110c_outbound.blocked||!plj110c_outbound.ended||!plj110c_outbound.has_cause||
    !plj110c_outbound.cause||plj110c_outbound.cause==16||plj110c_outbound.epoch<=sampled_epoch)return;
 uint8_t request[16];
 plj110cw_header(request,sizeof(request),0x90f,2,0);
 token=plj110_md_mipc_submit(request,sizeof(request));
 if(token){
  sampled_epoch=plj110c_outbound.epoch;
  deadline=now+10000;
  samples++;
 }
}
static void plj110c_poll(){
 /* Drain raw CALL events. CMD8901 is auto-approved in the measured subset
  * (Android RSP shape); ANSWER is never sent. The MD owner has already
  * reduced every complete4901 under its lock. Number buffers are erased
  * immediately; CMD identity tokens remain in MD owner. */
 // Bridge owner only. Not on the 16 KiB kernel stack: plj110q_poll + this frame left under 1 KiB for an IRQ context.
 static uint8_t frame[PLJ110_MIPC_FRAME_MAX];uint32_t n,token,sequence;
 for(unsigned i=0;i<8;i++){
  int rc=plj110_md_mipc_call_event_ordered(frame,sizeof(frame),&n,&token,&sequence);
  if(rc!=1)break;
  if(plj110cw_u16(frame+10)==0x4902)plj110c_handover_event(frame,n,sequence);
  else if(plj110cw_u16(frame+10)==0x8901)plj110c_incoming_deliver(frame,n,token);
  bzero(frame,sizeof(frame));
 }
 plj110c_observed=plj110_md_mipc_call_snapshot(&plj110c_outbound)==1;
 plj110c_incoming_observed=plj110_md_mipc_call_incoming_snapshot(&plj110c_inbound)==1;
 if(plj110c_incoming_observed)plj110c_mt_observe(plj110c_inbound);
 plj110c_approve_poll();
 plj110c_init_poll(frame);
 plj110c_sip_diag_poll(frame);
 for(unsigned slot=0;slot<CBQ_MAX_CLIENTS;slot++)plj110c_handover_flush(slot);
 for(unsigned slot=0;slot<CBQ_MAX_CLIENTS;slot++)plj110c_calllist_flush(slot);
 plj110c_end_poll(frame);
 plj110c_answer_poll(frame);
 plj110c_dial_poll(frame);
 plj110c_response_poll();
 plj110c_probe_reconcile();
 plj110c_finish_reason_poll(frame);
 plj110c_dial_ims_poll(frame);
}
static void plj110c_dial_poll(uint8_t *frame){
 uint32_t n;
 struct plj110c_dial_job &j=plj110c_dial_job;if(!j.used)return;
 if(j.answered&&j.cnf&&!j.token&&!j.join.failed&&plj110c_observed&&!plj110c_outbound.blocked&&
    j.join.epoch_floor!=UINT64_MAX&&plj110c_outbound.epoch==j.join.epoch_floor+1&&
    plj110c_outbound.sim==j.sim&&plj110c_outbound.ended&&plj110c_outbound.count_known&&!plj110c_outbound.native_count){
  bzero(&j,sizeof(j));return; /* real END + owned empty, not dial/hangup CNF */
 }
 if(!plj110c_live(j)){plj110c_response_release(j.reply);j.answered=true;bzero(j.req,sizeof(j.req));}
 if(j.token){
  int rc=plj110_md_mipc_take(j.token,frame,PLJ110_MIPC_FRAME_MAX,&n);
  if(rc==1){
   j.token=0;j.cnf=true;
   const bool parsed=plj110cw_dial_join_cnf(&j.join,frame,n);
   printf("PLJ110 CALL: VOICE20 txn %u owned CNF parsed=%u failed=%u result=0x%x bytes=%u; awaiting MO join if valid\n",
          j.transaction,parsed?1:0,j.join.failed,j.join.cnf_result,n);
   if(!parsed){j.held=true;plj110c_error(j,PLJ110Q_INTERNAL);}
   bzero(frame,PLJ110_MIPC_FRAME_MAX);
  }else if(rc<0){
   if(!j.held)printf("PLJ110 CALL: VOICE20 txn %u take rc=%d (not a call outcome)\n",j.transaction,rc);
   if(rc==-3){
    /* Writer proved no selection/TX; the native lease was retired there.
     * The separate response owner retains any undelivered terminal result. */
    plj110c_error(j,PLJ110Q_NOT_READY);bzero(&j,sizeof(j));return;
   }
   j.held=true;plj110c_error(j,PLJ110Q_NOT_READY);
  }
 }
 if(!j.answered&&plj110q_ms()>=j.deadline){
  /* Local60s host guard, NOT an inferred MD/network timer. Late results
   * are still drained but can never resurrect the timed-out host request. */
  printf("PLJ110 CALL: VOICE20 txn %u local deadline cnf=%u observed=%u blocked=%u; not an MD timer\n",
         j.transaction,j.cnf?1:0,plj110c_observed?1:0,plj110c_outbound.blocked);
  j.held=true;plj110c_error(j,PLJ110Q_NOT_READY);
 }
 if(!plj110c_observed||plj110c_outbound.blocked){
  if(!j.held)printf("PLJ110 CALL: VOICE20 txn %u snapshot unavailable/blocked observed=%u blocked=%u\n",
                    j.transaction,plj110c_observed?1:0,plj110c_outbound.blocked);
  j.held=true;plj110c_error(j,PLJ110Q_NOT_READY);
 }
 if(j.held||!j.cnf)return;
 unsigned id;int ready=plj110cw_dial_join_id(&j.join,&plj110c_outbound,&id);
 if(!ready)return;
 if(ready<0){printf("PLJ110 CALL: VOICE20 txn %u MO join rejected\n",j.transaction);j.held=true;plj110c_error(j,PLJ110Q_INTERNAL);return;}
 printf("PLJ110 CALL: VOICE20 txn %u owned CNF and MO epoch joined id=%u epoch=%llu; not connected/audio evidence\n",
        j.transaction,id,(unsigned long long)plj110c_outbound.epoch);
 if(!j.answered&&plj110c_live(j)){
  uint8_t response[18];unsigned size=plj110cw_dial_join_response(&j.join,&plj110c_outbound,j.req,j.len,response,sizeof(response));
  if(!size){j.held=true;plj110c_error(j,PLJ110Q_INTERNAL);return;}
  plj110c_response_dial(j.reply,response,size);bzero(response,sizeof(response));
 }
 j.answered=true;j.held=true;bzero(j.req,sizeof(j.req));
}
/* Fence the original VOICE20 owner before generic TLV validation so a
 * malformed retry cannot publish BAD ahead of the real pending terminal. */
static bool plj110c_dial_repeated_wire(uint32_t local,uint32_t node,uint32_t port,const uint8_t *req,unsigned len){
 const unsigned slot=local-CBQ_PORT_BASE;
 if(node!=PLJ110BB_NODE||local<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||port!=PLJ110BB_PORT_BASE+9||
  !req||len<7||req[0]!=0||plj110cw_u16(req+3)!=0x20)return false;
 const struct plj110c_dial_job &j=plj110c_dial_job;
 return (j.used&&j.slot==slot&&j.transaction==plj110cw_u16(req+1)&&plj110c_live(j))||
        plj110c_response_pending(slot,req);
}
/* END (including an already selected implicit target) and ANSWER own
 * their transaction even after the original request bytes are erased.
 * A retry cannot change target or race their terminal response. */
static bool plj110c_action_owned(unsigned slot,unsigned id,unsigned transaction){
 if(id==0x21||id==0x31)return plj110c_end_job.used&&plj110c_end_job.slot==slot&&
  plj110c_end_job.operation==id&&plj110c_end_job.transaction==transaction&&plj110c_end_live(plj110c_end_job);
 return id==0x22&&plj110c_answer_job.used&&plj110c_answer_job.slot==slot&&
  plj110c_answer_job.transaction==transaction&&plj110c_answer_live(plj110c_answer_job);
}
/* A bad TLV envelope never reaches plj110c_request. Inspect ONLY its fixed
 * header to find a live owner before returning a generic BAD. No new
 * operation, target, or binding can be created from this path. */
static bool plj110c_bad_repeat(uint32_t local,uint32_t node,uint32_t port,const uint8_t *req,unsigned len){
 const unsigned slot=local-CBQ_PORT_BASE;
 if(node!=PLJ110BB_NODE||port!=PLJ110BB_PORT_BASE+9||local<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||
    !req||len<7||req[0]!=0)return false;
 const unsigned id=plj110cw_u16(req+3),txn=plj110cw_u16(req+1);
 if(id!=3&&id!=0x21&&id!=0x22&&id!=0x31)return false;
 if(plj110c_response_pending(slot,req))return true;
 if(id!=3)return plj110c_action_owned(slot,id,txn);
 for(unsigned index=0;index<PLJ110_C_REG_WAITS;index++){
  const struct plj110c_reg_wait &w=plj110c_reg_wait[slot][index];
  if(!w.used||w.transaction!=txn||!plj110c_reg_live(slot,w))continue;
  // Same malformed-reuse policy as the operation decoder: resolve the
  // existing registration once, via its own retained terminal lease.
  if(!w.answered){plj110c_reg_answer(slot,index,PLJ110Q_ARG);plj110c_response_poll();}
  return true;
 }
 return false;
}
static bool plj110c_request(uint32_t local,uint32_t port,const uint8_t *req,unsigned len){
 if(port!=PLJ110BB_PORT_BASE+9)return false;
 if(!req||len<7)return true;
 if(plj110c_bind_repeated(local,PLJ110BB_NODE,port,req,len))return true;
 unsigned slot=local-CBQ_PORT_BASE;
 uint16_t err=PLJ110Q_UNSUPPORTED;
 if(local>=CBQ_PORT_BASE&&slot<CBQ_MAX_CLIENTS&&req[0]==0){
  if(plj110c_response_pending(slot,req)||plj110c_action_owned(slot,plj110cw_u16(req+3),plj110cw_u16(req+1)))return true;
  if(plj110cw_u16(req+3)==0x44){
   unsigned sim;
   const uint64_t bridge=bb_plj110_call_identity(local,PLJ110BB_NODE);
   if(!plj110cw_qmi_bind(req,len,&sim)||sim>=plj110_md_sim_count())err=PLJ110Q_ARG;
   else if(!bridge)err=PLJ110Q_NOT_READY;
   else{
    err=plj110c_bind_begin(slot,req,sim,bridge);if(!err)return true;
   }
  }else if(plj110cw_u16(req+3)==3){
   struct plj110cw_voice_register options;
   const bool valid=plj110cw_qmi_register(req,len,&options);
   for(unsigned index=0;index<PLJ110_C_REG_WAITS;index++){
    const struct plj110c_reg_wait &w=plj110c_reg_wait[slot][index];
    if(w.used&&w.generation==plj110q_clients[slot].generation&&w.transaction==plj110cw_u16(req+1)){
     if(valid&&w.options.present==options.present&&w.options.call_events==options.call_events&&
        w.options.handover==options.handover)return true;
     /* Changed or malformed reuse resolves through the original owner,
      * never through an independent response. */
     if(!w.answered){plj110c_reg_answer(slot,index,PLJ110Q_ARG);plj110c_response_poll();}
     // An answered owner already has its first terminal (queued or retained).
     // Changed reuse must not append ARG after that transaction's success/error.
     return true;
    }
   }
   if(!valid){plj110q_packet p(req,PLJ110Q_ARG);p.send(local,port);return true;}
   err=plj110c_bind_pending(slot,true)?PLJ110Q_BUSY:plj110c_reg_begin(slot,req,len);if(!err)return true;
  }else if(plj110cw_u16(req+3)==0x20){
   /* The accepted owner fences every later request under its transaction,
    * including a changed/malformed retry: one terminal, one MD mutation. */
   if(plj110c_dial_job.used&&plj110c_dial_job.slot==slot&&
      plj110c_dial_job.generation==plj110q_clients[slot].generation&&
      plj110c_dial_job.transaction==plj110cw_u16(req+1))return true;
   struct plj110cw_dial_number dial;
   if(!plj110cw_qmi_dial(req,len,&dial))err=PLJ110Q_ARG;
   else if(plj110c_bind_pending(slot,true))err=PLJ110Q_BUSY;
   else if(!plj110c_clients[slot].bound||!plj110c_clients[slot].registered||
           plj110c_clients[slot].generation!=plj110q_clients[slot].generation)err=PLJ110Q_NOT_READY;
   else if(plj110c_clients[slot].sim>1)err=PLJ110Q_UNSUPPORTED;
   else if(plj110c_dial_job.used)err=PLJ110Q_BUSY;
   else if(plj110c_dial_submit(slot,req,len,plj110c_clients[slot].sim==1?
           plj110c_measured_dial_profile:plj110c_sim1_dial_profile)){
    printf("PLJ110 CALL: VOICE20 txn %u admitted on measured SIM%u route (digits %u); no audio readiness implied\n",
     plj110cw_u16(req+1),plj110c_clients[slot].sim+1,dial.length);
    return true;
   }else err=PLJ110Q_NOT_READY;
   if(plj110_arg("plj110_call_sip_diag",0)==1){
    const struct plj110c_client &c=plj110c_clients[slot];
    const bool live=c.bound&&c.generation==plj110q_clients[slot].generation;
    printf("PLJ110 CALL: VOICE20 txn %u rejected before MD selected SIM%u registered %u error 0x%x\n",
     plj110cw_u16(req+1),live?c.sim+1:0u,live&&c.registered?1u:0u,err);
   }
  }else if(plj110cw_u16(req+3)==0x21||plj110cw_u16(req+3)==0x31){
   err=plj110c_bind_pending(slot,true)?PLJ110Q_BUSY:plj110c_end_begin(slot,req,len);if(!err)return true; /* asynchronous owned reply */
  }else if(plj110cw_u16(req+3)==0x22){
   err=plj110c_bind_pending(slot,true)?PLJ110Q_BUSY:plj110c_answer_begin(slot,req,len);if(!err)return true;
  }
 }
 plj110q_packet p(req,err);p.send(local,port);return true;
}

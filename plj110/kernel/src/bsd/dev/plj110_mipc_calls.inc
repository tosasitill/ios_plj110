/* Independent call inbox / command owner. RX/tick helpers hold plj110_mi_lock.
 * No registrations, call actions or approval policy are started here.
 * Raw CMD masks are preserved for ownership; RSP uses the proved RIL slot
 * conversion, not the raw CMD mask. No route is selected from high bits.
 * Successful and failed CMD identities are retained until boot: retirement
 * across call-end / sequence reuse is not yet proven in Android's RIL.
 * Overflow quarantines ONLY calls. No payload/number/sequence diagnostics. */
#include "plj110_call_state.h"
#include "plj110_call_handover.h"
#define PLJ110_MC_SLOTS 8u
struct plj110_mc_slot {
 uint32_t token;unsigned state,len;int result;
 uint16_t id,txid;uint8_t mask;
 uint8_t frame[PLJ110_MIPC_FRAME_MAX];
};
static struct plj110_mc_slot plj110_mc_slots[PLJ110_MC_SLOTS];
static uint32_t plj110_mc_next;
static unsigned plj110_mc_poisoned;
static struct plj110cw_outbound_state plj110_mc_outbound;
static struct plj110cw_inbound_state plj110_mc_inbound;
static struct plj110cw_current plj110_mc_current;
/* A guarded DIAL stays leased across CNF/client loss. Only real END + an
 * owned empty current snapshot with no remaining mutation can retire it. */
static uint64_t plj110_mc_dial_token;
/* One end attempt for an epoch; a missing/failed CNF never releases it.
 * Retirement requires real END + a fresh owned empty snapshot and all
 * CALL mutations drained, not a timer or hangup result0. direction records
 * which reducer's epoch the leased end belongs to (0 MO, 1 MT). */
static uint64_t plj110_mc_end_token,plj110_mc_end_selected;
/* One answer attempt per MT epoch, same conservative lease: a missing or
 * failed0908 never releases it; only real MT END + owned empty retires it.
 * END stays admissible while this lease is held, mirroring the dial lease. */
static uint64_t plj110_mc_answer_token;
static uint64_t plj110_mc_dial_floor,plj110_mc_end_epoch,plj110_mc_answer_epoch;
static unsigned plj110_mc_end_direction;
static int plj110mi_call_busy(void);
/* This callback receives only an OWNED GET_STATUS confirmation, never an
 * unsolicited090a or a logger-derived reconstruction. No state/ID adoption
 * from CS RIL states: the MO epoch still comes from full ECPI130. */
static void plj110mc_current(const uint8_t *p,unsigned n,uint64_t revision){
 if(revision!=plj110_mc_outbound.revision)return; /* in-flight status crossed an event/mutation */
 struct plj110cw_current c;
 if(!plj110cw_current(p,n,&c)){plj110_mc_outbound.blocked=1;return;}
 plj110cw_outbound_invalidate(&plj110_mc_outbound);
 if(c.result)return;
 plj110_mc_outbound.count_known=1;plj110_mc_outbound.native_count=c.count;
 plj110_mc_current=c;
 /* A complete snapshot conflicting with an active observed call is not a
  * licence to erase it or reuse an ID. Preserve the identity and fail closed. */
 if(plj110_mc_outbound.seen&&!plj110_mc_outbound.ended){
  unsigned found=0;for(unsigned i=0;i<c.count;i++)if(c.calls[i].id==plj110_mc_outbound.native_id)found++;
  if(!found)plj110_mc_outbound.blocked=1;
 }
 if(!plj110_mc_outbound.blocked&&!c.count&&plj110_mc_outbound.seen&&plj110_mc_outbound.ended&&
    !plj110mi_call_busy()){
  if(plj110_mc_dial_token&&plj110_mc_dial_floor!=UINT64_MAX&&plj110_mc_outbound.epoch==plj110_mc_dial_floor+1)
   plj110_mc_dial_token=0;
  if(plj110_mc_end_token&&!plj110_mc_end_direction&&plj110_mc_outbound.epoch==plj110_mc_end_epoch)plj110_mc_end_token=0;
 }
 /* MT retirement is independent of the MO reducer: after8901 the outbound
  * is permanently blocked, so its seen/ended can never prove MT emptiness.
  * Only the CMD-owned inbound END plus the same fresh owned empty snapshot. */
 if(!c.count&&plj110_mc_inbound.seen&&plj110_mc_inbound.ended&&!plj110_mc_inbound.blocked&&
    !plj110mi_call_busy()){
  if(plj110_mc_end_token&&plj110_mc_end_direction==1&&plj110_mc_inbound.epoch==plj110_mc_end_epoch)plj110_mc_end_token=0;
  if(plj110_mc_answer_token&&plj110_mc_inbound.epoch==plj110_mc_answer_epoch)plj110_mc_answer_token=0;
 }
}
int plj110_md_mipc_call_end_snapshot(struct plj110cw_end_target *out){
 if(!out)return -1;
 bzero(out,sizeof(*out));int rc=0;lck_mtx_lock(&plj110_mi_lock);
 if(plj110_mc_poisoned||plj110_mi_poisoned||!plj110_mi_online)rc=-1;
 else if(!plj110_mc_end_token){
  if(plj110cw_end_target(&plj110_mc_outbound,&plj110_mc_current,out))rc=1;
  else if(plj110cw_end_target_inbound(&plj110_mc_inbound,&plj110_mc_current,out))rc=1;
 }
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
int plj110_md_mipc_call_answer_snapshot(struct plj110cw_end_target *out){
 if(!out)return -1;
 bzero(out,sizeof(*out));int rc=0;lck_mtx_lock(&plj110_mi_lock);
 if(plj110_mc_poisoned||plj110_mi_poisoned||!plj110_mi_online)rc=-1;
 else if(!plj110_mc_answer_token&&!plj110_mc_end_token&&
         plj110cw_answer_target(&plj110_mc_inbound,&plj110_mc_current,out))rc=1;
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
int plj110_md_mipc_call_snapshot(struct plj110cw_outbound_state *out){
 if(!out)return -1;
 bzero(out,sizeof(*out));int rc=-1;lck_mtx_lock(&plj110_mi_lock);
 if(!plj110_mc_poisoned&&!plj110_mi_poisoned&&plj110_mi_online){*out=plj110_mc_outbound;rc=1;}
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
int plj110_md_mipc_call_incoming_snapshot(struct plj110cw_inbound_state *out){
 if(!out)return -1;
 bzero(out,sizeof(*out));int rc=-1;lck_mtx_lock(&plj110_mi_lock);
 if(!plj110_mc_poisoned&&!plj110_mi_poisoned&&plj110_mi_online){*out=plj110_mc_inbound;rc=1;}
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
static int plj110mc_id(unsigned id){return id==0x8901||id==0x4901||id==0x4902||id==0x4904;}
static void plj110mc_rx(const uint8_t *p,unsigned n,unsigned id,unsigned tx){
 /* 4904 is an optional SIP diagnostic, not a call ownership event. It can
  * contain strings: inspect only the four fixed scalar fields and never
  * enqueue or print the remaining payload. Malformed events are dropped. */
 if(id==0x4904){
  uint32_t fields[4];
  if(plj110_arg("plj110_call_sip_diag",0)==1&&plj110cw_frame(p,n,id)&&
     (p[8]==1||(p[8]==2&&plj110_md_sim_count()==2))&&
     plj110cw_word(p,n,0x101,&fields[0])&&plj110cw_word(p,n,0x102,&fields[1])&&
     plj110cw_word(p,n,0x103,&fields[2])&&plj110cw_word(p,n,0x104,&fields[3])){
   static unsigned shown;if(shown<64){shown++;
    printf("PLJ110 CALL: SIP4904 SIM%u fields101/102/103/104=%u/%u/%u/%u (unattributed)\n",
           p[8]==2?2:1,fields[0],fields[1],fields[2],fields[3]);
   }
  }
  return;
 }
 if(!plj110mc_id(id)||plj110_mc_poisoned)return;
 if(!plj110cw_frame(p,n,id)){
  printf("PLJ110 CALL: rx frame invalid id=0x%04x tx=%u bytes=%u; poisoned\n",id,tx,n);
  plj110_mc_poisoned=1;return;
 }
 if(id==0x4901){
  struct plj110cw_progress c;
  if(!plj110cw_progress(p,n,&c)){
   printf("PLJ110 CALL: 4901 parse failed tx=%u mask=0x%02x bytes=%u; poisoned\n",tx,(unsigned)p[8],n);
   plj110_mc_outbound.blocked=1;plj110_mc_poisoned=1;return;
  }
  int rc;
  if(c.mask==2&&c.direction==1){
   /* MT is not the next MO epoch; it must never complete an owned DIAL.
    * Its real identity must already exist from the complete incoming CMD. */
   plj110_mc_outbound.count_known=0;plj110_mc_outbound.blocked=1;
   rc=plj110cw_inbound_apply(&plj110_mc_inbound,&c);
  }else if(c.mask==2&&!c.direction&&!c.mode&&(c.event==134||c.event==1)&&
           plj110_mc_end_token&&plj110_mc_end_token==plj110_mc_end_selected&&!plj110_mc_end_direction&&
           plj110_mc_end_epoch==plj110_mc_outbound.epoch&&!plj110_mc_outbound.blocked&&
           plj110_mc_outbound.ios_state==1&&plj110_mc_outbound.native_id==c.id){
   /* Log 444 observed 134 -> 1 -> 129 -> 133 after selecting 0905
    * for the same dialing CS call. Only 133 publishes END. */
   rc=0;
  }else rc=plj110cw_outbound_apply(&plj110_mc_outbound,&c);
  static unsigned progress_logged;
  if(progress_logged<32){
   progress_logged++;
   /* Metadata only; never log phone numbers, PAU strings or binary detail. */
   printf("PLJ110 CALL: 4901 mask=0x%x id=%u dir=%u mode=%u ev=%u cause=%u/%u apply=%d ep=%llu blk=%u\n",
          (unsigned)c.mask,c.id,c.direction,c.mode,c.event,c.has_cause,c.cause,rc,
          (unsigned long long)plj110_mc_outbound.epoch,plj110_mc_outbound.blocked);
  }
 }
 if(id==0x4902){
  struct plj110cw_handover c;int rc=plj110cw_handover(p,n,&c);
  if(rc){
   /* A handover crosses the single IMS-only mutation policy. Invalidate
    * at RX, BEFORE a queued DIAL/END can be writer-selected. Forwarding
    * its real event is not permission to reuse pre-handover call IDs. */
   unsigned low=p[8]&15;
   if(low==2||rc<0){
    plj110cw_outbound_invalidate(&plj110_mc_outbound);plj110_mc_outbound.blocked=1;
    plj110_mc_inbound.blocked=1;
   }
   if(rc<0){plj110_mc_poisoned=1;return;}
  }
 }
 if(id==0x8901){
  /* Outside this MO-only policy. Never preserve a usable empty baseline
   * across an incoming approval command. Parsing the proved route is NOT
   * permission to approve, answer or publish this call. */
  plj110_mc_outbound.count_known=0;plj110_mc_outbound.blocked=1;
  struct plj110cw_incoming c;
  if(!plj110cw_incoming(p,n,&c)){plj110_mc_poisoned=1;return;}
  for(unsigned i=0;i<PLJ110_MC_SLOTS;i++){
   struct plj110_mc_slot *s=&plj110_mc_slots[i];
   if(s->state&&s->id==id&&s->txid==tx&&s->mask==p[8]){
    if(s->state>2||s->len!=n||memcmp(s->frame,p,n))plj110_mc_poisoned=1;
    return; /* same outstanding CMD is not a second incoming call */
   }
  }
  /* Capture the independent native MT lifecycle only after duplicate
   * ownership checks. No approval or telephony publication occurs here. */
  (void)plj110cw_inbound_begin(&plj110_mc_inbound,&c);
 }
 for(unsigned i=0;i<PLJ110_MC_SLOTS;i++)if(!plj110_mc_slots[i].state){
  if(plj110_mc_next==0xffffffffu){plj110_mc_poisoned=1;return;}
  struct plj110_mc_slot *s=&plj110_mc_slots[i];bzero(s,sizeof(*s));
  s->token=++plj110_mc_next;s->id=(uint16_t)id;s->txid=(uint16_t)tx;s->mask=p[8];
  s->len=n;memcpy(s->frame,p,n);s->state=1;return;
 }
 plj110_mc_poisoned=1;printf("PLJ110 CALL: inbox bounded; calls quarantined, SMS/WDS unchanged\n");
}
/* Subscription fences use the RX sequence, not the MD transaction or an
 * observer's latest-state snapshot. A reused QRTR slot cannot see events
 * that were already queued when it requested enable. */
int plj110_md_mipc_call_cursor(uint32_t *sequence){
 if(!sequence)return -1;
 *sequence=0;int rc=-1;lck_mtx_lock(&plj110_mi_lock);
 if(!plj110_mc_poisoned&&!plj110_mi_poisoned&&plj110_mi_online){*sequence=plj110_mc_next;rc=1;}
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
int plj110_md_mipc_call_publish(uint32_t floor,plj110_md_mipc_call_publish_cb callback,void *context){
 if(!callback)return -1;
 int rc=-1;lck_mtx_lock(&plj110_mi_lock);
 /* A getter followed by an unlocked queue write can grant a subscription
  * after changed-CMD poison. Cover the actual publication with this lock. */
 if(!plj110_mc_poisoned&&!plj110_mi_poisoned&&plj110_mi_online&&floor<=plj110_mc_next)
  rc=callback(context)?1:0;
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
int plj110_md_mipc_call_publish_state(uint32_t floor,plj110_md_mipc_call_publish_state_cb callback,void *context){
 if(!callback)return -1;
 int rc=-1;lck_mtx_lock(&plj110_mi_lock);
 if(!plj110_mc_poisoned&&!plj110_mi_poisoned&&plj110_mi_online&&floor<=plj110_mc_next)
  rc=callback(context,&plj110_mc_outbound,&plj110_mc_inbound)?1:0;
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
int plj110_md_mipc_call_event_ordered(uint8_t *out,uint32_t room,uint32_t *len,uint32_t *token,uint32_t *sequence){
 if(!out||!len||!token||!sequence)return -1;
 *len=*token=*sequence=0;int rc=0;lck_mtx_lock(&plj110_mi_lock);
 if(plj110_mc_poisoned||plj110_mi_poisoned||!plj110_mi_online)rc=-1;
 else{
  struct plj110_mc_slot *first=NULL;
  for(unsigned i=0;i<PLJ110_MC_SLOTS;i++)if(plj110_mc_slots[i].state==1&&
     (!first||plj110_mc_slots[i].token<first->token))first=&plj110_mc_slots[i];
  if(first){
   if(first->len>room)rc=-1;
   else{
    *len=first->len;*sequence=first->token;memcpy(out,first->frame,*len);rc=1;
    if(first->id==0x8901){*token=first->token;first->state=2;}
    else bzero(first,sizeof(*first));
   }
  }
 }
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
int plj110_md_mipc_call_event(uint8_t *out,uint32_t room,uint32_t *len,uint32_t *token){
 uint32_t sequence;return plj110_md_mipc_call_event_ordered(out,room,len,token,&sequence);
}
int plj110_md_mipc_call_reply(uint32_t token,unsigned approve,unsigned include_cause,uint32_t cause){
 if(!token||approve>1||include_cause>1)return -1;
 int rc=-1;lck_mtx_lock(&plj110_mi_lock);
 for(unsigned i=0;i<PLJ110_MC_SLOTS;i++){
  struct plj110_mc_slot *s=&plj110_mc_slots[i];if(!s->state||s->token!=token)continue;
  if(s->state!=2||s->id!=0x8901)break;
  if(plj110_mc_poisoned||plj110_mi_poisoned||!plj110_mi_online){rc=0;break;}
  uint8_t response[48];unsigned n=plj110cw_approve(s->frame,s->len,response,sizeof(response),approve,include_cause,cause);
  if(!n)break;
  bzero(s->frame,sizeof(s->frame));memcpy(s->frame,response,n);bzero(response,sizeof(response));
  s->len=n;s->state=3;rc=1;break;
 }
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
int plj110_md_mipc_call_reply_take(uint32_t token,int *result){
 if(!token||!result)return -1;
 int rc=-1;lck_mtx_lock(&plj110_mi_lock);
 for(unsigned i=0;i<PLJ110_MC_SLOTS;i++){
  struct plj110_mc_slot *s=&plj110_mc_slots[i];if(!s->state||s->token!=token)continue;
  rc=0;if(s->state==5){*result=s->result;s->state=6;rc=1;}
  break; /* identity tombstone remains even for physical TX success */
 }
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
static uint32_t plj110mc_tx(uint8_t *out,unsigned *len){
 if(plj110_mc_poisoned)return 0;
 struct plj110_mc_slot *first=NULL;
 for(unsigned i=0;i<PLJ110_MC_SLOTS;i++)if(plj110_mc_slots[i].state==3&&
    (!first||plj110_mc_slots[i].token<first->token))first=&plj110_mc_slots[i];
 if(!first)return 0;
 first->state=4;*len=first->len;memcpy(out,first->frame,*len);return first->token;
}
static void plj110mc_tx_done(uint32_t token,int rc){
 lck_mtx_lock(&plj110_mi_lock);
 for(unsigned i=0;i<PLJ110_MC_SLOTS;i++)if(plj110_mc_slots[i].state==4&&plj110_mc_slots[i].token==token){
  struct plj110_mc_slot *s=&plj110_mc_slots[i];s->result=rc<0?PLJ110_AT_OFFLINE:PLJ110_AT_OK;
  bzero(s->frame,sizeof(s->frame));s->len=0;s->state=5;break;
 }
 lck_mtx_unlock(&plj110_mi_lock);
}

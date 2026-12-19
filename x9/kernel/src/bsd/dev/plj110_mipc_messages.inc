/* Included with plj110_mi_lock held by RX/tick helpers. No second physical MD
 * writer and no WDS inbox sharing. Runtime contracts: libmtkmipc-ril's
 * GSM CMD8601/8603, libmipc::mipc_msg_rsp (flags=0, original id+1/txid).
 * Content stays in bounded RAM and is zeroed on release, never logged.
 * Overflow quarantines ONLY messaging; ambiguous commands are never ACKed. */
#define PLJ110_MM_SLOTS 16u
struct plj110_mm_slot {
 uint32_t token; unsigned state,len; int result;
 uint16_t id,txid; uint8_t mask;
 uint8_t frame[PLJ110_MIPC_FRAME_MAX];
};
static struct plj110_mm_slot plj110_mm_slots[PLJ110_MM_SLOTS];
static uint32_t plj110_mm_next;
static unsigned plj110_mm_poisoned;
static int plj110mm_ind_enabled(void){
 static int enabled=-1;
 if(enabled<0){int v=1;enabled=PE_parse_boot_argn("plj110_sms_ind",&v,sizeof(v))?v!=0:1;}
 return enabled;
}
static int plj110mm_id(unsigned id){
 if(id==0x8601||id==0x8603||id==0x4601||id==0x4a01)return 1;
 /* The no-ack SMS indications (4606 family: 4602 NEW_SMS, 4603
  * STORE_STATUS, 4606 STATUS_REPORT) enter the inbox only while the
  * gated consumer is enabled; unregistered at the MD otherwise, they
  * must never consume slots or trip the overflow quarantine. */
 if(plj110mm_ind_enabled()&&(id==0x4602||id==0x4603||id==0x4606))return 1;
 return 0;
}
/* Indication census (plj110_sms_ind, default on): the bridge RX fan-out drops
 * kind-1 ids that no consumer recognizes without a trace. Name each
 * such id once per boot (first 32 distinct ids; id + SIM mask +
 * frame length) so an
 * unexpected MD indication identifies itself; evidence only -- this
 * admits nothing and changes no dispatch decision. */
static uint16_t plj110mm_census_seen[32];
static unsigned plj110mm_census_count;
static int plj110mm_census_unseen(unsigned id){
 for(unsigned i=0;i<plj110mm_census_count;i++)if(plj110mm_census_seen[i]==id)return 0;
 if(plj110mm_census_count>=32)return 0;
 plj110mm_census_seen[plj110mm_census_count++]=(uint16_t)id;
 return 1;
}
static void plj110mm_census(unsigned id,unsigned mask,unsigned len){
 if(!plj110mm_ind_enabled()||!plj110mm_census_unseen(id))return;
 printf("PLJ110 SMS IND: census unhandled id 0x%04x mask 0x%02x len %u; evidence only\n",id,mask,len);
}
/* Exact padded TLVs, unique normalized tags. Enforce this again at the
 * transport boundary, not merely in the QMI adapter. */
static int plj110mm_find(const uint8_t *p,unsigned n,unsigned wanted,const uint8_t **out,unsigned *len){
 unsigned at=16;*out=NULL;*len=0;
 while(at<n){
  if(n-at<4)return 0;
  unsigned tag=plj110mi_u16(p+at)&0x7fff,k=plj110mi_u16(p+at+2),size=k?((k+11)&~7u):16;
  if(size>n-at)return 0;
  for(unsigned prev=16;prev<at;){
   if((plj110mi_u16(p+prev)&0x7fff)==tag)return 0;
   unsigned old=plj110mi_u16(p+prev+2);prev+=old?((old+11)&~7u):16;
  }
  if(tag==(wanted&0x7fff)){*out=p+at+4;*len=k;}
  at+=size;
 }
 return at==n;
}
static int plj110mm_one(const uint8_t *p,unsigned n,unsigned tag,unsigned value){
 const uint8_t *v;unsigned k;
 return plj110mm_find(p,n,tag,&v,&k)&&v&&k==1&&v[0]==value;
}
static int plj110mm_request(const uint8_t *p,unsigned n,unsigned id){
 const uint8_t *v;unsigned k;
 if(id==0x30b){
  return p[8]==0xff&&n==24&&plj110mm_find(p,n,0x100,&v,&k)&&v&&k==2&&
    (plj110mi_u16(v)==0x8601||plj110mi_u16(v)==0x8603);
 }
 if(p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))return 0;
 /* MD 91368e1c: header-only CPMS query; no storage selection or mutation. */
 if(id==0x60b)return n==16;
 if(id==0xa04)return n==24&&plj110mm_one(p,n,0x100,0);
 if(id==0x601){
  /* Real SMS host-ready settings, the factory 0x108 config tag that
   * follows it, or a read-only SMSC query. No SMS/NV writes. */
  return (n==40&&plj110mm_one(p,n,0x100,0)&&plj110mm_one(p,n,0x105,1)&&plj110mm_one(p,n,0x106,2))||
   (n==24&&plj110mm_one(p,n,0x102,1))||
   (n==24&&plj110mm_one(p,n,0x108,1));
 }
 if(id==0x607){
  /* MD 913677c6 + 91408c60/9140702a/91407060. GSM storage:
   * flag0..4 enumerate, flag5 reads a NONZERO native index; 103=1 preserves
   * tags (CMGL/CMGR ...,1). Only indexed CMGR may use 103=0 to mark MT read.
   * Explicit SIM/ME storage, no current-store guess or whole-store mutation. */
  if(!plj110mm_one(p,n,0x100,3)||
   !plj110mm_find(p,n,0x104,&v,&k)||!v||k!=1||v[0]>1||
   !plj110mm_find(p,n,0x101,&v,&k)||!v||k!=1||v[0]>5)return 0;
  if(v[0]<5)return n==48&&plj110mm_one(p,n,0x103,1);
  return n==56&&(plj110mm_one(p,n,0x103,1)||plj110mm_one(p,n,0x103,0))&&
   plj110mm_find(p,n,0x102,&v,&k)&&v&&k==2&&plj110mi_u16(v)!=0;
 }
 if(id!=0x605||!plj110mm_one(p,n,0x100,0)||!plj110mm_find(p,n,0x8101,&v,&k)||!v||k<2||k>255)return 0;
 unsigned full=k,smsc=v[0];
 if(smsc>12||smsc+1>=full)return 0;
 unsigned tpdu=full-smsc-1;
 if((v[smsc+1]&3)!=1||!plj110mm_one(p,n,0x102,tpdu))return 0;
 /* Only the three audited GSM send TLVs. No transport/IMS guessing. */
 return n==16+8+((full+11)&~7u)+8;
}
/* Only requests whose usable session depends on this separate inbox.
 * IMSA a04 snapshots and other generic/CALL registrations stay independent.
 * Called after transport framing/validation, including with plj110_mi_lock held. */
static int plj110mm_inbox_request(const uint8_t *p,unsigned n,unsigned id){
 if(id==0x601||id==0x605||id==0x607||id==0x60b)return 1;
 if(id==0x30b)return plj110mm_request(p,n,id);
 return id==0x307&&n==24&&plj110mi_u16(p+16)==0x100&&plj110mi_u16(p+18)==2&&
  (plj110mi_u16(p+20)==0x4601||plj110mi_u16(p+20)==0x4a01);
}
int plj110_md_mipc_message_online(void){
 lck_mtx_lock(&plj110_mi_lock);
 int on=plj110_mi_online&&!plj110_mi_poisoned&&!plj110_mm_poisoned;
 lck_mtx_unlock(&plj110_mi_lock);return on&&plj110_md_at_online();
}
static void plj110mm_rx(const uint8_t *p,unsigned n,unsigned id,unsigned tx){
 if(!plj110mm_id(id)||plj110_mm_poisoned)return;
 unsigned mask=p[8]&((1u<<plj110_md_sim_count())-1);
 if(!mask)return;
 /* Multi-SIM command ACK ownership is ambiguous; never pick the first bit. */
 if((id>>14)==2&&(mask&(mask-1))){plj110_mm_poisoned=1;return;}
 for(unsigned i=0;i<PLJ110_MM_SLOTS;i++){
  struct plj110_mm_slot *s=&plj110_mm_slots[i];
  if(s->state&&(id>>14)==2&&s->id==id&&s->txid==tx&&s->mask==p[8]){
   /* A retransmitted outstanding MD command is not a second SMS. Changed
    * content or retransmission after reply is ambiguous: keep ownership. */
   if(s->state>2||s->len!=n||memcmp(s->frame,p,n))plj110_mm_poisoned=1;
   return;
  }
 }
 for(unsigned i=0;i<PLJ110_MM_SLOTS;i++)if(!plj110_mm_slots[i].state){
  if(plj110_mm_next==0xffffffffu){plj110_mm_poisoned=1;return;}
  struct plj110_mm_slot *s=&plj110_mm_slots[i];bzero(s,sizeof(*s));
  s->token=++plj110_mm_next;s->id=(uint16_t)id;s->txid=(uint16_t)tx;s->mask=p[8];
  s->len=n;memcpy(s->frame,p,n);s->state=1;return;
 }
 plj110_mm_poisoned=1;printf("PLJ110 SMS: inbox overflow; messaging quarantined, WDS unchanged\n");
}
int plj110_md_mipc_message_event(uint8_t *out,uint32_t room,uint32_t *len,uint32_t *token){
 if(!out||!len||!token)return -1;
 *len=*token=0;int rc=0;lck_mtx_lock(&plj110_mi_lock);
 if(plj110_mm_poisoned||plj110_mi_poisoned||!plj110_mi_online)rc=-1;
 else{
  struct plj110_mm_slot *first=NULL;
  for(unsigned i=0;i<PLJ110_MM_SLOTS;i++)if(plj110_mm_slots[i].state==1&&
   (!first||plj110_mm_slots[i].token<first->token))first=&plj110_mm_slots[i];
  if(first){
   if(first->len>room)rc=-1;
   else{*len=first->len;memcpy(out,first->frame,*len);rc=1;
    if((first->id>>14)==2){*token=first->token;first->state=2;}
    else bzero(first,sizeof(*first));
   }
  }
 }
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
int plj110_md_mipc_message_publish(uint32_t token,unsigned sim,
 plj110_md_mipc_message_publish_cb callback,void *context){
 /* AT readiness has its own mutex: read before taking MD, never nest it in
  * the trusted admission callback. Generic/SMS quarantine is checked again
  * under the same mutex RX uses, through the actual host queue mutation. */
 if(!token||sim>=plj110_md_sim_count()||!callback||!plj110_md_at_online())return 0;
 int admitted=0;lck_mtx_lock(&plj110_mi_lock);
 if(plj110_mi_online&&!plj110_mi_poisoned&&!plj110_mm_poisoned){
  unsigned route_bits=(1u<<plj110_md_sim_count())-1;
  for(unsigned i=0;i<PLJ110_MM_SLOTS;i++){
   const struct plj110_mm_slot *s=&plj110_mm_slots[i];
   if(s->token==token&&s->state==2&&(s->id==0x8601||s->id==0x8603)&&
    (s->mask&route_bits)==(1u<<sim)){
    /* Same proven CS envelope as reply. The trusted callback cannot publish
     * non-CS type4 or a malformed status PDU merely by owning a token. */
    if(s->id==0x8601&&!plj110mm_one(s->frame,s->len,0x100,3))break;
    if(s->id==0x8603){
     const uint8_t *v;unsigned k;
     if(!plj110mm_find(s->frame,s->len,0x8100,&v,&k)||!v||k<3||k>255||v[0]>12||v[0]+2u>=k||
      (v[v[0]+1]&3)!=2)break;
    }
    admitted=callback(context)==1;break;
   }
  }
 }
 lck_mtx_unlock(&plj110_mi_lock);return admitted;
}
int plj110_md_mipc_message_reply(uint32_t token,unsigned success,uint8_t cause){
 if(!token||success>1)return -1;
 int rc=-1;lck_mtx_lock(&plj110_mi_lock);
 for(unsigned i=0;i<PLJ110_MM_SLOTS;i++){
  struct plj110_mm_slot *s=&plj110_mm_slots[i];if(!s->state||s->token!=token)continue;
  if(s->state!=2)break;
  /* Only the audited CS GSM variants. Non-CS type4/8105 needs its own adapter;
   * do not allow a caller to success-ACK it with a guessed CS response. */
  if(s->id==0x8601&&!plj110mm_one(s->frame,s->len,0x100,3))break;
  if(s->id==0x8603){
   const uint8_t *v;unsigned k;
   if(!plj110mm_find(s->frame,s->len,0x8100,&v,&k)||!v||k<3||k>255||v[0]>12||v[0]+2u>=k||
    (v[v[0]+1]&3)!=2)break;
  }
  if(plj110_mm_poisoned||plj110_mi_poisoned||!plj110_mi_online){rc=0;break;}
  bzero(s->frame,sizeof(s->frame));uint8_t *p=s->frame;unsigned id=s->id+1;
  p[0]=0x84;p[1]=0x19;p[2]=0x54;p[3]=0x24;p[8]=s->mask;
  p[10]=(uint8_t)id;p[11]=(uint8_t)(id>>8);p[12]=(uint8_t)s->txid;p[13]=(uint8_t)(s->txid>>8);
  p[16]=0;p[17]=1;p[18]=1;p[20]=(uint8_t)!success;s->len=24;
  if(!success){p[24]=1;p[25]=1;p[26]=1;p[28]=cause;s->len=32;}
  p[14]=(uint8_t)(s->len-16);s->state=3;rc=1;break;
 }
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
int plj110_md_mipc_message_reply_take(uint32_t token,int *result){
 if(!token||!result)return -1;
 int rc=-1;lck_mtx_lock(&plj110_mi_lock);
 for(unsigned i=0;i<PLJ110_MM_SLOTS;i++){
  struct plj110_mm_slot *s=&plj110_mm_slots[i];if(!s->state||s->token!=token)continue;
  rc=0;if(s->state==5){*result=s->result;rc=1;
   /* TX failure is not retirement. Deliver that result once but keep the
    * original command id/txid/mask owned; never recycle/retry its ACK. */
   if(s->result)s->state=6;else bzero(s,sizeof(*s));
  }break;
 }
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
static uint32_t plj110mm_tx(uint8_t *out,unsigned *len){
 if(plj110_mm_poisoned)return 0;
 for(unsigned i=0;i<PLJ110_MM_SLOTS;i++)if(plj110_mm_slots[i].state==3){
  struct plj110_mm_slot *s=&plj110_mm_slots[i];s->state=4;*len=s->len;memcpy(out,s->frame,*len);return s->token;
 }
 return 0;
}
static void plj110mm_tx_done(uint32_t token,int rc){
 lck_mtx_lock(&plj110_mi_lock);
 for(unsigned i=0;i<PLJ110_MM_SLOTS;i++)if(plj110_mm_slots[i].state==4&&plj110_mm_slots[i].token==token){
  struct plj110_mm_slot *s=&plj110_mm_slots[i];s->result=rc<0?PLJ110_AT_OFFLINE:PLJ110_AT_OK;
  bzero(s->frame,sizeof(s->frame));s->len=0;s->state=5;break;
 }
 lck_mtx_unlock(&plj110_mi_lock);
}

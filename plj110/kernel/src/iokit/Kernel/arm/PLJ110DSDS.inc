/* Default data subscription, same QMI owner as UIM/WDS; no fake readback.
 * 20H392 QMIDataSubscriptionCommandDriver: 38/18:u8 register, 4e/1:u32
 * target + 10:u32 switch type, 4f/10:u32 current, 50/1:u32 current IND,
 * 4e/1:u8 result IND. Current IND (0x1f1a01048) completes the operation;
 * a successful response alone does NOT. PLJ110 RIL 0x2cb1a0 sends MIPC
 * 020d, mask 1<<slot, no TLVs; 020e TLV0:u32 result=0 is real completion.
 * No native DDS read command has been established. On boot, explicitly
 * SELECT the host policy (plj110_dds_boot_slot=1/2, default 1, 0 disables), then
 * cache only a successful CNF. This is initialization, NOT an MD query.
 * Initialization belongs to the real card-pair/MIPC lifecycle, not to a
 * future DDS client registration. 181 had a READY pair and online MIPC but
 * no DDS38/18 or 4f; waiting for those left current permanently unknown and
 * every WDS start ineligible. Two READY, distinct physical ICCIDs are required. Sent mutation tokens
 * survive client death/timeouts; never retry an operation of unknown outcome.
 */
struct plj110ds_query {
 bool pending,selected,failed;uint8_t req[7];unsigned current,attempts;
 uint64_t deadline,next,generation,epoch;bb_dds_owner owner;
};
struct plj110ds_client { bool subscribed; plj110ds_query query; };
static plj110ds_client plj110ds_clients[CBQ_MAX_CLIENTS];
struct plj110ds_operation {
 bool used,host,reply,timed_out,hold;unsigned slot,target;
 uint8_t req[21];uint64_t generation,epoch,token,deadline;
};
static plj110ds_operation plj110ds_op;
static bool plj110ds_mutating(){return plj110ds_op.used;}
static uint8_t plj110ds_iccid[2][10];
static bool plj110ds_mapped_apps;
static void plj110ds_apps(bool ready){plj110ds_mapped_apps=ready;}
static bool plj110ds_pair,plj110ds_known,plj110ds_boot_attempted;
static unsigned plj110ds_current;
static uint64_t plj110ds_epoch;
static bool plj110ds_live(){return !plj110ds_op.host&&plj110ds_op.slot<CBQ_MAX_CLIENTS&&plj110q_clients[plj110ds_op.slot].generation==plj110ds_op.generation;}
static bool plj110ds_data_ready(unsigned slot){
 return plj110_md_sim_count()!=2||(plj110ds_pair&&plj110ds_mapped_apps&&plj110ds_known&&!plj110ds_op.used&&slot==plj110ds_current);
}
static void plj110ds_cards(const uint8_t *first,const uint8_t *second,bool ready){
 bool pair=ready&&first&&second&&memcmp(first,second,10)!=0;
 if(pair==plj110ds_pair&&(!pair||(!memcmp(plj110ds_iccid[0],first,10)&&!memcmp(plj110ds_iccid[1],second,10))))return;
 plj110ds_epoch++;plj110a_cards_changed();plj110ds_mapped_apps=false;plj110ds_known=false;plj110ds_pair=pair;bzero(plj110ds_iccid,sizeof(plj110ds_iccid));
 if(pair){memcpy(plj110ds_iccid[0],first,10);memcpy(plj110ds_iccid[1],second,10);}
 printf("PLJ110 DDS: real READY card pair %u epoch %llu; current subscription invalidated\n",pair,plj110ds_epoch);
}
static void plj110ds_current_ind(unsigned slot){
 uint8_t req[7]={};plj110q_packet p(req);uint8_t sub[4]={(uint8_t)(plj110ds_current+1),0,0,0};
 p.tlv(1,sub,4);p.send(CBQ_PORT_BASE+slot,PLJ110BB_PORT_BASE+0x2a,true,0x50);
}
static void plj110ds_result(unsigned error){
 if(!plj110ds_op.reply||!plj110ds_live()){plj110ds_op.reply=false;return;}
 plj110q_packet p(plj110ds_op.req,(uint16_t)error);p.send(CBQ_PORT_BASE+plj110ds_op.slot,PLJ110BB_PORT_BASE+0x2a);
 if(!error){plj110q_packet ind(plj110ds_op.req);uint8_t ok=0;ind.tlv(1,&ok,1);ind.send(CBQ_PORT_BASE+plj110ds_op.slot,PLJ110BB_PORT_BASE+0x2a,true,0x4e);}
 plj110ds_op.reply=false;
}
static void plj110ds_del(unsigned slot){
 bzero(&plj110ds_clients[slot],sizeof(plj110ds_clients[slot]));
 if(plj110ds_op.used&&!plj110ds_op.host&&plj110ds_op.slot==slot)plj110ds_op.reply=false;
 // In particular, do not cancel an already queued/sent 020d.
}
// Retain the host transaction, never the radio command. A duplicate
// in flight waits for its original result, not a competing BUSY response.
static unsigned plj110ds_query_begin(unsigned slot,const uint8_t *req){
 plj110ds_query &q=plj110ds_clients[slot].query;
 if(q.pending)return memcmp(q.req,req,7)?PLJ110Q_BUSY:0;
 const uint64_t now=plj110q_ms();
 if(now>UINT64_MAX-180000)return PLJ110Q_NOT_READY;
 if(!bb_dds_capture(slot,PLJ110BB_NODE,PLJ110BB_PORT_BASE+0x2a,q.owner))return PLJ110Q_NOT_READY;
 q.pending=true;q.generation=plj110q_clients[slot].generation;q.deadline=now+180000;
 memcpy(q.req,req,7);return 0;
}
static void plj110ds_query_poll(unsigned slot){
 plj110ds_query &q=plj110ds_clients[slot].query;if(!q.pending)return;
 if(q.generation!=plj110q_clients[slot].generation){bzero(&q,sizeof(q));return;}
 const uint64_t now=plj110q_ms();
 const bool ready=plj110ds_known&&plj110ds_pair&&!plj110ds_op.used;
 // Never retarget a confirmed answer to a different card, epoch or switch.
 // An unknown answer may still wait for the initial real device confirmation.
 if(now>=q.deadline||(q.selected&&(!ready||q.epoch!=plj110ds_epoch||q.current!=plj110ds_current)))q.failed=true;
 if(!q.failed&&!ready)return;
 if(!q.failed&&!q.selected){q.selected=true;q.epoch=plj110ds_epoch;q.current=plj110ds_current;}
 if(now<q.next)return;
 plj110q_packet p(q.req,q.failed?PLJ110Q_NOT_READY:0);
 if(!q.failed){uint8_t sub[4]={(uint8_t)(q.current+1),0,0,0};p.tlv(0x10,sub,4);}
 p.p[5]=(uint8_t)(p.n-7);p.p[6]=(uint8_t)((p.n-7)>>8);
 const bb_dds_receipt receipt=bb_dds_enqueue(slot,PLJ110BB_NODE,PLJ110BB_PORT_BASE+0x2a,q.owner,p.p,p.n,q.deadline);
 // Bounded host-only backoff, 10..640 ms; never extend the original
 // 180s wait for selection. One final NOT_READY attempt at timeout.
 if(receipt!=BB_DDS_RETRY||now>=q.deadline||++q.attempts>=8){bzero(&q,sizeof(q));return;}
 const uint64_t delay=10ull<<(q.attempts-1);
 q.next=delay<q.deadline-now?now+delay:q.deadline;
}
static void plj110ds_request(uint32_t local,uint32_t port,const uint8_t *req,unsigned n){
 unsigned slot=local-CBQ_PORT_BASE,id=plj110q_u16(req+3);plj110ds_client &c=plj110ds_clients[slot];
 unsigned error=0;
 if(plj110_md_sim_count()!=2)error=PLJ110Q_UNSUPPORTED;
 else if(id==0x25){
  plj110q_view flag=plj110q_tlv(req,n,0x11);
  if(n!=11||!flag.p||flag.n!=1||flag.p[0]>1)error=PLJ110Q_ARG;
  else{plj110q_clients[slot].dsd_system=flag.p[0]!=0;plj110q_clients[slot].next=0;}
 }else if(id==0x24){
  if(n!=7)error=PLJ110Q_ARG;
  else if(plj110q_enqueue(local,port,req,n))return;
  else error=PLJ110Q_BUSY;
 }else if(id==0x38){
  plj110q_view flag=plj110q_tlv(req,n,0x18);
  if(!flag.p)error=PLJ110Q_UNSUPPORTED; // e.g. 176: a2 dynamic-RRC registration, NOT DDS18
  else if(n!=11||flag.n!=1||flag.p[0]>1)error=PLJ110Q_ARG;
  else{c.subscribed=flag.p[0]!=0;plj110q_packet p(req);p.send(local,port);
   if(c.subscribed&&plj110ds_known&&plj110ds_pair&&!plj110ds_op.used)plj110ds_current_ind(slot);return;}
 }else if(id==0x4f){
  if(n!=7)error=PLJ110Q_ARG;
  else{error=plj110ds_query_begin(slot,req);if(!error)return;}
 }else if(id==0x4e){
  plj110q_view sub=plj110q_tlv(req,n,1),type=plj110q_tlv(req,n,0x10);
  if(n!=21||!sub.p||sub.n!=4||!type.p||type.n!=4||plj110q_u32(sub.p)<1||plj110q_u32(sub.p)>2||plj110q_u32(type.p)>1)error=PLJ110Q_ARG;
  else if(plj110ds_op.used)error=PLJ110Q_BUSY;
 else if(!plj110ds_pair||!plj110ds_mapped_apps||!plj110w_session_ready||!plj110_md_mipc_online())error=PLJ110Q_NOT_READY;
  else{
   bzero(&plj110ds_op,sizeof(plj110ds_op));plj110ds_op.used=plj110ds_op.reply=true;plj110ds_op.slot=slot;
   plj110ds_op.target=plj110q_u32(sub.p)-1;plj110ds_op.generation=plj110q_clients[slot].generation;plj110ds_op.epoch=plj110ds_epoch;
   plj110ds_op.deadline=plj110q_ms()+60000;memcpy(plj110ds_op.req,req,n);
   printf("PLJ110 DDS: switch request SIM%u -> SIM%u type %u; drain owned WDS before 020d\n",plj110ds_known?plj110ds_current+1:0,plj110ds_op.target+1,plj110q_u32(type.p));return;
  }
 }else error=PLJ110Q_UNSUPPORTED;
 if(error){plj110q_reject(local,port,req,n,(uint16_t)error);return;}
 plj110q_packet p(req);p.send(local,port);
}
static bool plj110ds_drain(){
 if(plj110a_busy())return false; // wait for actual attach completion; never cancel/replay it
 bool empty=true;
 for(unsigned i=0;i<CBP_INTERFACES;i++){
  plj110w_bearer &b=plj110w_bearers[i];if(!b.used)continue;empty=false;
  // Reuse WDS's actual ACT/DEACT ownership and late-CNF cleanup. Never
  // send a default-SIM mutation while a previous call is still owned.
  b.abandoned=true;plj110w_disconnect(b,i+1);plj110w_error(b,PLJ110Q_NOT_READY);
 }
 // AP final TX accounting is an additional prerequisite only, not a proof
 // that the MD user slot was released or RX/channel reuse is ordered.
 return empty&&!plj110w_accounting_pending();
}
static void plj110ds_expire(uint64_t now){
 if(!plj110ds_op.used||plj110ds_op.timed_out||now<plj110ds_op.deadline)return;
 // Retire the original host reply before take or submission. A late valid
 // 020e may still record actual current DDS, but never revive this reply.
 plj110ds_op.timed_out=true;plj110ds_result(PLJ110Q_NOT_READY);
 if(!plj110ds_op.token&&!plj110ds_op.hold)bzero(&plj110ds_op,sizeof(plj110ds_op));
 else printf("PLJ110 DDS: timeout; retain mutation owner, no repeated 020d\n");
}
static void plj110ds_poll(){
 uint64_t now=plj110q_ms();bool online=plj110_md_mipc_online();
 if(!online)plj110ds_known=false;
 if(!plj110ds_op.used&&!plj110ds_boot_attempted&&plj110ds_pair&&plj110w_session_ready&&online){
  int initial=1;PE_parse_boot_argn("plj110_dds_boot_slot",&initial,sizeof(initial));plj110ds_boot_attempted=true;
  if(initial==1||initial==2){
   bzero(&plj110ds_op,sizeof(plj110ds_op));plj110ds_op.used=plj110ds_op.host=true;plj110ds_op.target=(unsigned)initial-1;
   plj110ds_op.epoch=plj110ds_epoch;plj110ds_op.deadline=now+60000;
   printf("PLJ110 DDS: boot policy explicitly selects SIM%d via MD 020d (not native readback)\n",initial);
  }else printf("PLJ110 DDS: boot selection disabled; current unknown until an explicit switch succeeds\n");
 }
 plj110ds_expire(plj110q_ms()); // ready1 first observed after deadline is still late
 if(plj110ds_op.used){
  if(plj110ds_op.token){
   static uint8_t response[PLJ110_MIPC_FRAME_MAX];unsigned n=0,result=2; // owner only; inlined into plj110q_poll
   plj110ds_expire(plj110q_ms()); // latch before consuming the original token
   int done=plj110_md_mipc_take(plj110ds_op.token,response,sizeof(response),&n);
   if(done==1){
    bool wire=plj110w_wire(response,n)&&plj110q_u16(response+10)==0x20e&&plj110w_word(response,n,0,result);
    bzero(response,sizeof(response));
    if(!wire){plj110ds_known=false;plj110ds_op.hold=true;plj110ds_result(PLJ110Q_INTERNAL);
     printf("PLJ110 DDS: malformed 020e; outcome unknown, no retry until boot\n");}
    else{
     bool same=plj110ds_pair&&plj110ds_op.epoch==plj110ds_epoch&&online;
     if(result==0&&same){
      plj110ds_current=plj110ds_op.target;plj110ds_known=true;plj110ds_result(0);
      for(unsigned i=0;i<CBQ_MAX_CLIENTS;i++)if(plj110ds_clients[i].subscribed||(plj110ds_live()&&i==plj110ds_op.slot))plj110ds_current_ind(i);
     }else plj110ds_result(result==0?PLJ110Q_NOT_READY:PLJ110Q_INTERNAL);
     printf("PLJ110 DDS: 020e result %u target SIM%u same-card-epoch %u current-known %u late %u\n",result,plj110ds_op.target+1,same,plj110ds_known,plj110ds_op.timed_out);
     bzero(&plj110ds_op,sizeof(plj110ds_op));
    }
   }
  }else if(!plj110ds_op.hold){
   if(!plj110ds_pair||plj110ds_epoch!=plj110ds_op.epoch||!online||(!plj110ds_op.host&&!plj110ds_live())){
    plj110ds_result(PLJ110Q_NOT_READY);bzero(&plj110ds_op,sizeof(plj110ds_op));
   }else if(plj110ds_drain()){
    plj110ds_expire(plj110q_ms()); // AP drain cannot extend an already expired wait
    if(plj110ds_op.used&&!plj110ds_op.timed_out){
     plj110w_frame f(0x20d,1u<<plj110ds_op.target);plj110ds_op.token=f.submit();
     if(plj110ds_op.token){plj110ds_op.deadline=plj110q_ms()+60000;plj110ds_known=false;plj110ds_boot_attempted=true;
      printf("PLJ110 DDS: 020d queued mask %u; await transaction-matched 020e\n",1u<<plj110ds_op.target);}
    }
   }
  }
 }
 for(unsigned i=0;i<CBQ_MAX_CLIENTS;i++)plj110ds_query_poll(i);
}

/* 20H392 1f19febb8 builds UIM6e: 10 primary/11 secondary, each independently
 * optional, u8 physical slot. A zero HardwareSimSlot omits that TLV; omission
 * alone is not proof of a supported dynamic map. 182 sends 11-byte requests six times, while
 * the old mandatory-two-TLV parser returned ARG every time. The native
 * 1f1a01938 callback passes that failure into configureSubscription.
 * Current UIM CardStatus already maps primary USIM -> slot1, secondary USIM
 * -> slot2 from real EF_DIR. The evaluator's +1f8 dynamic mode instead asks
 * for primary->slot2 in 183; CCGATE state5 selects its fixed-slot branch.
 * Accept only supplied entries of the verified existing map;
 * no APDU, physical switching, arbitrary remap or fake provisioning success. */
static void plj110ds_map(uint32_t local,uint32_t port,const uint8_t *req,unsigned n){
 plj110q_view primary=plj110q_tlv(req,n,0x10),secondary=plj110q_tlv(req,n,0x11);
 unsigned error=0;
 if((!primary.p&&!secondary.p)||(primary.p&&primary.n!=1)||(secondary.p&&secondary.n!=1)||
    n!=7u+(primary.p?4u:0u)+(secondary.p?4u:0u))error=PLJ110Q_ARG;
 else if((primary.p&&primary.p[0]!=1)||(secondary.p&&secondary.p[0]!=2))error=PLJ110Q_UNSUPPORTED;
 else if(plj110_md_sim_count()!=2||!plj110ds_pair||!plj110ds_mapped_apps)error=PLJ110Q_NOT_READY;
 plj110q_packet p(req,(uint16_t)error);p.send(local,port);
 printf("PLJ110 DDS: UIM6e bytes %u primary %d secondary %d pair %u apps %u existing-map result %u (omitted=-1, no SIM mutation)\n",
  n,primary.p&&primary.n==1?(int)primary.p[0]:-1,secondary.p&&secondary.n==1?(int)secondary.p[0]:-1,
  plj110ds_pair,plj110ds_mapped_apps,error);
}

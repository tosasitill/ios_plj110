/* Unmodified iOS 20H392 QMISMSCommandDriver -> native MTK MIPC.
 * Apple wire contracts, checked in the actual driver: WMS47 indication
 * registration (13=service-ready), 4c BindSubscription (01/u8, 0/1),
 * 5c ready response (11/u8: 1=3GPP, NOT 2; parked up to 10 s while
 * init is still in progress, see plj110m_ready_query), 5d ready IND
 * (01/10/11/u8, re-sent every 15 s while ready),
 * RawSend20/SendAck37, ListMessages31/RawRead22/ModifyTag23 (MT read only).
 * Standard WMS transfer-route TLVs are byte encoded. RawRead preserves tags;
 * ModifyTag pre-reads, marks one MT message read, then verifies by readback.
 * List31: storage01, RequestedTag10, Message_Mode11 (not tag11/tag12).
 * MTK: GSM send605/606, SMS host-ready601/602, CMD8601/8603 with
 * ORIGINAL txid ACK8602/8604. Independent from the PDP/DPMAIF state.
 * IMSA exposes only proven registration a04/a05 and 4a01 snapshots.
 * No guessed IMS service capabilities/configuration or CS fallback for an
 * IMS-only send. SIP, non-CS type4/8105 and VoLTE are NOT implemented here.
 * MD maps type4 to C2K; the RIL event consumer is not yet reconciled.
 */
#include "../../../bsd/dev/plj110_sms_storage.h"
constexpr unsigned PLJ110M_JOBS=32, PLJ110M_INCOMING=16;
enum { PLJ110M_SEND=1, PLJ110M_ACK, PLJ110M_REG, PLJ110M_SMSC, PLJ110M_LIST, PLJ110M_READ, PLJ110M_TAG, PLJ110M_DIAG };
struct plj110m_client {
 bool events,mwi_events,ready_ind,ims_ind,routes,status_reports;
 uint8_t route[6],route_mask; uint64_t reg_next;
};
static plj110m_client plj110m_clients[CBQ_MAX_CLIENTS];
struct plj110m_job {
 unsigned op,slot,sim,len; uint64_t generation,token,deadline;
 bool answered,background,hold,follow; uint8_t req[PLJ110Q_REQ];
 unsigned step,stored_len; uint64_t store_order,reg_epoch; uint8_t stored_pdu[200];
 bool ack_done,ack_reply_pending;uint16_t ack_error;uint64_t bridge_generation;
 bool receipt_pending; unsigned receipt_len; uint8_t receipt[1536];
};
static plj110m_job plj110m_jobs[PLJ110M_JOBS];
static uint64_t plj110m_store_order;
static bool plj110m_storage(unsigned op){return op==PLJ110M_LIST||op==PLJ110M_READ||op==PLJ110M_TAG;}
static bool plj110m_has_receipt(unsigned op){return op==PLJ110M_SEND||plj110m_storage(op);}
/* A pending RawSend may have already sent 0605. Retransmissions, including
 * malformed reuse of the same transaction, cannot send again or race its
 * terminal result with BUSY/ARG. New transactions still validate normally. */
static bool plj110m_send_repeated_wire(uint32_t local,uint32_t node,uint32_t port,const uint8_t *req,unsigned len){
 const unsigned slot=local-CBQ_PORT_BASE;
 if(node!=PLJ110BB_NODE||local<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||port!=PLJ110BB_PORT_BASE+5||
  !req||len<7||req[0]!=0||plj110q_u16(req+3)!=0x20)return false;
 for(const plj110m_job &j:plj110m_jobs)if(j.op==PLJ110M_SEND&&j.slot==slot&&
  j.generation==plj110q_clients[slot].generation&&plj110q_u16(j.req+1)==plj110q_u16(req+1))return true;
 return false;
}
/* An active WMS storage transaction owns its QMI transaction number until
 * the native work is retired. A repeated or changed request cannot enqueue
 * another 0607 or produce a competing terminal response. */
static bool plj110m_storage_repeated(unsigned slot,uint64_t generation,const uint8_t *req,unsigned len){
 if(!req||len<7)return false;
 for(const plj110m_job &j:plj110m_jobs)if(plj110m_storage(j.op)&&j.slot==slot&&
  j.generation==generation&&plj110q_u16(j.req+1)==plj110q_u16(req+1)){
  if(j.len!=len||memcmp(j.req,req,len))
   printf("PLJ110 SMS: storage txn %u changed reuse rejected; original owner retained\n",plj110q_u16(req+1));
  return true;
 }
 return false;
}
/* Check an existing owner before generic TLV rejection, as for WMS37.
 * A malformed retransmission must not race the original terminal result. */
static bool plj110m_storage_repeated_wire(uint32_t local,uint32_t node,uint32_t port,const uint8_t *req,unsigned len){
 unsigned slot=local-CBQ_PORT_BASE;
 if(node!=PLJ110BB_NODE||local<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||port!=PLJ110BB_PORT_BASE+5||
  !req||len<7||req[0]!=0)return false;
 unsigned id=plj110q_u16(req+3);
 if(id!=0x31&&id!=0x22&&id!=0x23)return false;
 return plj110m_storage_repeated(slot,plj110q_clients[slot].generation,req,len);
}
struct plj110m_incoming {
 uint32_t token; unsigned sim,len,slot; uint64_t generation,next_delivery;
 bool delivered,replying,held,ind; uint64_t ack_wait; uint8_t pdu[255];
};
static plj110m_incoming plj110m_incoming_sms[PLJ110M_INCOMING];
enum { PLJ110M_CFG_IND=0, PLJ110M_READY_QUERY, PLJ110M_WAIT_READY, PLJ110M_HOST_READY, PLJ110M_FACTORY_CFG, PLJ110M_INIT_DONE };
struct plj110m_sim {
 bool wanted,ready,reg_valid,md_known,md_ready,init_hold,init_timed_out;
 unsigned reg,init,diag_stage,ims_stage; uint64_t sampled,init_token,init_deadline,ready_epoch,init_epoch;
 uint64_t reg_epoch,ims_epoch,ims_token,ims_deadline,ims_admit_deadline; bool ims_hold;
 unsigned fx_stage; uint64_t fx_token,fx_deadline; bool fx_hold,fx_pre,fx_cfg,fx_dds,fx_data;
 bool fx_act_open,fx_barrier_noted;
 uint64_t fx_local_since; bool fx_local_noted;
 uint64_t fx_act_next,fx_wait_since; unsigned fx_act_tries; bool fx_wait_noted,fx_camp_noted,fx_wait_over;
 bool mem_sent,mem_hold; uint64_t mem_token,mem_deadline;
 unsigned ind_stage; uint64_t ind_token,ind_deadline; bool ind_hold;
 uint64_t ready_ind_next;
};
static plj110m_sim plj110m_sims[2];
static unsigned plj110m_init_stage;
static uint64_t plj110m_init_token,plj110m_init_deadline;
static bool plj110m_init_hold;
static bool plj110m_live(unsigned slot,uint64_t generation){
 return slot<CBQ_MAX_CLIENTS&&plj110q_clients[slot].generation==generation;
}
static bool plj110m_ack_repeated(uint32_t local,uint32_t node,uint32_t port,const uint8_t *req,unsigned len){
 const unsigned slot=local-CBQ_PORT_BASE;
 if(node!=PLJ110BB_NODE||local<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||port!=PLJ110BB_PORT_BASE+5||
  !req||len<7||req[0]!=0||plj110q_u16(req+3)!=0x37)return false;
 // A submitted ACK owns this QMI transaction until its physical result
 // and actual host response admission retire it. Even a malformed reuse
 // must not get a second BAD/ARG before the original terminal response.
 for(const plj110m_job &j:plj110m_jobs)if(j.op==PLJ110M_ACK&&j.slot==slot&&
  j.generation==plj110q_clients[slot].generation&&plj110q_u16(j.req+1)==plj110q_u16(req+1)){
  if(j.len!=len||memcmp(j.req,req,len))
   printf("PLJ110 SMS: SIM%u WMS37 txn %u changed reuse rejected; original ACK owner/result retained\n",j.sim+1,plj110q_u16(req+1));
  return true; // same-size comparison is bounded by the original validated request
 }
 return false;
}
static void plj110m_number(plj110q_packet &p,uint8_t tag,uint32_t value,unsigned bytes=4){
 uint8_t v[4]={(uint8_t)value,(uint8_t)(value>>8),(uint8_t)(value>>16),(uint8_t)(value>>24)};
 p.tlv(tag,v,bytes);
}
static void plj110m_reply(unsigned slot,unsigned service,const uint8_t *req,uint16_t err){
 plj110q_packet p(req,err);p.send(CBQ_PORT_BASE+slot,PLJ110BB_PORT_BASE+service);
}
static unsigned plj110m_service(const plj110m_job &j){return j.op==PLJ110M_REG?0x21:5;}
static bool plj110m_ack_response(const plj110m_job &j){
 plj110q_packet p(j.req,j.ack_error);p.p[5]=(uint8_t)(p.n-7);p.p[6]=(uint8_t)((p.n-7)>>8);
 const uint32_t room=CBQ_HDR+p.n;
 uint8_t *owned=p.good?static_cast<uint8_t *>(IOMallocData(room)):nullptr;
 bool admitted=owned&&bb_plj110_sms_ack_result(CBQ_PORT_BASE+j.slot,PLJ110BB_NODE,j.bridge_generation,
  p.p,p.n,owned,room);
 if(!admitted&&owned){bzero(owned,room);IOFreeData(owned,room);}
 bzero(p.p,sizeof(p.p));return admitted;
}
/* A foreground IMSA20 / WMS34 owns its transaction through real host
 * admission. Never replay the MIPC read on a duplicate (even malformed);
 * unsolicited IMS refreshes have no host transaction to consume. */
static bool plj110m_read_repeated_wire(uint32_t local,uint32_t node,uint32_t port,const uint8_t *req,unsigned len){
 const unsigned slot=local-CBQ_PORT_BASE;
 if(node!=PLJ110BB_NODE||local<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||!req||len<7||req[0])return false;
 const unsigned id=plj110q_u16(req+3);
 if(!((port==PLJ110BB_PORT_BASE+5&&id==0x34)||(port==PLJ110BB_PORT_BASE+0x21&&id==0x20)))return false;
 for(const plj110m_job &j:plj110m_jobs)if(j.op==(id==0x34?PLJ110M_SMSC:PLJ110M_REG)&&!j.background&&
  j.slot==slot&&plj110m_live(slot,j.generation)&&plj110q_u16(j.req+1)==plj110q_u16(req+1))return true;
 return false;
}
static void plj110m_read_save(plj110m_job &j,plj110q_packet &p){
 j.answered=true;
 if(j.background||!plj110m_live(j.slot,j.generation)||!p.good)return;
 p.p[5]=(uint8_t)(p.n-7);p.p[6]=(uint8_t)((p.n-7)>>8);
 bzero(j.receipt,sizeof(j.receipt));memcpy(j.receipt,p.p,p.n);
 j.receipt_len=p.n;j.receipt_pending=true;
}
/* No native token after this point. A snapshot can become stale under
 * backpressure. Downgrade it once, erasing the old value; an error must
 * never be promoted to success by a reconnect or a newer observation. */
static bool plj110m_read_fresh(const plj110m_job &j){
 const plj110m_sim &s=plj110m_sims[j.sim];
 return plj110q_clients[j.slot].sim_slot==j.sim&&plj110w_control_ready&&
  (j.op==PLJ110M_SMSC?(s.ready&&j.reg_epoch==s.ready_epoch&&plj110_md_mipc_message_online()):
                  (s.reg_valid&&j.reg_epoch==s.reg_epoch&&plj110_md_mipc_online()))&&plj110q_ms()<j.deadline;
}
static void plj110m_read_retry(plj110m_job &j){
 if(!j.receipt_pending||!plj110m_live(j.slot,j.generation)){bzero(&j,sizeof(j));return;}
 const unsigned local=CBQ_PORT_BASE+j.slot,service=plj110m_service(j);
 const uint64_t current=bb_plj110_read_identity(local,PLJ110BB_NODE,service);
 if(current&&current!=j.bridge_generation){bzero(&j,sizeof(j));return;}
 if(!plj110q_u16(j.receipt+10)&&!plj110m_read_fresh(j)){
  plj110q_packet p(j.req,PLJ110Q_NOT_READY);plj110m_read_save(j,p);bzero(p.p,sizeof(p.p));
 }
 if(!current)return;
 const unsigned room=CBQ_HDR+j.receipt_len;
 uint8_t *owned=static_cast<uint8_t *>(IOMallocData(room));
 if(!owned)return;
 /* Allocation can block. Never admit an expired success or transfer a
  * buffer sized for the old success as a shorter terminal error. */
 if(!plj110q_u16(j.receipt+10)&&!plj110m_read_fresh(j)){
  bzero(owned,room);IOFreeData(owned,room);
  plj110q_packet p(j.req,PLJ110Q_NOT_READY);plj110m_read_save(j,p);bzero(p.p,sizeof(p.p));return;
 }
 if(bb_plj110_read_result(local,PLJ110BB_NODE,service,j.bridge_generation,j.receipt,j.receipt_len,owned,room,j.deadline))
  bzero(&j,sizeof(j));
 else{bzero(owned,room);IOFreeData(owned,room);}
}
/* First terminal SDU is immutable until admitted or original client loss. */
static void plj110m_receipt_retry(plj110m_job &j){
 if(!j.receipt_pending)return;
 bool retired=!plj110m_live(j.slot,j.generation);
 if(!retired){
  const unsigned room=CBQ_HDR+j.receipt_len;
  uint8_t *owned=static_cast<uint8_t *>(IOMallocData(room));
  const unsigned port=CBQ_PORT_BASE+j.slot;
  const bool admitted=owned&&bb_plj110_sms_terminal_result(port,PLJ110BB_NODE,j.bridge_generation,
    j.receipt,j.receipt_len,owned,room);
  if(!admitted&&owned){bzero(owned,room);IOFreeData(owned,room);}
  if(admitted){
   if(j.op==PLJ110M_SEND)
    printf("PLJ110 SMS: SIM%u RawSend txn %u terminal host queue receipt; not delivery\n",j.sim+1,plj110q_u16(j.req+1));
   retired=true;
  }
  else{
   // Allocation changed before a local DEL was observed. A new positive
   // identity is decisive; zero can also mean temporarily unavailable.
   const uint64_t current=bb_plj110_sms_ack_identity(port,PLJ110BB_NODE);
   retired=current&&current!=j.bridge_generation;
  }
 }
 if(retired){j.receipt_pending=false;bzero(j.receipt,sizeof(j.receipt));j.receipt_len=0;}
}
static void plj110m_terminal(plj110m_job &j,plj110q_packet &p){
 if(j.answered)return;
 j.answered=true;
 if(!plj110m_live(j.slot,j.generation)||!p.good)return;
 p.p[5]=(uint8_t)(p.n-7);p.p[6]=(uint8_t)((p.n-7)>>8);
 memcpy(j.receipt,p.p,p.n);j.receipt_len=p.n;j.receipt_pending=true;
 plj110m_receipt_retry(j);
}
static void plj110m_error(plj110m_job &j,uint16_t err){
 if(j.op==PLJ110M_DIAG){
  j.answered=true;if(j.sim<2)plj110m_sims[j.sim].diag_stage=2;return;
 }
 if(j.op==PLJ110M_REG||j.op==PLJ110M_SMSC){
  if(!j.answered){plj110q_packet p(j.req,err);plj110m_read_save(j,p);bzero(p.p,sizeof(p.p));}
  return;
 }
 if(plj110m_has_receipt(j.op)){
  plj110q_packet p(j.req,err);plj110m_terminal(j,p);bzero(p.p,sizeof(p.p));return;
 }
 if(j.op==PLJ110M_ACK){
  if(j.answered)return;
  if(!plj110m_live(j.slot,j.generation)){j.answered=true;return;}
  // First terminal result wins, including a timeout while physical TX is
  // still pending. A queue retry cannot convert it to a late success.
  if(!j.ack_reply_pending){j.ack_reply_pending=true;j.ack_error=err;}
  if(plj110m_ack_response(j)){
   j.answered=true;j.ack_reply_pending=false;
   printf("PLJ110 SMS: SIM%u command token %u WMS37 txn %u result %u host queue receipt; not durable storage proof\n",
    j.sim+1,(unsigned)j.token,plj110q_u16(j.req+1),j.ack_error);
  }
  return;
 }
 if(!j.answered&&!j.background&&plj110m_live(j.slot,j.generation))plj110m_reply(j.slot,plj110m_service(j),j.req,err);
 j.answered=true;
}
/* WMS 0x5c GetReadyStatus: CommCenter asks once early, before the real
 * host-ready CNF, and latches the 0 for the boot (bb:false in all three
 * 2026-12-17 boots) even though the 0x5d IND later reports ready. While
 * this SIM's init is still in progress the query is therefore parked per
 * client slot and answered 0x11=1 as soon as ready+online holds, or 0 at
 * a 10 s deadline -- never a synthesized ready. Init held/done without
 * ready answers 0 at once, as before. plj110m_del cancels the park. */
struct plj110m_ready_park {bool used;unsigned sim;uint64_t generation,deadline;uint8_t req[7];};
static plj110m_ready_park plj110m_ready_parks[CBQ_MAX_CLIENTS];
static bool plj110m_ready_online(unsigned sim){
 return plj110m_sims[sim].ready&&plj110w_control_ready&&plj110_md_mipc_message_online();
}
static bool plj110m_init_in_progress(unsigned sim){
 const plj110m_sim &s=plj110m_sims[sim];
 return !s.ready&&!s.init_hold&&!plj110m_init_hold&&s.init!=PLJ110M_INIT_DONE;
}
/* 0 keep waiting, 1 answer ready, 2 answer not-ready at the deadline. */
static int plj110m_ready_park_decide(uint64_t now,uint64_t deadline,bool ready_online){
 return ready_online?1:now>=deadline?2:0;
}
static void plj110m_ready_answer(unsigned slot,const uint8_t *req,unsigned sim,unsigned v,const char *how){
 plj110q_packet p(req);plj110m_number(p,0x11,v,1);
 static unsigned logged;
 if(logged<16){logged++;printf("PLJ110 SMS: SIM%u WMS5c ready query -> %u (%s)\n",sim+1,v,how);}
 p.send(CBQ_PORT_BASE+slot,PLJ110BB_PORT_BASE+5);
}
static void plj110m_ready_park_flush(unsigned slot){
 plj110m_ready_park &k=plj110m_ready_parks[slot];if(!k.used)return;
 if(!plj110m_live(slot,k.generation)||plj110q_clients[slot].sim_slot!=k.sim){k.used=false;return;}
 int decide=plj110m_ready_park_decide(plj110q_ms(),k.deadline,plj110m_ready_online(k.sim));
 if(!decide)return;
 uint8_t req[7];memcpy(req,k.req,7);unsigned sim=k.sim;k.used=false;
 plj110m_ready_answer(slot,req,sim,decide==1?1:0,
  decide==1?"parked until ready+online":"parked deadline, still not ready");
}
static void plj110m_ready_query(unsigned slot,unsigned sim,const uint8_t *req){
 plj110m_ready_park_flush(slot);
 plj110m_ready_park &k=plj110m_ready_parks[slot];
 if(k.used){
  if(plj110q_u16(k.req+1)==plj110q_u16(req+1))return; /* retransmit owns the park */
  uint8_t old[7];memcpy(old,k.req,7);unsigned osim=k.sim;k.used=false;
  plj110m_ready_answer(slot,old,osim,0,"superseded by a newer query");
 }
 if(plj110m_ready_online(sim)){plj110m_ready_answer(slot,req,sim,1,"ready+online");return;}
 if(plj110m_init_in_progress(sim)){
  k.used=true;k.sim=sim;k.generation=plj110q_clients[slot].generation;
  k.deadline=plj110q_ms()+10000;memcpy(k.req,req,7);
  static unsigned parked;
  if(parked<16){parked++;printf("PLJ110 SMS: SIM%u WMS5c query before ready, response parked up to 10 s\n",sim+1);}
  return;
 }
 plj110m_ready_answer(slot,req,sim,0,"not ready, init not in progress");
}
static void plj110m_ready_ind(unsigned sim){
 uint8_t req[7]={};unsigned v=plj110m_sims[sim].ready?1:0;
 /* Re-arm the 15 s ready-period resend (plj110m_ready_poll); a not-ready
  * IND stops it. CommCenter may miss or ignore the single transition
  * IND, so the current real state is repeated while it holds. */
 plj110m_sims[sim].ready_ind_next=v?plj110q_ms()+15000:0;
 for(unsigned i=0;i<CBQ_MAX_CLIENTS;i++)if(plj110m_clients[i].ready_ind&&plj110q_clients[i].sim_slot==sim){
  /* 24A446: the 0x5d IND reaches QMUX but CommCenter never leaves
   * SMSServiceState::kNotReady (bb:false in all three 2026-12-17 boots),
   * while its 0x5c query reads TLV 0x11. Carry the same WMSReadyStatus
   * value (1=k3GPP) under 0x01, 0x10 and 0x11; QMI parsers ignore
   * unknown TLVs. */
  plj110q_packet p(req);
  plj110m_number(p,0x01,v,1);plj110m_number(p,0x10,v,1);plj110m_number(p,0x11,v,1);
  p.send(CBQ_PORT_BASE+i,PLJ110BB_PORT_BASE+5,true,0x5d);
 }
}
static void plj110m_ready_poll(){
 for(unsigned slot=0;slot<CBQ_MAX_CLIENTS;slot++)plj110m_ready_park_flush(slot);
 uint64_t now=plj110q_ms();
 for(unsigned sim=0;sim<plj110_md_sim_count()&&sim<2;sim++){
  plj110m_sim &s=plj110m_sims[sim];
  if(s.ready&&s.ready_ind_next&&now>=s.ready_ind_next&&
   plj110w_control_ready&&plj110_md_mipc_message_online())plj110m_ready_ind(sim);
 }
}
static void plj110m_md_ready(unsigned sim,bool ready){
 plj110m_sim &s=plj110m_sims[sim];
 if(!s.md_known||s.md_ready!=ready){
  s.ready_epoch++;s.md_known=true;s.md_ready=ready;
  printf("PLJ110 SMS: SIM%u modem SMS readiness %u; not host-ready yet\n",sim+1,ready?1:0);
 }
 if(!ready){
  if(s.ready){s.ready=false;plj110m_ready_ind(sim);}
  /* Do not re-use a configured session across a modem/SIM readiness loss.
   * In-flight send/ACK tokens still own their late results. */
  if(s.init>=PLJ110M_HOST_READY)s.init_hold=true;
 }
}
static void plj110m_ims_ind(unsigned slot,unsigned sim,unsigned reg){
 uint8_t req[7]={};
 plj110q_packet p(req);plj110m_number(p,0x11,reg);
 p.send(CBQ_PORT_BASE+slot,PLJ110BB_PORT_BASE+0x21,true,0x23);
}
static void plj110m_reg(unsigned sim,unsigned reg){
 if(sim>=plj110_md_sim_count()||reg>2)return;
 plj110m_sim &s=plj110m_sims[sim];bool changed=!s.reg_valid||s.reg!=reg;
 s.reg_valid=true;s.reg=reg;s.sampled=plj110q_ms();
 if(!changed)return;
 for(unsigned i=0;i<CBQ_MAX_CLIENTS;i++)if(plj110m_clients[i].ims_ind&&plj110q_clients[i].sim_slot==sim){
  plj110m_ims_ind(i,sim,reg);
 }
 printf("PLJ110 IMS: SIM%u real registration snapshot %u; service capabilities unknown\n",sim+1,reg);
}
/* A new AIMS client can subscribe after the boot snapshot. Replay only a
 * state that came from a real MIPC read; unknown state stays unknown. */
static void plj110m_ims_subscribe(unsigned slot,unsigned sim,bool reg){
 plj110m_client &c=plj110m_clients[slot];bool was=c.ims_ind;
 c.ims_ind=reg;c.reg_next=0;
 if(reg&&!was&&sim<plj110_md_sim_count()&&plj110m_sims[sim].reg_valid)
  plj110m_ims_ind(slot,sim,plj110m_sims[sim].reg);
}
static plj110m_job *plj110m_new(unsigned op,unsigned slot,unsigned sim,const uint8_t *req,unsigned len,bool background=false){
 for(plj110m_job &j:plj110m_jobs)if(!j.op){
  bzero(&j,sizeof(j));j.op=op;j.slot=slot;j.sim=sim;j.len=len;j.background=background;
  j.generation=plj110q_clients[slot].generation;memcpy(j.req,req,len);j.deadline=plj110q_ms()+60000;
  if((op==PLJ110M_REG||op==PLJ110M_SMSC)&&!background){
   j.bridge_generation=bb_plj110_read_identity(CBQ_PORT_BASE+slot,PLJ110BB_NODE,plj110m_service(j));
   if(!j.bridge_generation){bzero(&j,sizeof(j));return nullptr;}
  }
  if(op==PLJ110M_ACK||plj110m_has_receipt(op))j.bridge_generation=bb_plj110_sms_ack_identity(CBQ_PORT_BASE+slot,PLJ110BB_NODE);
  return &j;
 }
 return nullptr;
}
static bool plj110m_pdu(const uint8_t *p,unsigned n,unsigned mti){
 return p&&n>=3&&n<=255&&p[0]<=12&&p[0]+2u<n&&(p[p[0]+1]&3)==mti;
}
/* MD 91367a2a: 0608/103 is the count, 8104 is count * 264 bytes.
 * Each record is native index/u16, TPDU length/u8, AT storage tag/u8,
 * class/u8, reserved[3], SMSC+TPDU. Never publish a partial/truncated list.
 * AT tags 0/1/2/3 = unread/read/unsent/sent; WMS = read/unread/sent/unsent.
 * Indices are opaque native storage IDs, not assumed zero-based offsets. */
static bool plj110m_stored(const uint8_t *p,unsigned n,plj110q_view &records,unsigned &count){
 plj110q_view c=plj110w_tlv(p,n,0x103);records=plj110w_tlv(p,n,0x8104);
 if(!c.p||c.n!=2)return false;
 count=plj110q_u16(c.p);
 if(!count)return !records.p||records.n==0;
 if(!records.p||count>PLJ110_MIPC_FRAME_MAX/264||records.n!=count*264)return false;
 for(unsigned i=0;i<count;i++){
  const uint8_t *r=records.p+264*i;unsigned index=plj110q_u16(r);
  if(!index||r[3]>3||r[8]>12)return false;
  unsigned full=1u+r[8]+r[2],mti=r[9+r[8]]&3;
  if(full>200||!plj110m_pdu(r+8,full,mti)||(r[3]<2?(mti!=0&&mti!=2):mti!=1))return false;
  for(unsigned prev=0;prev<i;prev++)if(plj110q_u16(records.p+264*prev)==index)return false;
 }
 return true;
}
/* One native 0607 transaction per SIM, including the entire tag mutation.
 * Apple fans out RawRead for a list: accept bounded queued work instead of
 * returning BUSY for every message after the first. Never replay a sent token.
 * An earlier completed job retaining only its host receipt no longer owns
 * native storage; queue backpressure must not stall later native requests. */
static bool plj110m_store_blocked(const plj110m_job &j){
 for(const plj110m_job &other:plj110m_jobs)if(&other!=&j&&other.sim==j.sim&&
   ((other.op==PLJ110M_DIAG&&other.token)||(plj110m_storage(other.op)&&
    (other.hold||other.token||(other.follow&&other.store_order<j.store_order)))))return true;
 return false;
}
static uint64_t plj110m_store_submit(const plj110m_job &j){
 plj110q_view storage=plj110q_tlv(j.req,j.len,1);unsigned flag=5;
 if(j.op==PLJ110M_LIST){plj110q_view tag=plj110q_tlv(j.req,j.len,0x10);
  const uint8_t flags[4]={2,1,3,4};flag=tag.p?flags[tag.p[0]]:0;}
 plj110w_frame f(0x607,1u<<j.sim);f.byte(0x100,3);f.byte(0x101,(uint8_t)flag);
 if(j.op!=PLJ110M_LIST)f.tlv(0x102,storage.p+1,2);
 /* 103=0 is permitted ONLY for a single indexed CMGR in ModifyTag step1;
  * never mark an entire CMGL enumeration read. CPMS is always explicit. */
 f.byte(0x103,j.op==PLJ110M_TAG&&j.step==1?0:1);f.byte(0x104,storage.p[0]);
 /* A CMGL failure conversion can produce 0x210000 from zero, but its
  * provenance in a particular 0608 is unproved; it is not an empty store.
  * Log request/result shape only;
  * never guess an empty list from a nonzero result or expose PDU/number bytes. */
 static unsigned diag_submits;
 if(diag_submits<8){
  diag_submits++;
  struct plj110ms_storage_request sr={};unsigned sok=plj110ms_storage_decode(j.req,j.len,&sr);
  printf("PLJ110 SMS DIAG: 0607 SIM%u op %u step %u dec %u storage %u tag %u/%u idx %u flag %u 103=%u\n",
   j.sim+1,j.op,j.step,sok,sok==PLJ110MS_OK?sr.storage:0xff,sok==PLJ110MS_OK?sr.has_tag:0xff,
   sok==PLJ110MS_OK?sr.tag:0xff,sok==PLJ110MS_OK?sr.index:0xffffffffu,flag,j.op==PLJ110M_TAG&&j.step==1?0:1);
 }
 if(j.op==PLJ110M_TAG&&j.step==1){
  /* Serialize exactly the same frame, but carry this mutation's original
   * owner and absolute host guard to the native allocator/unique writer. */
  f.p[14]=(uint8_t)(f.n-16);f.p[15]=(uint8_t)((f.n-16)>>8);
  return f.good?plj110_md_mipc_message_mark_read_submit(f.p,f.n,j.slot,j.generation,j.deadline):0;
 }
 return f.submit();
}
static bool plj110m_factory_enabled(){
 /* Default on since 2026-11-27 (owner decision): the factory provisioning
  * is part of normal init; plj110_factory_init=0 opts out for A/B. */
 static int enabled=-1;if(enabled<0)enabled=plj110_arg("plj110_factory_init",1)!=0;
 return enabled!=0;
}
static bool plj110m_factory_cfg211(){
 /* Default on: the factory RIL establishes the DATA_SET_CONFIG plane
  * ahead of every bearer ACT (Android datacycle, PLJ110WDS.inc), and that
  * plane was never established on either SIM when fx issued its ACT.
  * plj110_factory_cfg211=0 drops the 0211 step for A/B. */
 static int enabled=-1;if(enabled<0)enabled=plj110_arg("plj110_factory_cfg211",1)!=0;
 return enabled!=0;
}
static bool plj110m_factory_dds_cfg(){
 /* Default off: mirror the DATA_SET_CONFIG {DEFAULT_DATA_SIM_CARD106
  * =1, IMS_TEST_MODE103=0} designation as a waited fx sub-state on
  * the designated data SIM ahead of its ACT. The WDS path side-sends
  * the same frame unwaited when a bearer configures (PLJ110WDS.inc
  * plj110w_start_next PLJ110W_CONFIG); in the 2026-11-28 barrier round that
  * side-send only fired at 54.3 s, ~29 s after both IMS ACTs were
  * refused, so at ACT time the designation existed only as the 020d
  * boot selection (confirmed, PLJ110DSDS.inc). plj110_factory_dds_cfg=1
  * tests the 0211 form as the missing prelude. A/B only. */
 static int enabled=-1;if(enabled<0)enabled=plj110_arg("plj110_factory_dds_cfg",0)!=0;
 return enabled!=0;
}
static bool plj110m_factory_data_act_first(){
 /* Default off: establish a plain data call on the same SIM and let
  * it conclude (accepted or not) before the IMS ACT, mirroring the
  * factory order (radio-baseline.txt 2026-11-15: SIM1 data ACT
  * 18:38:15.050, CNF result 0 at 15.614, IMS ACT at 15.635). The
  * data outcome never holds the sequence -- the IMS ACT follows
  * either way -- so one boot discriminates the branch. A/B only. */
 static int enabled=-1;if(enabled<0)enabled=plj110_arg("plj110_factory_data_act_first",0)!=0;
 return enabled!=0;
}
static bool plj110m_fx_dds_sim(unsigned sim){
 /* Which SIM holds the default-data role at fx time: the same boot
  * policy PLJ110DSDS.inc acts on (plj110_dds_boot_slot: 1/2 select, 0
  * disables, default 1). The host's WDS 5569 routing confirmation
  * named the same SIM in the barrier round. A host QMI switch can
  * move the role later; fx is a boot-time sequence and runs first. */
 return plj110_arg("plj110_dds_boot_slot",1)==(int)sim+1;
}
static bool plj110m_fx_dds_pending(const plj110m_sim &s,unsigned sim){
 return plj110m_factory_dds_cfg()&&!s.fx_dds&&plj110m_fx_dds_sim(sim);
}
static bool plj110m_factory_act_wait(){
 /* Default on (2026-11-28, 460): the stage-4 IMS ACT went out at 23.78 s,
  * before CommCenter's DMS ONLINE (EFUN=3 at 27.77 s) and with the voice
  * RAT still networkType 0 (first non-zero at 33.76 s / 48.35 s); the MD
  * refused both SIMs' ACT within 6 ms (0x150102) and fx held for the
  * boot, so no IMS PDN, registration, MT ring or IMS SMS could follow.
  * The factory RIL only sets up the IMS bearer once the SIM is in
  * service. With this gate the ACT waits until the SIM's 042f voice RAT
  * cache is non-zero (bounded at 120 s, then sent anyway, as before),
  * and a modem CNF rejection of the IMS ACT is retried up to 4 times,
  * 15 s apart, instead of holding at once. plj110_factory_act_wait=0
  * restores the old send-once behaviour for A/B. */
 static int enabled=-1;if(enabled<0)enabled=plj110_arg("plj110_factory_act_wait",1)!=0;
 return enabled!=0;
}
static bool plj110c_sim_camped(unsigned sim,unsigned *networkType); /* PLJ110Calls.inc */
static bool plj110m_factory_act_barrier(){
 /* Default off: the factory RIL provisions the two SIMs on separate
  * sender threads, interleaved in time (radio-baseline.txt 2026-11-15:
  * SIM2's 0a18/0a00 land between SIM1's steps), so serialization is
  * not factory behaviour. plj110_factory_act_barrier=1 serializes the
  * stage-4 ACTs -- one SIM's ACT must conclude before the other SIM
  * may submit its own -- as an A/B variable. */
 static int enabled=-1;if(enabled<0)enabled=plj110_arg("plj110_factory_act_barrier",0)!=0;
 return enabled!=0;
}

/* Factory SMS memory-status report (0601 tag 0x108; the MD routes it to
 * AT+EMEMS=1). Android's RIL sends it from handleReportSmsMemStatus when
 * the HOST message store becomes available, as its own transaction -- it
 * is not a step of the config sequence (radio-baseline.txt: the host-ready
 * bundle is :1055, the memory-status report is the separate :2341 frame,
 * after whose success the same SIM later receives 8601). The bridge
 * equivalent of "host store available" is the host-ready declaration
 * itself: config confirmed, modem ready, GSM handlers installed. The
 * modem CFG IND (md_ready) is the opposite direction and precedes host
 * config, so it cannot be the trigger. The init sequence also carries
 * the report as PLJ110M_FACTORY_CFG; mem_sent dedupes the two sites so each
 * SIM reports exactly once per boot. A failure here never blocks or
 * revokes host-ready, and is never retried. */
static bool plj110m_ind_enabled(){
 /* Default on: the no-ack indication path is the inbound-SMS
  * discrimination surface and must be live without boot-arg juggling;
  * plj110_sms_ind=0 opts out for A/B. */
 static int enabled=-1;if(enabled<0)enabled=plj110_arg("plj110_sms_ind",1)!=0;
 return enabled!=0;
}
static void plj110m_mem_status_poll(uint8_t *p,unsigned room){
 if(!plj110m_factory_enabled())return;
 const bool online=plj110w_control_ready&&plj110_md_mipc_online();
 const uint64_t now=plj110q_ms();
 for(unsigned sim=0;sim<plj110_md_sim_count();sim++){
  plj110m_sim &s=plj110m_sims[sim];
  if(s.mem_sent||s.mem_hold)continue;
  if(s.mem_token){
   if(now>=s.mem_deadline){s.mem_hold=true;
    printf("PLJ110 SMS: SIM%u memory status report timeout; token retained, no retry\n",sim+1);continue;}
   unsigned n=0;int rc=plj110_md_mipc_take(s.mem_token,p,room,&n);
   if(!rc)continue;
   if(rc<0){s.mem_hold=true;
    printf("PLJ110 SMS: SIM%u memory status report transport error; held\n",sim+1);continue;}
   s.mem_token=0;
   unsigned result=1;
   bool known=plj110w_wire(p,n)&&p[8]==(1u<<sim)&&plj110q_u16(p+10)==0x602&&plj110w_word(p,n,0,result);
   if(!known||result){s.mem_hold=true;
    printf("PLJ110 SMS: SIM%u memory status report rejected known %u result %u; held\n",sim+1,known?1:0,result);}
   else{s.mem_sent=true;
    printf("PLJ110 SMS: SIM%u memory status reported at host-ready (factory EMEMS point)\n",sim+1);}
   bzero(p,room);continue;
  }
  if(!online||!s.ready)continue;
  plj110w_frame f(0x601,1u<<sim);f.byte(0x108,1);
  uint64_t token=f.submit();
  if(token){s.mem_token=token;s.mem_deadline=now+10000;}
  else s.mem_hold=true;
 }
}
static void plj110m_init_transport_loss(){
  /* Loss is not registration/config retirement. Stop advancing this boot,
   * but still drain any complete results belonging to the original token. */
  if(plj110m_init_stage||plj110m_init_token)plj110m_init_hold=true;
  for(unsigned sim=0;sim<plj110_md_sim_count();sim++){
   plj110m_sim &s=plj110m_sims[sim];if(s.init||s.init_token)s.init_hold=true;
   if(s.ready){s.ready=false;plj110m_ready_ind(sim);}
  }
}
static void plj110m_init_poll(uint8_t *response,unsigned room){
 bool wanted=false;for(unsigned sim=0;sim<plj110_md_sim_count();sim++)wanted|=plj110m_sims[sim].wanted;
 const bool online=plj110w_control_ready&&plj110_md_mipc_message_online();const uint64_t now=plj110q_ms();
 if(!online)plj110m_init_transport_loss();
 if(plj110m_init_token){
  /* Check BEFORE take: a CNF first polled at/after the guard is still late.
   * A previous timeout is terminal, never cleared by a successful CNF. */
  if(!plj110m_init_hold&&now>=plj110m_init_deadline){plj110m_init_hold=true;
   printf("PLJ110 SMS: init stage %u timeout; token retained, no retry\n",plj110m_init_stage);}
  unsigned n=0;int rc=plj110_md_mipc_take(plj110m_init_token,response,room,&n);
  if(rc==1){
   plj110m_init_token=0;unsigned result=1;
   if(!plj110w_control_ready||!plj110_md_mipc_message_online())plj110m_init_hold=true;
   bool known=plj110w_wire(response,n)&&plj110q_u16(response+10)==0x30c&&plj110w_word(response,n,0,result);
   bzero(response,room);
   if(!known||result){plj110m_init_hold=true;
    printf("PLJ110 SMS: CMD registration stage %u rejected known %u result %u\n",plj110m_init_stage,known?1:0,result);}
  }else if(rc==-3){plj110m_init_token=0;plj110m_init_hold=true; /* proven pre-TX rejection */
   printf("PLJ110 SMS: CMD registration stage %u locally rejected before TX; no retry\n",plj110m_init_stage);
  }else if(rc<0)plj110m_init_hold=true; /* uncertain physical token remains */
 }
 if(online&&wanted&&!plj110m_init_hold&&!plj110m_init_token&&plj110m_init_stage<2){
  unsigned stage=plj110m_init_stage+1,id=stage==1?0x8601:0x8603;
  plj110w_frame f(0x30b,0xff);
  uint8_t v[2]={(uint8_t)id,(uint8_t)(id>>8)};f.tlv(0x100,v,2);
  uint64_t token=f.submit();
  if(token){plj110m_init_stage=stage;plj110m_init_token=token;plj110m_init_deadline=plj110q_ms()+300000;}
  return;
 }
 /* Android: register SMS_CFG_IND, wait for 102=1, THEN notifySmsReady.
  * One read-only CFG query covers a ready IND sent before registration.
  * Each SIM owns its progress: a locked/absent SIM cannot block the other.
  * No retry of a timed-out config and no timer-generated ready state. */
 for(unsigned sim=0;sim<plj110_md_sim_count();sim++){
  plj110m_sim &s=plj110m_sims[sim];
  if(plj110m_init_hold&&(s.init||s.init_token))s.init_hold=true;
  if(s.init_token){
   if(!s.init_timed_out&&now>=s.init_deadline){s.init_timed_out=true;s.init_hold=true;
    printf("PLJ110 SMS: SIM%u init %u timeout; token retained, no retry\n",sim+1,s.init);}
   unsigned n=0;int rc=plj110_md_mipc_take(s.init_token,response,room,&n);
   if(rc!=1){if(rc<0)s.init_hold=true;
    if(rc==-3){s.init_token=0;printf("PLJ110 SMS: SIM%u init %u locally rejected before TX; no retry\n",sim+1,s.init);}
    continue;}
   s.init_token=0;
   if(!plj110w_control_ready||!plj110_md_mipc_message_online())s.init_hold=true;
   if(s.init_hold){bzero(response,room);continue;} /* drain, never grant/advance */
   unsigned result=1,ready=0;
   unsigned id=s.init==PLJ110M_CFG_IND?0x308:0x602;
   bool known=plj110w_wire(response,n)&&plj110q_u16(response+10)==id&&
    response[8]==(1u<<sim)&&plj110w_word(response,n,0,result);
   bool snapshot=known&&!result&&plj110w_byte(response,n,0x102,ready)&&ready<=1;
   if(s.init==PLJ110M_READY_QUERY){
    /* A later IND wins over this query's snapshot. No SMSC bytes logged. */
    if(snapshot&&s.init_epoch==s.ready_epoch)plj110m_md_ready(sim,ready!=0);
    s.init=PLJ110M_WAIT_READY;
    if(!snapshot)printf("PLJ110 SMS: SIM%u readiness query unavailable known %u result %u; waiting for CFG IND\n",sim+1,known?1:0,result);
   }else if(!known||result){
    s.init_hold=true;
    printf("PLJ110 SMS: SIM%u init %u rejected known %u result %u; other SIM unaffected\n",sim+1,s.init,known?1:0,result);
   }else if(s.init==PLJ110M_HOST_READY||s.init==PLJ110M_FACTORY_CFG){
    if(s.init==PLJ110M_HOST_READY&&plj110m_factory_enabled()){
     /* The factory SMS_CFG sequence carries tag 0x108 after the config
      * bundle; host-ready waits for that confirmation too. */
     s.init=PLJ110M_FACTORY_CFG;
    }else{
    if(s.init==PLJ110M_FACTORY_CFG)s.mem_sent=true; /* same report as the host-ready point */
    if(snapshot&&!ready)plj110m_md_ready(sim,false);
    s.init=PLJ110M_INIT_DONE;
    if(!s.init_hold&&s.md_known&&s.md_ready&&s.init_epoch==s.ready_epoch){
     s.ready=true;plj110m_ready_ind(sim);
     printf("PLJ110 SMS: SIM%u real host-ready CNF after modem-ready; GSM handlers installed\n",sim+1);
    }else{s.init_hold=true;printf("PLJ110 SMS: SIM%u config confirmed but readiness changed; session held\n",sim+1);}
    }
   }else s.init++;
   bzero(response,room);
  }
  if(!online||!s.wanted||plj110m_init_hold||plj110m_init_token||plj110m_init_stage<2||s.init_hold||s.init==PLJ110M_INIT_DONE)continue;
  unsigned step=s.init;
  if(step==PLJ110M_WAIT_READY){if(!s.md_known||!s.md_ready)continue;step=PLJ110M_HOST_READY;}
  plj110w_frame f(step==PLJ110M_CFG_IND?0x307:0x601,1u<<sim);
  if(step==PLJ110M_CFG_IND){
   unsigned id=0x4601;
   uint8_t v[2]={(uint8_t)id,(uint8_t)(id>>8)};f.tlv(0x100,v,2);
  }else if(step==PLJ110M_READY_QUERY)f.byte(0x102,1);
  else if(step==PLJ110M_FACTORY_CFG)f.byte(0x108,1);
  else{f.byte(0x100,0);f.byte(0x105,1);f.byte(0x106,2);}
  static unsigned submit_noted;
  uint64_t token=f.submit();
  if(token){s.init=step;s.init_token=token;s.init_epoch=s.ready_epoch;s.init_deadline=plj110q_ms()+300000;}
  else if(!(submit_noted&(1u<<(sim*8+step)))){submit_noted|=(1u<<(sim*8+step));printf("PLJ110 SMS: SIM%u init step %u submit rejected locally; retry continues\n",sim+1,step);}
 }
}
/* Boot IMS observation is independent of WMS clients and SMS readiness.
 * Register the already-supported 4a01 indication, then take one 0a04
 * snapshot per SIM. A timed-out read relinquishes its owner without retry;
 * subscriptions retain their existing ownership and no state is invented. */
static void plj110m_ims_poll(uint8_t *p,unsigned room){
 const bool online=plj110w_control_ready&&plj110_md_mipc_online();
 const uint64_t now=plj110q_ms();
 for(unsigned sim=0;sim<plj110_md_sim_count();sim++){
  plj110m_sim &s=plj110m_sims[sim];
  if(!online&&s.ims_stage)s.ims_hold=true;
  if(s.ims_token){
   if(now>=s.ims_deadline)s.ims_hold=true;
   if(s.ims_hold&&s.ims_stage==3){
    plj110_md_mipc_ims_registration_abandon(s.ims_token);s.ims_token=0;
    continue;
   }
   unsigned n=0;int rc=plj110_md_mipc_take(s.ims_token,p,room,&n);
   if(rc==1){
    s.ims_token=0;
    /* MIPC take can sleep. A previously live token is not authority
     * to publish after the deadline or a transport loss. */
    if(!online||!plj110w_control_ready||!plj110_md_mipc_online()||plj110q_ms()>=s.ims_deadline)s.ims_hold=true;
    unsigned result=1;
    bool known=plj110w_wire(p,n)&&p[8]==(1u<<sim)&&
     plj110q_u16(p+10)==(s.ims_stage==1?0x308:0xa05)&&plj110w_word(p,n,0,result);
    if(!s.ims_hold&&s.ims_stage==1){
     if(!known||result)printf("PLJ110 IMS: SIM%u indication registration unavailable known %u result %u\n",sim+1,known?1:0,result);
     s.ims_stage=2; /* A failed subscription does not prevent a read. */
    }else if(!s.ims_hold&&s.ims_stage==3){
     unsigned type=0,state=0;
     if(known&&!result&&plj110w_byte(p,n,0x100,type)&&!type&&
       plj110w_byte(p,n,0x101,state)&&state<=4&&s.ims_epoch==s.reg_epoch){
      s.reg_epoch++;
      if(state==1){s.reg_valid=false;printf("PLJ110 IMS: SIM%u registration state 1 unclassified\n",sim+1);}
      else plj110m_reg(sim,state==2?2:0);
     }else printf("PLJ110 IMS: SIM%u registration snapshot unavailable or superseded\n",sim+1);
     s.ims_stage=4;
    }
    bzero(p,room);
   }else if(rc==-3){s.ims_token=0;
    if(s.ims_stage==1&&!s.ims_hold&&online)s.ims_stage=2;
    else s.ims_hold=true;
   }
   else if(rc<0)s.ims_hold=true;
  }
  if(!online||s.ims_hold||s.ims_token||s.ims_stage>=3)continue;
  if(!s.ims_admit_deadline)s.ims_admit_deadline=now+60000;
  if(now>=s.ims_admit_deadline){s.ims_hold=true;printf("PLJ110 IMS: SIM%u admission timed out; no retry\n",sim+1);continue;}
  /* The indication inbox is quarantined independently of generic reads. */
  if(!s.ims_stage&&!plj110_md_mipc_message_online())s.ims_stage=2;
  if(!s.ims_stage){
   plj110w_frame f(0x307,1u<<sim);uint8_t v[2]={0x01,0x4a};f.tlv(0x100,v,2);
   uint64_t token=f.submit();if(token){s.ims_stage=1;s.ims_token=token;s.ims_admit_deadline=0;s.ims_deadline=plj110q_ms()+60000;}
  }else if(s.ims_stage==2){
   plj110w_frame f(0xa04,1u<<sim);f.byte(0x100,0);
   uint64_t token=f.submit();if(token){s.ims_stage=3;s.ims_token=token;s.ims_epoch=s.reg_epoch;s.ims_admit_deadline=0;s.ims_deadline=plj110q_ms()+60000;}
  }
 }
}
static bool plj110m_diag_enabled(){
 static int enabled=-1;if(enabled<0)enabled=plj110_arg("plj110_sms_diag",0)==1;
 return enabled!=0;
}
/* Observe the baseband feature cache independently of the registration
 * snapshot. Cached features do not authorize a provisioning write. */
static void plj110m_ims_feature_poll(uint8_t *p,unsigned room){
 static struct {uint64_t token,deadline;bool done;} reads[2];
 if(plj110_arg("plj110_call_sip_diag",0)!=1)return;
 const bool online=plj110w_control_ready&&plj110_md_mipc_online();
 const uint64_t now=plj110q_ms();
 for(unsigned sim=0;sim<plj110_md_sim_count();sim++){
  auto &query=reads[sim];
  if(query.done)continue;
  if(!query.token){
   if(!online||(!plj110m_sims[sim].reg_valid&&plj110m_sims[sim].ims_stage!=4&&!plj110m_sims[sim].ims_hold))continue;
   if(!query.deadline)query.deadline=now+10000;
   if(now<query.deadline){
    plj110w_frame f(0xa02,1u<<sim);f.word(0x100,0);
    query.token=f.submit();
    if(query.token)query.deadline=now+10000;
    continue;
   }
  }
  unsigned n=0,result=0;
  int rc=0;
  if(query.token&&online&&now<query.deadline){
   rc=plj110_md_mipc_take(query.token,p,room,&n);
   if(!rc)continue;
  }else if(query.token)plj110_md_mipc_ims_feature_abandon(query.token);
  plj110q_view data={nullptr,0};
  if(rc==1&&plj110w_wire(p,n)&&p[8]==(1u<<sim)&&plj110q_u16(p+10)==0xa03&&
     plj110w_word(p,n,0,result)&&!result)data=plj110w_tlv(p,n,0x100);
  if(data.p&&data.n==6){
   printf("PLJ110 IMS: SIM%u feature cache raw=%02x%02x%02x%02x%02x%02x "
          "volte=%u vonr=%u vilte=%u vinr=%u wfc=%u viwifi=%u sms=%u ims=%u\n",
    sim+1,data.p[0],data.p[1],data.p[2],data.p[3],data.p[4],data.p[5],
    (data.p[0]&1)?1u:0u,(data.p[0]&2)?1u:0u,
    (data.p[1]&1)?1u:0u,(data.p[1]&2)?1u:0u,
    data.p[2]?1u:0u,data.p[3]?1u:0u,data.p[4]?1u:0u,data.p[5]?1u:0u);
  }else printf("PLJ110 IMS: SIM%u feature cache unavailable rc=%d result=0x%x\n",sim+1,rc,result);
  query.done=true;query.token=0;bzero(p,room);
 }
}
static void plj110m_rawsend_reject_diag(unsigned sim,const uint8_t *req,unsigned len){
 static unsigned remaining=32;
 if(!remaining||!plj110m_diag_enabled()||len<7)return;
 for(unsigned at=7;remaining&&len-at>=3;){
  const unsigned size=plj110q_u16(req+at+1);
  if(size>len-at-3)return;
  if(req[at]!=1){
   printf("PLJ110 SMS DIAG: SIM%u RawSend rejected txn %u TLV 0x%02x len %u\n",
          sim+1,plj110q_u16(req+1),req[at],size);
   remaining--;
  }
  at+=3+size;
 }
}

/* Factory-init replay (plj110_factory_init, default on; =0 opts out). During telephony
 * init Android's RIL provisions each slot (this device's own capture,
 * radio-baseline.txt 2026-11-15): SIM1 first receives one zeroed
 * IMS_CFG_ADDITION_SERVICE 0a1c, then each SIM receives
 * IMS_ENABLE_DATA_CHANNEL 0a18 (tag 0x100 = 0) and IMS_SET_CONFIG 0a00
 * (tag 0x100 = 0, tag 0x102 = the six aggregated feature bytes), followed
 * by the minimal IMS DATA_ACT_CALL (APN_TYPE 2, URSP descriptor DNN
 * "ims") that establishes the factory IMS bearer. Under iOS
 * the MD feature cache reads all zero, so none of this ever happens. The
 * writer mirrors the factory frames and order, then re-reads the cache;
 * a config ACK alone does not prove registration, so registration
 * evidence stays with the existing 4a01/0a04 observers. A modem CNF
 * rejection or a CNF timeout holds the sequence for the boot. A purely
 * local submit failure (the shared MIPC allocator momentarily out of
 * slots during the registration storm) is not a modem answer: the stage
 * is retried under a 30 s budget before holding. The ACT itself is
 * preceded per SIM by the full RIL/WDS datacycle config chain:
 * DATA_SET_CONFIG 0211 {MOBILE_DATA=1, DATA_ROAMING=1,
 * IMS_TEST_MODE=0} and its successful 0212, then DATA_RETRY_TIMER
 * 021b MODE=1 (APN "ims") and its 021c. The bare ACT was refused with
 * result 0x15000A even when byte-exact (radio3), and with only the
 * 021b prelude added the stage-4 ACT was still refused 0x15000A on
 * three device rounds (final-merged A/B/C) with the data config
 * plane never established on either SIM. The second factory 0211
 * (DEFAULT_DATA_SIM_CARD106=1) is a global data-SIM designation the
 * WDS path side-sends for its own bearers, not a per-bearer
 * prerequisite at the time that was written; the role is in fact
 * established -- the DSDS boot policy selects SIM1 via 020d
 * (plj110_dds_boot_slot, PLJ110DSDS.inc) and the host's WDS 5569 routing
 * confirmation names the same SIM -- and the 2026-11-28 barrier
 * round showed the 020d designation confirmed (020e result 0)
 * BEFORE both ACTs were refused, while the WDS side-sent 0211{106}
 * only fired at 54.3 s, ~29 s AFTER the refusals. Decision-tree
 * status: the 0211 config prelude is excluded (round3: accepted on
 * both SIMs, ACT still refused) and the barrier is excluded
 * (2026-11-28: serialization held, ACT still refused). Two gated
 * preludes remain, both default off and A/B only: the DDS 0211 as a
 * waited sub-state on the designated data SIM (plj110_factory_dds_cfg)
 * and a same-SIM data call concluded before the IMS ACT
 * (plj110_factory_data_act_first; its outcome never holds the
 * sequence). plj110_factory_act_barrier=1 additionally serializes the
 * two SIMs' stage-4 ACTs as an A/B variable (default off; see the
 * helper). */
static void plj110m_factory_ims_bytes(uint8_t out[6]){
 /* Aggregation inputs are this device's factory-observed carrier policy
  * for its SIMs: VoLTE/VoNR/ViLTE/ViNR on, WFC/ViWiFi off, IMS SMS on,
  * eims byte on. Bit layout follows the feature-cache decode above. */
 const bool volte=true,vonr=true,vilte=true,vinr=true;
 const bool wfc=false,viwifi=false,sms=true,ims=true;
 out[0]=(uint8_t)((volte?1:0)|(vonr?2:0));
 out[1]=(uint8_t)((vilte?1:0)|(vinr?2:0));
 out[2]=wfc?1:0;out[3]=viwifi?1:0;out[4]=sms?1:0;out[5]=ims?1:0;
}
/* sd::ImsServiceType::{kVoice=0x1,kSms=0x2} in the NAS73 IMS preference
 * mask. Derive it from the same policy bytes provisioned into the modem so
 * disabling either carrier feature also withdraws that advertised service. */
static unsigned plj110m_ims_service_mask(void){
 uint8_t f[6];plj110m_factory_ims_bytes(f);
 return ((f[0]&3)?1u:0u)|(f[4]?2u:0u);
}
static void plj110m_factory_poll(uint8_t *p,unsigned room){
 if(!plj110m_factory_enabled())return;
 const bool online=plj110w_control_ready&&plj110_md_mipc_online();
 const uint64_t now=plj110q_ms();
 for(unsigned sim=0;sim<plj110_md_sim_count();sim++){
  plj110m_sim &s=plj110m_sims[sim];
  if(s.fx_stage>=6||s.fx_hold)continue;
  if(s.fx_token){
   if(now>=s.fx_deadline){s.fx_hold=true;
    printf("PLJ110 FACTORY: SIM%u stage %u timeout; token retained, no retry\n",sim+1,s.fx_stage);continue;}
   unsigned n=0;int rc=plj110_md_mipc_take(s.fx_token,p,room,&n);
   if(!rc)continue;
   if(rc<0){s.fx_hold=true;
    printf("PLJ110 FACTORY: SIM%u stage %u transport error; held\n",sim+1,s.fx_stage);continue;}
   s.fx_token=0;
   unsigned expect=s.fx_stage==1?0xa1d:s.fx_stage==2?0xa19:s.fx_stage==3?0xa01:
    s.fx_stage==4?(plj110m_fx_dds_pending(s,sim)||(!s.fx_cfg&&plj110m_factory_cfg211())?0x212:!s.fx_pre?0x21c:0x202):0xa03;
   unsigned result=1;
   bool known=p[8]==(1u<<sim)&&plj110q_u16(p+10)==expect&&plj110w_word(p,n,0,result)&&
    (s.fx_stage==4||plj110w_wire(p,n));
   if(s.fx_stage==4&&s.fx_pre)s.fx_act_open=false; /* this CNF concludes the ACT, accepted or not */
   if(s.fx_stage==4&&s.fx_pre&&plj110m_factory_data_act_first()&&!s.fx_data){
    /* This CNF concludes the gated data ACT, accepted or not. Its
     * outcome never holds the sequence: the IMS ACT is submitted
     * next either way, so a single boot discriminates the branch. */
    s.fx_data=true;
    if(known&&!result){
     printf("PLJ110 FACTORY: SIM%u data call accepted; IMS ACT follows\n",sim+1);
     /* Mirror the WDS ACT-CNF harvest (PLJ110WDS.inc): cache the DNN
      * the MD actually used, for later ACTs. */
     plj110q_view a=plj110w_tlv(p,n,0x101);
     if(a.p&&a.n>1&&a.n<=101){unsigned l=(unsigned)strnlen((const char *)a.p,a.n);
      if(l+1==a.n&&plj110w_apn(a.p,l)){memcpy(plj110w_last_dnn[sim],a.p,l);plj110w_last_dnn[sim][l]=0;}}
    }
    else printf("PLJ110 FACTORY: SIM%u data call rejected known %u result %u; IMS ACT follows anyway\n",sim+1,known?1:0,result);
    bzero(p,room);continue;
   }
   if(known&&result&&s.fx_stage==4&&s.fx_pre&&!plj110m_fx_dds_pending(s,sim)&&
      (s.fx_cfg||!plj110m_factory_cfg211())&&plj110m_factory_act_wait()&&s.fx_act_tries<4){
    s.fx_act_tries++;s.fx_act_next=now+15000;
    printf("PLJ110 FACTORY: SIM%u IMS ACT rejected result 0x%x; retry %u/4 in 15 s\n",sim+1,result,s.fx_act_tries);
    bzero(p,room);continue;}
   if(!known||result){s.fx_hold=true;
    printf("PLJ110 FACTORY: SIM%u stage %u rejected known %u result %u; held\n",sim+1,s.fx_stage,known?1:0,result);
    bzero(p,room);continue;}
   if(s.fx_stage==4&&plj110m_fx_dds_pending(s,sim)){
    s.fx_dds=true;
    printf("PLJ110 FACTORY: SIM%u DATA_SET_CONFIG default-data-SIM accepted; ACT prelude continues\n",sim+1);
    bzero(p,room);continue;
   }
   if(s.fx_stage==4&&!s.fx_cfg&&plj110m_factory_cfg211()){
    s.fx_cfg=true;
    printf("PLJ110 FACTORY: SIM%u DATA_SET_CONFIG accepted; RETRY_TIMER follows\n",sim+1);
    bzero(p,room);continue;
   }
   if(s.fx_stage==4&&!s.fx_pre){
    s.fx_pre=true;
    printf("PLJ110 FACTORY: SIM%u DATA_RETRY_TIMER ims accepted; ACT follows\n",sim+1);
    bzero(p,room);continue;
   }
   if(s.fx_stage==3)printf("PLJ110 FACTORY: SIM%u IMS config accepted by modem\n",sim+1);
   if(s.fx_stage==4){
    printf("PLJ110 FACTORY: SIM%u IMS data call accepted by modem\n",sim+1);
    plj110w_pcscf_publish(sim,p,n);
    if(plj110w_pcscf_lists[sim].v4_count||plj110w_pcscf_lists[sim].v6_count)
     printf("PLJ110 FACTORY: SIM%u P-CSCF stored from ACT CNF v4 %u v6 %u\n",sim+1,
      plj110w_pcscf_lists[sim].v4_count,plj110w_pcscf_lists[sim].v6_count);
   }
   if(s.fx_stage==5){
    plj110q_view data=plj110w_tlv(p,n,0x100);
    if(data.p&&data.n==6)
     printf("PLJ110 FACTORY: SIM%u feature cache after write raw=%02x%02x%02x%02x%02x%02x\n",
      sim+1,data.p[0],data.p[1],data.p[2],data.p[3],data.p[4],data.p[5]);
    else printf("PLJ110 FACTORY: SIM%u post-write feature cache unreadable\n",sim+1);
   }
   s.fx_stage++;bzero(p,room);continue;
  }
  if(!online)continue;
  /* Start only after the boot IMS snapshot concluded for this SIM. */
  if(!s.fx_stage&&!(s.ims_stage>=4||s.ims_hold))continue;
  if(!s.fx_stage)s.fx_stage=sim?2:1; /* 0a1c observed on SIM1 only. */
  if(s.fx_stage==4&&s.fx_pre&&!plj110m_fx_dds_pending(s,sim)&&plj110m_factory_act_wait()){
   if(now<s.fx_act_next)continue;
   unsigned rat=0;
   if(!s.fx_wait_over&&!plj110c_sim_camped(sim,&rat)){
    if(!s.fx_wait_since)s.fx_wait_since=now;
    if(now-s.fx_wait_since<120000){
     if(!s.fx_wait_noted){s.fx_wait_noted=true;
      printf("PLJ110 FACTORY: SIM%u IMS ACT waits for network service (042f voice RAT)\n",sim+1);}
     continue;
    }
    s.fx_wait_over=true;
    printf("PLJ110 FACTORY: SIM%u no network service after 120 s; IMS ACT sent anyway\n",sim+1);
   }else if(!s.fx_camp_noted){s.fx_camp_noted=true;
    if(rat)printf("PLJ110 FACTORY: SIM%u in service networkType %u after %llu ms wait; IMS ACT follows\n",
     sim+1,rat,(unsigned long long)(s.fx_wait_since?now-s.fx_wait_since:0));}
  }
  uint64_t token=0;
  if(s.fx_stage==1){plj110w_frame f(0xa1c,1u<<sim);uint8_t z[64]={};f.tlv(0x100,z,sizeof(z));token=f.submit();}
  else if(s.fx_stage==2){plj110w_frame f(0xa18,1u<<sim);f.byte(0x100,0);token=f.submit();}
  else if(s.fx_stage==3){plj110w_frame f(0xa00,1u<<sim);f.word(0x100,0);
   uint8_t b[6];plj110m_factory_ims_bytes(b);f.tlv(0x102,b,6);token=f.submit();}
  else if(s.fx_stage==4&&plj110m_fx_dds_pending(s,sim)){
   /* Gated DDS prelude (plj110_factory_dds_cfg, default off): the WDS
    * CONFIG op side-sends DATA_SET_CONFIG {DEFAULT_DATA_SIM_CARD106
    * =1, IMS_TEST_MODE103=0} to the data SIM next to the MOBILE_DATA
    * one (PLJ110WDS.inc plj110w_start_next), unwaited; fx mirrors the frame
    * byte for byte as a WAITED sub-state on the designated data SIM
    * only, so its 0212 is known to have landed before the ACT. The
    * 020d designation itself is not re-sent: the PLJ110DSDS boot policy
    * already confirmed it before the ACT in the barrier round. */
   plj110w_frame f(0x211,1u<<sim);f.byte(0x106,1);f.byte(0x103,0);token=f.submit();
  }
  else if(s.fx_stage==4&&!s.fx_cfg&&plj110m_factory_cfg211()){
   /* Datacycle prerequisite, first half (PLJ110WDS.inc plj110w_start_next,
    * Android datacycle): 0211 -> successful 0212 -> 021b -> successful
    * 021c -> 0201; the config steps are bearer-owned prerequisites,
    * not best-effort side queries. Stages 1-3 established the IMS
    * config plane and the step below the retry timer, but the data
    * config plane was never established on either SIM when fx issued
    * its ACT. The frame mirrors the WDS CONFIG construction byte for
    * byte (the bridge admission shape for 0211, 40 B): MOBILE_DATA100
    * =1, DATA_ROAMING101=1, IMS_TEST_MODE103=0. */
   plj110w_frame f(0x211,1u<<sim);f.byte(0x100,1);f.byte(0x101,1);f.byte(0x103,0);token=f.submit();
  }
  else if(s.fx_stage==4&&!s.fx_pre){
   /* Datacycle prerequisite (PLJ110WDS.inc plj110w_start_next, Android capture):
    * every 0201 is preceded by DATA_RETRY_TIMER 021b MODE=1 carrying the
    * APN, and the ACT waits for a successful 021c. The fx sequence sent
    * the ACT bare; with the retry-timer plane never established the MD
    * refused even a byte-exact ACT with result 0x15000A (radio3). The
    * frame mirrors the WDS MODE=1 construction byte for byte. */
   plj110w_frame f(0x21b,1u<<sim);f.byte(0x100,1);f.tlv(0x101,"ims",4);token=f.submit();
  }
  else if(s.fx_stage==4&&s.fx_pre&&plj110m_factory_data_act_first()&&!s.fx_data){
   /* Gated data-ACT prelude (plj110_factory_data_act_first, default
    * off): the factory established a plain data call on the same
    * SIM 585 ms before its IMS ACT (radio-baseline.txt 2026-11-15
    * 18:38:15.050 -> 15.635, CNF result 0 at 15.614); fx goes
    * straight to the IMS ACT. Mirror the WDS ACT construction field
    * for field (PLJ110WDS.inc plj110w_start_next PLJ110W_ACT): APN_TYPE 1, the
    * MD-reported DNN when a WDS ACT CNF cached one, else the
    * network-default empty APN with a match-all URSP descriptor --
    * the same fallback the WDS builder uses. The bearer is left up
    * (no DEACT): this is a precondition probe, not a data service,
    * and its CNF outcome never holds the sequence (see the CNF
    * handler). Note the factory dump truncates at 478 B; its length
    * field implies 824 B on the wire against this construction's
    * 808 B, a 16 B tail difference inside the un-dumped region that
    * the visible TLV chain (identical, including the 672 B
    * descriptor length) cannot account for. */
   plj110w_frame f(0x201,1u<<sim);
   static const char no_credentials[]="";
   static const uint8_t r11e[8]={0x0f,0,0,0,0,0,0,0};
   f.tlv(0x8106,no_credentials,sizeof(no_credentials));
   f.tlv(0x11e,r11e,sizeof(r11e));f.word(0x10f,0);
   f.tlv(0x8107,no_credentials,sizeof(no_credentials));
   f.byte(0x108,0x7f);
   const char *apn=plj110w_last_dnn[sim];
   f.tlv(0x101,apn,(unsigned)strlen(apn)+1);
   f.word(0x109,0x7ffdffff);f.word(0x102,1);f.byte(0x10a,0);f.byte(0x103,3);f.word(0x10c,0);f.byte(0x104,3);
   static uint8_t td[672];bzero(td,sizeof(td));
   unsigned dl=(unsigned)strnlen(apn,100);
   if(dl){td[1]=(uint8_t)dl;memcpy(td+4,apn,dl);}else td[0]=1; /* no DNN known: match all, as WDS */
   td[414]=0xff;f.tlv(0x10d,td,sizeof(td));token=f.submit();
  }
  else if(s.fx_stage==4){
   if(plj110m_factory_act_barrier()){
    /* A/B only (default off): hold this SIM's ACT until the other
     * SIM's ACT has concluded. Waiting is not a submit failure: no
     * frame is built, no token is consumed and the local-retry
     * budget is untouched. A held peer never concludes its ACT, so
     * it must not block: fx_hold peers are excluded above. */
    const plj110m_sim &o=plj110m_sims[sim^1];
    if(o.fx_act_open&&!o.fx_hold){
     if(!s.fx_barrier_noted){s.fx_barrier_noted=true;
      printf("PLJ110 FACTORY: SIM%u ACT barrier: SIM%u ACT still open; waiting\n",sim+1,(sim^1)+1);}
     continue;
    }
   }
   /* Factory IMS bearer (radio-baseline.txt 18:38:15.635): a minimal
    * DATA_ACT_CALL with APN_TYPE 2 and only the URSP traffic descriptor
    * carrying DNN "ims" (is_match_all 0, dnn_len 3 at +1, dnn at +4)
    * beside URSP_EVAL_FLAG 0 and tag 0x10a = 3. Byte-exact against the
    * factory frame (720 B on the wire, header len 704; the baseline
    * logcat dump truncates at 478 B): the descriptor is NOT all zero
    * past the DNN -- prot_id_next_hdr at +414 is 0xff (unspecified),
    * the same fill the WDS ACT path uses. Leaving it 0 named protocol
    * 0 instead and the MD rejected the ACT with result 0x15000A on
    * both SIMs (2026-11-27 radio2/P1/P2 rounds). */
   plj110w_frame f(0x201,1u<<sim);f.word(0x10f,0);f.word(0x102,2);f.byte(0x10a,3);
   static uint8_t td[672];bzero(td,sizeof(td));td[1]=3;memcpy(td+4,"ims",3);
   td[414]=0xff; /* prot_id_next_hdr: unspecified, factory fill */
   f.tlv(0x10d,td,sizeof(td));token=f.submit();
  }
  else if(s.fx_stage==5){plj110w_frame f(0xa02,1u<<sim);f.word(0x100,0);token=f.submit();}
  if(token){s.fx_token=token;s.fx_deadline=now+10000;s.fx_local_since=0;s.fx_local_noted=false;
   if(s.fx_stage==4&&s.fx_pre&&(!plj110m_factory_data_act_first()||s.fx_data)){s.fx_act_open=true;s.fx_barrier_noted=false;}}
  else{
   /* Local rejection means the frame never left the host: the shared
    * allocator (PLJ110_MI_SLOTS) is momentarily exhausted during the
    * registration storm. Keep the stage and retry on later polls
    * under a 30 s budget, like the SMS init machine; only a modem
    * CNF rejection or an exhausted budget holds the sequence. */
   if(!s.fx_local_since)s.fx_local_since=now;
   if(!s.fx_local_noted){s.fx_local_noted=true;
    printf("PLJ110 FACTORY: SIM%u stage %u submit rejected locally; retry continues\n",sim+1,s.fx_stage);}
   if(now-s.fx_local_since>=30000){s.fx_hold=true;
    printf("PLJ110 FACTORY: SIM%u stage %u submit retry budget exhausted; held\n",sim+1,s.fx_stage);}
  }
 }
}
static bool plj110m_diag_storage_busy(unsigned sim,const plj110m_job *self){
 for(const plj110m_job &other:plj110m_jobs)if(&other!=self&&other.sim==sim&&plj110m_storage(other.op))return true;
 return false;
}
static void plj110m_diag_poll(){
 if(!plj110m_diag_enabled())return;
 for(unsigned sim=0;sim<plj110_md_sim_count();sim++){
  plj110m_sim &s=plj110m_sims[sim];
  if(s.diag_stage||!s.ready||!plj110w_control_ready||!plj110_md_mipc_message_online())continue;
  bool busy=plj110m_diag_storage_busy(sim,nullptr);
  for(const plj110m_job &j:plj110m_jobs)if(j.op==PLJ110M_DIAG&&j.sim==sim){busy=true;s.diag_stage=1;}
  if(busy)continue;
  uint8_t req[7]={};plj110m_job *j=plj110m_new(PLJ110M_DIAG,0,sim,req,sizeof(req),true);
  if(j){s.diag_stage=1;j->follow=true;
   printf("PLJ110 SMS DIAG: SIM%u storage status probe armed; explicit bootarg only\n",sim+1);}
 }
}
struct plj110m_publication {
 uint32_t port,node;const uint8_t *sdu;uint32_t size;
 uint8_t *owned;uint32_t room;
};
/* No-ack indication registration (plj110_sms_ind, default on; =0 opts out). The CMD
 * path registers 8601/8603 through REGISTER_CMD (0x30b); the 4606
 * family is subscribed through REGISTER_IND (0x307) per SIM, mirroring
 * the 4a01 registration, after the SIM's CFG_IND step has passed. The
 * MD only emits 4602/4606 in its prefer_no_ack mode; the path is live
 * by default so a device round can prove which mode fires.
 * 4603 STORE_STATUS joins the rotation for evidence: if the MD runs
 * the store model (MT saved to ME storage, notify via 4603) instead
 * of pushing 8601, its handler already logs flag/index with no
 * delivery change -- but only once 4603 is actually registered. */
static void plj110m_ind_poll(uint8_t *p,unsigned room){
 if(!plj110m_ind_enabled())return;
 /* Registration rotation, one outstanding per SIM: 4602 NEW_SMS,
  * 4603 STORE_STATUS (evidence only at its handler), 4606
  * STATUS_REPORT. Stage 1..3 register ind_ids[stage-1]; stage 4
  * is the terminal state. */
 static const uint16_t ind_ids[3]={0x4602,0x4603,0x4606};
 const bool online=plj110w_control_ready&&plj110_md_mipc_online();
 const uint64_t now=plj110q_ms();
 for(unsigned sim=0;sim<plj110_md_sim_count();sim++){
  plj110m_sim &s=plj110m_sims[sim];
  if(s.ind_stage>3||s.ind_hold)continue;
  if(s.ind_token){
   if(now>=s.ind_deadline){s.ind_hold=true;
    printf("PLJ110 SMS IND: SIM%u stage %u timeout; token retained, no retry\n",sim+1,s.ind_stage);continue;}
   unsigned n=0;int rc=plj110_md_mipc_take(s.ind_token,p,room,&n);
   if(!rc)continue;
   if(rc<0){s.ind_hold=true;
    printf("PLJ110 SMS IND: SIM%u stage %u transport error; held\n",sim+1,s.ind_stage);continue;}
   s.ind_token=0;
   unsigned result=1;
   bool known=plj110w_wire(p,n)&&p[8]==(1u<<sim)&&plj110q_u16(p+10)==0x308&&plj110w_word(p,n,0,result);
   if(!known||result){s.ind_hold=true;
    printf("PLJ110 SMS IND: SIM%u stage %u rejected known %u result %u; held\n",sim+1,s.ind_stage,known?1:0,result);
    bzero(p,room);continue;}
   if(s.ind_stage==3)printf("PLJ110 SMS IND: SIM%u no-ack indications registered (4602/4603/4606)\n",sim+1);
   s.ind_stage++;bzero(p,room);continue;
  }
  if(!online||s.init<PLJ110M_READY_QUERY)continue;
  if(!s.ind_stage)s.ind_stage=1;
  plj110w_frame f(0x307,1u<<sim);
  uint16_t id=ind_ids[s.ind_stage-1];
  uint8_t v[2]={(uint8_t)id,(uint8_t)(id>>8)};f.tlv(0x100,v,2);
  uint64_t token=f.submit();
  if(token){s.ind_token=token;s.ind_deadline=now+10000;}
  else s.ind_hold=true;
 }
}
static int plj110m_publish(void *context){
 /* Trusted closure: host queue only, no allocation or MD API reentry. */
 plj110m_publication &p=*static_cast<plj110m_publication *>(context);
 return bb_plj110_sms_event(p.port,p.node,p.sdu,p.size,p.owned,p.room)?1:0;
}
static void plj110m_deliver(plj110m_incoming &in,unsigned mti){
 /* The QMI owner alone changes control-ready. Native publish below holds
  * the MD mutex through queue admission, closing event->poison->retry. */
 if(!plj110w_control_ready||plj110q_ms()<in.next_delivery||!plj110_md_mipc_message_online())return;
 unsigned cls=mti==2?4:plj110ms_pdu_class(in.pdu,in.len);
 if(cls>5)return;
 bool routed=false;
 for(unsigned i=0;i<CBQ_MAX_CLIENTS;i++){
  plj110m_client &c=plj110m_clients[i];
  if(c.events&&c.routes&&plj110q_clients[i].sim_slot==in.sim)routed=true;
  if(!c.events||!c.routes||plj110q_clients[i].sim_slot!=in.sim||(mti==2&&!c.status_reports))continue;
  if(!(c.route_mask&(1u<<cls)))continue;
  /* One client owns the command, even when multiple clients subscribe. */
  if(c.route[cls]==0){
   /* Explicit DISCARD policy still needs the original MD command ACK.
    * This is not an automatic successful ACK for a transfer-only route.
    * A no-ack indication owes no MD reply: discard closes it locally. */
   if(in.ind){bzero(&in,sizeof(in));return;}
   if(plj110_md_mipc_message_reply(in.token,1,0)==1){
    in.replying=true;bzero(in.pdu,sizeof(in.pdu));
   }
   return;
  }
  /* WMS transfer-route MT (TLV 0x11) GW raw data is the bare TPDU: unlike
   * stored-message raw reads it carries no SMSC address (ModemManager parses
   * these without SMSC too). CommCenter's CTParserService rejected every
   * SMSC-prefixed delivery -- real and textbook alike -- as "Decoding 3GPP
   * SMS failed" (470/471 unified log), so no ACK ever followed. in.pdu keeps
   * SMSC+TPDU for classification; strip only on the wire. plj110_sms_smsc=1
   * restores the old SMSC-prefixed framing for comparison. */
  unsigned skip=plj110_arg("plj110_sms_smsc",0)?0:1u+in.pdu[0];
  if(skip>=in.len)skip=0;
  const unsigned tl=in.len-skip;
  uint8_t req[7]={},v[8+255]={};v[0]=0;
  v[1]=(uint8_t)in.token;v[2]=(uint8_t)(in.token>>8);v[3]=(uint8_t)(in.token>>16);v[4]=(uint8_t)(in.token>>24);
  v[5]=6;v[6]=(uint8_t)tl;v[7]=(uint8_t)(tl>>8);memcpy(v+8,in.pdu+skip,tl);
  plj110q_packet p(req);p.tlv(0x11,v,8+tl);plj110m_number(p,0x12,1,1);plj110m_number(p,0x16,0,1);
  /* Serialize this indication without the response result TLV. The legacy
   * QRTR API returns port recognition, not enqueue success. Keep the PDU
   * and retry only admission (never MD ACK) if the actual host queue is full. */
  memmove(p.p+7,p.p+14,p.n-14);p.n-=7;p.p[0]=4;p.p[3]=1;
  p.p[5]=(uint8_t)(p.n-7);p.p[6]=(uint8_t)((p.n-7)>>8);
  uint32_t room=CBQ_HDR+p.n;
  uint8_t *owned=p.good?static_cast<uint8_t *>(IOMallocData(room)):nullptr;
  plj110m_publication publication={CBQ_PORT_BASE+i,PLJ110BB_NODE,p.p,p.n,owned,room};
  bool admitted=owned&&(in.ind?plj110m_publish(&publication)==1:
    plj110_md_mipc_message_publish(in.token,in.sim,plj110m_publish,&publication)==1);
  if(!admitted&&owned){bzero(owned,room);IOFreeData(owned,room);}
  bzero(v,sizeof(v));bzero(p.p,sizeof(p.p));
  if(!admitted){in.next_delivery=plj110q_ms()+100;return;}
  in.delivered=true;in.slot=i;in.generation=plj110q_clients[i].generation;in.ack_wait=plj110q_ms()+30000;
  bzero(in.pdu,sizeof(in.pdu));
  printf("PLJ110 SMS: incoming GSM %s SIM%u command token %u TPDU %u B (SMSC %u stripped); waiting for host ACK\n",
   mti==2?"status report":"message",in.sim+1,in.token,tl,skip);
  return;
 }
 /* A routed client exists but none asked for status reports (CommCenter's
  * WMS 0x32 omits TLV 0x10). QMI then leaves the report to the modem, which
  * acknowledges it itself. Without that RP-ACK the MD re-sends the report
  * (474: 8603 tokens 11..18) and the network holds every further MT on the
  * link -- only 1 of 4 concatenated segments ever arrived. ACK it locally;
  * the poll loop retires the slot once the reply TX completes. */
 if(mti==2&&routed&&!in.replying){
  if(in.ind){bzero(&in,sizeof(in));return;}
  if(plj110_md_mipc_message_reply(in.token,1,0)==1){
   in.replying=true;
   printf("PLJ110 SMS: SIM%u status report token %u not routed to host; local success ACK queued\n",in.sim+1,in.token);
   bzero(in.pdu,sizeof(in.pdu));
  }else in.next_delivery=plj110q_ms()+1000;
 }
}
static void plj110m_event(uint8_t *p,unsigned n,uint32_t token){
 if(!plj110w_wire(p,n))return; /* Bad commands stay owned, never success-ACKed. */
 unsigned mask=p[8]&((1u<<plj110_md_sim_count())-1),id=plj110q_u16(p+10);
 if(id==0x4601){
  unsigned result,ready;
  if(!plj110w_word(p,n,0,result)||result||!plj110w_byte(p,n,0x102,ready)||ready>1)return;
  for(unsigned sim=0;sim<plj110_md_sim_count();sim++)if(mask&(1u<<sim))plj110m_md_ready(sim,ready!=0);
  return; // Modem-ready is prerequisite, never proof of host config success.
 }
 if(id==0x4a01){
  /* RIL onHandleUrc 290e18..290ecc first dispatches tag100: only type0
   * owns CIREGU101 (0/1, NOT the query's 0..4 enumeration). Type1 is WFC;
   * type2/3 own account/URI/expiry/response, not this registration state.
   * The captured type2 expiry106=255 is NOT a service-capability mask. */
  unsigned type,state;
  if(!plj110w_byte(p,n,0x100,type)||type||!plj110w_byte(p,n,0x101,state)||state>1)return;
  for(unsigned sim=0;sim<plj110_md_sim_count();sim++)if(mask&(1u<<sim)){
   plj110m_sims[sim].reg_epoch++;plj110m_reg(sim,state?2:0);
  }
  return;
 }
 bool ind=false;
 if(!token){
  /* No-ack indications (4606 family) carry no MD command token. The
   * gated path synthesizes a host-side token from a bit31 namespace the
   * CMD inbox never issues, so WMS delivery and host-ACK matching work
   * unchanged while no MD reply is owed or attempted. STORE_STATUS is
   * evidence only: it proves the MD saved an MT SMS to DEVICE storage
   * instead of delivering it to the host. */
  if(!plj110m_ind_enabled()||(id!=0x4602&&id!=0x4603&&id!=0x4606))return;
  if(id==0x4603){
   unsigned flag=0;bool have=plj110w_byte(p,n,0x100,flag);
   plj110q_view ix=plj110w_tlv(p,n,0x101);
   unsigned index=ix.p&&ix.n>=2?(unsigned)(ix.p[0]|(ix.p[1]<<8)):0;
   for(unsigned sim=0;sim<plj110_md_sim_count();sim++)if(mask&(1u<<sim))
    printf("PLJ110 SMS IND: SIM%u store status flag %u index %u; no delivery change\n",
     sim+1,have?flag:0xffu,index);
   return;
  }
  static uint32_t ind_seq;
  token=0x80000000u|(++ind_seq&0xffffffu)|(id==0x4606?0x1000000u:0u);
  ind=true;
 }
 if(!token)return;
 if(mask!=1&&mask!=2)return;
 plj110q_view v={nullptr,0};unsigned mti=(id==0x8601||id==0x4602)?0:2;
 if(id==0x8601||id==0x4602){
  unsigned type=0xfe;bool have_type=plj110w_byte(p,n,0x100,type);
  if(id==0x8601&&(!have_type||type!=3)){
   static unsigned once;if(!once++)printf("PLJ110 SMS: non-CS command retained; type4/8105 encoding and ACK not mapped\n");return;}
  if(id==0x4602&&plj110m_diag_enabled())
   printf("PLJ110 SMS DIAG: 4602 SIM%u format %u; shared PDU_LIST extraction\n",mask==2?2u:1u,have_type?type:0xfeu);
  v=plj110w_tlv(p,n,0x8104);
  if(!v.p||v.n<11)return;
  unsigned full=1u+v.p[8]+v.p[2];
  if(full>v.n-8||!plj110m_pdu(v.p+8,full,0))return;
  v={v.p+8,full};
 }else if(id==0x8603||id==0x4606){
  v=plj110w_tlv(p,n,0x8100);
  bool valid=plj110m_pdu(v.p,v.n,2);
  printf("PLJ110 SMS DIAG: %04x SIM%u token %u status report valid %u\n",id,mask==2?2u:1u,token,valid?1u:0u);
  if(!valid)return;
 }
 else return;
 for(plj110m_incoming &in:plj110m_incoming_sms)if(!in.token){
  bzero(&in,sizeof(in));in.token=token;in.ind=ind;in.sim=mask==2?1:0;in.len=v.n;memcpy(in.pdu,v.p,v.n);
  plj110m_deliver(in,mti);return;
 }
 if(ind)printf("PLJ110 SMS IND: host inbox full; indication dropped, no MD ownership\n");
 else printf("PLJ110 SMS: host inbox full; MD command retained without ACK\n");
}
static bool plj110m_request(uint32_t local,uint32_t port,const uint8_t *req,unsigned len){
 unsigned service=port-PLJ110BB_PORT_BASE;if(service!=5&&service!=0x21)return false;
 if(plj110m_read_repeated_wire(local,PLJ110BB_NODE,port,req,len))return true;
 unsigned slot=local-CBQ_PORT_BASE,id=plj110q_u16(req+3),sim=plj110q_clients[slot].sim_slot;
 plj110m_client &c=plj110m_clients[slot];plj110m_sims[sim].wanted=true;
 uint16_t err=0;
 if(service==5&&id==0x4c){
  plj110q_view v=plj110q_tlv(req,len,1);
  if(len!=11||!v.p||v.n!=1||v.p[0]>=plj110_md_sim_count())err=PLJ110Q_ARG;
  else{
   /* DEL_CLIENT leaves physical sends, ACKs and delivered commands with
    * their original generation. Do not let those tombstones pin the SIM
    * route of a new allocation indefinitely. A diagnostic happens to
    * use slot zero but never belongs to the client on that port. */
   for(const plj110m_job &j:plj110m_jobs)if(j.op&&j.op!=PLJ110M_DIAG&&j.slot==slot&&
     plj110m_live(slot,j.generation))err=PLJ110Q_BUSY;
   for(const plj110m_incoming &in:plj110m_incoming_sms)if(in.token&&in.delivered&&in.slot==slot&&
     plj110m_live(slot,in.generation))err=PLJ110Q_BUSY;
   if(!err){plj110q_clients[slot].sim_slot=v.p[0];c.reg_next=0;plj110m_sims[v.p[0]].wanted=true;}
  }
 }else if(service==5&&id==1){
  /* 20H392 emits BOTH ReportMTMessage(10) and ReportMwiMessage(12).
   * Validate the entire patch before changing either subscription. MWI
   * subscription does not synthesize a voicemail state or IMS capability. */
  bool events=c.events,mwi=c.mwi_events;
  for(unsigned at=7;at<len;at+=3+plj110q_u16(req+at+1)){
   if((req[at]!=0x10&&req[at]!=0x12)||plj110q_u16(req+at+1)!=1||req[at+3]>1){err=PLJ110Q_ARG;break;}
   if(req[at]==0x10)events=req[at+3];else mwi=req[at+3];
  }
  if(!err){c.events=events;c.mwi_events=mwi;
   printf("PLJ110 SMS: SIM%u event subscription MT %u MWI %u\n",sim+1,events?1:0,mwi?1:0);}
 }else if(service==5&&id==0x47){
  bool ready=c.ready_ind;
  for(unsigned at=7;at<len;at+=3+plj110q_u16(req+at+1)){
   if(req[at]<0x10||req[at]>0x18||plj110q_u16(req+at+1)!=1||req[at+3]>1){err=PLJ110Q_ARG;break;}
   if(req[at]==0x13)ready=req[at+3];
  }
  /* These are subscriptions, not synthesized transport/MWI/storage state.
   * Only service-ready is currently produced; other events remain absent. */
  if(!err){bool was=c.ready_ind;c.ready_ind=ready;
   /* A client registering after host-ready (CommCenter restart/client
    * rotation) otherwise never sees the transition IND. Replay the
    * current real state once; this is not a synthesized ready. */
   if(ready&&!was&&plj110m_sims[sim].ready)plj110m_ready_ind(sim);}
 }else if(service==0x21&&id==0x22){
  bool reg=c.ims_ind;
  for(unsigned at=7;at<len;at+=3+plj110q_u16(req+at+1)){
   if(req[at]!=0x10||plj110q_u16(req+at+1)!=1||req[at+3]>1){err=PLJ110Q_UNSUPPORTED;break;}
   reg=req[at+3];
  }
  if(!err)plj110m_ims_subscribe(slot,sim,reg);
 }else if(service==5&&id==0x32){
  plj110q_view v=plj110q_tlv(req,len,1),reports=plj110q_tlv(req,len,0x10);uint8_t route[6]={};bool seen[6]={};
  if(!v.p||v.n<2||plj110q_u16(v.p)>6||v.n!=2+4u*plj110q_u16(v.p))err=PLJ110Q_ARG;
  if(!err)for(unsigned at=2;at<v.n;at+=4){
   unsigned cls=v.p[at+1];
   if(v.p[at]||cls>5||seen[cls]||v.p[at+2]!=0xff||(v.p[at+3]!=0&&v.p[at+3]!=2)){err=PLJ110Q_UNSUPPORTED;break;}
   seen[cls]=true;route[cls]=v.p[at+3];
  }
  if(reports.p&&(reports.n!=1||reports.p[0]!=1))err=PLJ110Q_UNSUPPORTED;
  if(len!=7+3+v.n+(reports.p?4:0))err=PLJ110Q_ARG;
  if(!err){memcpy(c.route,route,sizeof(route));c.route_mask=0;
   for(unsigned i=0;i<6;i++)if(seen[i])c.route_mask|=(uint8_t)(1u<<i);
   c.routes=true;c.status_reports=reports.p!=nullptr;}
 }else if(service==5&&id==0x33&&len==7){
  if(!c.routes)err=PLJ110Q_NOT_READY;
  else{
   uint8_t routes[2+4*6]={};unsigned n=2,count=0;
   for(unsigned i=0;i<6;i++)if(c.route_mask&(1u<<i)){
    routes[n++]=0;routes[n++]=(uint8_t)i;routes[n++]=0xff;routes[n++]=c.route[i];count++;
   }
   routes[0]=(uint8_t)count;plj110q_packet p(req);p.tlv(1,routes,n);
   if(c.status_reports)plj110m_number(p,0x10,1,1);p.send(local,port);return true;
  }
 }else if(service==5&&id==0x5c&&len==7){
  plj110m_ready_query(slot,sim,req);return true;
 }else if(service==5&&id==0x30&&len==7){
  if(!plj110m_sims[sim].ready||!plj110w_control_ready||!plj110_md_mipc_message_online())err=PLJ110Q_NOT_READY;
  else{plj110q_packet p(req);plj110m_number(p,1,1,1);p.send(local,port);return true;}
 }else if(service==5&&(id==0x31||id==0x22||id==0x23)){
  struct plj110ms_storage_request storage;unsigned decoded=plj110ms_storage_decode(req,len,&storage);
  if(decoded)err=decoded==PLJ110MS_ARG?PLJ110Q_ARG:PLJ110Q_UNSUPPORTED;
  /* Apple sends List31 during startup before the real host-ready CNF.
   * Accept validated bounded work into the existing per-SIM queue; poll
   * still requires THIS SIM's actual ready CNF before any native TX.
   * Do not synthesize an empty list or enqueue with an offline transport. */
  if(!err&&(!plj110w_control_ready||!plj110_md_mipc_message_online()))err=PLJ110Q_NOT_READY;
  if(plj110m_store_order==~0ull)err=PLJ110Q_BUSY;
  if(!err){
   plj110m_job *j=plj110m_new(storage.list?PLJ110M_LIST:storage.modify?PLJ110M_TAG:PLJ110M_READ,slot,sim,req,len);
   if(!j)err=PLJ110Q_BUSY;
   else if(!j->bridge_generation){bzero(j,sizeof(*j));err=PLJ110Q_NOT_READY;}
   else{
    j->store_order=++plj110m_store_order;j->follow=true;
    printf("PLJ110 SMS: SIM%u stored %s queued QMI txn %u; native per-SIM serialization\n",
     sim+1,storage.list?"list":storage.modify?"mark-read":"read",plj110q_u16(req+1));return true;
   }
  }
 }else if(service==5&&id==0x20){
  plj110q_view raw=plj110q_tlv(req,len,1),ims=plj110q_tlv(req,len,0x13);
  plj110q_view retry=plj110q_tlv(req,len,0x14),retry_id=plj110q_tlv(req,len,0x15);
  const bool is_retry=retry.p&&retry.n==1&&retry.p[0]==1;
  const bool has_retry_id=retry_id.p&&retry_id.n==4&&plj110q_u32(retry_id.p)<=255;
  if(!raw.p||raw.n<6||raw.p[0]!=6||plj110q_u16(raw.p+1)!=raw.n-3||!plj110m_pdu(raw.p+3,raw.n-3,1))err=PLJ110Q_ARG;
  for(unsigned at=7;at<len;at+=3+plj110q_u16(req+at+1))if(req[at]!=1&&
   !(req[at]==0x13&&plj110q_u16(req+at+1)==1&&req[at+3]==0)&&
   req[at]!=0x14&&req[at]!=0x15&&
   /* LinkTimer is a dedicated-channel reuse hint, not the SMS delivery
    * timeout. Leave MTK's native link lifetime unchanged; never resend. */
   !(req[at]==0x12&&plj110q_u16(req+at+1)==1&&req[at+3]<=1))err=PLJ110Q_UNSUPPORTED;
  if(ims.p&&(ims.n!=1||ims.p[0]))err=PLJ110Q_UNSUPPORTED;
  if(!err&&((retry.p&&(retry.n!=1||retry.p[0]>1))||
            (is_retry?!has_retry_id:retry_id.p!=nullptr)))err=PLJ110Q_ARG;
  if(err==PLJ110Q_UNSUPPORTED)plj110m_rawsend_reject_diag(sim,req,len);
  if(!err&&(!plj110m_sims[sim].ready||!plj110w_control_ready||!plj110_md_mipc_message_online()))err=PLJ110Q_NOT_READY;
  for(const plj110m_job &j:plj110m_jobs)if(j.op==PLJ110M_SEND&&j.sim==sim)err=PLJ110Q_BUSY;
  if(!err){
   plj110m_job *j=plj110m_new(PLJ110M_SEND,slot,sim,req,len);
   if(!j)err=PLJ110Q_BUSY;
   else if(!j->bridge_generation){bzero(j,sizeof(*j));err=PLJ110Q_NOT_READY;}
   else{
    plj110w_frame f(0x605,1u<<sim);f.byte(0x100,0);
    const unsigned pdu_offset=f.n+4;
    f.tlv(0x8101,raw.p+3,raw.n-3);
    if(is_retry&&f.good&&!plj110ms_submit_retry(f.p+pdu_offset,raw.n-3,plj110q_u32(retry_id.p))){
     bzero(j,sizeof(*j));plj110q_packet p(req,PLJ110Q_ARG);p.send(local,port);return true;
    }
    const bool report=f.good&&plj110ms_submit_report(f.p+pdu_offset,raw.n-3,
                                                plj110_arg("plj110_sms_srr",1)!=0);
    f.byte(0x102,(uint8_t)(raw.n-4-raw.p[3]));j->token=f.submit();
    if(j->token){printf("PLJ110 SMS: SIM%u send submitted token %llu QMI txn %u status report requested %u retry %u; waiting for modem CNF\n",
      sim+1,(unsigned long long)j->token,plj110q_u16(req+1),report?1u:0u,is_retry?1u:0u);return true;}
    bzero(j,sizeof(*j));err=PLJ110Q_BUSY;
   }
  }
 }else if(service==5&&id==0x37){
  if(plj110m_ack_repeated(local,PLJ110BB_NODE,port,req,len))return true;
  plj110q_view info=plj110q_tlv(req,len,1),failure=plj110q_tlv(req,len,0x11),ims=plj110q_tlv(req,len,0x12);
  if(!info.p||info.n!=6||info.p[4]!=1||info.p[5]>1)err=PLJ110Q_ARG;
  if(failure.p&&(failure.n!=2||info.n!=6||info.p[5]))err=PLJ110Q_ARG;
  uint8_t cause=0xff;
  if(!err&&failure.p){
   /* QMISMS sendAck writes RP memory-capacity=22, TP=0. Android's GSM
    * acknowledge expects a TP failure (23.040): memory-capacity is D3,
    * not 00 and not the RP enumeration. Other RP-only causes are unmapped. */
   if(failure.p[0]==0x16&&failure.p[1]==0)cause=0xd3;
   else if(failure.p[1]>=0x80)cause=failure.p[1];
   else err=PLJ110Q_UNSUPPORTED;
  }
  if(ims.p&&(ims.n!=1||ims.p[0]))err=PLJ110Q_UNSUPPORTED;
  for(unsigned at=7;at<len;at+=3+plj110q_u16(req+at+1))if(req[at]!=1&&req[at]!=0x11&&req[at]!=0x12)err=PLJ110Q_UNSUPPORTED;
  plj110m_incoming *owner=nullptr;
  if(!err)for(plj110m_incoming &in:plj110m_incoming_sms)if(in.token==plj110q_u32(info.p)&&in.delivered&&
   in.sim==sim&&in.slot==slot&&in.generation==plj110q_clients[slot].generation)owner=&in;
  if(!err&&(!owner||owner->replying))err=PLJ110Q_ARG;
  printf("PLJ110 SMS: host ACK SIM%u txn %u owner %u validation %u; no payload logged\n",
   sim+1,plj110q_u16(req+1),owner?1:0,err);
  if(!err){
   plj110m_job *j=plj110m_new(PLJ110M_ACK,slot,sim,req,len);
   if(!j)err=PLJ110Q_BUSY;
   else if(owner->ind){
    /* 4602/4606 owe no MD reply, but WMS37 is still a host request.
     * Reserve its generation-bound receipt before retiring the indication.
     * Queue pressure retries only that local receipt, never the PDU or TX. */
    if(!j->bridge_generation){bzero(j,sizeof(*j));err=PLJ110Q_NOT_READY;}
    else{
     j->token=owner->token;j->ack_done=true;bzero(owner,sizeof(*owner));
     plj110m_error(*j,0);if(j->answered)bzero(j,sizeof(*j));
     return true;
    }
   }else{
    int rc=j->bridge_generation?plj110_md_mipc_message_reply(owner->token,info.p[5],cause):0;
    if(rc==1){j->token=owner->token;owner->replying=true;
     printf("PLJ110 SMS: SIM%u command token %u host %s queued; waiting for physical ACK TX\n",
      sim+1,owner->token,info.p[5]?"ACK":"NACK");return true;}
    bzero(j,sizeof(*j));err=rc<0?PLJ110Q_ARG:PLJ110Q_NOT_READY;
   }
  }
 }else if((service==0x21&&id==0x20)||(service==5&&id==0x34)){
  if(len!=7)err=PLJ110Q_ARG;
  else{
   unsigned op=service==0x21?PLJ110M_REG:PLJ110M_SMSC;
   plj110m_job *j=plj110m_new(op,slot,sim,req,len);
   if(!j){
    if(!bb_plj110_read_identity(local,PLJ110BB_NODE,service))return true;
    err=PLJ110Q_BUSY;
   }else{
    if(!plj110w_control_ready||!(service==5?plj110_md_mipc_message_online():plj110_md_mipc_online()))err=PLJ110Q_NOT_READY;
    else if(op==PLJ110M_SMSC){
     /* iOS asks once during startup. Like Android checkSMSC, serialize the
      * read after this SIM's ready/config handshake rather than racing it. */
     j->deadline=plj110q_ms()+20000;return true;
    }else{
     plj110w_frame f(0xa04,1u<<sim);f.byte(0x100,0);j->reg_epoch=plj110m_sims[sim].reg_epoch;
     j->token=f.submit();if(j->token)return true;
     err=PLJ110Q_BUSY;
    }
    plj110m_error(*j,err);plj110m_read_retry(*j);return true;
   }
  }
 }else err=PLJ110Q_UNSUPPORTED;
 plj110m_reply(slot,service,req,err);return true;
}
static void plj110m_job_done(plj110m_job &j,const uint8_t *p,unsigned n){
 if(j.op==PLJ110M_DIAG){
  const unsigned expected=j.step?0x608:0x60c;unsigned result=1;
  bool known=plj110w_wire(p,n)&&plj110q_u16(p+10)==expected&&p[8]==(1u<<j.sim)&&plj110w_word(p,n,0,result);
  if(!known||result){
   printf("PLJ110 SMS DIAG: SIM%u %s known %u result 0x%x id 0x%04x tx %u; no retry\n",
    j.sim+1,j.step?"CMGR":"CPMS",known?1:0,result,known?(unsigned)plj110q_u16(p+10):0u,
    known?(unsigned)plj110q_u16(p+12):0u);
   plj110m_error(j,PLJ110Q_INTERNAL);return;
  }
  if(!j.step){
   const unsigned tags[5]={0x100,0x101,0x102,0x103,0x104},sizes[5]={4,2,2,2,1};
   unsigned values[5]={UINT32_MAX,0,0,0,0};
   for(unsigned i=0;i<5;i++){
    plj110q_view v=plj110w_tlv(p,n,tags[i]);if(!v.p||v.n!=sizes[i])continue;
    values[i]=0;for(unsigned k=0;k<v.n;k++)values[i]|=(unsigned)v.p[k]<<(8*k);
   }
   printf("PLJ110 SMS DIAG: SIM%u CPMS 100=%u 101=%u 102=%u 103=%u 104=%u\n",
    j.sim+1,values[0],values[1],values[2],values[3],values[4]);
   j.step=1;j.follow=true;j.token=0;return;
  }
  plj110q_view records={nullptr,0};unsigned count=0,type=UINT32_MAX,index=0;
  bool valid=plj110m_stored(p,n,records,count);
  if(valid&&count){plj110w_byte(p,n,0x100,type);index=plj110q_u16(records.p);}
  printf("PLJ110 SMS DIAG: SIM%u CMGR index1 valid %u count %u type %u index_match %u; payload not logged\n",
   j.sim+1,valid?1:0,count,type,valid&&count==1&&index==1?1:0);
  j.answered=true;j.follow=false;j.token=0;plj110m_sims[j.sim].diag_stage=2;return;
 }
 unsigned result=1;
 bool stored=plj110m_storage(j.op);
 bool known=plj110w_wire(p,n)&&plj110q_u16(p+10)==(stored?0x608:j.op==PLJ110M_SEND?0x606:j.op==PLJ110M_REG?0xa05:0x602)&&
  p[8]==(1u<<j.sim)&&plj110w_word(p,n,0,result);
 if(j.op==PLJ110M_SEND){
  /* Correlate the real 0606 with the submitted 0605 and WMS request.
   * Do not print TPDU, address, message reference or infer delivery. */
  printf("PLJ110 SMS: send CNF SIM%u token %llu QMI txn %u known %u result 0x%x; not delivery\n",
   j.sim+1,(unsigned long long)j.token,(unsigned)plj110q_u16(j.req+1),known?1:0,result);
 }
 if(!known||result){j.hold=(j.op==PLJ110M_SEND&&!known)||(j.op==PLJ110M_TAG&&j.step!=0);
  static unsigned diag_failures;
  if((stored||j.op==PLJ110M_SEND)&&diag_failures<16){
   diag_failures++;
   bool wire=plj110w_wire(p,n);
   printf("PLJ110 SMS DIAG: %s SIM%u op %u known %u result 0x%x id 0x%04x tx %u mask 0x%02x bytes %u tlvs",
    stored?"0608":"0606",j.sim+1,j.op,known?1:0,result,
    n>=16?(unsigned)plj110q_u16(p+10):0u,n>=16?(unsigned)plj110q_u16(p+12):0u,
    n>=16?(unsigned)p[8]:0u,n);
   /* Print short non-payload scalar TLV values (<0x8000, <=4B) only; never log PDU/address payloads. */
   for(unsigned at=16;wire&&at+4<=n;){
    unsigned raw_tag=plj110q_u16(p+at),tag=raw_tag&0x7fffu,k=plj110q_u16(p+at+2);
    if(k>n-at-4){printf(" %x/%u!",tag,k);break;}
    if(raw_tag<0x8000u&&k>0&&k<=4&&(j.op!=PLJ110M_SEND||tag==0||tag==0x106)){
     unsigned v=0;for(unsigned i=0;i<k;i++)v|=(unsigned)p[at+4+i]<<(8u*i);
     printf(" %x/%u=0x%x",tag,k,v);
    }else printf(" %x/%u",tag,k);
    at+=k?((k+11)&~7u):16;
   }
   printf("\n");
  }
  printf("PLJ110 SMS/IMS: operation %u SIM%u CNF known %u result %u\n",j.op,j.sim+1,known?1:0,result);
  plj110m_error(j,PLJ110Q_INTERNAL);return;}
 plj110q_packet response(j.req);
 if(j.op==PLJ110M_SEND){
  unsigned mr;if(!plj110w_byte(p,n,0x103,mr)){j.hold=true;plj110m_error(j,PLJ110Q_INTERNAL);return;}plj110m_number(response,1,mr,2);
  printf("PLJ110 SMS: SIM%u send CNF accepted by modem; NOT a delivery receipt\n",j.sim+1);
 }else if(j.op==PLJ110M_REG){
  unsigned type,state;
  if(!plj110w_byte(p,n,0x100,type)||type||!plj110w_byte(p,n,0x101,state)||state>4){plj110m_error(j,PLJ110Q_INTERNAL);return;}
  /* This RIL explicitly maps 2 -> registered, 3/4 -> not registered.
   * It passes through 0/1 without naming them; do not invent REGISTERING
   * from a numeric similarity to IMSA. State 1 remains unclassified. */
  if(j.reg_epoch!=plj110m_sims[j.sim].reg_epoch){plj110m_error(j,PLJ110Q_NOT_READY);return;}
  j.reg_epoch=++plj110m_sims[j.sim].reg_epoch;
  if(state==1){plj110m_sims[j.sim].reg_valid=false;plj110m_error(j,PLJ110Q_NOT_READY);return;}
  unsigned reg=state==2?2:0;plj110m_reg(j.sim,reg);plj110m_number(response,0x12,reg);
 }else if(stored){
  plj110q_view records={nullptr,0};unsigned count=0,type=0;
  if(!plj110m_stored(p,n,records,count)||
   (count&&(!plj110w_byte(p,n,0x100,type)||type!=3))){j.hold=j.op==PLJ110M_TAG&&j.step!=0;plj110m_error(j,PLJ110Q_INTERNAL);return;}
  if(j.op==PLJ110M_LIST){
   /* Bounded by the native frame, not a guessed SIM capacity. */
   uint8_t values[4+5*(PLJ110_MIPC_FRAME_MAX/264)]={};values[0]=(uint8_t)count;
   plj110q_view tag=plj110q_tlv(j.req,j.len,0x10);
   for(unsigned i=0;i<count;i++){
    const uint8_t *r=records.p+264*i;unsigned at=4+5*i;
    if(tag.p&&(r[3]^1u)!=tag.p[0]){bzero(values,sizeof(values));plj110m_error(j,PLJ110Q_INTERNAL);return;}
    values[at]=r[0];values[at+1]=r[1];values[at+4]=r[3]^1u;
   }
   response.tlv(1,values,4+5*count);bzero(values,sizeof(values));
   printf("PLJ110 SMS: SIM%u real stored list CNF count %u; no synthetic empty list\n",j.sim+1,count);
  }else{
   plj110q_view storage=plj110q_tlv(j.req,j.len,1);
   if(count!=1||plj110q_u16(records.p)!=plj110q_u32(storage.p+1)){
    j.hold=j.op==PLJ110M_TAG&&j.step!=0;plj110m_error(j,PLJ110Q_INTERNAL);return;}
   const uint8_t *r=records.p;unsigned full=1u+r[8]+r[2];uint8_t value[4+200]={};
   if(j.op==PLJ110M_TAG){
    if(r[3]>1){j.hold=j.step!=0;plj110m_error(j,PLJ110Q_UNSUPPORTED);return;}
    if(j.step==0){
     if(r[3]==0){
      if(j.answered||!plj110m_live(j.slot,j.generation)||plj110q_ms()>=j.deadline){plj110m_error(j,PLJ110Q_NOT_READY);return;}
      j.stored_len=full;memcpy(j.stored_pdu,r+8,full);j.step=1;j.follow=true;j.token=0;return;
     } // Already read: the requested tag is confirmed by a real native read.
    }else{
     if(full!=j.stored_len||memcmp(j.stored_pdu,r+8,full)||(j.step==2&&r[3]!=1)){
      j.hold=true;plj110m_error(j,PLJ110Q_INTERNAL);return;
     }
     if(j.step==1){j.step=2;j.follow=true;j.token=0;return;}
    }
    printf("PLJ110 SMS: SIM%u stored MT read tag verified by native readback; not application persistence proof\n",j.sim+1);
   }else{
    value[0]=r[3]^1u;value[1]=6;value[2]=(uint8_t)full;memcpy(value+4,r+8,full);
    response.tlv(1,value,4+full);bzero(value,sizeof(value));
    printf("PLJ110 SMS: SIM%u real stored read CNF; read tag unchanged\n",j.sim+1);
   }
  }
 }else{
  plj110q_view text=plj110w_tlv(p,n,0x8101);
  if(!text.p||text.n<2||text.n>23||text.p[text.n-1]||strnlen((const char *)text.p,text.n)!=text.n-1){plj110m_error(j,PLJ110Q_INTERNAL);return;}
  bool intl=text.p[0]=='+';unsigned start=intl?1:0,k=text.n-1-start;
  if(!k||k>20){plj110m_error(j,PLJ110Q_INTERNAL);return;}
  for(unsigned i=start;i<text.n-1;i++)if(text.p[i]<'0'||text.p[i]>'9'){plj110m_error(j,PLJ110Q_INTERNAL);return;}
  uint8_t value[24]={'1',(uint8_t)(intl?'4':'2'),(uint8_t)(intl?'5':'9'),(uint8_t)k};
  memcpy(value+4,text.p+start,k);response.tlv(1,value,k+4);bzero(value,sizeof(value));
 }
 if(j.op==PLJ110M_REG||j.op==PLJ110M_SMSC)plj110m_read_save(j,response);
 else if(plj110m_has_receipt(j.op))plj110m_terminal(j,response);
 else if(!j.answered&&!j.background&&plj110m_live(j.slot,j.generation))response.send(CBQ_PORT_BASE+j.slot,PLJ110BB_PORT_BASE+plj110m_service(j));
 bzero(response.p,sizeof(response.p));
}
/* 0a04 is strictly a read. Do not apply the send/ACK hold-until-CNF
 * rule to it: a lost confirmation would otherwise pin every subsequent
 * IMSA observer on this SIM, even after the QRTR client has gone. */
static void plj110m_reg_retire(plj110m_job &j){
 if(j.token)plj110_md_mipc_ims_registration_abandon(j.token);
 j.token=0;plj110m_read_retry(j);
}
static bool plj110m_reg_read_live(const plj110m_job &j){
 return !j.answered&&j.token&&plj110m_live(j.slot,j.generation)&&
  plj110q_clients[j.slot].sim_slot==j.sim&&j.reg_epoch==plj110m_sims[j.sim].reg_epoch&&
  plj110w_control_ready&&plj110_md_mipc_online()&&plj110q_ms()<j.deadline;
}
static void plj110m_reg_read_poll(plj110m_job &j,uint8_t *p,unsigned room){
 if(!plj110m_reg_read_live(j)){
  plj110m_error(j,PLJ110Q_NOT_READY);plj110m_reg_retire(j);return;
 }
 unsigned n=0;int taken=plj110_md_mipc_take(j.token,p,room,&n);
 if(!taken)return;
 if(taken==1&&plj110m_reg_read_live(j))plj110m_job_done(j,p,n);
 else plj110m_error(j,PLJ110Q_NOT_READY);
 if(taken==1){bzero(p,room);j.token=0;}
 plj110m_reg_retire(j);
}
/* WMS34 waits for host-ready, but after submission its SMSC read must
 * remain on that same ready epoch. A lost read is not a sent SMS or a
 * provisioning transaction; only this tagged request may be abandoned. */
static void plj110m_smsc_retire(plj110m_job &j){
 if(j.token)plj110_md_mipc_smsc_query_abandon(j.token);
 j.token=0;plj110m_read_retry(j);
}
static bool plj110m_smsc_current(const plj110m_job &j){
 return !j.answered&&plj110m_live(j.slot,j.generation)&&plj110q_clients[j.slot].sim_slot==j.sim&&
  plj110m_sims[j.sim].ready&&j.reg_epoch==plj110m_sims[j.sim].ready_epoch&&
  plj110w_control_ready&&plj110_md_mipc_message_online()&&plj110q_ms()<j.deadline;
}
static void plj110m_smsc_poll(plj110m_job &j,uint8_t *p,unsigned room){
 if(!j.token&&!j.answered&&plj110m_live(j.slot,j.generation)&&plj110q_ms()<j.deadline){
  if(!plj110m_sims[j.sim].ready||!plj110w_control_ready||!plj110_md_mipc_message_online())return;
  j.reg_epoch=plj110m_sims[j.sim].ready_epoch;
  if(plj110m_smsc_current(j)){
   plj110w_frame f(0x601,1u<<j.sim);f.byte(0x102,1);j.token=f.submit();
   if(!j.token)return;
  }
 }
 if(!j.token||!plj110m_smsc_current(j)){
  plj110m_error(j,PLJ110Q_NOT_READY);plj110m_smsc_retire(j);return;
 }
 unsigned n=0;int taken=plj110_md_mipc_take(j.token,p,room,&n);
 if(!taken)return;
 if(taken==1&&plj110m_smsc_current(j))plj110m_job_done(j,p,n);
 else plj110m_error(j,PLJ110Q_NOT_READY);
 if(taken==1){bzero(p,room);j.token=0;}
 plj110m_smsc_retire(j);
}
static void plj110m_del(unsigned slot){
 plj110m_ready_parks[slot].used=false; /* parked 0x5c dies with its client */
 bzero(&plj110m_clients[slot],sizeof(plj110m_clients[slot]));
 /* Sent SMS/ACK owners survive deletion and drain their late result. */
 for(plj110m_job &j:plj110m_jobs)if(j.op&&j.op!=PLJ110M_DIAG&&j.slot==slot){
  if(j.op==PLJ110M_REG){j.receipt_pending=false;plj110m_reg_retire(j);continue;}
  if(j.op==PLJ110M_SMSC){j.receipt_pending=false;plj110m_smsc_retire(j);continue;}
  if(j.op==PLJ110M_TAG&&j.step==1&&j.token)
   plj110_md_mipc_message_mark_read_abandon(j.token,j.slot,j.generation);
  j.answered=true;j.receipt_pending=false;j.receipt_len=0;bzero(j.receipt,sizeof(j.receipt));
 }
 /* A delivered no-ack indication has no physical owner or retained PDU.
  * Its departed client can never close it. Keep undelivered PDUs intact. */
 for(plj110m_incoming &in:plj110m_incoming_sms)
  if(in.ind&&in.delivered&&in.slot==slot)bzero(&in,sizeof(in));
 /* No successful auto-ACK on client loss. Commands remain bound to the old
  * generation, so a reused port/SIM cannot acknowledge someone else's SMS. */
}

/* plj110_sms_synth=<mask> (2026-11-28, docs/2026-11-28_sms-mt-commcenter-completion-plan.md
 * step 2; default off, diagnostic only): 5 s after SIMn host-ready, inject ONE
 * textbook SMS-DELIVER (SMSC +8613800250500, OA +8613800138000, GSM7 "hello",
 * no UDH) through plj110m_deliver's no-ack indication path: same frame build and
 * host-queue admission as a real MT, bit31 host token, no MD reply owed.
 * Verdict from the existing lines: "no-ack indication host ACK accepted" =
 * CommCenter ACKs a clean PDU (real PDU content is the gap); "host ACK still
 * absent" = independent of content (core response layer). */
static void plj110m_synth_poll(){
 static int mask=-1;static uint64_t ready_at[2];static bool done[2];
 if(mask<0)mask=plj110_arg("plj110_sms_synth",0)&3;
 if(!mask)return;
 static const uint8_t pdu[]={0x07,0x91,0x68,0x31,0x08,0x20,0x05,0x05,0xF0,
  0x04,0x0D,0x91,0x68,0x31,0x08,0x10,0x83,0x00,0xF0,0x00,0x00,
  0x62,0x11,0x82,0x21,0x00,0x00,0x23,0x05,0xE8,0x32,0x9B,0xFD,0x06};
 uint64_t now=plj110q_ms();
 for(unsigned sim=0;sim<plj110_md_sim_count()&&sim<2;sim++){
  if(!(mask&(1u<<sim))||done[sim]||!plj110m_sims[sim].ready)continue;
  if(!ready_at[sim]){ready_at[sim]=now;continue;}
  if(now<ready_at[sim]+5000)continue;
  done[sim]=true;
  if(!plj110m_pdu(pdu,sizeof(pdu),0)){printf("PLJ110 SMS SYNTH: SIM%u textbook PDU rejected by plj110m_pdu; not injected\n",sim+1);continue;}
  for(plj110m_incoming &in:plj110m_incoming_sms)if(!in.token){
   static uint32_t seq;
   bzero(&in,sizeof(in));in.token=0x80000000u|0x2000000u|(++seq&0xffffffu);in.ind=true;in.sim=sim;
   in.len=sizeof(pdu);memcpy(in.pdu,pdu,sizeof(pdu));
   printf("PLJ110 SMS SYNTH: SIM%u textbook SMS-DELIVER token %u (%u B) -> no-ack indication path\n",sim+1,in.token,in.len);
   plj110m_deliver(in,0);break;
  }
 }
}
static void plj110m_poll(){
 static uint8_t p[PLJ110_MIPC_FRAME_MAX];uint64_t now=plj110q_ms();
 if(!plj110w_control_ready||!plj110_md_mipc_message_online())plj110m_init_transport_loss();
 if(!plj110_md_mipc_online())for(unsigned sim=0;sim<plj110_md_sim_count();sim++){
  if(plj110m_sims[sim].md_known)plj110m_md_ready(sim,false);
  plj110m_sims[sim].reg_valid=false;
 }
 for(unsigned i=0;i<PLJ110M_INCOMING;i++){
  unsigned n=0;uint32_t token=0;int rc=plj110_md_mipc_message_event(p,sizeof(p),&n,&token);
  if(rc!=1)break;plj110m_event(p,n,token);bzero(p,sizeof(p));
 }
 for(plj110m_job &j:plj110m_jobs)if(j.op){
  if((j.op==PLJ110M_REG||j.op==PLJ110M_SMSC)&&j.receipt_pending){plj110m_read_retry(j);continue;}
  if(j.op==PLJ110M_REG){plj110m_reg_read_poll(j,p,sizeof(p));continue;}
  if(j.op==PLJ110M_SMSC){plj110m_smsc_poll(j,p,sizeof(p));continue;}
  if(plj110m_has_receipt(j.op)){
   plj110m_receipt_retry(j);
   if(j.answered&&!j.token&&!j.follow&&!j.hold&&!j.receipt_pending){bzero(&j,sizeof(j));continue;}
  }
  if(j.hold)continue;
  /* Host guard is not a delivery timeout or cancellation of MD side
   * effects. Reply once before taking a late result, then keep/drain every
   * sent MO/ACK token; no resend or second success for the timed-out txn. */
  if(!j.answered&&now>=j.deadline){plj110m_error(j,PLJ110Q_NOT_READY);
   printf("PLJ110 SMS/IMS: operation %u SIM%u timed out; sent token retained, no resend\n",j.op,j.sim+1);}
  if(j.op==PLJ110M_TAG&&j.step==1&&j.token&&
    (j.answered||now>=j.deadline||!plj110m_live(j.slot,j.generation)||!plj110w_control_ready||!plj110m_sims[j.sim].ready))
   plj110_md_mipc_message_mark_read_abandon(j.token,j.slot,j.generation);
  if(j.op==PLJ110M_DIAG&&!j.token){
   if(j.answered||now>=j.deadline){plj110m_error(j,PLJ110Q_NOT_READY);bzero(&j,sizeof(j));continue;}
   if(!plj110m_sims[j.sim].ready||!plj110w_control_ready||!plj110_md_mipc_message_online())continue;
   /* A queued diagnostic yields to storage work. Only its in-flight
    * token blocks that work until the native confirmation is drained. */
   if(plj110m_diag_storage_busy(j.sim,&j))continue;
   plj110w_frame f(j.step?0x607:0x60b,1u<<j.sim);
   if(j.step){
    const uint8_t index[2]={1,0};f.byte(0x100,3);f.byte(0x101,5);f.tlv(0x102,index,2);
    /* Diagnostic CMGR observes record shape only; preserve its read tag. */
    f.byte(0x103,1);f.byte(0x104,0);
   }
   j.token=f.submit();if(!j.token)continue;j.follow=false;
   printf("PLJ110 SMS DIAG: SIM%u %s submitted token %llu\n",j.sim+1,j.step?"CMGR":"CPMS",
    (unsigned long long)j.token);
  }
  if(plj110m_storage(j.op)&&!j.token){
   if(!j.follow||now>=j.deadline||j.answered||!plj110m_live(j.slot,j.generation)){
    plj110m_error(j,PLJ110Q_NOT_READY);
    if(j.op==PLJ110M_TAG&&j.step==2){j.hold=true;bzero(j.stored_pdu,sizeof(j.stored_pdu));}
    else {j.follow=false;if(!j.receipt_pending)bzero(&j,sizeof(j));}
    continue; // A lost/expired client may not start a delayed mutation.
   }
   if(plj110m_store_blocked(j)||!plj110m_sims[j.sim].ready||!plj110w_control_ready||!plj110_md_mipc_message_online())continue;
   j.token=plj110m_store_submit(j);
   if(!j.token)continue;
   j.follow=false;
   printf("PLJ110 SMS: SIM%u stored op %u step %u submitted QMI txn %u\n",j.sim+1,j.op,j.step,plj110q_u16(j.req+1));
  }
  unsigned n=0;
  if(j.op==PLJ110M_ACK){
   if(j.ack_done){
    // Pure host completion only: the native result was already consumed.
    // No MD API, PDU replay or transfer to a replacement client here.
    plj110m_error(j,j.ack_error);if(j.answered)bzero(&j,sizeof(j));continue;
   }
   int result=0,rc=plj110_md_mipc_message_reply_take((uint32_t)j.token,&result);
   if(rc==1){
    j.ack_done=true;
    // Native take can wait on the sleepable MD lock. Decide an as-yet
    // unanswered result after that wait, not solely at poll entry.
    const uint16_t terminal_error=result||(!j.answered&&!j.ack_reply_pending&&plj110q_ms()>=j.deadline)?PLJ110Q_NOT_READY:0;
    plj110m_error(j,terminal_error);
    printf("PLJ110 SMS: SIM%u command token %u ACK physical TX result %d; not durable storage proof\n",
     j.sim+1,(unsigned)j.token,result);
    for(plj110m_incoming &in:plj110m_incoming_sms)if(in.token==j.token){
     if(result)in.held=true;else bzero(&in,sizeof(in));
    }
    if(j.answered)bzero(&j,sizeof(j));continue;
   }
  }else{
   int taken=plj110_md_mipc_take(j.token,p,sizeof(p),&n);
   if(taken==-3){
    /* This request never reached writer selection. A TAG step2 still owns
     * the earlier physical mark-read until verification; do not release it. */
    plj110m_error(j,PLJ110Q_NOT_READY);j.token=0;
    printf("PLJ110 SMS: SIM%u operation %u step %u locally rejected before TX\n",j.sim+1,j.op,j.step);
    if(j.op==PLJ110M_TAG&&j.step==2){j.hold=true;bzero(j.stored_pdu,sizeof(j.stored_pdu));}
    else if(!j.receipt_pending)bzero(&j,sizeof(j));
    continue;
   }
   if(taken==-2){
    plj110m_error(j,PLJ110Q_INTERNAL);
    printf("PLJ110 SMS: SIM%u operation %u oversized CNF fully drained; no partial list\n",j.sim+1,j.op);
    if(j.op==PLJ110M_TAG&&j.step!=0){j.hold=true;bzero(j.stored_pdu,sizeof(j.stored_pdu));}
    else {j.token=0;if(!j.receipt_pending)bzero(&j,sizeof(j));}
    continue;
   }
   if(taken==1){
    /* take may wait for the MD lock: recheck after it returns, before
     * an MO/storage CNF can publish success or start a later TAG stage.
     * Still drain the actual result; a timed-out send is never retried. */
    if((j.op==PLJ110M_SEND||plj110m_storage(j.op))&&!j.answered&&plj110q_ms()>=j.deadline)
     plj110m_error(j,PLJ110Q_NOT_READY);
    plj110m_job_done(j,p,n);bzero(p,sizeof(p));
    if(j.hold){bzero(j.req+7,sizeof(j.req)-7);bzero(j.stored_pdu,sizeof(j.stored_pdu));
     printf("PLJ110 SMS: SIM%u ambiguous operation %u CNF; owner retained until boot, payload erased\n",j.sim+1,j.op);}
    else if(j.follow)continue;
    else {j.token=0;if(!j.receipt_pending)bzero(&j,sizeof(j));}continue;
   }
  }
 }
 plj110m_ims_poll(p,sizeof(p));
 plj110m_ims_feature_poll(p,sizeof(p));
 plj110m_factory_poll(p,sizeof(p));
 plj110m_ind_poll(p,sizeof(p));
 plj110m_init_poll(p,sizeof(p)); // Consume pending readiness INDs before submitting config.
 plj110m_mem_status_poll(p,sizeof(p));
 plj110m_ready_poll(); /* after init: flush parks, resend ready IND */
 plj110m_synth_poll();
 for(plj110m_incoming &in:plj110m_incoming_sms)if(in.token&&!in.held){
  if(in.delivered){
   if(!in.replying&&in.ack_wait&&now>=in.ack_wait){in.ack_wait=0;
    printf("PLJ110 SMS: SIM%u command token %u host ACK still absent after 30s client-live %u; ownership retained; host queue depth %d\n",
     in.sim+1,in.token,plj110m_live(in.slot,in.generation)?1:0,bb_plj110_sms_event_depth(CBQ_PORT_BASE+in.slot));}
  }else if(in.replying){int result=0;if(plj110_md_mipc_message_reply_take(in.token,&result)==1){
   if(result){in.held=true;printf("PLJ110 SMS: SIM%u command token %u discard ACK TX failed; retained without retry\n",in.sim+1,in.token);}
   else bzero(&in,sizeof(in));}}
  else plj110m_deliver(in,in.pdu[in.pdu[0]+1]&3);
 }
 for(unsigned slot=0;slot<CBQ_MAX_CLIENTS;slot++)if(plj110m_clients[slot].ims_ind&&now>=plj110m_clients[slot].reg_next&&plj110w_control_ready&&plj110_md_mipc_online()){
  unsigned sim=plj110q_clients[slot].sim_slot;bool pending=false;
  for(const plj110m_job &j:plj110m_jobs)if(j.op==PLJ110M_REG&&j.sim==sim&&j.token)pending=true;
  plj110m_clients[slot].reg_next=now+15000;if(pending)continue;
  uint8_t req[7]={0,0,0,0x20,0,0,0};plj110m_job *j=plj110m_new(PLJ110M_REG,slot,sim,req,7,true);
  if(j){plj110w_frame f(0xa04,1u<<sim);f.byte(0x100,0);j->reg_epoch=plj110m_sims[sim].reg_epoch;j->token=f.submit();if(!j->token)bzero(j,sizeof(*j));}
 }
 plj110m_diag_poll();
}

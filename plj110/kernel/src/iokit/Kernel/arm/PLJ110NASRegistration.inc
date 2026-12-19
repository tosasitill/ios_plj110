/* NAS03 indication registration and NAS45 host subscription binding are
 * local operations, not network registration/readiness. Retain the original
 * transaction/result until an actual host queue receipt; retry no MD command.
 * NAS45 has the original Apple 25s SendProxy guard; NAS03 has no invented timer. */
constexpr unsigned PLJ110R_PENDING=PLJ110Q_JOBS;
struct plj110r_reply {
 bool used,replay,bind;unsigned slot,sim,route,len;uint8_t mask,values;uint16_t error;
 uint64_t generation,bridge_generation,order,deadline;uint8_t req[PLJ110Q_REQ];
};
static plj110r_reply plj110r_pending[PLJ110R_PENDING],plj110r_completed[CBQ_MAX_CLIENTS];
static uint64_t plj110r_order;
static bool plj110r_local_live(const plj110r_reply &w){
 return w.slot<CBQ_MAX_CLIENTS&&plj110q_clients[w.slot].generation==w.generation&&
  plj110q_clients[w.slot].sim_slot==w.sim;
}
static bool plj110r_live(const plj110r_reply &w){
 return plj110r_local_live(w)&&w.bridge_generation&&
  bb_plj110_nas_registration_identity(CBQ_PORT_BASE+w.slot,PLJ110BB_NODE)==w.bridge_generation;
}
static void plj110r_del(unsigned slot){
 for(plj110r_reply &w:plj110r_pending)if(w.used&&w.slot==slot)bzero(&w,sizeof(w));
 if(slot<CBQ_MAX_CLIENTS)bzero(&plj110r_completed[slot],sizeof(plj110r_completed[slot]));
}
static bool plj110r_binding_busy(unsigned slot){
 for(const plj110r_reply &w:plj110r_pending)if(w.used&&w.slot==slot&&plj110r_local_live(w))return true;
 return false;
}
static bool plj110r_route_pending(unsigned slot){
 for(const plj110r_reply &w:plj110r_pending)if(w.used&&w.bind&&!w.error&&w.slot==slot&&
  w.route!=w.sim&&plj110r_local_live(w))return true;
 return false;
}
static void plj110r_rebound(unsigned slot){
 if(slot<CBQ_MAX_CLIENTS)bzero(&plj110r_completed[slot],sizeof(plj110r_completed[slot]));
}
static bool plj110r_indication_allowed(uint32_t local,unsigned sim,uint64_t generation,uint16_t id){
 const unsigned slot=local-CBQ_PORT_BASE;
 if(local<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS)return false;
 const plj110q_client &c=plj110q_clients[slot];
 return c.generation==generation&&c.sim_slot==sim&&
  (id==0x24?c.serving:id==0x4d?c.system:id==0x4f?c.signal:false);
}
static bool plj110r_repeated(uint32_t local,uint32_t node,uint32_t port,const uint8_t *req,unsigned len){
 const unsigned slot=local-CBQ_PORT_BASE;
 if(node!=PLJ110BB_NODE||port!=PLJ110BB_PORT_BASE+3||local<CBQ_PORT_BASE||slot>=CBQ_MAX_CLIENTS||
  !req||len<7||req[0]!=0||(plj110q_u16(req+3)!=3&&plj110q_u16(req+3)!=0x45))return false;
 const uint64_t bridge=bb_plj110_nas_registration_identity(local,node);
 for(plj110r_reply &w:plj110r_pending)if(w.used&&w.slot==slot&&plj110r_local_live(w)&&
  bridge&&w.bridge_generation==bridge&&plj110q_u16(w.req+1)==plj110q_u16(req+1)){
  if(w.len!=len||memcmp(w.req,req,len))
   printf("PLJ110 NAS: SIM%u msg %04x txn %u changed reuse rejected; original owner/result retained\n",w.sim+1,plj110q_u16(w.req+3),plj110q_u16(req+1));
  return true; // same-size comparison is bounded by the original validated request
 }
 plj110r_reply &w=plj110r_completed[slot];
 if(!w.used||!plj110r_local_live(w)||!bridge||w.bridge_generation!=bridge||
  plj110q_u16(w.req+1)!=plj110q_u16(req+1))return false;
 if(w.len!=len||memcmp(w.req,req,len))
  printf("PLJ110 NAS: SIM%u msg %04x txn %u changed completed reuse rejected; first result retained\n",w.sim+1,plj110q_u16(w.req+3),plj110q_u16(req+1));
 else w.replay=true; // reply only: never rebind, reapply flags or restart samples
 return true;
}
/* Caller has passed the generic framing/unique-TLV validator. Unknown tags
 * retain the existing accepted-but-unserved semantics, with no invented IND. */
static uint16_t plj110r_begin(unsigned slot,const uint8_t *req,unsigned len){
 uint8_t mask=0,values=0;char unserved[96];unsigned used=0;unserved[0]=0;
 for(unsigned i=7;i<len;i+=3+plj110q_u16(req+i+1)){
  const unsigned k=plj110q_u16(req+i+1);const uint8_t tag=req[i];
  if(tag==0x13||tag==0x18||tag==0x19||tag==0x25){
   if(k!=1||req[i+3]>1)return PLJ110Q_ARG;
   const uint8_t bit=tag==0x13?1:tag==0x18?2:tag==0x19?4:8;mask|=bit;if(req[i+3])values|=bit;
  }else if(used+8<sizeof(unserved))used+=(unsigned)snprintf(unserved+used,sizeof(unserved)-used," %02x",tag);
 }
 // A pending route change must not invalidate a newly accepted NAS03 owner.
 if(plj110r_route_pending(slot))return PLJ110Q_BUSY;
 const uint64_t bridge=bb_plj110_nas_registration_identity(CBQ_PORT_BASE+slot,PLJ110BB_NODE);
 if(!bridge)return PLJ110Q_NOT_READY;
 if(plj110r_order==UINT64_MAX)return PLJ110Q_BUSY; // never wrap FIFO order or retire the cache
 for(plj110r_reply &w:plj110r_pending)if(!w.used){
  bzero(&w,sizeof(w));w.used=true;w.slot=slot;w.sim=plj110q_clients[slot].sim_slot;
  w.generation=plj110q_clients[slot].generation;w.bridge_generation=bridge;
  w.len=len;w.mask=mask;w.values=values;w.order=++plj110r_order;memcpy(w.req,req,len);
  // Only successful new admission may retire a completed transaction cache.
  // Cached replies never occupy the bounded pending pool.
  plj110r_rebound(slot);
  static unsigned logged;if(used&&logged<8){logged++;
   printf("PLJ110 NAS: registration03 txn %u admitted; never indicated:%s (subscription awaits host receipt)\n",plj110q_u16(req+1),unserved);}
  return 0;
 }
 // Existing bounded admission boundary: BUSY is not a guaranteed queue receipt.
 return PLJ110Q_BUSY;
}
/* Caller validated the exact NAS45 tag01/u8 wire and checked existing NAS03
 * and NetworkName owners before a route change. Admission preserves the old
 * route; no query/token is cancelled or retargeted while receipt is pending. */
static uint16_t plj110r_bind(unsigned slot,const uint8_t *req,unsigned len,unsigned route){
 if(plj110r_route_pending(slot))return PLJ110Q_BUSY;
 const uint64_t bridge=bb_plj110_nas_registration_identity(CBQ_PORT_BASE+slot,PLJ110BB_NODE);
 if(!bridge)return PLJ110Q_NOT_READY;
 const uint64_t now=plj110q_ms();
 if(plj110r_order==UINT64_MAX||now>UINT64_MAX-25000)return PLJ110Q_BUSY;
 for(plj110r_reply &w:plj110r_pending)if(!w.used){
  bzero(&w,sizeof(w));w.used=w.bind=true;w.slot=slot;w.sim=plj110q_clients[slot].sim_slot;w.route=route;
  w.generation=plj110q_clients[slot].generation;w.bridge_generation=bridge;
  w.len=len;w.order=++plj110r_order;w.deadline=now+25000;memcpy(w.req,req,len);
  plj110r_rebound(slot);return 0;
 }
 return PLJ110Q_BUSY;
}
static bool plj110r_response(const plj110r_reply &w){
 plj110q_packet p(w.req,w.error);p.p[5]=(uint8_t)(p.n-7);p.p[6]=(uint8_t)((p.n-7)>>8);
 const unsigned room=CBQ_HDR+p.n;
 uint8_t *owned=p.good?static_cast<uint8_t *>(IOMallocData(room)):nullptr;
 const bool admitted=owned&&plj110r_local_live(w)&&
  bb_plj110_nas_registration_result(CBQ_PORT_BASE+w.slot,PLJ110BB_NODE,w.bridge_generation,p.p,p.n,owned,room,
   w.bind&&!w.error?w.deadline:0);
 if(!admitted&&owned){bzero(owned,room);IOFreeData(owned,room);}
 bzero(p.p,sizeof(p.p));return admitted;
}
static void plj110r_poll(){
 for(plj110r_reply &w:plj110r_pending)if(w.used&&!plj110r_live(w))bzero(&w,sizeof(w));
 for(unsigned slot=0;slot<CBQ_MAX_CLIENTS;slot++){
  plj110r_reply &cache=plj110r_completed[slot];
  if(cache.used&&!plj110r_live(cache))bzero(&cache,sizeof(cache));
  if(cache.used&&cache.replay){if(!plj110r_response(cache))continue;cache.replay=false;}
  plj110r_reply *first=nullptr;
  for(plj110r_reply &w:plj110r_pending)if(w.used&&w.slot==slot&&(!first||w.order<first->order))first=&w;
  if(!first)continue;
  if(first->bind&&!first->error&&plj110q_ms()>=first->deadline)first->error=PLJ110Q_NOT_READY;
  if(!plj110r_response(*first))continue;
  plj110q_client &c=plj110q_clients[slot];
  // The sole QMI thread also runs send/del callbacks. BB notifications only
  // complete host reads; host writes enqueue work for its NEXT poll, not reentry.
  // Only queue receipt grants the atomic patch. Untouched options use CURRENT
  // flags, not a stale admission snapshot from an earlier pending transaction.
  if(!first->error){
   if(first->bind){
    if(c.sim_slot!=first->route)c.ims_delivered=false;
    c.sim_slot=(uint8_t)first->route;
   }
   else{
    if(first->mask&1)c.serving=(first->values&1)!=0;
    if(first->mask&2)c.system=(first->values&2)!=0;
    if(first->mask&4)c.signal=(first->values&4)!=0;
    if(first->mask&8){
     c.ims_pref=(first->values&8)!=0;c.ims_host=c.ims_pref?first->bridge_generation:0;
     c.ims_delivered=false;
    }
   }
   c.next=0;
  }
  printf("PLJ110 NAS: SIM%u msg %04x txn %u result %u host queue receipt; route SIM%u serving %u system %u signal %u ims_pref %u (not network registration/ready)\n",
   first->sim+1,plj110q_u16(first->req+3),plj110q_u16(first->req+1),first->error,c.sim_slot+1,c.serving,c.system,c.signal,c.ims_pref);
  cache=*first;cache.sim=c.sim_slot;cache.deadline=0;cache.replay=false;bzero(first,sizeof(*first));
 }
}

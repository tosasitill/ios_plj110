/* PBM reads and NAS IMS policy share a public, generation-bound QMUX
 * queue receipt. A read count and its record IND must be committed together.
 * The cbq_private_message serializer only writes a frame. The owner check
 * below separately requires a live public allocation on the right service. */
static uint64_t plj110qr_host_locked(unsigned slot,unsigned service){
 if((service!=0x0c&&service!=3)||slot>=CBQ_MAX_CLIENTS)return 0;
 const cbq_client &c=bb_qmux.client[slot];
 const cbq_server *srv=cbq_server_find(&bb_qmux,service);
 return c.used&&!c.private_service&&!c.release_pending&&c.service==service&&
  c.channel<2&&srv&&srv->node==PLJ110BB_NODE?c.generation:0;
}
static uint64_t plj110qr_host(unsigned slot,unsigned service){
 if(!bb_lock)return 0;
 IOLockLock(bb_lock);uint64_t gen=plj110qr_host_locked(slot,service);IOLockUnlock(bb_lock);
 return gen;
}
struct plj110qr_sdu {
 bool ind;uint16_t txn,id,error;const uint8_t *tlv;unsigned n;
};
static bool plj110qr_deliver(unsigned slot,unsigned service,uint64_t host,uint64_t until,
                         const plj110qr_sdu &first,const plj110qr_sdu *next=nullptr){
 if(!bb_lock||!host||slot>=CBQ_MAX_CLIENTS||first.n>512||(!first.tlv&&first.n)||
    (next&&(!next->ind||next->n>512||!next->tlv)))return false;
 const unsigned count=next?2:1;
 unsigned lens[2]={CBQ_HDR+(first.ind?7u:14u)+first.n,next?CBQ_HDR+7u+next->n:0u};
 uint8_t *owned[2]={};
 bool ok=true;
 for(unsigned i=0;i<count;i++){
  owned[i]=static_cast<uint8_t *>(IOMallocData(lens[i]));
  if(!owned[i]){ok=false;break;}
 }
 if(ok){
  IOLockLock(bb_lock);
  const cbq_client &c=bb_qmux.client[slot];
  ok=plj110qr_host_locked(slot,service)==host&&(!until||plj110q_ms()<until);
  if(ok){
   bb_channel *ch=&bb_ch[c.channel==0?CBH_QMUX1:CBH_QMUX2];
   ok=ch->count<=BB_QUEUE-count;
   for(unsigned i=0;ok&&i<count;i++){
    const plj110qr_sdu &f=i?*next:first;
    ok=cbq_private_message(f.ind?CBQ_QMI_INDICATION:CBQ_QMI_RESPONSE,
     f.txn,f.id,service,c.cid,f.error,f.tlv,f.n,owned[i],lens[i])==lens[i];
   }
   if(ok){
    for(unsigned i=0;i<count;i++){
     ch->frames[(ch->head+ch->count++)%BB_QUEUE]={lens[i],owned[i]};
     ch->frames_out++;ch->bytes_out+=lens[i];
    }
    IOLockWakeup(bb_lock,ch,false);
    if(ch->reads_waiting&&bb_complete_call)thread_call_enter(bb_complete_call);
   }
  }
  IOLockUnlock(bb_lock);
 }
 if(!ok)for(unsigned i=0;i<count;i++)if(owned[i]){bzero(owned[i],lens[i]);IOFreeData(owned[i],lens[i]);}
 return ok;
}

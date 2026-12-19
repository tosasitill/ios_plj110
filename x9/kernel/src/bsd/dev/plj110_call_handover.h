/* Matching MD913258e6 / RIL37cef0 / Apple20H392 1f1ad380c.
 * This reports actual SRVCC events; it does NOT migrate call identities,
 * select a RAT/profile, turn on speech or synthesize a completed handover. */
#ifndef PLJ110_CALL_HANDOVER_H
#define PLJ110_CALL_HANDOVER_H
#include "plj110_call_wire.h"

struct plj110cw_handover {unsigned sim,native_state,ios_state;};
/* Publication ownership, not network/SRVCC state. Never coalesce repeated
 * START/COMPLETE: retain receive order until the host queue actually owns it.
 * Overflow is terminal for this subscription, not permission to lose a
 * middle event and continue. Explicit disable/new client can retire it. */
struct plj110cw_handover_queue {uint32_t last;unsigned count,blocked;uint8_t events[8];};
static inline int plj110cw_handover_queue_push(struct plj110cw_handover_queue *q,
                                          uint32_t floor,uint32_t sequence,unsigned state){
 if(!q||q->blocked)return -1;
 if(sequence<=floor)return 0;
 if(!sequence||sequence<=q->last||state<1||state>4||q->count>=8){q->blocked=1;return -1;}
 q->events[q->count++]=(uint8_t)state;q->last=sequence;return 1;
}
static inline void plj110cw_handover_queue_published(struct plj110cw_handover_queue *q){
 if(q&&!q->blocked){plj110cw_zero(q->events,sizeof(q->events));q->count=0;}
}
/* MD event jump9298f81c: EVENT3 -> tag115/u32, sourced from u8.
 * RIL37cfd4..37d020 passes values0..3 unchanged to notifySrvccState.
 * Android radio SrvccState: STARTED0/COMPLETED1/FAILED2/CANCELED3.
 * Apple193a040: START1/FAIL2/COMPLETE3/CANCEL4. Not numeric passthrough.
 * URC19f898..19f8a4 uses the same low-SIM converter as CMD19f978.
 * Return0 for other event classes, -1 for malformed SRVCC, 1 for SRVCC. */
static inline int plj110cw_handover(const uint8_t *p,unsigned n,struct plj110cw_handover *out){
 uint32_t event,state;
 if(!out||!plj110cw_frame(p,n,0x4902)||!plj110cw_word(p,n,0x100,&event))return -1;
 if(event!=3)return 0;
 unsigned low=p[8]&15;
 if((low!=1&&low!=2)||n!=32||!plj110cw_word(p,n,0x115,&state)||state>3)return -1;
 for(unsigned at=16;at<n;at+=8){
  unsigned tag=plj110cw_u16(p+at);
  if((tag!=0x100&&tag!=0x115)||plj110cw_u16(p+at+2)!=4)return -1;
 }
 static const uint8_t mapping[4]={1,3,2,4};
 out->sim=low-1;out->native_state=state;out->ios_state=mapping[state];return 1;
}
/* Apple handler19 constructs indication54, consumer1ac325c reads tag1,
 * parseV192ad18 consumes one byte. No QMI Result TLV in an indication. */
static inline unsigned plj110cw_handover_indication(uint8_t *out,unsigned room,unsigned state){
 if(!out||room<11||state<1||state>4)return 0;
 plj110cw_zero(out,11);out[0]=4;out[3]=0x54;out[5]=4;
 out[7]=1;out[8]=1;out[10]=(uint8_t)state;return 11;
}
#endif

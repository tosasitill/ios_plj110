/* PLJ110 outbound state provider. Full MD frames only, never logger prefixes.
 * RIL 37ca80 -> 268db0: 109 is ECPI, NOT RIL_CallState. Apple 1939f8c
 * names the corresponding CallEventStatus values. No approval/audio policy.
 * MO state uses per-SIM IND masks. MT and current-call control remain SIM2 only.
 * Kept freestanding so the transport and iOS owner share one implementation. */
#ifndef PLJ110_CALL_STATE_H
#define PLJ110_CALL_STATE_H
#include "plj110_call_wire.h"

/* MD8104/progress and8111/current are independent NUL-terminated numbers,
 * each at most128B including NUL. Their presentation is detail_info[0]
 * (8106/8114), NOT TYPE or VIDEO_CAP. Own the bytes: RX storage is reused.
 * Retaining native metadata is not permission to publish caller identity. */
struct plj110cw_number {uint8_t value[128];unsigned length;uint8_t presentation,valid;};
/* RIL388380: native0 -> Available0,1 -> Restricted1,2..4 -> Unavailable2.
 * Unlike the RIL's unknown fallback, do not make an unknown value public.
 * The caller must omit/reject identity when this returns0, and must not
 * publish value[] for Restricted/Unavailable. No inferred defaults. */
static inline int plj110cw_number_presentation(const struct plj110cw_number *number,unsigned *out){
 if(!number||!out||!number->valid||number->presentation>4)return 0;
 *out=number->presentation<2?number->presentation:2;return 1;
}
struct plj110cw_progress {
 uint32_t id,direction,mode,toa,flags,aux,event,cause;
 unsigned has_cause,valid;uint8_t mask;
 struct plj110cw_number number;
 uint8_t detail[408],pau[512];unsigned pau_length;
};
static inline int plj110cw_cstring(const uint8_t *v,unsigned k,unsigned bound){
 if(!v||!k||k>bound||v[k-1])return 0;
 for(unsigned i=0;i+1<k;i++)if(!v[i])return 0;
 return 1;
}
/* MD 913257b6: scalar 100/101/102/103/105/107/109, strings
 * 8104 <=128 and 810b <=512, opaque 8106 exactly408, optional10a/u32.
 * 8106 carries binary RIL information despite its USIR/string bit.
 * Validate the WHOLE frame before committing any ID or state. */
static inline int plj110cw_progress(const uint8_t *p,unsigned n,struct plj110cw_progress *out){
 struct plj110cw_progress c;const uint8_t *v;unsigned k;
 plj110cw_zero((uint8_t *)&c,sizeof(c));
 if(!out||!plj110cw_frame(p,n,0x4901)||!p[8]||(p[8]&(p[8]-1)))return 0;
 if(!plj110cw_word(p,n,0x100,&c.id)||!c.id||
    !plj110cw_word(p,n,0x101,&c.direction)||c.direction>255||
    !plj110cw_word(p,n,0x102,&c.mode)||c.mode>255||
    !plj110cw_word(p,n,0x103,&c.toa)||c.toa>255||
    !plj110cw_word(p,n,0x105,&c.flags)||!plj110cw_word(p,n,0x107,&c.aux)||
    !plj110cw_word(p,n,0x109,&c.event)||c.event>255||
    !plj110cw_tlv(p,n,0x8104,&v,&k)||!plj110cw_cstring(v,k,128)||
    !plj110cw_tlv(p,n,0x8106,&v,&k)||!v||k!=408||
    !plj110cw_tlv(p,n,0x810b,&v,&k)||!plj110cw_cstring(v,k,512))return 0;
 c.has_cause=0;c.cause=0;c.mask=p[8];
 if(!plj110cw_tlv(p,n,0x10a,&v,&k))return 0;
 if(v){if(k!=4)return 0;c.has_cause=1;c.cause=plj110cw_u32(v);if(c.cause>65535)return 0;}
 for(unsigned at=16;at<n;){
  unsigned tag=plj110cw_u16(p+at);
  if(tag!=0x100&&tag!=0x101&&tag!=0x102&&tag!=0x103&&tag!=0x8104&&
     tag!=0x105&&tag!=0x8106&&tag!=0x107&&tag!=0x109&&tag!=0x10a&&tag!=0x810b)return 0;
  at+=(plj110cw_u16(p+at+2)+11)&~7u;
 }
 /* Commit only after the complete frame, every TLV and optional cause
  * have passed validation. Never retain a pointer into a reusable inbox. */
 if(!plj110cw_tlv(p,n,0x8104,&v,&k))return 0;
 c.number.length=k-1;for(unsigned i=0;i<k;i++)c.number.value[i]=v[i];
 if(!plj110cw_tlv(p,n,0x8106,&v,&k))return 0;
 for(unsigned i=0;i<k;i++)c.detail[i]=v[i];
 c.number.presentation=v[0];c.number.valid=1;
 if(!plj110cw_tlv(p,n,0x810b,&v,&k))return 0;
 c.pau_length=k-1;for(unsigned i=0;i<k;i++)c.pau[i]=v[i];
 c.valid=1;*out=c;return 1;
}

/* Internal END metadata only, NOT a CallList/END publisher. Matching MD
 * IMS end and CEER both use imc_map_last_cause_to_ext_report911006ec;
 * CEER table929950d8[16] names CM_NORMAL_CALL_CLR. ECPI cause is retained
 * as u16 and emitted as10a/u32 by9132587e..94. Apple1f19fd3c8 names145
 * NORMAL_CALL_CLEARING; native16 is Unknown, not Apple's reason16.
 * Only a successful whole-progress parse grants provenance. Missing or
 * other causes stay unknown; never derive a call identity from0910. */
struct plj110cw_end_reason {unsigned known;uint16_t apple;};
static inline struct plj110cw_end_reason plj110cw_end_reason_metadata(const struct plj110cw_progress *c){
 struct plj110cw_end_reason r={0,0};
 if(c&&c->valid&&c->event==133&&c->mode==20&&c->has_cause&&c->cause==16){r.known=1;r.apple=145;}
 return r;
}

/* CallList46 (QMI VOICE 0x2E) indication encoder. Pure bytes only; never
 * submits, announces or approves. One ordinary-voice call, the measured SIM2
 * mode20 subset. SDU: [0]=4 ind, [1..2]=txn0, [3..4]=0x2e, [5..6]=TLV len;
 * CallList tag1 value = count/u8 + one 7-byte item. Item (parseField
 * 1f1929b2c straight copy; stride 7 proven by validateCallCollisionScenario
 * 1f1ac59bc reciprocal /7):
 *   +0 id, +1 CallEventStatus, +2 Call_Type=0 (ordinary voice; sendDialReq
 *      Normal1->0 / Emergency2->9 cross-check, consumer jump table 0/9 voice),
 *   +3 direction (MO1/MT2, callDirectionToString 1f03908b4),
 *   +4 CallTechnology, +5 multiparty=0 (admitted single call is non-multiparty:
 *      end/answer targets reject flags&1), +6 dead byte=0 (never consumed by
 *      the handler; encode 0 as proven-inert, not a semantic claim).
 * CallTechnology MUST be a proven value the caller supplies (tech_known);
 * no rat2->LTE4 cast and no Unknown placeholder (docs 495-506). Without a
 * proven technology the encoder returns 0 and publication does not fire.
 * END (status9) attaches CallEndReasonList tag14 {count1,id,reason/u16LE}
 * only when end_reason->known (apple145 NORMAL_CALL_CLEARING); an unknown
 * cause omits tag14, never Apple0 OFFLINE. No RemoteNumberList this round
 * (docs 443-453 number-merge boundary). States restricted to the reducer's
 * observed set {1 ORIGINATION,2 INCOMING,3 CONVERSATION,5 ALERTING,9 END}. */
static inline unsigned plj110cw_calllist(uint8_t *out,unsigned room,
                                    unsigned id,unsigned ios_state,unsigned direction,
                                    unsigned technology,unsigned tech_known,
                                    const struct plj110cw_end_reason *end_reason){
 unsigned reason=(ios_state==9&&end_reason&&end_reason->known)?1:0;
 unsigned size=reason?25:18;
 if(!out||room<size||!id||id>255||!tech_known||technology>7)return 0;
 if(ios_state!=1&&ios_state!=2&&ios_state!=3&&ios_state!=5&&ios_state!=9)return 0;
 if(direction!=1&&direction!=2)return 0;
 if(reason&&(!end_reason->apple||end_reason->apple>65535))return 0;
 plj110cw_zero(out,size);
 out[0]=4;plj110cw_put16(out+3,0x2e);plj110cw_put16(out+5,size-7);
 out[7]=1;plj110cw_put16(out+8,8);out[10]=1;
 out[11]=(uint8_t)id;out[12]=(uint8_t)ios_state;out[13]=0;
 out[14]=(uint8_t)direction;out[15]=(uint8_t)technology;out[16]=0;out[17]=0;
 if(reason){
  out[18]=0x14;plj110cw_put16(out+19,4);out[21]=1;out[22]=(uint8_t)id;
  plj110cw_put16(out+23,end_reason->apple);
 }
 return size;
}

/* Proven voice-registration networkType -> Apple CallTechnology codec for the
 * CallList46 item+4 byte. Input is the MIPC 042f/8100 response networkType
 * (value+1 u16LE; requestVoiceRegistrationState 30f8f0 sends a HEADER-ONLY
 * 042f, response forced 10 bytes, ldurh w8,[x22,#1] 30fa5c). The chain:
 *   convertCSNetworkType 2fd710 (实测 bit-mask) -> RIL voiceRat
 *   -> Apple RAT (语义对应, 推断: no binary converts Android voiceRat to Apple
 *      RAT because Apple only consumes QMI; 16->0,3->2,6->3,8->4,13->9,14->7,20->10)
 *   -> asWirelessTechnology 1f03304ac (实测 table 1f03c27c4)
 *   -> convertWirelessTechnologyToCallTechnology 1f03921e8 (实测: WT4->CT2 GSM,
 *      WT8->CT1 CDMA, WT0x20->CT4 LTE, else incl 0/0x28/0x80 ->CT6).
 * NOTE the WT4->CT2 direction (an earlier note had it reversed; corrected from
 * bytes, WT4 string is "GSM/UMTS" 1f03e86e5). CT6 for NR(32768, WT0x80) and for
 * unknown/no-service is the REAL measured mapping result, NOT an Unknown
 * placeholder bypassing the source (docs 495-506). Collapsed table (q7-tech-
 * tables.txt): LTE{4096,8192,16384}->4; NR 32768->6; 1xRTT/EVDO{256,512}->1;
 * GSM{1,2}/EHRPD 1024/UMTS{4,8,16,24,32,48,64,72,96,136,152,160,176,200,224}->2;
 * else->6. Pure codec: the caller MUST own a real queried networkType; this
 * never invents one and is never called without a populated registration cache. */
static inline int plj110cw_calltechnology(unsigned networkType,unsigned *ct){
 if(!ct)return 0;
 if(networkType==4096||networkType==8192||networkType==16384){*ct=4;return 1;}
 if(networkType==32768){*ct=6;return 1;}
 if(networkType==256||networkType==512){*ct=1;return 1;}
 if(networkType==1||networkType==2||networkType==1024){*ct=2;return 1;}
 if(networkType==4||networkType==8||networkType==16||networkType==24||networkType==32||
    networkType==48||networkType==64||networkType==72||networkType==96||networkType==136||
    networkType==152||networkType==160||networkType==176||networkType==200||networkType==224){*ct=2;return 1;}
 *ct=6;return 1;
}

/* Raw identity from the last accepted WHOLE progress, scoped by the
 * enclosing MO/MT epoch and revision. Keep all sources before the MD inbox
 * and observer erase RX bytes; neither a borrowed pointer nor an unrelated
 * current snapshot may fill this owner. RIL26931c/269c44 ->26e000 merges
 * PAU/ECPI/existing number conditionally using additional slot status.
 * Therefore this is NOT its normalized display number: an empty8104 must
 * not silently reuse old availability/TOA, and PAU parsing is unimplemented.
 * Opaque detail is retained, not interpreted beyond its known byte0.
 * Restricted/unavailable/unknown presentation still forbids disclosure. */
struct plj110cw_progress_identity {
 struct plj110cw_number number;
 uint32_t toa;unsigned known,pau_length;
 uint8_t detail[408],pau[512];
};
static inline void plj110cw_progress_identity_commit(struct plj110cw_progress_identity *out,
                                                 const struct plj110cw_progress *c){
 plj110cw_zero((uint8_t *)out,sizeof(*out));
 /* Legacy hand-built reducer objects retain state admission but cannot
  * carry raw-identity provenance from a previous accepted revision. */
 if(!c->valid||!c->number.valid)return;
 out->number=c->number;out->toa=c->toa;out->pau_length=c->pau_length;
 for(unsigned i=0;i<sizeof(out->detail);i++)out->detail[i]=c->detail[i];
 for(unsigned i=0;i<sizeof(out->pau);i++)out->pau[i]=c->pau[i];
 out->known=1;
}

/* Unknown idle != known empty. A status stream cannot prove there are no
 * other calls. count_known comes ONLY from a complete GET_STATUS snapshot.
 * An ended identity is retained until a NEW130, never revived by late6.
 * No u32->u8 truncation, no artificial ID allocator or CNF-derived ID. */
struct plj110cw_outbound_state {
 uint64_t epoch,revision;
 uint32_t native_id,event,flags,mode,cause;
 unsigned ios_state,has_cause,seen,ended,blocked,count_known,native_count,sim;
 struct plj110cw_end_reason end_reason;
 struct plj110cw_progress_identity identity;
};
static inline void plj110cw_outbound_invalidate(struct plj110cw_outbound_state *s){
 s->count_known=0;
 if(s->revision==UINT64_MAX)s->blocked=1;else s->revision++;
}
static inline int plj110cw_outbound_apply(struct plj110cw_outbound_state *s,
                                     const struct plj110cw_progress *c){
 if(!s||!c||!c->id||s->blocked)return -1;
 if(c->mask!=1&&c->mask!=2)return 0; /* live AT capture proves per-SIM IND masks, not CMD20 */
 const unsigned evsim=c->mask==2?1:0;
 if(c->event==130){
  if(c->direction||c->mode!=0){s->blocked=1;return -1;}
  if(s->seen&&!s->ended){
   if(s->sim!=evsim)return 0; /* the other SIM's call is not this epoch */
   if(s->native_id==c->id&&s->event==130)return 0;
   s->blocked=1;return -1;
  }
  if(s->epoch==UINT64_MAX||s->revision==UINT64_MAX){s->blocked=1;return -1;}
  s->epoch++;s->native_id=c->id;s->sim=evsim;s->seen=1;s->ended=0;s->ios_state=1;
 }else{
  /* A foreign/unsupported event invalidates completeness but cannot adopt
   * an arbitrary ID as our MO, or complete a pending dial with it. */
  if(s->seen&&s->sim!=evsim)return 0; /* foreign-SIM progress cannot poison this epoch */
  if(!s->seen||s->native_id!=c->id){s->count_known=0;s->blocked=1;return -1;}
  if(c->direction||(c->mode!=20&&c->mode!=0)){s->blocked=1;return -1;}
  if(c->event==129)return 0; /* RIL handleCallProgressIndicationMessage ignores ECPI 129 */
  if(s->ended){
   if(c->event==2||c->event==132||c->event==6||c->event==133)return 0;
   s->count_known=0;s->blocked=1;return -1;
  }
  if(c->event==2){if(s->ios_state!=1&&s->ios_state!=5){s->blocked=1;return -1;}s->ios_state=5;}
  else if(c->event==132||c->event==6)s->ios_state=3;
  else if(c->event==133){s->ios_state=9;s->ended=1;}
  else{s->blocked=1;return -1;}
 }
 if(s->revision==UINT64_MAX){s->blocked=1;return -1;}
 s->revision++;s->event=c->event;s->flags=c->flags;s->mode=c->mode;
 s->has_cause=c->has_cause;s->cause=c->cause;
 /* Only accepted events reach this commit; late/foreign/rejected END
  * cannot rewrite metadata. Accepted NEW130 clears the prior epoch. */
 s->end_reason=plj110cw_end_reason_metadata(c);
 plj110cw_progress_identity_commit(&s->identity,c);
 /* Even END133 does not prove global emptiness. Query again for that. */
 s->count_known=0;return 1;
}
static inline int plj110cw_outbound_id(const struct plj110cw_outbound_state *s,unsigned *id){
 if(!s||!id||s->blocked||!s->seen||s->ended||!s->native_id||s->native_id>255)return 0;
 *id=(unsigned)s->native_id;return 1;
}

/* Incoming identity is provided by the complete CMD, not by ANSWER_CNF.
 * Actual SIM2 capture: CMD22/id1/seq100/mode20 -> ECPI0/direction1 ->
 * 132/6 ->133. RIL2686ec..268784 adopts the CMD's real id for IMS;
 * 269910..269918 sets ACTIVE3, 2695e0..2695f8 sets END8/removes.
 * Apple1939f8c names INCOMING2/CONVERSATION3/END9. CMD alone is a
 * pending identity, NOT an iOS incoming state, an approval, or an answer.
 * Keep this independent of the MO join so an MT can never complete DIAL.
 * No global call count or permission to target empty ANSWER is inferred. */
struct plj110cw_inbound_state {
 uint64_t epoch,revision;
 uint32_t native_id,sequence,event,flags,mode,cause;
 unsigned pending,seen,ended,blocked,ios_state,has_cause;
 struct plj110cw_end_reason end_reason;
 struct plj110cw_progress_identity identity;
 uint16_t txid;uint8_t mask,response_mask,sim;
};
static inline int plj110cw_inbound_begin(struct plj110cw_inbound_state *s,
                                    const struct plj110cw_incoming *c){
 if(!s||!c||s->blocked||!c->call_id)return -1;
 /* Only the observed ordinary SIM2 IMS mode20 subset; route codec can
  * decode SIM1 without asserting its state/voice profile here. */
 if(c->sim!=1)return 0;
 if(c->mode!=20||c->evoltesi_flow||s->pending||(s->seen&&!s->ended)||
    (s->seen&&s->sequence==c->sequence)||s->revision==UINT64_MAX){s->blocked=1;return -1;}
 s->native_id=c->call_id;s->sequence=c->sequence;s->txid=c->txid;
 s->mask=c->mask;s->response_mask=c->response_mask;s->sim=c->sim;
 s->pending=1;s->seen=s->ended=s->ios_state=s->has_cause=0;
 s->end_reason.known=0;s->end_reason.apple=0;
 plj110cw_zero((uint8_t *)&s->identity,sizeof(s->identity));
 s->event=s->flags=s->cause=0;s->mode=c->mode;s->revision++;return 1;
}
static inline int plj110cw_inbound_apply(struct plj110cw_inbound_state *s,
                                    const struct plj110cw_progress *c){
 if(!s||!c||s->blocked||!c->id)return -1;
 if(c->mask!=2||c->direction!=1)return 0;
 if(c->mode!=20||s->native_id!=c->id||(!s->pending&&!s->seen)){s->blocked=1;return -1;}
 if(c->event==129)return 0;
 if(s->ended){
  /* Late progress never creates a new epoch or resurrects an ended id. */
  if(c->event==0||c->event==132||c->event==6||c->event==133)return 0;
  s->blocked=1;return -1;
 }
 if(c->event==0){
  if(s->seen){
   if(s->ios_state==2)return 0;
   s->blocked=1;return -1; /* do not regress ACTIVE to INCOMING */
  }
  if(!s->pending||s->epoch==UINT64_MAX){s->blocked=1;return -1;}
  s->epoch++;s->pending=0;s->seen=1;s->ios_state=2;
 }else if(c->event==133){
  if(!s->seen){s->blocked=1;return -1;} /* unobserved pre-ECPI0 cancellation */
  s->pending=0;s->seen=1;s->ended=1;s->ios_state=9;
 }else if(c->event==132||c->event==6){
  if(!s->seen){s->blocked=1;return -1;}
  s->ios_state=3;
 }else{s->blocked=1;return -1;}
 if(s->revision==UINT64_MAX){s->blocked=1;return -1;}
 s->revision++;s->event=c->event;s->flags=c->flags;
 s->has_cause=c->has_cause;s->cause=c->cause;
 /* The CMD owns this MT identity; only its accepted complete END can
  * attach the mapped reason. A late133 cannot fill an unknown END. */
 s->end_reason=plj110cw_end_reason_metadata(c);
 plj110cw_progress_identity_commit(&s->identity,c);return 1;
}
static inline int plj110cw_inbound_id(const struct plj110cw_inbound_state *s,unsigned *id){
 if(!s||!id||s->blocked||s->pending||!s->seen||s->ended||!s->native_id||s->native_id>255)return 0;
 *id=(unsigned)s->native_id;return 1;
}

/* MIPC arrays are descriptors + individually tagged elements, NOT count*u32.
 * libmipc add_array12310 / add_idx12420; MD9141b68a/9141b77c.
 * Descriptor: len0, reserved[8]=0, base/u16, count/u16. */
struct plj110cw_array {unsigned tag,base,count;};
static inline int plj110cw_array(const uint8_t *p,unsigned n,unsigned tag,unsigned count,
                            struct plj110cw_array *out){
 const uint8_t *v;unsigned k;
 if(!out||!plj110cw_tlv(p,n,tag,&v,&k))return 0;
 if(!count)return !v; /* add_array(size0) produces no descriptor */
 if(!v||k||plj110cw_u32(v)||plj110cw_u32(v+4)||plj110cw_u16(v+10)!=count)return 0;
 unsigned base=plj110cw_u16(v+8),low=base&0x7fff;
 if((base&0x8000)!=(tag&0x8000)||!low||count>0x8000-low)return 0;
 out->tag=tag;out->base=base;out->count=count;return 1;
}
struct plj110cw_current_call {
 uint32_t id,direction,mode,state,number_type,toa,rat,flags,aux;
 struct plj110cw_number number;
};
#define PLJ110_CW_CURRENT_MAX 7u
struct plj110cw_current {uint32_t result,count;struct plj110cw_current_call calls[PLJ110_CW_CURRENT_MAX];};
/* MD9131d574..d86c, RIL385180. MD includes IMS-mode records; the RIL's
 * later filtering of modes20..39 is a CS consumer policy, NOT missing data.
 * Result failure does not contain a usable snapshot or invent count0. */
static inline int plj110cw_current(const uint8_t *p,unsigned n,struct plj110cw_current *out){
 struct plj110cw_current c;struct plj110cw_array a[11];const uint8_t *v;unsigned k;
 const unsigned tags[11]={0x10b,0x10c,0x10d,0x10e,0x10f,0x110,0x8111,0x112,0x113,0x8114,0x115};
 plj110cw_zero((uint8_t *)&c,sizeof(c));
 if(!out||!plj110cw_frame(p,n,0x90a)||!plj110cw_word(p,n,0,&c.result))return 0;
 /* The MD producer unconditionally writes result AND count, also on error.
  * Validate its arrays but never use a failed result as an idle snapshot. */
 if(!plj110cw_word(p,n,0x100,&c.count)||c.count>PLJ110_CW_CURRENT_MAX)return 0;
 for(unsigned j=0;j<11;j++)if(!plj110cw_array(p,n,tags[j],c.count,&a[j]))return 0;
 for(unsigned i=0;i<c.count;i++){
  uint32_t words[11]={0};
  for(unsigned j=0;j<11;j++){
   if(!plj110cw_tlv(p,n,a[j].base+i,&v,&k)||!v)return 0;
   if(j==6){if(!plj110cw_cstring(v,k,128))return 0;
    c.calls[i].number.length=k-1;for(unsigned byte=0;byte<k;byte++)c.calls[i].number.value[byte]=v[byte];}
   else if(j==9){if(k!=408)return 0;c.calls[i].number.presentation=v[0];c.calls[i].number.valid=1;}
   else{if(k!=4)return 0;words[j]=plj110cw_u32(v);}
  }
  struct plj110cw_current_call *r=&c.calls[i];
  r->id=words[0];r->direction=words[1];r->mode=words[2];r->state=words[3];
  /* MD records:10f is NUMBER_TYPE (record+17/u8),112 is CALL_RAT
   * (record+99/u8). Multiparty is113/TYPE bit0, NOT NUMBER_TYPE.
   * RIL385494..4a4 ->3855a0/5bc retains the full TYPE word first. */
  r->number_type=words[4];r->toa=words[5];r->rat=words[7];r->flags=words[8];r->aux=words[10];
  if(!r->id||r->direction>255||r->mode>255||r->state>5||r->number_type>255||r->toa>255||r->rat>255)return 0;
  for(unsigned prev=0;prev<i;prev++)if(c.calls[prev].id==r->id)return 0;
 }
 /* Every tag is a scalar, known descriptor or a referenced element.
  * Reject aliases/overlapping ranges, orphan elements and extra fields. */
 for(unsigned at=16;at<n;){
  unsigned tag=plj110cw_u16(p+at),hits=tag==0||tag==0x100;
  for(unsigned j=0;j<11;j++){
   if(tag==tags[j])hits++;
   if(c.count&&tag>=a[j].base&&tag-a[j].base<c.count)hits++;
  }
  if(hits!=1)return 0;
  unsigned z=plj110cw_u16(p+at+2);at+=z?((z+11)&~7u):16;
 }
 *out=c;return 1;
}
/* A hangup targets a real observed MO epoch AND a complete owned current
 * snapshot. Current states ACTIVE0/DIALING2/ALERTING3 are the RIL enum
 * (RIL386180); ECPI130 maps to ORIGINATION1 and RIL DIALING2
 * (RIL268db0/199ee0). No wildcard, inferred count, default ID or MT here.
 * The snapshot revision is copied again and checked at writer selection. */
struct plj110cw_end_target {uint64_t epoch,revision;uint32_t native_id;unsigned sim,direction;};
static inline int plj110cw_end_target(const struct plj110cw_outbound_state *s,
                                  const struct plj110cw_current *c,
                                  struct plj110cw_end_target *out){
 unsigned id;
 /* plj110mc_current admits only the SIM2 query. Never relabel a SIM1
  * progress epoch as SIM2 just because the two local call IDs coincide. */
 if(!out||!s||!c||s->sim!=1||!plj110cw_outbound_id(s,&id)||!s->epoch||
    !s->count_known||s->native_count!=1||c->result||c->count!=1||
    (s->mode!=20&&s->mode!=0))return 0;
 const struct plj110cw_current_call *r=&c->calls[0];
 if(r->id!=id||r->direction||(r->mode!=20&&r->mode!=0)||(r->flags&1u)||
    !((s->ios_state==1&&r->state==2)||
      (s->ios_state==5&&r->state==3)||
      (s->ios_state==3&&r->state==0)))return 0;
 out->epoch=s->epoch;out->revision=s->revision;out->native_id=id;out->sim=1;out->direction=0;return 1;
}
/* MT hangup targets the complete CMD identity after observed ECPI132/6
 * (CONVERSATION3). The owned snapshot must hold exactly that one call:
 * id/direction1/mode20 match, not multiparty. The snapshot state byte is
 * validated by plj110cw_current but NOT interpreted: no MD 090a state value
 * for an MT call has been captured, so no state pair is invented here.
 * Ending while still INCOMING is a different, unobserved Android action. */
static inline int plj110cw_end_target_inbound(const struct plj110cw_inbound_state *s,
                                          const struct plj110cw_current *c,
                                          struct plj110cw_end_target *out){
 unsigned id;
 if(!out||!s||!c||!plj110cw_inbound_id(s,&id)||!s->epoch||s->ios_state!=3||
    c->result||c->count!=1)return 0;
 const struct plj110cw_current_call *r=&c->calls[0];
 if(r->id!=id||r->direction!=1||r->mode!=20||(r->flags&1u))return 0;
 out->epoch=s->epoch;out->revision=s->revision;out->native_id=id;out->sim=1;out->direction=1;return 1;
}
/* ANSWER targets the same owned MT identity while still INCOMING2 (ECPI0
 * observed, never ended). Android capture: ECPI0 -> 0907{} -> 0908/result0.
 * Single owned count plus id/direction/mode match; state byte uninterpreted
 * for the same missing-sample reason as the MT end target above. */
static inline int plj110cw_answer_target(const struct plj110cw_inbound_state *s,
                                     const struct plj110cw_current *c,
                                     struct plj110cw_end_target *out){
 unsigned id;
 if(!out||!s||!c||!plj110cw_inbound_id(s,&id)||!s->epoch||s->ios_state!=2||
    c->result||c->count!=1)return 0;
 const struct plj110cw_current_call *r=&c->calls[0];
 if(r->id!=id||r->direction!=1||r->mode!=20||(r->flags&1u))return 0;
 out->epoch=s->epoch;out->revision=s->revision;out->native_id=id;out->sim=1;out->direction=1;return 1;
}
static inline int plj110cw_end_matches(const struct plj110cw_end_target *a,
                                   const struct plj110cw_end_target *b){
 return a&&b&&a->epoch==b->epoch&&a->revision==b->revision&&
        a->native_id==b->native_id&&a->sim==b->sim&&a->direction==b->direction;
}
/* Join a single explicitly admitted DIAL with BOTH its owned0902 and the
 * next observed MO epoch on the original SIM. Capture's0902 has no ID. Caller retains its real
 * transport token independently through timeout/client loss/late CNF.
 * No fallback to ID1, no casting an out-of-range native ID, no retry. */
struct plj110cw_dial_join {uint64_t epoch_floor,token;unsigned started,confirmed,failed,sim;uint32_t cnf_result;};
static inline int plj110cw_dial_join_begin(struct plj110cw_dial_join *j,
                                      const struct plj110cw_outbound_state *s,
                                      const struct plj110cw_dial_profile *profile){
 if(!j||!s||j->started||!plj110cw_dial_profile_valid(profile)||s->blocked||
    !s->count_known||s->native_count||(s->seen&&!s->ended)||s->epoch==UINT64_MAX)return 0;
 j->epoch_floor=s->epoch;j->sim=profile->sim;j->token=0;j->started=1;j->confirmed=j->failed=0;j->cnf_result=0;return 1;
}
/* Existing MD owner allocates token=txid in1..65534; bind only its accepted
 * token, not a transaction supplied by iOS or parsed from an indication. */
static inline int plj110cw_dial_join_sent(struct plj110cw_dial_join *j,uint64_t token){
 if(!j||!j->started||j->token||!token||token>65534)return 0;
 j->token=token;return 1;
}
static inline int plj110cw_dial_join_cnf(struct plj110cw_dial_join *j,const uint8_t *p,unsigned n){
 uint32_t result;
 if(!j||!j->started||!j->token||j->confirmed||j->failed||!p||n<16||
    plj110cw_u16(p+10)!=0x902||plj110cw_u16(p+12)!=j->token)return 0;
 if(!plj110cw_dial_cnf(p,n,&result)){j->failed=1;return 0;}
 j->cnf_result=result;j->confirmed=1;j->failed=result!=0;return 1;
}
static inline int plj110cw_dial_join_id(const struct plj110cw_dial_join *j,
                                   const struct plj110cw_outbound_state *s,unsigned *id){
 if(!j||!s||!id||!j->started||j->failed||s->blocked)return -1;
 if(!j->confirmed||s->epoch==j->epoch_floor)return 0;
 if(s->sim!=j->sim||s->epoch!=j->epoch_floor+1||!plj110cw_outbound_id(s,id))return -1;
 return 1;
}
/* Apple handleNormalVoiceDialResp1f1ac2a34 reads CallIdentifier tag10/u8.
 * Retain original QMI txn/message; successful result + ID only after join.
 * This writes a RESPONSE, not the seven-byte CallList indication (other
 * fields of that list still require mode/direction/audio reconciliation). */
static inline unsigned plj110cw_dial_join_response(const struct plj110cw_dial_join *j,
                                              const struct plj110cw_outbound_state *s,
                                              const uint8_t *req,unsigned len,
                                              uint8_t *out,unsigned room){
 struct plj110cw_dial_number number;unsigned id;
 if(!out||room<18||!plj110cw_qmi_dial(req,len,&number)||plj110cw_dial_join_id(j,s,&id)!=1)return 0;
 uint8_t header[4];for(unsigned i=0;i<4;i++)header[i]=req[i+1];
 plj110cw_zero(out,18);out[0]=2;for(unsigned i=0;i<4;i++)out[i+1]=header[i];
 plj110cw_put16(out+5,11);out[7]=2;plj110cw_put16(out+8,4);
 out[14]=0x10;plj110cw_put16(out+15,1);out[17]=(uint8_t)id;return 18;
}
#endif

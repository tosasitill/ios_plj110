/* Evidence-bounded call wire codec, shared by the iOS adapter and MD owner.
 * No call policy, dial defaults or state mapping here. Incoming routing uses
 * the original RIL's proved CMD -> slot -> response serializer chain.
 * See docs/call-ios-bridge.md for original consumer/producer addresses.
 * Freestanding C/C++; host tests compile this exact implementation. */
#ifndef PLJ110_CALL_WIRE_H
#define PLJ110_CALL_WIRE_H
#include <stdint.h>
#include <stddef.h>

#define PLJ110_CW_MAX 4096u
static inline unsigned plj110cw_u16(const uint8_t *p){return p[0]|((unsigned)p[1]<<8);}
static inline uint32_t plj110cw_u32(const uint8_t *p){return plj110cw_u16(p)|((uint32_t)plj110cw_u16(p+2)<<16);}
static inline void plj110cw_put16(uint8_t *p,unsigned v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);}
static inline void plj110cw_put32(uint8_t *p,uint32_t v){plj110cw_put16(p,v);plj110cw_put16(p+2,v>>16);}
static inline void plj110cw_zero(uint8_t *p,unsigned n){for(unsigned i=0;i<n;i++)p[i]=0;}
/* libmipc does not validate received magic, reserved bytes or byte9. Do not
 * invent an RX rejection rule from the AP serializer's zero-filled header. */
static inline int plj110cw_frame(const uint8_t *p,unsigned n,unsigned id){
 return p&&n>=16&&n<=PLJ110_CW_MAX&&plj110cw_u16(p+14)==n-16&&plj110cw_u16(p+10)==id;
}
/* Scalar/string TLVs only. libmipc's zero-length array form is 16 bytes,
 * not eight. It may be framed here, but is never interpreted as a scalar.
 * Duplicate normalized tags are ambiguous, including 0100 + 8100. */
static inline int plj110cw_tlv(const uint8_t *p,unsigned n,unsigned wanted,
                          const uint8_t **value,unsigned *length){
 if(!p||n<16||n>PLJ110_CW_MAX||!value||!length)return 0;
 *value=NULL;*length=0;
 for(unsigned at=16;at<n;){
  if(n-at<4)return 0;
  unsigned raw=plj110cw_u16(p+at),k=plj110cw_u16(p+at+2),size=k?((k+11)&~7u):16;
  if(size>n-at)return 0;
  for(unsigned prev=16;prev<at;){
   if((plj110cw_u16(p+prev)&0x7fff)==(raw&0x7fff))return 0;
   unsigned old=plj110cw_u16(p+prev+2);prev+=old?((old+11)&~7u):16;
  }
  if(raw==wanted){*value=p+at+4;*length=k;}
  at+=size;
 }
 return 1;
}
static inline int plj110cw_word(const uint8_t *p,unsigned n,unsigned tag,uint32_t *out){
 const uint8_t *v;unsigned k;
 if(!out||!plj110cw_tlv(p,n,tag,&v,&k)||!v||k!=4)return 0;
 *out=plj110cw_u32(v);return 1;
}
struct plj110cw_incoming {
 uint32_t call_id,toa,sequence,mode;
 uint16_t txid;uint8_t mask,response_mask,sim,evoltesi_flow;
 const uint8_t *number;unsigned number_length; /* includes NUL; never log */
};
static inline int plj110cw_incoming(const uint8_t *p,unsigned n,struct plj110cw_incoming *out){
 const uint8_t *v;unsigned k;struct plj110cw_incoming c;
 if(!out||!plj110cw_frame(p,n,0x8901))return 0;
 /* RfxMclMessage::obtainMipcCmd 19f978..980 calls RfxMipcUtils
  * 1ada10: mask & 0xf, then table129c50. RSP382464..47c supplies the
  * handler's slot to obtainMipcData; 1c0814..824 converts it back via
  * 1ad9e0/table129c44 and preserves ONLY the original txid. Confirmed
  * live SIM2: CMD22 -> slot1 -> RSP02. Do not route high-only masks
  * using Android's fallback slot0; reject absent/ambiguous low selectors.
  * This device's two slots use low1/2; no SIM3/4 or fanout admission. */
 unsigned route=p[8]&0x0f;
 if(route!=1&&route!=2)return 0;
 if(!plj110cw_word(p,n,0x100,&c.call_id)||!c.call_id||
    !plj110cw_word(p,n,0x102,&c.toa)||!plj110cw_word(p,n,0x103,&c.sequence)||
    !plj110cw_word(p,n,0x104,&c.mode)||
    !plj110cw_tlv(p,n,0x8101,&v,&k)||!v||!k||k>128||v[k-1])return 0;
 for(unsigned i=0;i+1<k;i++)if(!v[i])return 0;
 c.number=v;c.number_length=k;
 if(!plj110cw_tlv(p,n,0x105,&v,&k)||!v||k!=1)return 0;
 c.evoltesi_flow=v[0];c.mask=p[8];c.response_mask=(uint8_t)route;
 c.sim=(uint8_t)(route==2);c.txid=(uint16_t)plj110cw_u16(p+12);
 /* Only this producer's six fields. Unknown variants require new evidence. */
 for(unsigned at=16;at<n;){
  unsigned tag=plj110cw_u16(p+at);
  if(tag!=0x100&&tag!=0x8101&&tag!=0x102&&tag!=0x103&&tag!=0x104&&tag!=0x105)return 0;
  at+=(plj110cw_u16(p+at+2)+11)&~7u;
 }
 *out=c;return 1;
}
static inline void plj110cw_header(uint8_t *p,unsigned n,unsigned id,unsigned mask,unsigned txid){
 plj110cw_zero(p,n);p[0]=0x84;p[1]=0x19;p[2]=0x54;p[3]=0x24;p[8]=(uint8_t)mask;
 plj110cw_put16(p+10,id);plj110cw_put16(p+12,txid);plj110cw_put16(p+14,n-16);
}
static inline void plj110cw_scalar(uint8_t *p,unsigned tag,uint32_t v,unsigned bytes){
 plj110cw_put16(p,tag);plj110cw_put16(p+2,bytes);
 for(unsigned i=0;i<bytes;i++)p[4+i]=(uint8_t)(v>>(8*i));
}
/* 8902/100 is APPROVE/u8, NOT the call id. The id is 102/u32. An explicit
 * caller policy supplies approve/cause; parsing 8901 alone never approves it.
 * Android's archived accepted shape omits cause; include it only explicitly.
 * out must not overlap cmd. There is no new request transaction here. */
static inline unsigned plj110cw_approve(const uint8_t *cmd,unsigned n,uint8_t *out,unsigned room,
                                   unsigned approve,unsigned include_cause,uint32_t cause){
 struct plj110cw_incoming c;unsigned size=include_cause?48:40;
 if(!out||room<size||approve>1||include_cause>1||!plj110cw_incoming(cmd,n,&c))return 0;
 plj110cw_header(out,size,0x8902,c.response_mask,c.txid);plj110cw_scalar(out+16,0x100,approve,1);
 unsigned at=24;if(include_cause){plj110cw_scalar(out+at,0x101,cause,4);at+=8;}
 plj110cw_scalar(out+at,0x102,c.call_id,4);plj110cw_scalar(out+at+8,0x103,c.sequence,4);
 return size;
}
/* iOS20H392 sendDialReq 1f1ac1f8c: VOICE20, tag1 CallingNumber is
 * raw bytes (writer 1f192a104), NOT a NUL string. Ordinary CallType tag10
 * is u8=0 (1f1ac2188..2198). Restrict this stage to decimal digits and
 * the RIL's <=40-byte limit (3814f4..4fc). Reject, do not silently discard,
 * CLIR, emergency/IP/video, pause/USSD, duplicate and unknown variants. */
struct plj110cw_dial_number {const uint8_t *digits;unsigned length;};
static inline int plj110cw_qmi_dial(const uint8_t *p,unsigned n,struct plj110cw_dial_number *out){
 if(!p||!out||n<8||n>64||p[0]||plj110cw_u16(p+3)!=0x20||plj110cw_u16(p+5)!=n-7)return 0;
 struct plj110cw_dial_number d={NULL,0};unsigned seen=0;
 for(unsigned at=7;at<n;){
  if(n-at<3)return 0;
  unsigned tag=p[at],k=plj110cw_u16(p+at+1);at+=3;
  if(k>n-at)return 0;
  if(tag==1){
   if((seen&1)||!k||k>40)return 0;
   for(unsigned i=0;i<k;i++)if(p[at+i]<'0'||p[at+i]>'9')return 0;
   seen|=1;d.digits=p+at;d.length=k;
  }else if(tag==0x10){
   if((seen&2)||k!=1||p[at])return 0;
   seen|=2;
  }else return 0;
  at+=k;
 }
 if(!(seen&1))return 0;
 *out=d;return 1;
}
/* Route/profile is supplied EXPLICITLY by the caller, not chosen from QMI
 * CallType or a modem default. Only PLJ110 SIM2's measured non-emergency IMS
 * route is implemented. CLIR0 is the captured value; explicit Android CLIR1/2
 * also survive the matching Rtm/Rmm ordinary decimal path unchanged into108.
 * Matching Java temporary SC31 supplies those explicit values independently
 * of the still-unqualified vendor default. The matching MD normal-number
 * consumer, after its special-case gate, uses raw1 for "#31#" and raw2 for
 * "*31#"; raw0 can consult existing CLIR and is not an explicit show request.
 * This is NOT an Apple-enum cast,
 * prefix parser, default selector or permission to discard typed privacy.
 * Non-emergency getDomain returns0 on the IMS request branch;
 * getEccPreferredDomain still reads runtime state. No production provider yet
 * establishes the complete IMS/profile context in iOS. */
struct plj110cw_dial_profile {
 unsigned sim;uint32_t address_type,call_type,domain,ecc_domain;
 unsigned clir; /* already-owned Android raw value, not Apple CLIR/CT enum */
};
static inline int plj110cw_dial_profile_valid(const struct plj110cw_dial_profile *p){
 return p&&p->sim<=1&&p->address_type==2&&p->call_type==1&&p->domain==0&&
        p->ecc_domain==0&&p->clir<=2;
}
/* Pure encoder, never submits/announces/approves. Reject a second dial while
 * any native call is known. Copy digits before output writes, permitting
 * input/output overlap without corrupting the private number. */
static inline unsigned plj110cw_dial(const uint8_t *qmi,unsigned n,uint8_t *out,unsigned room,
                                const struct plj110cw_dial_profile *profile,unsigned native_count){
 struct plj110cw_dial_number d;uint8_t number[40];
 if(!out||!profile||native_count||!plj110cw_qmi_dial(qmi,n,&d))return 0;
 /* Validate the exact owned scalars that will be encoded, not a prior read
  * of caller storage. Neither profile nor digits are reread after output. */
 const struct plj110cw_dial_profile route=*profile;
 if(!plj110cw_dial_profile_valid(&route))return 0;
 unsigned string_size=(d.length+12)&~7u,size=16+string_size+40;
 if(room<size)return 0;
 for(unsigned i=0;i<d.length;i++)number[i]=d.digits[i];
 plj110cw_header(out,size,0x901,1u<<route.sim,0);
 plj110cw_put16(out+16,0x8100);plj110cw_put16(out+18,d.length+1);
 for(unsigned i=0;i<d.length;i++)out[20+i]=number[i];
 plj110cw_zero(number,sizeof(number));
 unsigned at=16+string_size;
 /* Exactly the observed serialized order, including CLIR108/u8. */
 plj110cw_scalar(out+at,0x108,route.clir,1);
 plj110cw_scalar(out+at+8,0x101,route.address_type,4);
 plj110cw_scalar(out+at+16,0x102,route.call_type,4);
 plj110cw_scalar(out+at+24,0x103,route.domain,4);
 plj110cw_scalar(out+at+32,0x104,route.ecc_domain,4);return size;
}
static inline int plj110cw_native_dial(const uint8_t *p,unsigned n,unsigned sim_count){
 if(!plj110cw_frame(p,n,0x901)||sim_count!=2||(p[8]!=1&&p[8]!=2)||n<64||
    plj110cw_u16(p+16)!=0x8100)return 0;
 unsigned k=plj110cw_u16(p+18);
 if(k<2||k>41)return 0;
 unsigned size=(k+11)&~7u,at=16+size;
 if(n!=at+40||p[20+k-1])return 0;
 for(unsigned i=0;i<k-1;i++)if(p[20+i]<'0'||p[20+i]>'9')return 0;
 for(unsigned i=4+k;i<size;i++)if(p[16+i])return 0;
 const unsigned tags[]={0x108,0x101,0x102,0x103,0x104},values[]={0,2,1,0,0};
 for(unsigned i=0;i<5;i++,at+=8){
  unsigned bytes=i?4:1;
  if(plj110cw_u16(p+at)!=tags[i]||plj110cw_u16(p+at+2)!=bytes)return 0;
  unsigned value=bytes==4?plj110cw_u32(p+at+4):p[at+4];
  /* Raw CLIR1/2 are original explicit requests, not a missing108 default.
   * Keep the exact tag/order/width and all other measured profile fields. */
  if(i?value!=values[i]:value>2)return 0;
  for(unsigned j=4+bytes;j<8;j++)if(p[at+j])return 0;
 }
 return 1;
}
/* This observed DIAL_CNF has result0/u32 ONLY. It contains no call id.
 * Do not generate a QMI20 success/CallIdentifier from this confirmation. */
static inline int plj110cw_dial_cnf(const uint8_t *p,unsigned n,uint32_t *result){
 if(!result||!plj110cw_frame(p,n,0x902)||n!=24||plj110cw_u16(p+16)||plj110cw_u16(p+18)!=4)return 0;
 *result=plj110cw_u32(p+20);return 1;
}
/* requestVoiceRegistrationState 0x30f8f0 sends header-only MIPC 042f
 * (addMipcReq, no addMipcVal); the response is NW_GET_CS_CNF 0430 (libmipc
 * name stub 0x15e24; RX CNF matched by id+1/txid, plj110_mipc_bridge.inc:520).
 * Mirrors the proven 042a NW query (plj110n_result): CNF result tag0/u32==0, then
 * TLV 8100. getMipcVal(0x8100) 0x30f9ec cmp w5,#0xa forces a 10-byte value:
 * regState u8 @+0, networkType u16LE @+1 (0x30fa5c); +3..+9 are stored but never
 * interpreted by libmipc, so only networkType is consumed here. libmipc looks
 * up TLV key tag&0x7fff, so wire 0x8100 and 0x0100 are the same record; accept
 * either. Fail-closed: any other frame/result/length leaves the cache empty. */
static inline int plj110cw_voice_rat(const uint8_t *p,unsigned n,unsigned *networkType){
 const uint8_t *v;unsigned k;uint32_t result=~0u;
 if(!networkType||!plj110cw_frame(p,n,0x430))return 0;
 if(!plj110cw_word(p,n,0,&result)||result)return 0;
 if(!plj110cw_tlv(p,n,0x8100,&v,&k))return 0;
 if(!v&&!plj110cw_tlv(p,n,0x0100,&v,&k))return 0;
 if(!v||k!=10)return 0;
 *networkType=plj110cw_u16(v+1);return 1;
}
/* AP request whitelist, zero padding, no wildcard hangup/cause/fanout.
 * DIAL is restricted to the explicit measured SIM2 profile above.
 * No status subscription or guessed call/voice configuration. */
static inline int plj110cw_request(const uint8_t *p,unsigned n,unsigned id,unsigned sim_count){
 if(!plj110cw_frame(p,n,id)||(p[8]!=1&&(p[8]!=2||sim_count!=2)))return 0;
 if(id==0x901)return plj110cw_native_dial(p,n,sim_count);
 if(id==0x909)return n==16; /* RIL381354..398: read-only GET_STATUS{} */
 if(id==0x907)return n==16; /* archived Android ANSWER: no TLVs */
 if(id!=0x905||n!=32||plj110cw_u16(p+16)!=0x100||plj110cw_u16(p+18)!=4||
    plj110cw_u32(p+20)||plj110cw_u16(p+24)!=0x101||plj110cw_u16(p+26)!=4||!plj110cw_u32(p+28))return 0;
 return 1;
}
/* Actual iOS20H392 answer22/end21: tag1 CallIdentifier is a byte.
 * No optional TLVs silently discarded. Return 0 for every other request. */
static inline int plj110cw_qmi_action(const uint8_t *p,unsigned n,unsigned *id,unsigned *call_id){
 if(!p||!id||!call_id||n!=11||p[0]||plj110cw_u16(p+5)!=4||p[7]!=1||
    plj110cw_u16(p+8)!=1||(plj110cw_u16(p+3)!=0x21&&plj110cw_u16(p+3)!=0x22))return 0;
 *id=plj110cw_u16(p+3);*call_id=p[10];return 1;
}
/* Apple registerForQMIIndications::$_11, 1f1ad1b30..1b4c:
 * VOICE44/tag01/u8, internal subscription2 -> wire1 (SIM2), else0.
 * writer192ad04 writes ONE byte; size192acfc=4 includes the TLV header.
 * Binding is local routing only, not MD registration/voice readiness. */
static inline int plj110cw_qmi_bind(const uint8_t *p,unsigned n,unsigned *sim){
 if(!p||!sim||n!=11||p[0]||plj110cw_u16(p+3)!=0x44||
    plj110cw_u16(p+5)!=4||p[7]!=1||plj110cw_u16(p+8)!=1||p[10]>1)return 0;
 *sim=p[10];return 1;
}
/* Original MD hangup_cnf9131d374..398 emits exactly tag0/result u32.
 * Match the owned token, not a result from another action or an IND.
 * CNF success means the command completed, NOT END or an empty call set. */
static inline int plj110cw_end_cnf(const uint8_t *p,unsigned n,uint64_t token,uint32_t *result){
 if(!result||!token||token>65534||!plj110cw_frame(p,n,0x906)||n!=24||
    plj110cw_u16(p+12)!=token||plj110cw_u16(p+16)||plj110cw_u16(p+18)!=4)return 0;
 *result=plj110cw_u32(p+20);return 1;
}
/* MD mipc_call_answer_get_cnf9131bf98..bfbc emits the same tag0/result u32
 * as hangup_cnf; capture shows0908/result0 after0907{}. Match the owned
 * token. CNF success means ANSWER completed, not CONVERSATION: that state
 * still requires the complete ECPI132/6 sequence. */
static inline int plj110cw_answer_cnf(const uint8_t *p,unsigned n,uint64_t token,uint32_t *result){
 if(!result||!token||token>65534||!plj110cw_frame(p,n,0x908)||n!=24||
    plj110cw_u16(p+12)!=token||plj110cw_u16(p+16)||plj110cw_u16(p+18)!=4)return 0;
 *result=plj110cw_u32(p+20);return 1;
}
/* Staged adapter only: the caller MUST supply a verified single-call mapping.
 * Native id is opaque u32, not a cast of Apple's u8. Empty Android ANSWER
 * cannot target one member of a multi-call set; do not send in that case.
 * This creates bytes only, never submits a mutation or advertises VOICE. */
static inline unsigned plj110cw_action(const uint8_t *qmi,unsigned n,uint8_t *out,unsigned room,
                                  unsigned ios_id,uint32_t native_id,unsigned sim,
                                  unsigned native_call_count){
 unsigned id,call;unsigned size;
 if(!out||sim>1||native_call_count!=1||!native_id||!ios_id||ios_id>255||
    !plj110cw_qmi_action(qmi,n,&id,&call)||call!=ios_id)return 0;
 size=id==0x22?16:32;if(room<size)return 0;
 plj110cw_header(out,size,id==0x22?0x907:0x905,1u<<sim,0);
 if(id==0x21){plj110cw_scalar(out+16,0x100,0,4);plj110cw_scalar(out+24,0x101,native_id,4);}
 return size;
}
#endif

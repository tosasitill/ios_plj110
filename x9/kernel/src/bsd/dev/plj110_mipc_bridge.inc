/* Single MD owner, independent MIPC mailbox. The actual RIL uses ttyCMIPC1,
 * not libmipc's default ttyCMIPC0. Wire contract was checked against this
 * device's libmipc serializer/init and libmtkmipc-ril, not just old headers.
 * Header: LE magic24541984, padding4, SIM mask8, flags9, id10, txid12, len14.
 * TLVs: LE type16/len16, payload, eight-byte padded. Never log payloads.
 * Bounded frames/slots; oversized frames or event overflow quarantine until boot. Sent mutations
 * remain owned indefinitely, including after host timeout. No txid wrap/reuse.
 */
#define PLJ110_MI_SLOTS 8u
#define PLJ110_MI_EVENTS 8u
static LCK_GRP_DECLARE(plj110_mi_grp,"plj110_mipc_bridge");
static LCK_MTX_DECLARE(plj110_mi_lock,&plj110_mi_grp);
struct plj110_mi_slot {
 uint64_t token; unsigned state,len; uint16_t id,txid; uint8_t mask,cancelled;
 uint8_t call_guard,sip_registration,smsc_query;uint64_t call_revision;
 uint64_t call_epoch;uint32_t call_id;unsigned call_direction;
 struct plj110_mipc_call_owner call_owner;
 unsigned sms_guard,sms_owner;uint64_t sms_generation,sms_deadline_ms;
 uint8_t frame[PLJ110_MIPC_FRAME_MAX];
};
static struct plj110_mi_slot plj110_mi_slots[PLJ110_MI_SLOTS];
static struct { unsigned len; uint8_t frame[PLJ110_MIPC_FRAME_MAX]; } plj110_mi_events[PLJ110_MI_EVENTS];
static unsigned plj110_mi_head,plj110_mi_count,plj110_mi_next,plj110_mi_online,plj110_mi_poisoned;
static uint8_t plj110_mi_stream[PLJ110_MIPC_FRAME_MAX];
static unsigned plj110_mi_bytes;
static unsigned plj110_mi_sms_skip;
static uint64_t plj110_mi_sms_skip_token;
static unsigned plj110mi_u16(const uint8_t *p){return p[0]|((unsigned)p[1]<<8);}
static int plj110mi_enabled(void){return plj110_at_enabled()&&plj110_arg("plj110_mipc",1);}
unsigned plj110_md_sim_count(void){return plj110_arg("plj110_dual_sim",0)==1?2:1;}
#include "plj110_mipc_messages.inc"
#include "plj110_mipc_calls.inc"
#include "plj110_call_init.h"
static int plj110mi_call_mutation(unsigned id){return id==0x901||id==0x905||id==0x907;}
static int plj110mi_call_busy(void){
 for(unsigned i=0;i<PLJ110_MI_SLOTS;i++)if(plj110_mi_slots[i].state&&plj110mi_call_mutation(plj110_mi_slots[i].id))return 1;
 return 0;
}
/* libmtk-ril RfxSender::atSendCommandFullNolockAck, 0x23dcf4..0x23dd58:
 * mipc_msg_init(3, 1<<slot), add_tlv(8100, strlen(command)+1), sync, get 8100.
 * Slot table 0x150d1c = {2,4,8}; Android slot 0 defaults to mask 1.
 * No SIM mapping/capability/PIN/NV mutation is allowed on this entrypoint. */
static int plj110mi_at_read(const char *cmd){
 static const char *const reads[]={"AT+CPIN?","AT+CREG?","AT+CEREG?","AT+C5GREG?",
  "AT+CGATT?","AT+COPS?","AT+CSQ","AT+ECSQ","AT+CIMI","AT+CGSN",
  "AT+CGMI","AT+CGMM","AT+CGMR","AT+CFUN?",
  /* CELL225 user-plane probe: 27.007 read/execute forms only, list all CIDs. */
  "AT+CGACT?","AT+CGDCONT?","AT+CGPADDR","AT+CGCONTRDP","AT+C5GQOSRDP",
  "AT+CGEQOSRDP","AT+CGTFTRDP","AT+CSCON?",
  /* 242: 27.007 UE usage setting / MTK IMS config reads per SIM. */
  "AT+CEUS?","AT+EIMSCFG?","AT+CIREG?",
  /* The ONLY write on this entrypoint (243): UE usage setting = data centric,
   * so a SIM without IMS voice keeps N1 mode (242: SIM1 stayed on NR SA
   * across an RRC release, the voice-centric SIM2 fell back to LTE). Gated by
   * plj110_md_ceus in the caller. Not a SIM/NV/PIN mutation. */
  "AT+CEUS=1"};
 for(unsigned i=0;i<sizeof(reads)/sizeof(reads[0]);i++)if(!strcmp(cmd,reads[i]))return 1;
 /* CRSM 176 READ BINARY, 178 READ RECORD, 192 GET RESPONSE. Only printable
  * decimal/hex/path punctuation, one command, no data field or AT chaining. */
 if(strncmp(cmd,"AT+CRSM=176,",12)&&strncmp(cmd,"AT+CRSM=178,",12)&&strncmp(cmd,"AT+CRSM=192,",12))return 0;
 const char *p=cmd+12;
 for(unsigned field=0;field<4;field++){
  unsigned digits=0,value=0;
  while(*p>='0'&&*p<='9'){if(++digits>5)return 0;value=value*10+(*p++-'0');}
  if(!digits||value>(field?255:65535)||*p++!=',')return 0;
 }
 if(*p++!=','||*p++!='"')return 0;
 unsigned n=0;while((*p>='0'&&*p<='9')||(*p>='A'&&*p<='F')){p++;if(++n>32)return 0;}
 return n&&!(n%4)&&*p++=='"'&&!*p;
}
/* Audited APN_SET_IA_REQ only, not a general MIPC mutation escape hatch.
 * Exact six TLVs from requestSetInitialAttachApn, strict unique/raw tags,
 * padded lengths, NUL strings and protocol types. Adapter supports no-auth;
 * credentials must be empty here too. No payload diagnostics. */
static int plj110mi_attach_request(const uint8_t *p,unsigned n){
 if(p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))return 0;
 unsigned seen=0,at=16;
 while(at<n){
  if(n-at<4)return 0;
  unsigned tag=plj110mi_u16(p+at),k=plj110mi_u16(p+at+2),size=(k+11)&~7u,bit;
  if(!k||size>n-at)return 0;
  const uint8_t *v=p+at+4;
  switch(tag){
  case 0x101:
   bit=1;if(k>101||v[k-1]||strnlen((const char *)v,k)!=k-1)return 0;
   {unsigned label=0;
    for(unsigned i=0;i+1<k;i++){
     unsigned c=v[i];if(c=='.'){if(!label||v[i-1]=='-')return 0;label=0;continue;}
     if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'))return 0;
     if((!label&&c=='-')||++label>63)return 0;
    }
    if(k>1&&(!label||v[k-2]=='-'))return 0;
   }break;
  case 0x102:case 0x103:bit=tag==0x102?2:4;if(k!=1||v[0]<1||v[0]>3)return 0;break;
  case 0x104:bit=8;if(k!=1||v[0])return 0;break;
  case 0x8105:case 0x8106:bit=tag==0x8105?16:32;if(k!=1||v[0])return 0;break;
  default:return 0;
  }
  if(seen&bit)return 0;seen|=bit;
  for(unsigned i=4+k;i<size;i++)if(p[at+i])return 0;
  at+=size;
 }
 return at==n&&seen==63;
}
int plj110_md_mipc_online(void){
 lck_mtx_lock(&plj110_mi_lock);int on=plj110_mi_online&&!plj110_mi_poisoned;
 lck_mtx_unlock(&plj110_mi_lock);return on&&plj110_md_at_online();
}
struct plj110mi_sms_mutation {unsigned owner;uint64_t generation,deadline_ms;};
static uint64_t plj110mi_now_ms(void){uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000000;}
struct plj110mi_admission {
 const uint8_t *frame;unsigned len,id;const struct plj110cw_outbound_state *baseline;
 const struct plj110cw_end_target *end,*answer;const struct plj110mi_sms_mutation *sms;
 const struct plj110_mipc_call_owner *owner;uint64_t token;
};
/* Trusted commit only: caller holds MD lock, and guarded CALL also bb_lock.
 * No allocation, API callback, transport write or QMI state access here. */
static int plj110mi_allocate(void *context){
 struct plj110mi_admission *a=(struct plj110mi_admission *)context;
 if(plj110_mi_online&&!plj110_mi_poisoned&&plj110_mi_next<65534)for(unsigned i=0;i<PLJ110_MI_SLOTS;i++)if(!plj110_mi_slots[i].state){
  struct plj110_mi_slot *s=&plj110_mi_slots[i];bzero(s,sizeof(*s));
  a->token=++plj110_mi_next;s->token=a->token;s->txid=(uint16_t)a->token;s->id=(uint16_t)a->id;s->mask=a->frame[8];s->len=a->len;
  /* 0601 is shared with host-ready and factory configuration. Remember
   * the read-only discriminator now; a 0602 replaces the request bytes. */
  s->smsc_query=a->id==0x601&&a->len==24&&plj110mm_one(a->frame,a->len,0x102,1);
  s->sip_registration=a->id==0x307&&a->len==24&&plj110mi_u16(a->frame+20)==0x4904;
  if(a->sms){s->sms_guard=1;s->sms_owner=a->sms->owner;s->sms_generation=a->sms->generation;s->sms_deadline_ms=a->sms->deadline_ms;}
  if(a->baseline){s->call_guard=1;s->call_revision=a->baseline->revision;s->call_owner=*a->owner;plj110_mc_dial_token=a->token;plj110_mc_dial_floor=a->baseline->epoch;}
  else if(a->end){s->call_guard=2;s->call_revision=a->end->revision;s->call_epoch=a->end->epoch;s->call_id=a->end->native_id;
   s->call_direction=a->end->direction;s->call_owner=*a->owner;plj110_mc_end_token=a->token;plj110_mc_end_epoch=a->end->epoch;plj110_mc_end_direction=a->end->direction;}
  else if(a->answer){s->call_guard=3;s->call_revision=a->answer->revision;s->call_epoch=a->answer->epoch;s->call_id=a->answer->native_id;
   s->call_direction=1;s->call_owner=*a->owner;plj110_mc_answer_token=a->token;plj110_mc_answer_epoch=a->answer->epoch;}
  else if(plj110mi_call_mutation(a->id)||(a->id==0x909&&a->frame[8]==2))plj110cw_outbound_invalidate(&plj110_mc_outbound);
  memcpy(s->frame,a->frame,a->len);s->frame[12]=(uint8_t)a->token;s->frame[13]=(uint8_t)(a->token>>8);s->state=1;return 1;
 }
 return 0;
}
static uint64_t plj110mi_submit(const uint8_t *p,uint32_t n,const struct plj110cw_outbound_state *baseline,
 const struct plj110cw_end_target *end,const struct plj110cw_end_target *answer,
 const struct plj110mi_sms_mutation *sms,const struct plj110_mipc_call_owner *owner){
 if(!p||n<16||n>PLJ110_MIPC_FRAME_MAX||plj110mi_u16(p+14)!=n-16||
   p[0]!=0x84||p[1]!=0x19||p[2]!=0x54||p[3]!=0x24||
   p[4]||p[5]||p[6]||p[7]||p[9])return 0;
 unsigned id=plj110mi_u16(p+10);
 /* OPEN/version handshake and two IND registrations are required by libmipc.
  * Still no arbitrary MIPC, SIM/NV writes or speculative EIF/EIPPORT commands. */
 if(id==0x301){if(p[8]!=0xff)return 0;}
 else if(id==3){
  unsigned k=n>=20?plj110mi_u16(p+18):0;
  if(plj110_md_sim_count()!=2||(p[8]!=1&&p[8]!=2)||n<24||plj110mi_u16(p+16)!=0x8100||
     k<3||k>PLJ110_AT_COMMAND_MAX||n!=16+((k+11)&~7u)||p[20+k-1]||
     strnlen((const char *)p+20,k)!=k-1||!plj110mi_at_read((const char *)p+20))return 0;
 }
 else if(id==0x30b){if(!plj110mm_request(p,n,id)&&!plj110cw_call_register_request(p,n,plj110_md_sim_count()))return 0;}
 else if(id==0x601||id==0x605||id==0x607||id==0x60b||id==0xa04){if(!plj110mm_request(p,n,id))return 0;}
 /* IMS_GET_CONFIG class FEATURE reads six cached bytes for the selected SIM.
  * Other classes require a different backend and are outside this query. */
 else if(id==0xa02){
  if((p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))||n!=24||
     plj110mi_u16(p+16)!=0x100||plj110mi_u16(p+18)!=4||p[20]||p[21]||p[22]||p[23])return 0;
 }
 /* Factory IMS config writes (plj110m_factory_poll stages 1-3, radio-baseline
  * shapes only): 0a18 clears the config word, SIM1-only 0a1c carries the
  * 64-byte zero block, 0a00 carries word 0 plus the 6-byte IMS feature
  * bytes. No other 0axx write is admitted here. */
 else if(id==0xa18){
  if((p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))||n!=24||!plj110mm_one(p,n,0x100,0))return 0;
 }
 else if(id==0xa1c){
  const uint8_t *v;unsigned k;
  if(p[8]!=1||n!=88||!plj110mm_find(p,n,0x100,&v,&k)||!v||k!=64)return 0;
  for(unsigned i=0;i<64;i++)if(v[i])return 0;
 }
 else if(id==0xa00){
  const uint8_t *v;unsigned k;
  if((p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))||n!=40||
     !plj110mm_find(p,n,0x100,&v,&k)||!v||k!=4||v[0]||v[1]||v[2]||v[3])return 0;
  if(!plj110mm_find(p,n,0x102,&v,&k)||!v||k!=6)return 0;
 }
 /* Evidence-bounded call actions. DIAL mirrors the measured PLJ110 SIM2
  * profile (2026-11-15); VOICE09/CallList publication does not imply audio
  * readiness. ANSWER{} and HANGUP{MODE0,ID} mirror Android captures.
  * RSP8902 can ONLY use the original CMD owner, never this txid allocator. */
 else if(id==0x901||id==0x905||id==0x907||id==0x909){if(!plj110cw_request(p,n,id,plj110_md_sim_count()))return 0;}
 else if(id==0x101){if(!plj110mi_attach_request(p,n))return 0;}
 /* Existing data/SMS registrations keep their contract. CALL registrations
  * have a narrow, original-RIL-derived shape at the physical boundary. */
 else if(id==0x307&&n>=22&&(plj110mi_u16(p+20)==0x4901||plj110mi_u16(p+20)==0x4902||plj110mi_u16(p+20)==0x4904)){
  if(!plj110cw_call_register_request(p,n,plj110_md_sim_count()))return 0;
 }
 /* Read-only per-SIM provider-name query. MD 91345dbc/91345e9e:
  * 0429 -> 042a; exact PLMN ASCII + NUL, LAC0 (MD current area), OPTION1.
  * This is not permission for other NW controls or an arbitrary AT query. */
 else if(id==0x429){
  if((p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))||n!=48||
     plj110mi_u16(p+16)!=0x100||(plj110mi_u16(p+18)!=6&&plj110mi_u16(p+18)!=7))return 0;
  unsigned k=plj110mi_u16(p+18);
  for(unsigned i=0;i<k-1;i++)if(p[20+i]<'0'||p[20+i]>'9')return 0;
  if((p[20]=='0'&&p[21]=='0'&&p[22]=='0')||p[20+k-1])return 0;
  for(unsigned i=20+k;i<32;i++)if(p[i])return 0;
  if(plj110mi_u16(p+32)!=0x101||plj110mi_u16(p+34)!=4||p[36]||p[37]||p[38]||p[39]||
     plj110mi_u16(p+40)!=0x102||plj110mi_u16(p+42)!=1||p[44]!=1||p[45]||p[46]||p[47])return 0;
 }
 /* requestVoiceRegistrationState 0x30f8f0: header-only MIPC 042f -> 0430
  * (addMipcReq, no addMipcVal). Read-only per-SIM voice RAT query feeding the
  * call technology cache; not a NW control or registration mutation. */
 else if(id==0x42f){if((p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))||n!=16)return 0;}
 else if(id==0x90f){if(p[8]!=2||plj110_md_sim_count()!=2||n!=16)return 0;}
 /* PLJ110 2d19d8..2d1a34: PS-only attach/detach, not combined CS/PS
  * 0403 and not RESET/CFUN. Only exact two raw u8 TLVs, original single
  * SIM route, zero padding. WDS attach owner retains each token. */
 else if(id==0x40b){
  if((p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))||n!=32||
     plj110mi_u16(p+16)!=0x101||plj110mi_u16(p+18)!=1||p[20]!=1||p[21]||p[22]||p[23]||
     plj110mi_u16(p+24)!=0x100||plj110mi_u16(p+26)!=1||p[28]>1||p[29]||p[30]||p[31])return 0;
 }
 /* PLJ110 RmmDcEventHandler::requestSetPreferredDataModem, ELF 0x2cb1a0:
  * 020d has no TLVs; the target is the header SIM mask. Only the DDS
  * owner may issue this operation, retaining its token through late 020e. */
 else if(id==0x20d){if(plj110_md_sim_count()!=2||(p[8]!=1&&p[8]!=2)||n!=16)return 0;}
 /* INTERNAL_EIF_REQ (vendor mipc_msg_tlv_const.h 0x313): the netagent
  * report of the AP interface state for an MD-owned ccmni. Only
  * TRANSID100/u32 + CMD101/u8 IFUP(0)|IFDOWN(1), and for IFUP the
  * ADDRESS_TYPE104/u8 1..3, in that order with zero padding; IPUPDATE(2)
  * carries exactly one IPv4 NEW_ADDR8102 (0x20 B: len u32 4, address, zero
  * tail) = AT+EIF=<id>,"ipupdate",1,"a.b.c.d". No IPv6/IPCHG/IPDEL. */
 /* SYS_CONNECTIVITY_STATISTICS_REQ 0x004b: read-only counters; exactly one
  * u8 TLV, START101 (reset+start) or READ_FLAG100, mask SIM1, 24 bytes. */
 /* DATA_SET_CONFIG_REQ 0x0211, the exact RIL frame: MOBILE_DATA100 u8 0|1,
  * DATA_ROAMING101 u8 0|1, IMS_TEST_MODE103 u8 0, in that order, 40 B. */
 else if(id==0x1151||id==0x4c7){if((p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))||n!=16)return 0;} /* cell161: empty read-only state queries */
 else if(id==0x211&&n==32){ /* cell161: RIL DEFAULT_DATA_SIM_CARD106/u8=1 + IMS_TEST_MODE103/u8=0 */
  if((p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))||
     plj110mi_u16(p+16)!=0x106||plj110mi_u16(p+18)!=1||p[20]!=1||p[21]||p[22]||p[23]||
     plj110mi_u16(p+24)!=0x103||plj110mi_u16(p+26)!=1||p[28]||p[29]||p[30]||p[31])return 0;
 }
 else if(id==0x211){
  if((p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))||n!=40||
     plj110mi_u16(p+16)!=0x100||plj110mi_u16(p+18)!=1||p[20]>1||p[21]||p[22]||p[23]||
     plj110mi_u16(p+24)!=0x101||plj110mi_u16(p+26)!=1||p[28]>1||p[29]||p[30]||p[31]||
     plj110mi_u16(p+32)!=0x103||plj110mi_u16(p+34)!=1||p[36]||p[37]||p[38]||p[39])return 0;
 }
 /* RIL-mirror data requests (Android datacycle capture), exact shapes only:
  * 021b RETRY_TIMER {MODE100 u8 0/1, APN101 NUL-terminated string <=101},
  * 022d GET_5GQOS {ID100 u8}, 0233 GET_URSP_ROUTE_PROFILE {CID100 u32},
  * 020f GET_MD_DATA_CALL_LIST {}. 021b MODE1 mutates retry-count state
  * (requestResetMdDataRetryCount); MODE0 reads the retry advice and the
  * other three are read-only queries. Never use MODE1 to bypass a failure. */
 /* DATA_ACT_PACKET_ROUTE 025f / DATA_IFUP_PACKET_ROUTE 0261: exactly one
  * ROUTE100/u8 (subsys_daemon sends value 3), 24 bytes. */
 else if(id==0x25f||id==0x261){
  if((p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))||n!=24||plj110mi_u16(p+16)!=0x100||plj110mi_u16(p+18)!=1||p[20]!=3||p[21]||p[22]||p[23])return 0;
 }
 else if(id==0x21b||id==0x22d||id==0x233||id==0x20f){
  if(p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))return 0;
  if(id==0x20f){if(n!=16)return 0;}
  else if(id==0x22d){if(n!=24||plj110mi_u16(p+16)!=0x100||plj110mi_u16(p+18)!=1||p[21]||p[22]||p[23])return 0;}
  else if(id==0x233){if(n!=24||plj110mi_u16(p+16)!=0x100||plj110mi_u16(p+18)!=4)return 0;}
  else{
   if(n<32||plj110mi_u16(p+16)!=0x100||plj110mi_u16(p+18)!=1||p[20]>1||p[21]||p[22]||p[23]||plj110mi_u16(p+24)!=0x101)return 0;
   unsigned k=plj110mi_u16(p+26);
   if(!k||k>101||n!=24+((k+11)&~7u)||p[28+k-1]||strnlen((const char *)p+28,k)!=k-1)return 0;
   for(unsigned i=28+k;i<n;i++)if(p[i])return 0;
  }
 }
 else if(id==0x4b){
  if(p[8]!=1||n!=24||(plj110mi_u16(p+16)!=0x100&&plj110mi_u16(p+16)!=0x101)||plj110mi_u16(p+18)!=1||p[20]!=1||p[21]||p[22]||p[23])return 0;
 }
 else if(id==0x313){
  if((p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))||(n!=32&&n!=40&&n!=72)||
     plj110mi_u16(p+16)!=0x100||plj110mi_u16(p+18)!=4||
     plj110mi_u16(p+24)!=0x101||plj110mi_u16(p+26)!=1||p[28]>2||p[29]||p[30]||p[31])return 0;
  if(n==40&&(p[28]!=0||plj110mi_u16(p+32)!=0x104||plj110mi_u16(p+34)!=1||p[36]<1||p[36]>3||p[37]||p[38]||p[39]))return 0;
  if(n==32&&p[28]!=1)return 0; // IFUP always carries its address type
  if(n==72){
   if(p[28]!=2||plj110mi_u16(p+32)!=0x8102||plj110mi_u16(p+34)!=0x20||
      p[36]!=4||p[37]||p[38]||p[39]||!(p[40]|p[41]|p[42]|p[43]))return 0;
   for(unsigned i=44;i<72;i++)if(p[i])return 0;
  }else if(p[28]==2)return 0;
 }
 else if((p[8]!=1&&(p[8]!=2||plj110_md_sim_count()!=2))||
    (id!=0x201&&id!=0x203&&id!=0x205&&id!=0x219&&id!=0x307))return 0;
 if(((baseline||end||answer)&&!owner)||(owner&&((!baseline&&!end&&!answer)||sms||!owner->generation||!owner->deadline_ms)))return 0;
 lck_mtx_lock(&plj110_mi_lock);
 /* A live generic mailbox is not a usable SMS inbox. Recheck under the
  * allocator lock: poison may follow the adapter's readiness snapshot. */
 if(plj110_mm_poisoned&&plj110mm_inbox_request(p,n,id)){
  lck_mtx_unlock(&plj110_mi_lock);return 0;
 }
 if(sms&&(baseline||end||id!=0x607||n!=56||!plj110mm_one(p,n,0x101,5)||
    !plj110mm_one(p,n,0x103,0)||!sms->deadline_ms||plj110mi_now_ms()>=sms->deadline_ms)){
  lck_mtx_unlock(&plj110_mi_lock);return 0;
 }
 if(plj110mi_call_mutation(id)&&(plj110_mc_end_token||
    (id!=0x905&&(plj110_mc_dial_token||plj110_mc_answer_token)))){
  lck_mtx_unlock(&plj110_mi_lock);return 0;
 }
 if(end){
  struct plj110cw_end_target current;
  int ok=end->direction?plj110cw_end_target_inbound(&plj110_mc_inbound,&plj110_mc_current,&current):
   plj110cw_end_target(&plj110_mc_outbound,&plj110_mc_current,&current);
  if(!end->direction&&plj110_mc_inbound.pending)ok=0;
  if(baseline||answer||id!=0x905||p[8]!=2||plj110_mc_poisoned||plj110mi_call_busy()||
     !ok||!plj110cw_end_matches(end,&current)||plj110cw_u32(p+28)!=end->native_id){
   lck_mtx_unlock(&plj110_mi_lock);return 0;
  }
 }
 if(answer){
  struct plj110cw_end_target current;
  if(baseline||end||id!=0x907||p[8]!=2||plj110_mc_poisoned||plj110mi_call_busy()||
     !plj110cw_answer_target(&plj110_mc_inbound,&plj110_mc_current,&current)||
     !plj110cw_end_matches(answer,&current)){
   lck_mtx_unlock(&plj110_mi_lock);return 0;
  }
 }
 if(baseline){
  const struct plj110cw_outbound_state *s=&plj110_mc_outbound;
  if(id!=0x901||plj110_mc_poisoned||s->blocked||!s->count_known||s->native_count||
     (s->seen&&!s->ended)||s->epoch!=baseline->epoch||s->revision!=baseline->revision||plj110mi_call_busy()){
   lck_mtx_unlock(&plj110_mi_lock);return 0;
  }
 }
 struct plj110mi_admission admission={p,n,id,baseline,end,answer,sms,owner,0};
 if(owner)coachz_baseband_call_guard(owner,plj110mi_allocate,&admission);
 else plj110mi_allocate(&admission);
 lck_mtx_unlock(&plj110_mi_lock);return admission.token;
}
uint64_t plj110_md_mipc_submit(const uint8_t *p,uint32_t n){return plj110mi_submit(p,n,NULL,NULL,NULL,NULL,NULL);}
uint64_t plj110_md_mipc_message_mark_read_submit(const uint8_t *p,uint32_t n,
 unsigned owner,uint64_t generation,uint64_t deadline_ms){
 const struct plj110mi_sms_mutation guard={owner,generation,deadline_ms};
 return plj110mi_submit(p,n,NULL,NULL,NULL,&guard,NULL);
}
void plj110_md_mipc_message_mark_read_abandon(uint64_t token,unsigned owner,uint64_t generation){
 if(!token)return;
 lck_mtx_lock(&plj110_mi_lock);
 for(unsigned i=0;i<PLJ110_MI_SLOTS;i++){
  struct plj110_mi_slot *s=&plj110_mi_slots[i];
  if(s->token!=token||!s->sms_guard||s->sms_owner!=owner||s->sms_generation!=generation||s->state!=1)continue;
  s->state=6;s->len=0;bzero(s->frame,sizeof(s->frame));break;
 }
 lck_mtx_unlock(&plj110_mi_lock);
}
uint64_t plj110_md_mipc_call_dial_submit(const uint8_t *p,uint32_t n,
                                   const struct plj110cw_outbound_state *baseline,const struct plj110_mipc_call_owner *owner){
 if(!owner||!baseline||!baseline->count_known||baseline->native_count||baseline->blocked||
    !p||n<16||plj110mi_u16(p+10)!=0x901)return 0;
 return plj110mi_submit(p,n,baseline,NULL,NULL,NULL,owner);
}
uint64_t plj110_md_mipc_call_end_submit(const uint8_t *p,uint32_t n,
 const struct plj110cw_end_target *target,const struct plj110_mipc_call_owner *owner){
 if(!target||!owner||!p||n!=32||plj110mi_u16(p+10)!=0x905)return 0;
 const struct plj110cw_end_target native=*target;
 const struct plj110_mipc_call_owner host=*owner;
 return plj110mi_submit(p,n,NULL,&native,NULL,NULL,&host);
}
/* Before writer selection, abandon only OUR guarded end slot. A selected
 * or partially written action is irrevocable here; keep its real token and
 * consume late CNF without retrying or retargeting it to a new client. */
void plj110_md_mipc_call_end_abandon(uint64_t token){
 if(!token)return;
 lck_mtx_lock(&plj110_mi_lock);
 for(unsigned i=0;i<PLJ110_MI_SLOTS;i++){
  struct plj110_mi_slot *s=&plj110_mi_slots[i];
  if(s->token!=token||s->call_guard!=2||s->state!=1)continue;
  s->state=6;s->len=0;bzero(s->frame,sizeof(s->frame));
  if(plj110_mc_end_token==token)plj110_mc_end_token=0;
  break;
 }
 lck_mtx_unlock(&plj110_mi_lock);
}
/* Guarded ANSWER0907 for the single owned MT call. Same irrevocability as
 * END: only an unselected state1 slot may be abandoned by its own token. */
uint64_t plj110_md_mipc_call_answer_submit(const uint8_t *p,uint32_t n,
 const struct plj110cw_end_target *target,const struct plj110_mipc_call_owner *owner){
 if(!target||!owner||!p||n!=16||plj110mi_u16(p+10)!=0x907)return 0;
 const struct plj110cw_end_target native=*target;
 const struct plj110_mipc_call_owner host=*owner;
 return plj110mi_submit(p,n,NULL,NULL,&native,NULL,&host);
}
void plj110_md_mipc_call_answer_abandon(uint64_t token){
 if(!token)return;
 lck_mtx_lock(&plj110_mi_lock);
 for(unsigned i=0;i<PLJ110_MI_SLOTS;i++){
  struct plj110_mi_slot *s=&plj110_mi_slots[i];
  if(s->token!=token||s->call_guard!=3||s->state!=1)continue;
  s->state=6;s->len=0;bzero(s->frame,sizeof(s->frame));
  if(plj110_mc_answer_token==token)plj110_mc_answer_token=0;
  break;
 }
 lck_mtx_unlock(&plj110_mi_lock);
}
uint64_t plj110_md_sim_at_submit(unsigned sim,const char *cmd){
 if(!cmd||sim>=plj110_md_sim_count()||plj110_md_sim_count()!=2)return 0;
 size_t n=strnlen(cmd,PLJ110_AT_COMMAND_MAX);
 if(n<4||n>=PLJ110_AT_COMMAND_MAX||cmd[n-1]!='\r')return 0;
 uint8_t frame[16+((PLJ110_AT_COMMAND_MAX+11)&~7u)]={0x84,0x19,0x54,0x24};
 frame[8]=(uint8_t)(1u<<sim);frame[10]=3;frame[16]=0;frame[17]=0x81;
 /* RfxSender sends a NUL-terminated string, NOT the tty trailing CR. */
 frame[18]=(uint8_t)n;frame[19]=(uint8_t)(n>>8);memcpy(frame+20,cmd,n-1);
 unsigned len=(unsigned)((n+11)&~7u);frame[14]=(uint8_t)len;frame[15]=(uint8_t)(len>>8);
 uint64_t token=plj110_md_mipc_submit(frame,16+len);bzero(frame,sizeof(frame));return token;
}
void plj110_md_sim_at_cancel(uint64_t token){
 lck_mtx_lock(&plj110_mi_lock);
 for(unsigned i=0;i<PLJ110_MI_SLOTS;i++){
  struct plj110_mi_slot *s=&plj110_mi_slots[i];if(!s->state||s->token!=token||s->id!=3)continue;
  if(s->state==2)s->cancelled=1;else bzero(s,sizeof(*s));break;
 }
 lck_mtx_unlock(&plj110_mi_lock);
}
static void plj110mi_read_abandon(uint64_t token,unsigned id){
 lck_mtx_lock(&plj110_mi_lock);
 for(unsigned slot=0;slot<PLJ110_MI_SLOTS;slot++){
  struct plj110_mi_slot *entry=&plj110_mi_slots[slot];
  if(!entry->state||entry->id!=id||entry->token!=token)continue;
  if(id==0x601&&!entry->smsc_query)break;
  bzero(entry,sizeof(*entry));break;
 }
 lck_mtx_unlock(&plj110_mi_lock);
}
void plj110_md_mipc_voice_rat_abandon(uint64_t token){plj110mi_read_abandon(token,0x42f);}
void plj110_md_mipc_finish_reason_abandon(uint64_t token){plj110mi_read_abandon(token,0x90f);}
void plj110_md_mipc_smsc_query_abandon(uint64_t token){plj110mi_read_abandon(token,0x601);}
void plj110_md_mipc_ims_registration_abandon(uint64_t token){plj110mi_read_abandon(token,0xa04);}
void plj110_md_mipc_ims_feature_abandon(uint64_t token){plj110mi_read_abandon(token,0xa02);}
void plj110_md_mipc_sip_registration_abandon(uint64_t token){
 lck_mtx_lock(&plj110_mi_lock);
 for(unsigned slot=0;slot<PLJ110_MI_SLOTS;slot++){
  struct plj110_mi_slot *entry=&plj110_mi_slots[slot];
  if(!entry->state||entry->token!=token||!entry->sip_registration)continue;
  bzero(entry,sizeof(*entry));break;
 }
 lck_mtx_unlock(&plj110_mi_lock);
}
int plj110_md_mipc_take(uint64_t token,uint8_t *out,uint32_t room,uint32_t *len){
 if(!token||!out||!len)return -1;
 int found=-1;*len=0;lck_mtx_lock(&plj110_mi_lock);
 for(unsigned i=0;i<PLJ110_MI_SLOTS;i++)if(plj110_mi_slots[i].state&&plj110_mi_slots[i].token==token){
  struct plj110_mi_slot *s=&plj110_mi_slots[i];found=0;
  if(s->state==3){
   if(s->len<=room){memcpy(out,s->frame,s->len);*len=s->len;found=1;bzero(s,sizeof(*s));}
   else found=-1;
  }else if(s->state==5){
   /* A complete oversized SMS CNF was drained, not synthesized/truncated. */
   *len=0;found=-2;bzero(s,sizeof(*s));
  }else if(s->state==6){
   /* Guard rejected BEFORE the unique writer. Not a fabricated MD CNF. */
   found=-3;bzero(s,sizeof(*s));
  }break;
 }
 lck_mtx_unlock(&plj110_mi_lock);return found;
}
/* Single QMI owner calls this. No payload (ICCID/IMSI/EF bytes) in diagnostics.
 * A CNF is a complete response, not a successful AT result: require exactly
 * one final OK/ERROR line. Reject truncated, duplicate or nonterminal results. */
int plj110_md_sim_at_take(uint64_t token,char *out,uint32_t room,int *result){
 static uint8_t frame[PLJ110_MIPC_FRAME_MAX];uint32_t n=0;
 if(!out||!room||!result)return -1;
 int ready=plj110_md_mipc_take(token,frame,sizeof(frame),&n);if(ready!=1)return ready;
 const uint8_t *text=NULL;unsigned len=0,at=16;int good=n>=16&&plj110mi_u16(frame+10)==4;
 while(good&&at<n){
  if(n-at<4){good=0;break;}
  unsigned tag=plj110mi_u16(frame+at)&0x7fff,k=plj110mi_u16(frame+at+2),size=k?((k+11)&~7u):16;
  if(size>n-at){good=0;break;}
  if(tag==0x100){if(text){good=0;break;}text=frame+at+4;len=k;}
  else if(tag==0&&(k!=4||frame[at+4]||frame[at+5]||frame[at+6]||frame[at+7]))good=0;
  at+=size;
 }
 out[0]=0;*result=PLJ110_AT_OVERFLOW;
 if(good&&text&&len&&len<=room&&text[len-1]==0&&strnlen((const char *)text,len)==len-1){
  unsigned pos=0,finals=0;int final_result=PLJ110_AT_MODEM_ERROR;
  while(pos<len-1&&good){
   while(pos<len-1&&(text[pos]=='\r'||text[pos]=='\n'))pos++;
   unsigned start=pos;
   while(pos<len-1&&text[pos]!='\r'&&text[pos]!='\n'){
    if(text[pos]<32||text[pos]>126)good=0;pos++;
   }
   unsigned k=pos-start;if(!k)continue;
   if(finals){good=0;break;}
   if(k==2&&!memcmp(text+start,"OK",2)){finals++;final_result=PLJ110_AT_OK;}
   else if((k==5&&!memcmp(text+start,"ERROR",5))||
      (k>=11&&!memcmp(text+start,"+CME ERROR:",11))||
      (k>=11&&!memcmp(text+start,"+CMS ERROR:",11))){finals++;final_result=PLJ110_AT_MODEM_ERROR;}
  }
  if(good&&finals==1){memcpy(out,text,len);*result=final_result;}
 }
 if(*result==PLJ110_AT_OVERFLOW){static unsigned logged;if(logged<12){logged++;
  printf("PLJ110 MIPC AT: CNF txn %llu rejected: frame bytes %u TLV text bytes %u framing %d (payload private)\n",token,n,len,good);}}
 bzero(frame,sizeof(frame));return 1;
}
int plj110_md_mipc_event(uint8_t *out,uint32_t room,uint32_t *len){
 if(!out||!len)return -1;int rc=0;*len=0;lck_mtx_lock(&plj110_mi_lock);
 if(plj110_mi_poisoned)rc=-1;
 else if(plj110_mi_count){
  unsigned n=plj110_mi_events[plj110_mi_head].len;
  if(n>room)rc=-1;
  else{memcpy(out,plj110_mi_events[plj110_mi_head].frame,n);*len=n;rc=1;
   bzero(&plj110_mi_events[plj110_mi_head],sizeof(plj110_mi_events[0]));plj110_mi_head=(plj110_mi_head+1)%PLJ110_MI_EVENTS;plj110_mi_count--;}
 }
 lck_mtx_unlock(&plj110_mi_lock);return rc;
}
static void plj110mi_online(int on){
 lck_mtx_lock(&plj110_mi_lock);plj110_mi_online=on&&plj110mi_enabled();
 /* MD loss is not deactivation proof. Do not discard any mutation/token. */
 if(!on){plj110_mi_poisoned=1;plj110_mi_bytes=0;bzero(plj110_mi_stream,sizeof(plj110_mi_stream));}
 lck_mtx_unlock(&plj110_mi_lock);
}
/* Header-only diagnostics (magic/pad/mask/flag/id/txid/len), never TLV payload. */
static void plj110mi_hdr_log(const char *what,const uint8_t *h){
 printf("PLJ110 MIPC: %s hdr %02x%02x%02x%02x %02x%02x%02x%02x mask 0x%02x flag 0x%02x id 0x%04x txn %u len %u\n",what,
  h[0],h[1],h[2],h[3],h[4],h[5],h[6],h[7],h[8],h[9],plj110mi_u16(h+10),plj110mi_u16(h+12),plj110mi_u16(h+14));
}
static void plj110mi_poison(const char *why){
 plj110_mi_poisoned=1;printf("PLJ110 MIPC: quarantined (%s); no bearer reuse\n",why);
 if(plj110_mi_bytes>=16)plj110mi_hdr_log("offending",plj110_mi_stream);
}
/* Lock held. CMGL ALL may exceed 15 native records. Drain ONLY a proven
 * owned 0608 header; no length guess, resync scan, partial/synthetic CNF. */
static int plj110mi_sms_oversize(unsigned need){
 if(plj110_mi_bytes!=16||plj110mi_u16(plj110_mi_stream+10)!=0x608||
  plj110_mi_stream[0]!=0x84||plj110_mi_stream[1]!=0x19||plj110_mi_stream[2]!=0x54||plj110_mi_stream[3]!=0x24)return 0;
 for(unsigned i=0;i<PLJ110_MI_SLOTS;i++){
  struct plj110_mi_slot *s=&plj110_mi_slots[i];
  if(s->state!=2||s->id!=0x607||s->txid!=plj110mi_u16(plj110_mi_stream+12)||s->mask!=plj110_mi_stream[8])continue;
  plj110_mi_sms_skip=need-16;plj110_mi_sms_skip_token=s->token;s->state=4;s->len=0;bzero(s->frame,sizeof(s->frame));
  printf("PLJ110 SMS: owned stored reply txn %u bytes %u exceeds capacity; draining exactly, WDS unchanged\n",s->txid,need);
  bzero(plj110_mi_stream,sizeof(plj110_mi_stream));plj110_mi_bytes=0;return 1;
 }
 return 0;
}
/* Framing follows the device's libmipc RX loop (mipc_init+0x4c0, 158.txt analysis):
 * READCOM(16), then READCOM(len@14); no check of magic, byte 9 (flag) or the SIM
 * mask on CNFs. Dispatch is msg_id>>14: 0 = CNF matched by txid, 1 = IND fanned
 * out per SIM bit in byte 8, 2 = MD->AP command. hs quarantined on the first
 * OPEN_CNF because it rejected byte 9 != 0 / required mask bit 0. */
static void plj110mi_rx(const uint8_t *p,unsigned n){
 static unsigned rx_logged;
 lck_mtx_lock(&plj110_mi_lock);
 if(!plj110mi_enabled()||plj110_mi_poisoned){lck_mtx_unlock(&plj110_mi_lock);return;}
 while(n&&!plj110_mi_poisoned){
  if(plj110_mi_sms_skip){
   unsigned k=n<plj110_mi_sms_skip?n:plj110_mi_sms_skip;
   p+=k;n-=k;plj110_mi_sms_skip-=k;
   if(!plj110_mi_sms_skip){
    for(unsigned i=0;i<PLJ110_MI_SLOTS;i++)if(plj110_mi_slots[i].state==4&&plj110_mi_slots[i].token==plj110_mi_sms_skip_token)
     plj110_mi_slots[i].state=5;
    plj110_mi_sms_skip_token=0;
   }
   continue;
  }
  unsigned need=plj110_mi_bytes<16?16:16+plj110mi_u16(plj110_mi_stream+14);
  if(need>PLJ110_MIPC_FRAME_MAX){
   if(plj110mi_sms_oversize(need))continue;
   plj110mi_poison("oversized frame");break;
  }
  unsigned k=need-plj110_mi_bytes;if(k>n)k=n;
  memcpy(plj110_mi_stream+plj110_mi_bytes,p,k);plj110_mi_bytes+=k;p+=k;n-=k;
  if(plj110_mi_bytes<16)continue;
  need=16+plj110mi_u16(plj110_mi_stream+14);
  if(need>PLJ110_MIPC_FRAME_MAX){
   if(plj110mi_sms_oversize(need))continue;
   plj110mi_poison("oversized frame");break;
  }
  if(plj110_mi_bytes<need)continue;
  unsigned id=plj110mi_u16(plj110_mi_stream+10),tx=plj110mi_u16(plj110_mi_stream+12),kind=id>>14;
  if(rx_logged<64){rx_logged++;plj110mi_hdr_log("RX",plj110_mi_stream);}
  if(plj110_mi_stream[0]!=0x84||plj110_mi_stream[1]!=0x19||plj110_mi_stream[2]!=0x54||plj110_mi_stream[3]!=0x24)
   printf("PLJ110 MIPC: RX magic differs (libmipc does not check it), framed by length\n");
  if(kind==0){
   unsigned i=0;
   for(;i<PLJ110_MI_SLOTS;i++){
    struct plj110_mi_slot *s=&plj110_mi_slots[i];
    if(s->state==2&&s->txid==tx&&id==(unsigned)s->id+1){
     if(s->call_guard==1)printf("PLJ110 CALL: MD dial CNF matched token %llu txid %u bytes %u cancelled %u\n",
       (unsigned long long)s->token,tx,need,s->cancelled);
     if(!s->cancelled&&s->id==0x909&&s->mask==2&&!plj110mi_call_busy())
      plj110mc_current(plj110_mi_stream,need,s->call_revision);
     if(s->cancelled)bzero(s,sizeof(*s));
     else{s->len=need;memcpy(s->frame,plj110_mi_stream,need);s->state=3;}break;
    }
   }
   if(i==PLJ110_MI_SLOTS)printf("PLJ110 MIPC: CNF id 0x%04x txn %u has no owner, dropped\n",id,tx);
  }else if(kind==1){
   plj110mm_rx(plj110_mi_stream,need,id,tx);
   plj110mc_rx(plj110_mi_stream,need,id,tx);
   if(id==0x4409||id==0x4419){ // cell160 diagnostic: RRC connection / physical channel indications, if the MD sends them
    static unsigned shown;if(shown<80){shown++;const uint8_t *q=plj110_mi_stream;unsigned m=need<40?need:40;char h[90];unsigned o=0;h[0]=0;
     for(unsigned j=16;j<m;j++)o+=(unsigned)snprintf(h+o,sizeof(h)-o,"%02x",q[j]);
     printf("PLJ110 MIPC DIAG: IND %04x simmask %u bytes %u payload %s\n",id,q[8],need,h);}
   }
   if((id==0x4202||id==0x4203||id==0x4302||id==0x4220)&&(plj110_mi_stream[8]&((1u<<plj110_md_sim_count())-1))){
    if(plj110_mi_count==PLJ110_MI_EVENTS){plj110mi_poison("event queue overflow");break;}
    unsigned at=(plj110_mi_head+plj110_mi_count++)%PLJ110_MI_EVENTS;
    plj110_mi_events[at].len=need;memcpy(plj110_mi_events[at].frame,plj110_mi_stream,need);
   }
   /* Census: a kind-1 id no consumer recognizes vanishes at this
    * fan-out. Name it once per boot (gated inside plj110mm_census) so an
    * unexpected MD indication is evidence instead of silence. The
    * recognition set mirrors the fan-out above exactly; nothing is
    * admitted or rerouted by logging it. */
   if(!plj110mm_id(id)&&!plj110mc_id(id)&&id!=0x4409&&id!=0x4419&&
      id!=0x4202&&id!=0x4203&&id!=0x4302&&id!=0x4220)
    plj110mm_census(id,plj110_mi_stream[8],need);
  }else if(kind==2&&plj110mm_id(id))plj110mm_rx(plj110_mi_stream,need,id,tx);
  else if(kind==2&&plj110mc_id(id))plj110mc_rx(plj110_mi_stream,need,id,tx);
  else printf("PLJ110 MIPC: MD command id 0x%04x txn %u ignored (no AP handler)\n",id,tx);
  bzero(plj110_mi_stream,sizeof(plj110_mi_stream));plj110_mi_bytes=0;
 }
 lck_mtx_unlock(&plj110_mi_lock);
}
struct plj110mi_selection {struct plj110_mi_slot *slot;uint8_t *frame;unsigned *len,*id,*tx;};
/* MD is held through native target check. For guarded END, bb_lock remains
 * held from actual allocation/deadline validation through state2 selection.
 * This is not physical TX: a release AFTER selection still drains the token. */
static int plj110mi_select(void *context){
 struct plj110mi_selection *a=(struct plj110mi_selection *)context;struct plj110_mi_slot *s=a->slot;
 if(s->id==0x909&&s->mask==2)s->call_revision=plj110_mc_outbound.revision;
 if(plj110mi_call_mutation(s->id))plj110cw_outbound_invalidate(&plj110_mc_outbound);
 if(s->call_guard==2)plj110_mc_end_selected=s->token;
 s->state=2;*a->len=s->len;*a->id=s->id;*a->tx=s->txid;memcpy(a->frame,s->frame,s->len);return 1;
}
static void plj110mi_tick(void){
 if(!plj110_md_at_online())return;
 static uint8_t frame[PLJ110_MIPC_FRAME_MAX];unsigned len=0,id=0,tx=0;
 lck_mtx_lock(&plj110_mi_lock);
 uint32_t reply_token=0,call_token=0;
 if(plj110_mi_online&&!plj110_mi_poisoned)reply_token=plj110mm_tx(frame,&len);
 if(plj110_mi_online&&!plj110_mi_poisoned&&!reply_token)call_token=plj110mc_tx(frame,&len);
 if(plj110_mi_online&&!plj110_mi_poisoned&&!reply_token&&!call_token){
  // Slots are recycled independently of enqueue order. Scanning by slot
  // index let newer requests overtake older ones (210: txn36 before txn19).
  // Tokens never wrap in this session; preserve FIFO among unsent requests.
  struct plj110_mi_slot *s=NULL;
  for(unsigned i=0;i<PLJ110_MI_SLOTS;i++)if(plj110_mi_slots[i].state==1&&
     (!s||plj110_mi_slots[i].token<s->token))s=&plj110_mi_slots[i];
  if(s){
   struct plj110cw_end_target current,target={s->call_epoch,s->call_revision,s->call_id,1,s->call_direction};
   int rejected=s->call_guard==1&&(plj110_mc_poisoned||plj110_mc_outbound.blocked||!plj110_mc_outbound.count_known||
      plj110_mc_outbound.native_count||plj110_mc_outbound.revision!=s->call_revision);
   /* Only state1 is still pre-TX. Retire it through local -3, never a fake
    * MD CNF; selected/partial SMS and physical ACK results retain owners. */
   if(plj110_mm_poisoned&&plj110mm_inbox_request(s->frame,s->len,s->id))rejected=1;
   /* Indexed mark-read carries its own host deadline. It is rechecked
    * here, even if the QMI owner has not polled since enqueue. Once state2
    * is selected no timeout/deletion can cancel or replay the physical TX. */
   if(s->sms_guard&&plj110mi_now_ms()>=s->sms_deadline_ms)rejected=1;
   if(s->call_guard==2){
    int ok=s->call_direction?plj110cw_end_target_inbound(&plj110_mc_inbound,&plj110_mc_current,&current):
     plj110cw_end_target(&plj110_mc_outbound,&plj110_mc_current,&current);
    if(!s->call_direction&&plj110_mc_inbound.pending)ok=0;
    if(plj110_mc_poisoned||!ok||!plj110cw_end_matches(&target,&current))rejected=1;
   }
   if(s->call_guard==3&&(plj110_mc_poisoned||
      !plj110cw_answer_target(&plj110_mc_inbound,&plj110_mc_current,&current)||!plj110cw_end_matches(&target,&current)))rejected=1;
   if(!rejected){
    struct plj110mi_selection selection={s,frame,&len,&id,&tx};
    if(s->call_guard==1||s->call_guard==2||s->call_guard==3){
     if(!coachz_baseband_call_guard(&s->call_owner,plj110mi_select,&selection))rejected=1;
    }else plj110mi_select(&selection);
   }
   if(rejected){
    /* State1 has not been selected: this DIAL never reached MD. */
    if(s->call_guard==1&&plj110_mc_dial_token==s->token)plj110_mc_dial_token=0;
    if(s->call_guard==2&&plj110_mc_end_token==s->token)plj110_mc_end_token=0;
    if(s->call_guard==3&&plj110_mc_answer_token==s->token)plj110_mc_answer_token=0;
    s->state=6;s->len=0;bzero(s->frame,sizeof(s->frame));
   }
  }
 }
 lck_mtx_unlock(&plj110_mi_lock);if(!len)return;
 if(reply_token||call_token){id=plj110mi_u16(frame+10);tx=plj110mi_u16(frame+12);}
 int rc=plj110md_tx(5,217,0,16+len,0,frame,len);bzero(frame,sizeof(frame));
 if(reply_token){
  printf("PLJ110 SMS: ACK token %u MD msg 0x%04x original txn %u transport %d\n",reply_token,id,tx,rc);
  plj110mm_tx_done(reply_token,rc);if(rc<0)plj110mi_online(0);return;
 }
 if(call_token){
  printf("PLJ110 CALL: RSP token %u MD msg 0x%04x original txn %u transport %d\n",call_token,id,tx,rc);
  plj110mc_tx_done(call_token,rc);if(rc<0)plj110mi_online(0);return;
 }
 printf("PLJ110 MIPC: TX msg 0x%04x txn %u bytes %u transport %d\n",id,tx,len,rc);
 if(rc<0)plj110mi_online(0); /* possible partial side effect: retain sent owner */
}

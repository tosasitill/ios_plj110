/* 20H392 Mav16: 27 creates a NON-PERSISTENT profile, c7 replaces its
 * settings, 31/32 select the resulting profile in Start20 (also V2). These are
 * adapter-owned QMI configuration objects, NOT MTK CIDs or connected calls.
 * Storage success means only RAM was changed. Only the IPv4 dialler can
 * create a modem call, and only matched ACT/GET/EIF can publish success.
 * The namespace is shared by WDS clients on one SIM (as on QMI), but never
 * across SIM/card epoch. IDs are not reused before reboot; DEL_CLIENT does
 * not erase another client's profile or an already copied bearer config.
 */
#include "PLJ110WDSOptions.inc"
struct plj110p_profile {
 bool used,configured;uint8_t sim,type,index;uint64_t epoch;
 unsigned len;uint8_t settings[PLJ110Q_REQ];
};
static plj110p_profile plj110p_profiles[64];
static unsigned plj110p_next[2][2];
static void plj110p_expire(){
 for(plj110p_profile &p:plj110p_profiles)if(p.used&&p.epoch!=plj110a_epoch)bzero(&p,sizeof(p));
}
static plj110p_profile *plj110p_find(unsigned sim,unsigned type,unsigned index){
 for(plj110p_profile &p:plj110p_profiles)
  if(p.used&&p.epoch==plj110a_epoch&&p.sim==sim&&p.type==type&&p.index==index)return &p;
 return nullptr;
}
static bool plj110p_request(uint32_t local,uint32_t port,const uint8_t *req,unsigned n,unsigned sim){
 unsigned id=plj110q_u16(req+3);
 if(id!=0x27&&id!=0x29&&id!=0x2b&&id!=0xc7)return false;
 plj110p_expire();unsigned error=0;plj110q_view key=plj110q_tlv(req,n,1);plj110p_profile *p=nullptr;
 if(sim>=plj110_md_sim_count())error=PLJ110Q_ARG;
 else if(id==0x27){
  // Runtime189: exactly ProfileType01/u8 (0 or 1), Persistence8f/u8=0.
  plj110q_view persist=plj110q_tlv(req,n,0x8f);
  if(!key.p||key.n!=1||key.p[0]>1||!persist.p||persist.n!=1||n!=15)error=PLJ110Q_ARG;
  else if(persist.p[0])error=PLJ110Q_UNSUPPORTED;
  else if(plj110p_next[sim][key.p[0]]>=255)error=PLJ110Q_BUSY;
  else{
   for(plj110p_profile &candidate:plj110p_profiles)if(!candidate.used){p=&candidate;break;}
   if(!p)error=PLJ110Q_BUSY;
   else{
    bzero(p,sizeof(*p));p->used=true;p->sim=(uint8_t)sim;p->type=key.p[0];
    p->index=(uint8_t)++plj110p_next[sim][p->type];p->epoch=plj110a_epoch;
    uint8_t identifier[2]={p->type,p->index};plj110q_packet reply(req);reply.tlv(1,identifier,2);reply.send(local,port);
    printf("PLJ110 PROFILE: create SIM%u type %u index %u epoch %llu RAM-only; no PDP claim\n",sim+1,p->type,p->index,p->epoch);
    return true;
   }
  }
 }else if(!key.p||key.n!=2||key.p[0]>1||!key.p[1])error=PLJ110Q_ARG;
 else if(!(p=plj110p_find(sim,key.p[0],key.p[1])))error=10; // INVALID_PROFILE
 else if(id==0xc7){
  plj110q_view persist=plj110q_tlv(req,n,0x8f);
  plj110o_profile_options options={};
  if(persist.p&&(persist.n!=1||persist.p[0]))error=PLJ110Q_UNSUPPORTED;
  else if((error=plj110o_decode_profile(req,n,options))!=0){}
  else{
   // Atomic replacement, not a modem write. Opaque options are retained,
   // not silently executed; Start validates what this dialler can apply.
   bzero(p->settings,sizeof(p->settings));memcpy(p->settings,req,n);p->len=n;p->configured=true;
   printf("PLJ110 PROFILE: configure SIM%u type %u index %u bytes %u RAM-only; no PDP claim\n",sim+1,p->type,p->index,n);
  }
 }else if(n!=12)error=PLJ110Q_ARG;
 else if(id==0x29)bzero(p,sizeof(*p));
 else{
  plj110q_packet reply(req);
  if(p->configured)for(unsigned at=7;at<p->len;at+=3+plj110q_u16(p->settings+at+1)){
   unsigned tag=p->settings[at],k=plj110q_u16(p->settings+at+1);
   if(tag!=1)reply.tlv((uint8_t)tag,p->settings+at+3,k);
  }
  reply.send(local,port);return true;
 }
 if(error)plj110bb_reply_error(local,port,req,n,(uint16_t)error);
 else{plj110q_packet reply(req);reply.send(local,port);}
 return true;
}
static unsigned plj110p_start(const uint8_t *req,unsigned n,unsigned sim,unsigned family,char *apn){
 plj110q_view primary=plj110q_tlv(req,n,0x31),secondary=plj110q_tlv(req,n,0x32);
 if(!primary.p&&!secondary.p)return 0;
 plj110p_expire();
 if((primary.p&&primary.n!=1)||(secondary.p&&secondary.n!=1))return PLJ110Q_ARG;
 plj110p_profile *p=primary.p?plj110p_find(sim,0,primary.p[0]):nullptr;
 if(primary.p&&(!p||!p->configured))return 10;
 // Native creates both types even on a 3GPP-only SIM. Validate the secondary
 // reference but never choose a CDMA profile as the fallback Internet APN.
 if(secondary.p&&!plj110p_find(sim,1,secondary.p[0]))return 10;
 if(!p||(family!=4&&family!=6))return PLJ110Q_UNSUPPORTED;
 plj110q_view pdp=plj110q_tlv(p->settings,p->len,0x11),auth=plj110q_tlv(p->settings,p->len,0x1d);
 if(pdp.p&&(pdp.n!=1||(pdp.p[0]!=(family==4?0:1)&&pdp.p[0]!=3)))return PLJ110Q_UNSUPPORTED; // IPv4 or dual-capable
 if(auth.p&&(auth.n!=1||auth.p[0]))return PLJ110Q_UNSUPPORTED;
 for(unsigned tag=0x1b;tag<=0x1c;tag++){
  plj110q_view credentials=plj110q_tlv(p->settings,p->len,(uint8_t)tag);
  if(credentials.p&&credentials.n)return PLJ110Q_UNSUPPORTED;
 }
 plj110o_profile_options options={};unsigned option_error=plj110o_decode_profile(p->settings,p->len,options);
 if(option_error)return option_error;
 plj110o_modem_plan plan=plj110o_make_plan(options);
 if((option_error=plj110o_start_route(plan))!=0){
  printf("PLJ110 PROFILE: Start SIM%u index %u present option %02x plan %u lacks qualified before-ACT route; no dial\n",sim+1,p->index,plan.blocked_tag,plan.kind);
  return option_error;
 }
 // These options affect modem configuration, not just QMI RAM metadata.
 // 29/37/38/39/47/4e are decoded/planned above. Any present29, including
 // subscribed/all-zero29, needs a real setter: TCM SET_EQOS sets the
 // requested-QoS marker and overwrites FIC QoS, unlike an absent request.
 // 1f is PCSCF address via PCO, 36 is emergency support; both are u8.
 const unsigned flags[]={0x1f,0x36};
 const unsigned sizes[]={1,1};
 for(unsigned j=0;j<2;j++){
  unsigned tag=flags[j];
  plj110q_view option=plj110q_tlv(p->settings,p->len,(uint8_t)tag);
  if(!option.p)continue;
  if(option.n!=sizes[j]){
   printf("PLJ110 PROFILE: Start SIM%u index %u malformed tag %02x length %u expected %u; no dial\n",sim+1,p->index,tag,option.n,sizes[j]);
   return PLJ110Q_ARG;
  }
  for(unsigned i=0;i<option.n;i++)if(option.p[i]){
   printf("PLJ110 PROFILE: Start SIM%u index %u unmapped nonzero modem option %02x length %u; no dial\n",sim+1,p->index,tag,option.n);
   return PLJ110Q_UNSUPPORTED;
  }
 }
 plj110q_view mask=plj110q_tlv(p->settings,p->len,0xdd);
 if(mask.p&&(mask.n!=8||plj110q_u32(mask.p)!=1||plj110q_u32(mask.p+4)))return PLJ110Q_UNSUPPORTED;
 for(unsigned at=7;at<p->len;at+=3+plj110q_u16(p->settings+at+1)){
  unsigned tag=p->settings[at];
  switch(tag){
   case 1:case 0x10:case 0x11:case 0x14:case 0x1b:case 0x1c:case 0x1d:
   case 0x1f:case 0x29:case 0x36:case 0x8f:case 0xdd:break;
   default:
    printf("PLJ110 PROFILE: Start SIM%u type 0 index %u unsupported configured tag %02x length %u; no dial\n",sim+1,p->index,tag,plj110q_u16(p->settings+at+1));
    return PLJ110Q_UNSUPPORTED;
  }
 }
 plj110q_view configured=plj110q_tlv(p->settings,p->len,0x14),explicit_apn=plj110q_tlv(req,n,0x14);
 plj110q_view chosen=explicit_apn.p?explicit_apn:configured;
 if(!plj110w_apn(chosen.p,chosen.n))return PLJ110Q_ARG;
 if(chosen.n)memcpy(apn,chosen.p,chosen.n);apn[chosen.n]=0;
 return 0;
}

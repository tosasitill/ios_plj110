#ifndef PLJ110_WDS_RESULT_INC
#define PLJ110_WDS_RESULT_INC
/* Bounded value-only facts. Included after the MIPC wire/TLV helpers.
 * GET identity is frozen by the owner when submitting GET205, and supplied
 * ONLY after consuming that exact token. CNF byte8 is not SIM provenance.
 * epoch is the existing card-pair epoch (plj110a_epoch), not a CID ownership proof.
 * family0/effective3 describes a physical dual-capable call, not its
 * initiating QMI client. MD may negotiate PDP1/2/3. Each host family is
 * qualified independently; no IPv4 owner is required for an IPv6 lease.
 * EIF4302 facts carry the dispatch SIM, card epoch and monotonic event serial.
 * No helper binds DPMAIF, changes an ACT lease, sends QMI, or claims host-ready.
 */
struct plj110wr_identity {
 uint64_t generation,epoch,if_floor;
 uint8_t sim,cid,family,effective_pdp_type;
};
struct plj110wr_family {
 bool address_present,mtu_present;
 uint32_t mtu;
 uint8_t address[16],dns[3][16],dns_count;
};
struct plj110wr_get {
 plj110wr_identity identity;
 uint32_t channel,trans_id;
 uint8_t modem_pdp;
 plj110wr_family v4,v6;
};
struct plj110wr_ifup {
 uint64_t epoch,serial;
 uint32_t channel,trans_id;
 uint8_t sim;
 plj110wr_family v4,v6;
};
struct plj110wr_settings {
 plj110wr_identity identity;
 uint64_t if_serial;
 uint32_t channel,trans_id;
 uint8_t modem_pdp;
 bool matched;
 plj110wr_family v4,v6;
};
static inline bool plj110wr_same_identity(const plj110wr_identity &a,const plj110wr_identity &b){
 return a.generation==b.generation&&a.epoch==b.epoch&&a.if_floor==b.if_floor&&
  a.sim==b.sim&&a.cid==b.cid&&a.family==b.family&&a.effective_pdp_type==b.effective_pdp_type;
}
static inline bool plj110wr_address(const uint8_t *p,unsigned bytes){
 uint8_t any=0;for(unsigned i=0;i<bytes;i++)any|=p[i];
 if(!any)return false;
 return bytes==4?(p[0]!=0&&p[0]!=127&&p[0]<224):p[0]!=0xff;
}
static inline bool plj110wr_optional_byte(const uint8_t *p,unsigned n,unsigned tag,unsigned &value){
 plj110q_view t=plj110w_tlv(p,n,tag);value=0;
 if(!t.p)return true;if(t.n!=1)return false;value=t.p[0];return true;
}
static inline bool plj110wr_get_family(const uint8_t *p,unsigned n,unsigned bytes,
 unsigned count_tag,unsigned address_tag,unsigned dns_count_tag,unsigned dns_tag,
 unsigned mtu_tag,bool requested,plj110wr_family &out){
 unsigned count=0,dns=0;
 if(!plj110wr_optional_byte(p,n,count_tag,count)||count>1||
    !plj110wr_optional_byte(p,n,dns_count_tag,dns)||dns>4)return false; // MD caps at 4 (913275ec)
 if(requested&&count!=1)return false;
 if(!requested&&(count||dns))return false;
 plj110q_view address=plj110w_tlv(p,n,address_tag);
 if(count){
  if(!address.p||address.n!=bytes||!plj110wr_address(address.p,bytes))return false;
  out.address_present=true;memcpy(out.address,address.p,bytes);
 }else if(address.p)return false;
 for(unsigned i=0;i<4;i++){
  plj110q_view d=plj110w_tlv(p,n,dns_tag+i);
  if(i<dns){if(!d.p||d.n!=bytes)return false;if(i<3)memcpy(out.dns[i],d.p,bytes);}
  else if(d.p)return false;
 }
 out.dns_count=(uint8_t)(dns>3?3:dns); // a 4th server is not used
 plj110q_view mtu=plj110w_tlv(p,n,mtu_tag);
 if(mtu.p){if(mtu.n!=4)return false;out.mtu_present=true;out.mtu=plj110q_u32(mtu.p);}
 /* Zero remains unspecified: no invented 1500/1280 or cross-family copy. */
 return true;
}
static inline bool plj110wr_decode_get(const uint8_t *p,unsigned n,
 const plj110wr_identity &query,plj110wr_get &output){
 bzero(&output,sizeof(output));plj110wr_get out={};unsigned result,cid,type,channel,trans;
 if(query.sim>=2||(query.family!=0&&query.family!=4&&query.family!=6)||
    (query.effective_pdp_type!=0&&query.effective_pdp_type!=1&&query.effective_pdp_type!=3)||
    !p||!plj110w_wire(p,n)||plj110q_u16(p+10)!=0x206||
    !plj110w_word(p,n,0,result)||result||!plj110w_byte(p,n,0x100,cid)||cid!=query.cid||
    !plj110w_byte(p,n,0x102,type)||!plj110w_word(p,n,0x125,channel)||channel>=20||
    !plj110w_word(p,n,0x129,trans)||trans%100!=channel)return false;
 // Physical call always requests PDP3, but each host family has its own lease.
 // Accept the MD's negotiated PDP1/2/3; family qualification happens separately.
 if(type<1||type>3)return false;
 out.identity=query;out.channel=channel;out.trans_id=trans;out.modem_pdp=(uint8_t)type;
 if(!plj110wr_get_family(p,n,4,0x103,0x8104,0x10d,0x810e,0x123,type!=2,out.v4)||
    !plj110wr_get_family(p,n,16,0x108,0x8109,0x112,0x8113,0x124,type!=1,out.v6))return false;
 output=out;return true;
}
static inline bool plj110wr_eif_family(const uint8_t *p,unsigned n,unsigned count_tag,
 unsigned address_tag,unsigned bytes,plj110wr_family &out){
 unsigned count=0;if(!plj110wr_optional_byte(p,n,count_tag,count)||count>1)return false;
 plj110q_view full=plj110w_tlv(p,n,address_tag);
 if(!count)return !full.p;
 /* Current RIL copies MTU at +0, address at +4; +bytes+4 is not a proved
  * prefix, gateway or subnet. IFUP103 is NOT a fallback IPv6 MTU. */
 if(!full.p||full.n!=bytes+8||!plj110wr_address(full.p+4,bytes))return false;
 out.address_present=out.mtu_present=true;out.mtu=plj110q_u32(full.p);
 memcpy(out.address,full.p+4,bytes);return true;
}
static inline bool plj110wr_decode_ifup(const uint8_t *p,unsigned n,unsigned sim,
 uint64_t epoch,uint64_t serial,plj110wr_ifup &output){
 bzero(&output,sizeof(output));plj110wr_ifup out={};unsigned trans,cmd;
 if(sim>=2||!serial||!p||!plj110w_wire(p,n)||plj110q_u16(p+10)!=0x4302||!(p[8]&(1u<<sim))||
    !plj110w_word(p,n,0x100,trans)||trans%100>=20||
    !plj110w_byte(p,n,0x101,cmd)||cmd!=0)return false;
 out.epoch=epoch;out.serial=serial;out.sim=(uint8_t)sim;
 out.trans_id=trans;out.channel=trans%100;
 if(!plj110wr_eif_family(p,n,0x104,0x8105,4,out.v4)||
    !plj110wr_eif_family(p,n,0x106,0x8107,16,out.v6)||
    (!out.v4.address_present&&!out.v6.address_present))return false;
 output=out;return true;
}
static inline bool plj110wr_match_family(const plj110wr_family &get,const plj110wr_family &eif,
 unsigned bytes,plj110wr_family &out){
 if(!get.address_present)return !eif.address_present;
 if(!eif.address_present||memcmp(get.address,eif.address,bytes))return false;
 // The network may give no MTU (MD then omits ACT/GET 0x123/0x124 and the
 // EIF MTU word is 0). Use whichever valid value exists (the smaller if both),
 // else 1500, the Android default for a PDN without a network MTU.
 const uint32_t low=bytes==4?68u:1280u;
 // An explicit invalid cap is not an absent cap; never enlarge it to 1500.
 if((eif.mtu_present&&eif.mtu&&(eif.mtu<low||eif.mtu>PLJ110D_TX_SIZE))||
    (get.mtu_present&&get.mtu&&(get.mtu<low||get.mtu>PLJ110D_TX_SIZE)))return false;
 bool e=eif.mtu_present&&eif.mtu>=low&&eif.mtu<=PLJ110D_TX_SIZE,g=get.mtu_present&&get.mtu>=low&&get.mtu<=PLJ110D_TX_SIZE;
 uint32_t mtu=e&&g?(eif.mtu<get.mtu?eif.mtu:get.mtu):e?eif.mtu:g?get.mtu:1500u;
 out=get;out.mtu=mtu;out.mtu_present=true;return true;
}
static inline bool plj110wr_match_settings(const plj110wr_get &get,const plj110wr_ifup &eif,
 const plj110wr_identity &current,plj110wr_settings &output){
 bzero(&output,sizeof(output));plj110wr_settings out={};
 if(!plj110wr_same_identity(get.identity,current)||eif.epoch!=current.epoch||
    eif.sim!=current.sim||eif.serial<=current.if_floor||
    eif.trans_id!=get.trans_id||eif.channel!=get.channel)return false;
 out.identity=current;out.if_serial=eif.serial;out.channel=get.channel;
 out.trans_id=get.trans_id;out.modem_pdp=get.modem_pdp;
 if(!plj110wr_match_family(get.v4,eif.v4,4,out.v4))bzero(&out.v4,sizeof(out.v4));
 if(!plj110wr_match_family(get.v6,eif.v6,16,out.v6))bzero(&out.v6,sizeof(out.v6));
 if(!out.v4.address_present&&!out.v6.address_present)return false;
 out.matched=true;output=out;return true;
}
static inline bool plj110wr_ipv4_facts(const plj110wr_settings &settings){
 return settings.matched&&(settings.modem_pdp==1||settings.modem_pdp==3)&&
  settings.channel<20&&settings.trans_id%100==settings.channel&&
  settings.if_serial>settings.identity.if_floor&&settings.v4.address_present&&
  plj110wr_address(settings.v4.address,4)&&settings.v4.mtu_present&&
  settings.v4.mtu>=68&&settings.v4.mtu<=PLJ110D_TX_SIZE&&settings.v4.dns_count<=3;
}
static inline void plj110wr_ipv4_tlv(plj110q_packet &p,unsigned tag,const uint8_t *ip){
 uint8_t le[4]={ip[3],ip[2],ip[1],ip[0]};p.tlv((uint8_t)tag,le,4);
}
static inline bool plj110wr_serialize_ipv4(const plj110wr_settings &settings,plj110q_packet &p){
 if(!plj110wr_ipv4_facts(settings))return false;
 plj110wr_ipv4_tlv(p,0x1e,settings.v4.address);
 for(unsigned i=0;i<settings.v4.dns_count&&i<2;i++)plj110wr_ipv4_tlv(p,0x15+i,settings.v4.dns[i]);
 uint32_t mtu=settings.v4.mtu;
 uint8_t le[4]={(uint8_t)mtu,(uint8_t)(mtu>>8),(uint8_t)(mtu>>16),(uint8_t)(mtu>>24)},family=4;
 p.tlv(0x29,le,4);p.tlv(0x2b,&family,1);
 return p.good; // No gateway/netmask or host-ready/route/DNS acceptance claim.
}
/* v6 half of a PDP2/3 call, verified by matched GET205+EIF4302.
 * iOS treats the modem address as the interface identifier and configures the
 * global address itself from the network RA (pdp_ip SLAAC), like a Qualcomm
 * modem's runtime settings. No prefix is invented here. */
static inline bool plj110wr_ipv6_attach_ready(const plj110wr_settings &settings){
 return settings.matched&&(settings.modem_pdp==2||settings.modem_pdp==3)&&
  settings.channel<20&&settings.trans_id%100==settings.channel&&
  settings.if_serial>settings.identity.if_floor&&settings.v6.address_present&&
  plj110wr_address(settings.v6.address,16)&&settings.v6.mtu_present&&
  settings.v6.mtu>=1280&&settings.v6.mtu<=PLJ110D_TX_SIZE&&settings.v6.dns_count<=3;
}
static inline bool plj110wr_serialize_ipv6(const plj110wr_settings &settings,plj110q_packet &p){
 if(!plj110wr_ipv6_attach_ready(settings))return false;
 uint8_t address[17];memcpy(address,settings.v6.address,16);address[16]=64; // 3GPP /64 per PDN
 p.tlv(0x25,address,17);
 for(unsigned i=0;i<settings.v6.dns_count&&i<2;i++)p.tlv((uint8_t)(0x27+i),settings.v6.dns[i],16);
 uint32_t mtu=settings.v6.mtu;
 uint8_t le[4]={(uint8_t)mtu,(uint8_t)(mtu>>8),(uint8_t)(mtu>>16),(uint8_t)(mtu>>24)},family=6;
 p.tlv(0x29,le,4);p.tlv(0x2b,&family,1);
 return p.good; // No gateway26: the router comes from the RA.
}
static inline bool plj110wr_serialize_ipv6_metadata(const plj110wr_settings &settings,plj110q_packet &p){
 if(!settings.matched||settings.identity.family!=6||!settings.v6.address_present||!settings.v6.mtu_present||
    settings.v6.mtu<1280||settings.v6.mtu>PLJ110D_TX_SIZE||settings.v6.dns_count>3)return false;
 for(unsigned i=0;i<settings.v6.dns_count&&i<2;i++)p.tlv((uint8_t)(0x27+i),settings.v6.dns[i],16);
 uint32_t mtu=settings.v6.mtu;
 uint8_t le[4]={(uint8_t)mtu,(uint8_t)(mtu>>8),(uint8_t)(mtu>>16),(uint8_t)(mtu>>24)},family=6;
 p.tlv(0x29,le,4);p.tlv(0x2b,&family,1);
 /* NO IPv6/CarrierIPv6 tags25/c0 (both need address16+prefix1), NO gateway26.
  * Caller must never publish connected merely because metadata encoded. */
 return p.good;
}

/* P-CSCF sourcing for IMS runtime settings. The MTK ACT CNF carries the
 * proxy lists the network returned in the PCO: pcscfV4 count tag 0x117
 * with addresses at 0x8118+i (4 B each), pcscfV6 count tag 0x11c with
 * addresses at 0x811d+i (16 B each). Tag assignment cross-checked two
 * ways: RmmDcEventHandler::decodeDataCallProfile in this device's
 * libmtkmipc-ril.so reads exactly those tags before printing its
 * pcscfV4/pcscfV6 dump, and this device's factory IMS ACT CNF
 * (radio-baseline.txt 18:38:15.639) carries 0x11c=2 plus two 16-byte
 * entries while the cbnet CNF carries neither list. The PDN's own
 * addresses remain the family fields decoded elsewhere (0x8104/0x8109). */
static inline bool plj110w_pcscf_decode(const uint8_t *p,unsigned n,plj110w_pcscf_list &out){
 bzero(&out,sizeof(out));unsigned count=0;
 if(!plj110wr_optional_byte(p,n,0x117,count)||count>4)return false;
 for(unsigned i=0;i<count;i++){
  plj110q_view t=plj110w_tlv(p,n,0x8118+i);
  if(!t.p||t.n!=4||!plj110wr_address(t.p,4))return false;
  memcpy(out.v4[i],t.p,4);
 }
 out.v4_count=(uint8_t)count;count=0;
 if(!plj110wr_optional_byte(p,n,0x11c,count)||count>4)return false;
 for(unsigned i=0;i<count;i++){
  plj110q_view t=plj110w_tlv(p,n,0x811d+i);
  if(!t.p||t.n!=16||!plj110wr_address(t.p,16))return false;
  memcpy(out.v6[i],t.p,16);
 }
 out.v6_count=(uint8_t)count;
 return out.v4_count||out.v6_count;
}
static inline void plj110w_pcscf_publish(unsigned sim,const uint8_t *p,unsigned n){
 if(sim>=2)return;
 plj110w_pcscf_list decoded;
 if(plj110w_pcscf_decode(p,n,decoded))plj110w_pcscf_lists[sim]=decoded;
}
/* An IMS settings context is a bearer whose effective APN is "ims"; the
 * proxy lists attach only when this SIM's factory ACT produced them. */
static inline bool plj110wr_ims_settings_applicable(const char *apn,const plj110w_pcscf_list &list){
 return apn&&!strcasecmp(apn,"ims")&&(list.v4_count||list.v6_count);
}
/* QMI wire format per 20H392 parseField<ProxyIPv4List/ProxyIPv6List>:
 * u8 count followed by raw addresses; IPv4 entries are byte-reversed
 * like plj110wr_ipv4_tlv (MIPC stores them little-endian). */
static inline bool plj110wr_serialize_pcscf(const plj110w_pcscf_list &list,plj110q_packet &p){
 if(list.v4_count){
  uint8_t buf[1+4*4];buf[0]=list.v4_count;
  for(unsigned i=0;i<list.v4_count;i++){
   buf[1+4*i]=list.v4[i][3];buf[2+4*i]=list.v4[i][2];
   buf[3+4*i]=list.v4[i][1];buf[4+4*i]=list.v4[i][0];
  }
  p.tlv(0x23,buf,(unsigned)(1+4*list.v4_count));
 }
 if(list.v6_count){
  uint8_t buf[1+16*4];buf[0]=list.v6_count;
  for(unsigned i=0;i<list.v6_count;i++)memcpy(buf+1+16*i,list.v6[i],16);
  p.tlv(0x2e,buf,(unsigned)(1+16*list.v6_count));
 }
 return p.good;
}
#endif

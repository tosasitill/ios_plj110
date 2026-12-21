/* 24A446 has no QMI IMSA service in its CommCenter open list. All observed
 * IMS state comes from the WMS 4a01 snapshot in PLJ110Messages.inc, and service
 * capability comes from the carrier policy cached there. This bridge answers
 * NAS33/NAS010b set/get requests from that proven state; unsupported IDs are
 * rejected with the native QMI error and no modem write is issued. */
struct plj110i_sample {
 uint64_t epoch,token,deadline,sampled;
 uint8_t features[6],last_voice;
 bool online,valid,requested;
};
struct plj110i_setting {
 uint64_t host,generation,epoch,until;
 unsigned slot,sim;
 uint16_t id,txn,error;
 uint8_t value;
 bool used,done;
};
static plj110i_sample plj110i_samples[2];
static plj110i_setting plj110i_pending[16];

static unsigned plj110i_mask(const uint8_t f[6]){
 return ((f[0]&1u)?1u:0u)|(f[4]?2u:0u);
}
static unsigned plj110i_services(unsigned sim){
 const plj110i_sample &s=plj110i_samples[sim];
 if(s.valid&&s.epoch==plj110ds_epoch)return plj110i_mask(s.features);
 return plj110m_factory_enabled()&&plj110m_sims[sim].fx_stage>=4?plj110m_ims_service_mask():0;
}
static void plj110i_del(unsigned slot){
 for(plj110i_setting &w:plj110i_pending)if(w.used&&w.slot==slot)bzero(&w,sizeof(w));
}
static bool plj110i_binding_busy(unsigned slot){
 for(const plj110i_setting &w:plj110i_pending)if(w.used&&w.slot==slot)return true;
 return false;
}
static bool plj110i_matches(uint16_t id,unsigned value,const uint8_t f[6]){
 if(id==0x10b)return value<=1&&((f[0]>>1)&1u)==value;
 if(id==0x33)return value<=2&&(value==2||(f[0]&1u)!=0);
 return false;
}
static void plj110i_failed(unsigned sim){
 for(plj110i_setting &w:plj110i_pending)if(w.used&&w.sim==sim&&!w.done){
  w.done=true;w.error=PLJ110Q_NOT_READY;
 }
}
static void plj110i_read(unsigned sim,uint64_t now){
 plj110i_sample &s=plj110i_samples[sim];plj110m_sim &m=plj110m_sims[sim];
 if(s.token&&plj110q_ms()>s.deadline){s.token=0;s.requested=false;}
 if(!m.reg_valid||m.fx_stage<4){s.valid=false;plj110i_failed(sim);return;}
 plj110m_factory_ims_bytes(s.features);
 s.epoch=plj110ds_epoch;s.sampled=now;s.valid=true;s.requested=false;s.token=0;
 s.last_voice=m.reg==2?1:0;
}
static void plj110i_poll(){
 uint64_t now=plj110q_ms();
 for(unsigned sim=0;sim<2;sim++)plj110i_read(sim,now);
 for(plj110i_setting &w:plj110i_pending)if(w.used&&!w.done&&w.sim<2){
  const plj110i_sample &s=plj110i_samples[w.sim];
  if(s.valid&&s.epoch==w.epoch){
   w.done=true;w.error=plj110i_matches(w.id,w.value,s.features)?0:PLJ110Q_UNSUPPORTED;
  }else if(now>=w.until){w.done=true;w.error=PLJ110Q_NOT_READY;}
 }
}
/* NAS GetSysInfo (0x004d) / SysInfo indication (0x004e) voice support.
 * libqmi tags: 0x21 = LTE voice support, 0x29 = IMS voice support (u8,
 * 1 = supported); NOTES r2172/r2175 recorded both at 1 on NR SA. The
 * previous stub emitted a single TLV 0x14, which is LTE *service status*
 * and is already present (3 bytes) earlier in the same SysInfo packet, so
 * CommCenter never saw an IMS voice-support TLV, kept Ims Voice Support
 * kNotSupported / qualifiedToBringupPDN[0], and zeroed the bars
 * (Data-only attached) despite NAS73 sysmode 12 services 0x3 and a real
 * NR sample (r2194). Emit both tags in response and indication alike;
 * a parser that only reads one of them ignores the other.
 * Value semantics: serving-network VoPS *support*, not IMS registration.
 * AT+CIREG? read 2,0,0 at 16 s in r2194 (before the factory IMS ACT was
 * accepted at 41/46 s) and is diagnostic only -- gating support on IMS
 * already being registered would be circular, since qualifiedToBringupPDN
 * is what lets CommCenter bring the IMS PDN up. Support is therefore
 * claimed only from proven inputs: caller has CGATT=1 and LTE or NR SA
 * registration, and plj110i_services() proves the carrier voice service
 * from the accepted factory IMS config (fx_stage>=4). It must not depend
 * on the MIPC registration snapshot validity/epoch: an unclassified
 * snapshot (reg_valid=false) says nothing about network VoPS and must
 * not withdraw support for the boot. */
static void plj110i_voice(plj110q_packet &p,unsigned sim,bool ind,bool lte,bool nr){
 unsigned services=plj110i_services(sim);
 uint8_t voice=((lte||nr)&&(services&1u))?1:0;
 p.tlv(0x21,&voice,1);
 p.tlv(0x29,&voice,1);
 static int last[2]={-1,-1};
 if(sim<2&&last[sim]!=(int)voice){last[sim]=(int)voice;
  printf("PLJ110 IMS: SysInfo SIM%u %s voice-support TLV 0x21=%u 0x29=%u (%s, services 0x%x; support, not IMS registration)\n",
   sim+1,ind?"indication":"response",voice,voice,lte&&nr?"LTE+NR":nr?"NR SA":lte?"LTE":"no serving RAT",services);}
}

/* NAS 0x0033 SetSystemSelectionPreference, TLV 0x33 = IMS preference
 * (2 = WithVoLTE; docs/network/cellular-data.md section 6).
 * CommCenter sends it once per SIM at NAS bind (r2194: 19.0 s, both
 * SIMs) and the previous dead stub rejected it UNSUPPORTED(94) every
 * boot, so the preference was never confirmed. The modem already
 * carries the same policy from the factory replay: 0a00 six bytes
 * with byte0 = VoLTE|VoNR, accepted by the modem (fx_stage>=4) at
 * 16.1 s, before CommCenter asks, and the MIPC snapshot later reads
 * registered. ACK therefore only the exact observed shape (single
 * TLV 0x33/1=2, len 11) and only while that accepted factory config
 * proves the voice service; no modem write is issued, and an
 * unproven state falls through to the native UNSUPPORTED reject
 * instead of an ACK on spec. Every other NAS33 variant (TLV
 * 0x01/0x18/0x2e/0x31/0x32/0x34/0xa4-0xa8) and NAS010b VoNR
 * (TLV 0x01/4, value semantics unclosed) likewise keep the reject
 * so their shapes stay visible in the boot log. 24A446 never opens
 * QMI IMSA(0x21); this is not IMS registration. */
static bool plj110i_request(unsigned slot,const uint8_t *req,unsigned len){
 if(!req||len!=11||plj110q_u16(req+3)!=0x33)return false;
 plj110q_view v=plj110q_tlv(req,len,0x33);
 if(!v.p||v.n!=1||v.p[0]!=2)return false;
 unsigned sim=plj110q_clients[slot].sim_slot;
 if(sim>=2||!plj110m_factory_enabled()||plj110m_sims[sim].fx_stage<4||
    !(plj110i_services(sim)&1u))return false;
 plj110q_packet p(req);
 p.send(CBQ_PORT_BASE+slot,PLJ110BB_PORT_BASE+3);
 static unsigned logged;
 if(logged<8){logged++;printf("PLJ110 IMS: NAS33 WithVoLTE SIM%u acknowledged (factory IMS config accepted; no modem write, not registration)\n",sim+1);}
 return true;
}

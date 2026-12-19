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
static void plj110i_voice(plj110q_packet &p,unsigned sim,bool ind,bool lte,bool nr){
 const plj110i_sample &s=plj110i_samples[sim];
 uint8_t voice=(s.valid&&s.epoch==plj110ds_epoch&&(lte||nr))?1:0;
 (void)ind;
 p.tlv(0x14,&voice,1); /* TLV 0x14: IMS voice support, 1=present */
}

/* 24A446 never opens QMI IMSA(0x21) from CommCenter: NAS33/NAS010b are
 * carrier policy reads/writes with no writable service on this target.
 * Report unsupported natively; no modem setting is synthesized. */
static bool plj110i_request(unsigned slot,const uint8_t *req,unsigned len){
 (void)slot;
 if(!req||len<7)return false;
 unsigned service=req[4]-(unsigned)PLJ110BB_PORT_BASE;
 uint16_t id=plj110q_u16(req+3);
 if(service!=0x21||!(id==0x33||id==0x10b||id==0xa04||id==0xa05||id==0x4a01))return false;
 return false;
}

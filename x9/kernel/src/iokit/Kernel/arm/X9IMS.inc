/* 24A446 has no QMI IMSA service in its CommCenter open list. All observed
 * IMS state comes from the WMS 4a01 snapshot in X9Messages.inc, and service
 * capability comes from the carrier policy cached there. This bridge answers
 * NAS33/NAS010b set/get requests from that proven state; unsupported IDs are
 * rejected with the native QMI error and no modem write is issued. */
struct x9i_sample {
 uint64_t epoch,token,deadline,sampled;
 uint8_t features[6],last_voice;
 bool online,valid,requested;
};
struct x9i_setting {
 uint64_t host,generation,epoch,until;
 unsigned slot,sim;
 uint16_t id,txn,error;
 uint8_t value;
 bool used,done;
};
static x9i_sample x9i_samples[2];
static x9i_setting x9i_pending[16];

static unsigned x9i_mask(const uint8_t f[6]){
 return ((f[0]&1u)?1u:0u)|(f[4]?2u:0u);
}
static unsigned x9i_services(unsigned sim){
 const x9i_sample &s=x9i_samples[sim];
 if(s.valid&&s.epoch==x9ds_epoch)return x9i_mask(s.features);
 return x9m_factory_enabled()&&x9m_sims[sim].fx_stage>=4?x9m_ims_service_mask():0;
}
static void x9i_del(unsigned slot){
 for(x9i_setting &w:x9i_pending)if(w.used&&w.slot==slot)bzero(&w,sizeof(w));
}
static bool x9i_binding_busy(unsigned slot){
 for(const x9i_setting &w:x9i_pending)if(w.used&&w.slot==slot)return true;
 return false;
}
static bool x9i_matches(uint16_t id,unsigned value,const uint8_t f[6]){
 if(id==0x10b)return value<=1&&((f[0]>>1)&1u)==value;
 if(id==0x33)return value<=2&&(value==2||(f[0]&1u)!=0);
 return false;
}
static void x9i_failed(unsigned sim){
 for(x9i_setting &w:x9i_pending)if(w.used&&w.sim==sim&&!w.done){
  w.done=true;w.error=X9Q_NOT_READY;
 }
}
static void x9i_read(unsigned sim,uint64_t now){
 x9i_sample &s=x9i_samples[sim];x9m_sim &m=x9m_sims[sim];
 if(s.token&&x9q_ms()>s.deadline){s.token=0;s.requested=false;}
 if(!m.reg_valid||m.fx_stage<4){s.valid=false;x9i_failed(sim);return;}
 x9m_factory_ims_bytes(s.features);
 s.epoch=x9ds_epoch;s.sampled=now;s.valid=true;s.requested=false;s.token=0;
 s.last_voice=m.reg==2?1:0;
}
static void x9i_poll(){
 uint64_t now=x9q_ms();
 for(unsigned sim=0;sim<2;sim++)x9i_read(sim,now);
 for(x9i_setting &w:x9i_pending)if(w.used&&!w.done&&w.sim<2){
  const x9i_sample &s=x9i_samples[w.sim];
  if(s.valid&&s.epoch==w.epoch){
   w.done=true;w.error=x9i_matches(w.id,w.value,s.features)?0:X9Q_UNSUPPORTED;
  }else if(now>=w.until){w.done=true;w.error=X9Q_NOT_READY;}
 }
}
static void x9i_voice(x9q_packet &p,unsigned sim,bool ind,bool lte,bool nr){
 const x9i_sample &s=x9i_samples[sim];
 uint8_t voice=(s.valid&&s.epoch==x9ds_epoch&&(lte||nr))?1:0;
 (void)ind;
 p.tlv(0x14,&voice,1); /* TLV 0x14: IMS voice support, 1=present */
}

/* 24A446 never opens QMI IMSA(0x21) from CommCenter: NAS33/NAS010b are
 * carrier policy reads/writes with no writable service on this target.
 * Report unsupported natively; no modem setting is synthesized. */
static bool x9i_request(unsigned slot,const uint8_t *req,unsigned len){
 (void)slot;
 if(!req||len<7)return false;
 unsigned service=req[4]-(unsigned)X9BB_PORT_BASE;
 uint16_t id=x9q_u16(req+3);
 if(service!=0x21||!(id==0x33||id==0x10b||id==0xa04||id==0xa05||id==0x4a01))return false;
 return false;
}

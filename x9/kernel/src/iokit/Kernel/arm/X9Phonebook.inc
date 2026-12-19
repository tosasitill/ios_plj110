/* QMI PBM, restricted to the bound USIM's own-number EF (6F40).
 * 24A446 QMIPhonebookCommandDriver uses 22 for both fetch and record IND.
 * The client's other books, writes and emergency lists are unsupported.
 * No phone number is logged or retained in a per-card cache. */
struct x9pbm_client {uint64_t host,ready_epoch;bool ready_events,announced;};
static x9pbm_client x9pbm_clients[CBQ_MAX_CLIENTS];
static constexpr unsigned X9PBM_MAX_RECORDS=10;
static bool x9pbm_present(){
 return x9_md_sim_count()==1||(x9ds_pair&&x9ds_mapped_apps);
}
static bool x9pbm_live(const x9q_job &j){
 unsigned slot=j.local-CBQ_PORT_BASE;
 return slot<CBQ_MAX_CLIENTS&&j.pb_host&&j.sim_slot<x9_md_sim_count()&&
  j.generation==x9q_clients[slot].generation&&j.sim_slot==x9q_clients[slot].sim_slot&&
  x9pbm_clients[slot].host==j.pb_host&&j.pb_epoch==x9ds_epoch&&x9pbm_present()&&
  x9qr_host(slot,0x0c)==j.pb_host;
}
static void x9pbm_request(uint32_t local,uint32_t port,const uint8_t *req,unsigned len){
 unsigned slot=local-CBQ_PORT_BASE,id=x9q_u16(req+3);
 x9q_client &c=x9q_clients[slot];x9pbm_client &pb=x9pbm_clients[slot];
 uint64_t host=x9qr_host(slot,0x0c);x9q_view v=x9q_tlv(req,len,1);
 unsigned error=0;uint8_t accepted[4]={};
 if(!host)error=X9Q_NOT_READY;
 else if(!v.p||len!=10+v.n)error=X9Q_ARG;
 else if(id==0x1a){ // BindSubscription, zero-based primary/secondary
  if(v.n!=1||v.p[0]>=x9_md_sim_count())error=X9Q_ARG;
  else{
   for(const x9q_job &j:x9q_jobs)if(j.used&&!j.probe&&j.local==local)error=X9Q_BUSY;
   if(!error){bzero(&pb,sizeof(pb));c.sim_slot=v.p[0];pb.host=host;}
  }
 }else if(pb.host!=host)error=X9Q_NOT_READY;
 else if(id==1){
  if(v.n!=4)error=X9Q_ARG;
  else{
   // Return the effective mask. Only PB_READY is implemented.
   accepted[0]=(uint8_t)(v.p[0]&2);pb.ready_events=accepted[0]!=0;
   if(!pb.ready_events)pb.announced=false;
  }
 }else if(id==0x11||id==2||id==0x22){
  if(v.n!=(id==0x22?7u:3u)||v.p[0]!=2u*c.sim_slot)error=X9Q_ARG;
  else if(x9q_u16(v.p+1)!=4)error=X9Q_UNSUPPORTED;
  else if(!x9pbm_present())error=X9Q_NOT_READY;
  else if(id==0x22&&(!x9q_u16(v.p+3)||x9q_u16(v.p+5)<x9q_u16(v.p+3)))error=X9Q_ARG;
  else{
   x9q_job *j=nullptr;
   if(!x9q_enqueue(local,port,req,len,false,&j))error=X9Q_BUSY;
   else{
    j->pb_epoch=x9ds_epoch;j->pb_host=host;j->deadline=x9q_ms()+20000;
    return;
   }
  }
 }else error=X9Q_UNSUPPORTED;
 if(error){x9q_reject(local,port,req,len,(uint16_t)error);return;}
 x9q_packet p(req);
 if(id==1)p.tlv(0x10,accepted,sizeof(accepted));
 p.send(local,port);
}
/* The fixed tail follows the alpha identifier. Only a complete, numeric
 * primary number is representable here. No extension EF or contact reads.
 * Returns 0 for an unused number, -1 for malformed/unsupported input. */
static int x9pbm_number(const uint8_t *record,unsigned n,uint8_t *out){
 if(n<14)return -1;
 const uint8_t *tail=record+n-14;
 unsigned len=tail[0];
 if(!len||len==0xff)return 0;
 if(len<2||len>11||!(tail[1]&0x80)||(tail[13]!=0xff&&tail[13]!=0))return -1;
 unsigned ton=(tail[1]>>4)&7,plan=tail[1]&15;
 if(ton>2||plan>1)return -1;
 out[0]=(uint8_t)ton;out[1]=(uint8_t)plan;
 unsigned digits=0;
 for(unsigned k=0;k<2*(len-1);k++){
  unsigned d=(tail[2+k/2]>>(4*(k&1)))&15;
  if(d==15&&k+1==2*(len-1))break;
  if(d>9)return -1;
  out[3+digits++]=(uint8_t)('0'+d);
 }
 out[2]=(uint8_t)digits;out[3+digits]=0; // empty display name
 return (int)digits+4;
}
static void x9pbm_flush(x9q_job &j){
 x9pbm_client &pb=x9pbm_clients[j.local-CBQ_PORT_BASE];
 uint8_t session=(uint8_t)(2*j.sim_slot);
 uint8_t response[12]={0x10,4,0,session,4,0,0};
 uint8_t ready[6]={1,3,0,session,4,0};
 unsigned length=7,bytes=0;uint16_t ind=0;const uint8_t *body=nullptr;
 if(j.id==0x11){
  if(pb.ready_events&&(!pb.announced||pb.ready_epoch!=j.pb_epoch)){
   ind=0x0b;body=ready;bytes=sizeof(ready);
  }
 }else if(j.id==2){
  length=12;response[1]=9;response[6]=j.raw[8];response[8]=(uint8_t)j.record_count;
  response[10]=20; // max digits from 10 BCD bytes, no alpha name exposed
 }else{
  length=5;response[1]=2;response[3]=j.raw[8];response[4]=0;
  if(j.raw[8]){ind=j.id;body=j.raw;bytes=j.raw_len;cbq_wr16(j.raw+1,bytes-3);}
 }
 const x9qr_sdu result={false,x9q_u16(j.req+1),j.id,0,response,length};
 const x9qr_sdu event={true,0,ind,0,body,bytes};
 if(!x9pbm_live(j)){x9q_error(j,X9Q_NOT_READY);return;}
 if(!x9qr_deliver(j.local-CBQ_PORT_BASE,0x0c,j.pb_host,j.deadline,result,ind?&event:nullptr)){
  j.order=++x9q_order;x9q_active=-1;return;
 }
 if(ind==0x0b){pb.announced=true;pb.ready_epoch=j.pb_epoch;}
 static unsigned logged;
 if(logged<24){logged++;printf("X9 PBM: SIM%u msg 0x%02x records %u used %u ind 0x%02x (numbers private)\n",
   j.sim_slot+1,j.id,j.record_count,j.raw[8],ind);}
 bzero(&j,sizeof(j));x9q_active=-1;
}
static void x9pbm_decode(x9q_job &j,const char *r){
 uint8_t data[255]={},a,b;unsigned n=0;
 if(!x9pbm_live(j)){x9q_error(j,X9Q_NOT_READY);return;}
 if(!x9q_crsm(r,data,sizeof(data),n,a,b)||!x9q_sw(a,b)){x9q_error(j,X9Q_NOT_READY);return;}
 if(j.stage==5){
  if(!x9q_fcp(j,data,n,0x6f40)||j.structure!=2||!j.record_count||
     j.record_count>X9PBM_MAX_RECORDS||j.record_size<14||j.record_size>255){
   x9q_error(j,X9Q_UNSUPPORTED);return;
  }
  j.raw_len=9;j.raw[0]=1;j.raw[3]=1;j.raw[5]=(uint8_t)(2*j.sim_slot);j.raw[6]=4;
  j.record=1;j.amount=j.record_count;
  if(j.id==0x22){
   j.record=x9q_u16(j.req+13);j.amount=x9q_u16(j.req+15);
   if(j.amount==0xffff)j.amount=j.record_count;
   if(!j.record||j.record>j.amount||j.amount>j.record_count){x9q_error(j,X9Q_ARG);return;}
  }
 }else if(j.stage==6&&n==j.record_size&&j.raw_len<=sizeof(j.raw)-26){
  int used=x9pbm_number(data,n,j.raw+j.raw_len+2);
  bzero(data,sizeof(data));
  if(used<0){x9q_error(j,X9Q_UNSUPPORTED);return;}
  if(used){
   cbq_wr16(j.raw+j.raw_len,j.record);j.raw_len+=2+(unsigned)used;j.raw[8]++;
  }
  j.record++;
 }else{x9q_error(j,X9Q_INTERNAL);return;}
 if(j.id!=0x11&&j.record<=j.amount){
  x9q_sim_command(j,178,0x6f40,j.record,4,j.record_size,"3F007FFF",6);return;
 }
 j.stage=7;x9pbm_flush(j);
}

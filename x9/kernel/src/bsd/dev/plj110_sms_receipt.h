/* Structural admission for retained WMS/IMSA terminal SDUs. This checks
 * framing/result only; it does not validate the operation payload or prove
 * modem, SIM, host-consumer, or durable-storage completion. */
#ifndef PLJ110_SMS_RECEIPT_H
#define PLJ110_SMS_RECEIPT_H
#include <stdint.h>
static inline unsigned plj110sr_u16(const uint8_t *p){return p[0]|((unsigned)p[1]<<8);}
/* The two read results have different schemas. In particular IMSA20
 * cannot take a WMS RawSend20 reference or a service-capability TLV. */
static inline int plj110sr_read_response(unsigned service,const uint8_t *p,unsigned n){
 if(!p||n<14||n>41||p[0]!=2||plj110sr_u16(p+5)!=n-7||
    p[7]!=2||plj110sr_u16(p+8)!=4)return 0;
 unsigned id=plj110sr_u16(p+3);
 if(!((service==5&&id==0x34)||(service==0x21&&id==0x20)))return 0;
 unsigned result=plj110sr_u16(p+10),error=plj110sr_u16(p+12);
 if(result==1)return n==14&&error!=0;
 if(result||error)return 0;
 if(service==0x21)return n==21&&p[14]==0x12&&plj110sr_u16(p+15)==4&&
   (p[17]==0||p[17]==2)&&!p[18]&&!p[19]&&!p[20];
 if(n<22||p[14]!=1||plj110sr_u16(p+15)!=n-17||p[17]!='1'||p[20]!=n-21||
    !((p[18]=='2'&&p[19]=='9')||(p[18]=='4'&&p[19]=='5')))return 0;
 for(unsigned i=21;i<n;i++)if(p[i]<'0'||p[i]>'9')return 0;
 return 1;
}
/* RawSend20: result TLV, then exactly one 16-bit message reference on
 * success. An error has no reference. This is host queue admission only. */
static inline int plj110sr_send_response(const uint8_t *p,unsigned n){
 if(!p||(n!=14&&n!=19)||p[0]!=2||plj110sr_u16(p+3)!=0x20||
    plj110sr_u16(p+5)!=n-7||p[7]!=2||plj110sr_u16(p+8)!=4)return 0;
 unsigned result=plj110sr_u16(p+10),error=plj110sr_u16(p+12);
 if(result==1)return n==14&&error!=0;
 return result==0&&error==0&&n==19&&p[14]==1&&plj110sr_u16(p+15)==2;
}
static inline int plj110sr_storage_response(const uint8_t *p,unsigned n){
 if(!p||n<14||n>1536||p[0]!=2||plj110sr_u16(p+5)!=n-7)return 0;
 unsigned id=plj110sr_u16(p+3);if(id!=0x31&&id!=0x22&&id!=0x23)return 0;
 unsigned at=7;int result_seen=0;uint8_t seen[256]={0};
 while(at<n){
  if(n-at<3)return 0;
  unsigned tag=p[at],k=plj110sr_u16(p+at+1);if(k>n-at-3||seen[tag])return 0;
  seen[tag]=1;
  if(tag==2){
   if(k!=4||plj110sr_u16(p+at+3)>1||
      (!!plj110sr_u16(p+at+3))!=(!!plj110sr_u16(p+at+5)))return 0;
   result_seen=1;
  }
  at+=3+k;
 }
 return result_seen;
}
#endif

/* Single physical-MD owner; callers only enqueue/take under a short mutex.
 * AT has no transaction id. A missing final result quarantines ttyC0 until boot. */
#include "plj110_modem_bridge.h"
#define PLJ110_AT_SLOTS 16u
static LCK_GRP_DECLARE(plj110_at_grp,"plj110_at_bridge");
static LCK_MTX_DECLARE(plj110_at_lock,&plj110_at_grp);
struct plj110_at_slot {
 uint64_t token;
 uint32_t state,timeout_ms; /* free, queued, sent, completed */
 int result,cancelled;
 char command[PLJ110_AT_COMMAND_MAX],response[PLJ110_AT_RESPONSE_MAX];
};
static struct plj110_at_slot plj110_at_slots[PLJ110_AT_SLOTS];
static uint64_t plj110_at_next_token;
static int plj110_at_online,plj110_at_initialized,plj110_at_poisoned,plj110_at_active=-1;
static unsigned plj110_at_sent_ms;
static int plj110_at_enabled(void){return plj110_arg("plj110_bb",0)&&plj110_arg("plj110_qmi_at",1);}
int plj110_md_at_online(void){
 lck_mtx_lock(&plj110_at_lock);
 int on=plj110_at_online&&plj110_at_initialized&&!plj110_at_poisoned;
 lck_mtx_unlock(&plj110_at_lock);return on;
}
uint64_t plj110_md_at_submit(const char *cmd,uint32_t timeout){
 if(!cmd||timeout<100||timeout>60000)return 0;
 size_t n=strnlen(cmd,PLJ110_AT_COMMAND_MAX);
 if(n<3||n>=PLJ110_AT_COMMAND_MAX||cmd[n-1]!='\r'||cmd[0]!='A'||cmd[1]!='T')return 0;
 for(size_t i=0;i<n-1;i++)if((unsigned char)cmd[i]<32||(unsigned char)cmd[i]>126)return 0;
 uint64_t token=0;
 lck_mtx_lock(&plj110_at_lock);
 if(plj110_at_online&&plj110_at_initialized&&!plj110_at_poisoned)for(unsigned i=0;i<PLJ110_AT_SLOTS;i++)if(!plj110_at_slots[i].state){
  struct plj110_at_slot *s=&plj110_at_slots[i];bzero(s,sizeof(*s));
  token=++plj110_at_next_token;if(!token)token=++plj110_at_next_token;
  s->token=token;s->timeout_ms=timeout;memcpy(s->command,cmd,n+1);s->state=1;break;
 }
 lck_mtx_unlock(&plj110_at_lock);return token;
}
int plj110_md_at_take(uint64_t token,char *out,uint32_t room,int *result){
 if(!token||!out||!room||!result)return -1;
 int found=-1;
 lck_mtx_lock(&plj110_at_lock);
 for(unsigned i=0;i<PLJ110_AT_SLOTS;i++)if(plj110_at_slots[i].state&&plj110_at_slots[i].token==token){
  struct plj110_at_slot *s=&plj110_at_slots[i];found=0;
  if(s->state==3){
   size_t n=strnlen(s->response,sizeof(s->response));*result=s->result;
   if(n>=room){*result=PLJ110_AT_OVERFLOW;n=0;}
   memcpy(out,s->response,n);out[n]=0;bzero(s,sizeof(*s));found=1;
  }break;
 }
 lck_mtx_unlock(&plj110_at_lock);return found;
}
void plj110_md_at_cancel(uint64_t token){
 lck_mtx_lock(&plj110_at_lock);
 for(unsigned i=0;i<PLJ110_AT_SLOTS;i++)if(plj110_at_slots[i].state&&plj110_at_slots[i].token==token){
  /* Sent requests must drain their final result even after their client dies. */
  if(plj110_at_slots[i].state==2)plj110_at_slots[i].cancelled=1;
  else bzero(&plj110_at_slots[i],sizeof(plj110_at_slots[i]));break;
 }
 lck_mtx_unlock(&plj110_at_lock);
}
/* MD owner only. Exceptions never leave a stale active slot for a new client. */
static void plj110at_bridge_online(int online){
 lck_mtx_lock(&plj110_at_lock);plj110_at_online=online&&plj110_at_enabled();
 if(!online){
  plj110_at_initialized=0;plj110_at_active=-1;plj110at_pending=0;plj110at_done=0;
  for(unsigned i=0;i<PLJ110_AT_SLOTS;i++){
   struct plj110_at_slot *s=&plj110_at_slots[i];
   if(s->state&&s->state!=3){
    if(s->cancelled)bzero(s,sizeof(*s));
    else{s->result=PLJ110_AT_OFFLINE;s->state=3;s->response[0]=0;}
   }
  }
 }
 lck_mtx_unlock(&plj110_at_lock);
}
static void plj110at_bridge_poison(void){
 lck_mtx_lock(&plj110_at_lock);plj110_at_poisoned=1;lck_mtx_unlock(&plj110_at_lock);
 printf("PLJ110 QMI AT: missing final result, ttyC0 quarantined until boot\n");
}
static int plj110at_bridge_tick(unsigned ms,int allow_start){
 if(!plj110_at_enabled())return 0;
 char cmd[PLJ110_AT_COMMAND_MAX];int send_slot=-1;
 lck_mtx_lock(&plj110_at_lock);
 if(allow_start)plj110_at_initialized=1;
 if(plj110_at_active>=0){
  struct plj110_at_slot *s=&plj110_at_slots[plj110_at_active];
  if(plj110at_done||ms-plj110_at_sent_ms>=s->timeout_ms){
   s->result=!plj110at_done?PLJ110_AT_TIMEOUT:plj110at_overflow?PLJ110_AT_OVERFLOW:
     plj110at_done>0?PLJ110_AT_OK:PLJ110_AT_MODEM_ERROR;
   if(!plj110at_done)plj110_at_poisoned=1;
   if(s->cancelled)bzero(s,sizeof(*s));
   else{memcpy(s->response,plj110at_buf,plj110at_len+1);s->state=3;}
   plj110at_pending=0;plj110at_done=0;plj110_at_active=-1;
   if(plj110_at_poisoned)printf("PLJ110 QMI AT: transaction timed out, no late-reply reuse\n");
  }
  lck_mtx_unlock(&plj110_at_lock);return 1;
 }
 if(plj110_at_poisoned){
  for(unsigned i=0;i<PLJ110_AT_SLOTS;i++)if(plj110_at_slots[i].state==1){
   plj110_at_slots[i].result=PLJ110_AT_TIMEOUT;plj110_at_slots[i].state=3;
  }
  lck_mtx_unlock(&plj110_at_lock);return 1;
 }
 if(!plj110at_pending&&allow_start&&plj110_at_online){
  for(unsigned i=0;i<PLJ110_AT_SLOTS;i++)if(plj110_at_slots[i].state==1&&
    (send_slot<0||plj110_at_slots[i].token<plj110_at_slots[send_slot].token))send_slot=(int)i;
  if(send_slot>=0){
   struct plj110_at_slot *s=&plj110_at_slots[send_slot];
   memcpy(cmd,s->command,sizeof(cmd));s->state=2;plj110_at_active=send_slot;
   plj110_at_sent_ms=ms;plj110at_reset();plj110at_pending=1;
  }
 }
 lck_mtx_unlock(&plj110_at_lock);
 if(send_slot<0)return 0;
 /* CCIF TX can sleep waiting for ring space: never hold the mailbox lock. */
 int rc=plj110md_at_send(cmd);bzero(cmd,sizeof(cmd));
 if(rc<0){
  /* A transport failure is not evidence that no bytes reached the MD. */
  plj110at_bridge_poison();plj110at_bridge_online(0);
 }
 return 1;
}

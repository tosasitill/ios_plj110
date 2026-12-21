/* UFSHCI 4.0 MCQ (multi-circular queue) on the MT6993 UFS host.
 *
 * Android (ufs-mediatek.c + drivers/ufs/core/ufs-mcq.c) runs this host in
 * MCQ mode: 8 hardware queues, MTK operation registers at 0x2800 with stride
 * 0x30, one GIC SPI per completion queue (DT interrupts index 1..8 =
 * SPI 0x156..0x15d), MAC = min(64, device bQueueDepth). Until this switch
 * the kernel drove one legacy doorbell slot, polled, behind one mutex.
 *
 * After the switch:
 *  - the existing synchronous API keeps working through io.mcq_submit on a
 *    reserved tag 0 (UCD at host dma+0x1000, serialized by plj110ufs_lock);
 *  - plj110_media_async() is the block-device fast path: up to depth-1
 *    concurrent commands, DMA straight to/from the caller's physical pages
 *    (no bounce), completion from the queue interrupt (polled fallback).
 *
 * Sequence follows ufshcd_device_init (first init): MCQ_MODE_SELECT,
 * ufs_mtk_config_mcq (MMIO_OPT_CTRL_0: clear MULTI|CMB, set AH8|MULTI),
 * enable CQ event interrupt, make_queues_operational, config_mac.
 * Default ON (2026-12-21 user full-speed test; races fixed overnight,
 * host 105/105); plj110_ufs_mcq=0 opts out to legacy single slot.
 * Included from plj110_ufs_high.inc (end of plj110_ufs_ext.c). */
#include <kern/cpu_number.h>
#include <kern/sched_prim.h>
#include <kern/kalloc.h>
extern int get_preemption_level(void);
bool plj110_ufs_mcq_irq_filter(uint32_t intid);
int plj110_media_mcq_active(void);
int plj110_media_async(unsigned,uint64_t,uint64_t,int,const struct plj110u_segment *,unsigned,
    void (*)(void *,int,uint64_t),void *);

#define MCQ_NQ_MAX 8U
#define MCQ_ENTRIES 64U
#define MCQ_TAGS 32U
#define MCQ_UCD_BYTES 0x1000U
#define MCQ_PRD_MAX ((MCQ_UCD_BYTES-0x400U)/16U)
#define MCQ_CMD_MAX (1024U*1024U)
#define MCQ_DMA_QUEUES (MCQ_NQ_MAX*0x1000U)
#define MCQ_DMA_BYTES (MCQ_DMA_QUEUES+MCQ_TAGS*MCQ_UCD_BYTES)
#define MCQ_SQD(q) (0x2800U+0x30U*(q))
#define MCQ_SQIS(q) (0x2814U+0x30U*(q))
#define MCQ_CQD(q) (0x281cU+0x30U*(q))
#define MCQ_CQIS(q) (0x2824U+0x30U*(q))
#define MCQ_INTID0 (0x156U+32U)
#define MCQ_GICD 0x06800000ULL /* GICD, /arm-io/gic reg[0]+0x400000 */
#define MCQ_IO_TIMEOUT_US 5000000ULL
#define MCQ_FLUSH_TIMEOUT_US 30000000ULL
#define MCQ_TASK_TAG(t) ((uint8_t)(0x80U+(t)))
_Static_assert(MCQ_INTID0/32==(MCQ_INTID0+MCQ_NQ_MAX-1)/32,"MCQ SPIs share one GICD bank");
_Static_assert(sizeof(struct plj110u_segment)==16,"segment ABI shared with PLJ110Storage.cpp");

struct mcq_req;
struct mcq_tag {
 struct mcq_req *req;
 struct mcq_tag *next;
 uint64_t submit_us,timeout_us,lba;
 struct plj110u_segment segs[MCQ_PRD_MAX];
 unsigned nseg;
 uint32_t bytes,ocs;
 uint8_t lun,writing,queue;
 volatile uint8_t busy,done;
};
struct mcq_req {
 void (*done)(void *,int,uint64_t);
 void *ctx;
 uint32_t pending;
 int error,completion_error; /* submitter and worker own separate fields */
 uint64_t bytes,length,start_us;
 uint8_t writing;
};
static struct {
 vm_offset_t dma; uint64_t pa;
 volatile uint32_t *gic;
 unsigned nq,depth,qbase,device_depth;
 uint32_t cap,mcqcap,memcfg_before,opt_before,ie_before;
 bool active,legacy,irq_owned,irq_seen,worker_started;
 thread_t worker;
 uint8_t *reference; /* legacy-path read of the self-test window */
 uint32_t sq_tail[MCQ_NQ_MAX],cq_head[MCQ_NQ_MAX];
 uint64_t route_saved[MCQ_NQ_MAX]; uint8_t prio_saved[MCQ_NQ_MAX];
 struct mcq_tag tag[MCQ_TAGS];
 uint32_t free_mask;
 unsigned tag_waiters;
 struct mcq_tag *done_head,*done_tail;
 unsigned outstanding,max_outstanding;
 uint64_t irqs[MCQ_NQ_MAX],irq_empty,polled_done,stray,bad_tail;
 /* 5 s report, worker-owned except the atomics noted */
 uint64_t rd_reqs,rd_bytes,rd_us,rd_max_us,wr_reqs,wr_bytes,wr_us,wr_max_us,cmds,errors,report_at;
 uint8_t fail_resp[16]; uint32_t fail_ocs; uint64_t fail_lba; unsigned fail_tag,failures,refusals;
} xq;
static LCK_SPIN_DECLARE(xq_q0,&plj110ufs_grp);
static LCK_SPIN_DECLARE(xq_q1,&plj110ufs_grp);
static LCK_SPIN_DECLARE(xq_q2,&plj110ufs_grp);
static LCK_SPIN_DECLARE(xq_q3,&plj110ufs_grp);
static LCK_SPIN_DECLARE(xq_q4,&plj110ufs_grp);
static LCK_SPIN_DECLARE(xq_q5,&plj110ufs_grp);
static LCK_SPIN_DECLARE(xq_q6,&plj110ufs_grp);
static LCK_SPIN_DECLARE(xq_q7,&plj110ufs_grp);
static lck_spin_t *const xq_qlock[MCQ_NQ_MAX]={&xq_q0,&xq_q1,&xq_q2,&xq_q3,&xq_q4,&xq_q5,&xq_q6,&xq_q7};
static LCK_SPIN_DECLARE(xq_lock,&plj110ufs_grp);      /* free mask, done list, counters */
static LCK_MTX_DECLARE(xq_map_lock,&plj110ufs_grp); /* write-range gate (advisory hint) */

static uint32_t mcq_le32(const uint8_t *p){return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static uint64_t mcq_le64(const uint8_t *p){return mcq_le32(p)|(uint64_t)mcq_le32(p+4)<<32;}
static uint32_t mcq_be32(const uint8_t *p){return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3];}
static void mcq_put32(uint8_t *p,uint32_t v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);p[2]=(uint8_t)(v>>16);p[3]=(uint8_t)(v>>24);}
static void mcq_big32(uint8_t *p,uint32_t v){p[0]=(uint8_t)(v>>24);p[1]=(uint8_t)(v>>16);p[2]=(uint8_t)(v>>8);p[3]=(uint8_t)v;}
static boolean_t mcq_spin(lck_spin_t *l){boolean_t o=ml_set_interrupts_enabled(FALSE);lck_spin_lock(l);return o;}
static void mcq_unspin(lck_spin_t *l,boolean_t o){lck_spin_unlock(l);ml_set_interrupts_enabled(o);}
static uint8_t *mcq_ucd(unsigned t){return t?(uint8_t *)(xq.dma+MCQ_DMA_QUEUES+t*MCQ_UCD_BYTES):xu.host.dma+0x1000;}
static uint64_t mcq_ucd_pa(unsigned t){return t?xq.pa+MCQ_DMA_QUEUES+(uint64_t)t*MCQ_UCD_BYTES:xu.host.dma_pa+0x1000;}
static void mcq_clean(uint64_t pa,size_t n){clean_dcache64(pa,(unsigned)n,TRUE);__asm__ volatile("dsb sy":::"memory");}
static void mcq_flush(uint64_t pa,size_t n){flush_dcache64(pa,(unsigned)n,TRUE);__asm__ volatile("dsb sy":::"memory");}

static struct mcq_tag *mcq_tag_for(uint64_t ucd)
{
 if(ucd==mcq_ucd_pa(0))return &xq.tag[0];
 uint64_t base=xq.pa+MCQ_DMA_QUEUES;
 if(ucd<base+MCQ_UCD_BYTES||ucd>=base+(uint64_t)MCQ_TAGS*MCQ_UCD_BYTES||((ucd-base)&(MCQ_UCD_BYTES-1)))return NULL;
 return &xq.tag[(ucd-base)/MCQ_UCD_BYTES];
}
/* A stale CQE for another queue must not retire a reused tag. */
static bool mcq_owned(struct mcq_tag *t,unsigned q)
{
 return t && __atomic_load_n(&t->busy,__ATOMIC_ACQUIRE) &&
     __atomic_load_n(&t->queue,__ATOMIC_RELAXED)==q &&
     !__atomic_load_n(&t->done,__ATOMIC_ACQUIRE);
}
/* Caller holds xq_qlock[q] with interrupts off. Returns entries consumed. */
static unsigned mcq_drain_locked(unsigned q,bool *wake_worker)
{
 uint32_t tail=read32(NULL,MCQ_CQD(q)+4);
 if((tail&31)||tail/32>=MCQ_ENTRIES){xq.bad_tail=((uint64_t)q<<32)|tail;return 0;}
 tail/=32;unsigned n=0;
 uint64_t cq_pa=xq.pa+q*0x1000U+0x800U;uint8_t *cq=(uint8_t *)(xq.dma+q*0x1000U+0x800U);
 while(xq.cq_head[q]!=tail) {
  unsigned h=xq.cq_head[q];
  mcq_flush(cq_pa+32U*h,32);
  const uint8_t *e=cq+32U*h;
  struct mcq_tag *t=mcq_tag_for(mcq_le64(e)&~0x7fULL);
  if(mcq_owned(t,q)) {
   t->ocs=mcq_le32(e+16)&0x0fU;
   __atomic_store_n(&t->done,1,__ATOMIC_RELEASE);
   if(t==&xq.tag[0])thread_wakeup((event_t)t);
   else {
    lck_spin_lock(&xq_lock);
    t->next=NULL;if(xq.done_tail)xq.done_tail->next=t;else xq.done_head=t;xq.done_tail=t;
    lck_spin_unlock(&xq_lock);*wake_worker=true;
   }
  }else xq.stray++;
  xq.cq_head[q]=(h+1)%MCQ_ENTRIES;n++;
 }
 if(n)write32(NULL,MCQ_CQD(q)+0,xq.cq_head[q]*32U);
 return n;
}
static void mcq_poll_all(void)
{
 bool wake=false;
 for(unsigned q=0;q<xq.nq;q++) {
  boolean_t o=mcq_spin(xq_qlock[q]);
  unsigned n=mcq_drain_locked(q,&wake);
  mcq_unspin(xq_qlock[q],o);
  if(n)__atomic_fetch_add(&xq.polled_done,n,__ATOMIC_RELAXED);
 }
 if(wake)thread_wakeup((event_t)&xq.done_head);
}
/* sleh.c IRQ chain (0087). Real IAR only; level SPI deasserts on CQIS clear. */
bool plj110_ufs_mcq_irq_filter(uint32_t intid)
{
 uint32_t q=intid-MCQ_INTID0;
 if(q>=MCQ_NQ_MAX)return false;
 if(!xq.gic)return false;
 if(!xq.irq_owned||q>=xq.nq) {
  xq.gic[(0x180U+4U*(MCQ_INTID0/32U))/4U]=1U<<((MCQ_INTID0+q)%32U);
  return true;
 }
 xq.irqs[q]++;
 lck_spin_lock(xq_qlock[q]);
 uint32_t events=read32(NULL,MCQ_CQIS(q));
 if(events)write32(NULL,MCQ_CQIS(q),events);
 bool wake=false;
 if(!mcq_drain_locked(q,&wake))xq.irq_empty++;
 lck_spin_unlock(xq_qlock[q]);
 xq.irq_seen=true;
 if(wake)thread_wakeup((event_t)&xq.done_head);
 return true;
}
static void mcq_submit_locked(unsigned q,const uint8_t utrd[32])
{
 uint32_t tail=xq.sq_tail[q];
 uint8_t *sq=(uint8_t *)(xq.dma+q*0x1000U);
 memcpy(sq+32U*tail,utrd,32);
 mcq_clean(xq.pa+q*0x1000U+32U*tail,32);
 tail=(tail+1)%MCQ_ENTRIES;xq.sq_tail[q]=tail;
 write32(NULL,MCQ_SQD(q)+4,tail*32U);
}
static unsigned mcq_queue(void){return (unsigned)cpu_number()%xq.nq;}
static bool mcq_can_sleep(void)
{return ml_get_interrupts_enabled()&&get_preemption_level()==0&&current_thread()!=THREAD_NULL;}

/* io.mcq_submit for the existing synchronous API; plj110ufs_lock held. */
static int mcq_legacy_submit(void *ctx,uint8_t *tr,uint32_t timeout_us)
{
 (void)ctx;struct mcq_tag *t=&xq.tag[0];
 if(!xq.legacy||t->busy||xu.failed)return PLJ110U_NOT_READY;
 unsigned q=mcq_queue();
 __atomic_store_n(&t->done,0,__ATOMIC_RELAXED);
 __atomic_store_n(&t->queue,(uint8_t)q,__ATOMIC_RELAXED);
 t->submit_us=now_us(NULL);
 boolean_t o=mcq_spin(xq_qlock[q]);
 __atomic_store_n(&t->busy,1,__ATOMIC_RELEASE);
 mcq_submit_locked(q,tr);mcq_unspin(xq_qlock[q],o);
 bool sleep=mcq_can_sleep();
 for(;;) {
  if(__atomic_load_n(&t->done,__ATOMIC_ACQUIRE))break;
  if(sleep) {
   assert_wait_timeout((event_t)t,THREAD_UNINT,1000,NSEC_PER_USEC);
   if(__atomic_load_n(&t->done,__ATOMIC_ACQUIRE)){clear_wait(current_thread(),THREAD_AWAKENED);break;}
   thread_block(THREAD_CONTINUE_NULL);
   if(__atomic_load_n(&t->done,__ATOMIC_ACQUIRE))break;
  }else delay_us(NULL,2);
  bool wake=false;o=mcq_spin(xq_qlock[q]);
  unsigned n=mcq_drain_locked(q,&wake);mcq_unspin(xq_qlock[q],o);
  if(n)__atomic_fetch_add(&xq.polled_done,n,__ATOMIC_RELAXED);
  if(wake)thread_wakeup((event_t)&xq.done_head);
  if(__atomic_load_n(&t->done,__ATOMIC_ACQUIRE))break;
  if(now_us(NULL)-t->submit_us>=timeout_us) {
   /* Tag 0 targets the private bounce window only; keep it busy forever. */
   xu.host.poisoned=1;xu.failed=true;xa.failed=true;
   printf("PLJ110 UFS MCQ: legacy tag timeout q=%u SQHP=%x SQTP=%x CQHP=%x CQTP=%x CQIS=%x IS=%x; native I/O disabled\n",
    q,read32(NULL,MCQ_SQD(q)),read32(NULL,MCQ_SQD(q)+4),read32(NULL,MCQ_CQD(q)),
    read32(NULL,MCQ_CQD(q)+4),read32(NULL,MCQ_CQIS(q)),read32(NULL,0x20));
   return PLJ110U_DMA_PENDING;
  }
 }
 mcq_put32(tr+8,t->ocs);__atomic_store_n(&t->busy,0,__ATOMIC_RELEASE);
 return 0;
}

static struct mcq_tag *mcq_tag_get(void)
{
 for(;;) {
  boolean_t o=mcq_spin(&xq_lock);
  if(xq.free_mask) {
   unsigned t=(unsigned)__builtin_ctz(xq.free_mask);xq.free_mask&=~(1U<<t);
   if(++xq.outstanding>xq.max_outstanding)xq.max_outstanding=xq.outstanding;
   mcq_unspin(&xq_lock,o);
   struct mcq_tag *tag=&xq.tag[t];__atomic_store_n(&tag->done,0,__ATOMIC_RELAXED);return tag;
  }
  xq.tag_waiters++;
  assert_wait((event_t)&xq.free_mask,THREAD_UNINT);
  mcq_unspin(&xq_lock,o);
  thread_block(THREAD_CONTINUE_NULL);
 }
}
static void mcq_tag_put(struct mcq_tag *t)
{
 unsigned i=(unsigned)(t-xq.tag);bool wake;
 t->req=NULL;__atomic_store_n(&t->busy,0,__ATOMIC_RELEASE);
 boolean_t o=mcq_spin(&xq_lock);
 xq.free_mask|=1U<<i;xq.outstanding--;wake=xq.tag_waiters!=0;xq.tag_waiters=0;
 mcq_unspin(&xq_lock,o);
 if(wake)thread_wakeup((event_t)&xq.free_mask);
}
static void mcq_req_finish(struct mcq_req *r)
{
 uint64_t dt=now_us(NULL)-r->start_us;int error=(r->error||r->completion_error)?EIO:0;
 boolean_t o=mcq_spin(&xq_lock);
 if(r->writing){xq.wr_reqs++;xq.wr_bytes+=r->bytes;xq.wr_us+=dt;if(dt>xq.wr_max_us)xq.wr_max_us=dt;}
 else{xq.rd_reqs++;xq.rd_bytes+=r->bytes;xq.rd_us+=dt;if(dt>xq.rd_max_us)xq.rd_max_us=dt;}
 if(error)xq.errors++;
 mcq_unspin(&xq_lock,o);
 void (*done)(void *,int,uint64_t)=r->done;void *ctx=r->ctx;uint64_t bytes=error?0:r->bytes;
 kfree_data(r,sizeof(*r));
 done(ctx,error,bytes);
}
static void mcq_req_drop(struct mcq_req *r)
{if(__atomic_sub_fetch(&r->pending,1,__ATOMIC_ACQ_REL)==0)mcq_req_finish(r);}

static void mcq_finish_tag(struct mcq_tag *t)
{
 unsigned i=(unsigned)(t-xq.tag);uint8_t *ucd=mcq_ucd(i),*resp=ucd+0x200;int e=0;
 if(high_platform_check(NULL))e=EIO;
 if(!t->writing)for(unsigned s=0;s<t->nseg;s++)mcq_flush(t->segs[s].pa,t->segs[s].bytes);
 mcq_flush(mcq_ucd_pa(i)+0x200,0x200);
 if(!e&&(t->ocs||resp[0]!=0x21||resp[2]!=t->lun||resp[3]!=MCQ_TASK_TAG(i)||resp[6]||resp[7]||
    (resp[1]&0x60)||mcq_be32(resp+12)))e=EIO;
 if(e) {
  boolean_t o=mcq_spin(&xq_lock);
  unsigned nth=xq.failures++;
  if(!nth){memcpy(xq.fail_resp,resp,16);xq.fail_ocs=t->ocs;xq.fail_lba=t->lba;xq.fail_tag=i;}
  mcq_unspin(&xq_lock,o);
  if(nth<8)printf("PLJ110 MCQ IO: command failed tag=%u %s lba=%llu bytes=%u ocs=%u resp=%02x %02x %02x %02x %02x %02x %02x %02x key=%x asc=%02x ascq=%02x\n",
   i,t->writing?"write":"read",t->lba,t->bytes,t->ocs,resp[0],resp[1],resp[2],resp[3],resp[4],resp[5],resp[6],resp[7],
   resp[36]&0x0fU,resp[46],resp[47]);
 }
 __atomic_fetch_add(&xq.cmds,1,__ATOMIC_RELAXED);
 struct mcq_req *r=t->req;uint32_t bytes=t->bytes;
 mcq_tag_put(t);
 if(e)__atomic_store_n(&r->completion_error,e,__ATOMIC_RELEASE);else __atomic_fetch_add(&r->bytes,bytes,__ATOMIC_RELAXED);
 mcq_req_drop(r);
}
static void mcq_report(uint64_t now)
{
 if(now<xq.report_at)return;
 boolean_t o=mcq_spin(&xq_lock);
 uint64_t rr=xq.rd_reqs,rb=xq.rd_bytes,ru=xq.rd_us,rm=xq.rd_max_us,wr=xq.wr_reqs,wb=xq.wr_bytes,wu=xq.wr_us,wm=xq.wr_max_us,er=xq.errors;
 unsigned mo=xq.max_outstanding;
 xq.rd_reqs=xq.rd_bytes=xq.rd_us=xq.rd_max_us=xq.wr_reqs=xq.wr_bytes=xq.wr_us=xq.wr_max_us=0;xq.max_outstanding=xq.outstanding;
 mcq_unspin(&xq_lock,o);
 xq.report_at=now+5000000ULL;
 if(!rr&&!wr)return;
 uint64_t irq=0;for(unsigned q=0;q<xq.nq;q++)irq+=xq.irqs[q];
 printf("PLJ110 MCQ IO(5s): rd=%llu/%lluKiB/%lluus(max=%llu) wr=%llu/%lluKiB/%lluus(max=%llu) qd_max=%u cmds=%llu irq=%llu irq_empty=%llu polled=%llu err=%llu stray=%llu\n",
  rr,rb>>10,ru,rm,wr,wb>>10,wu,wm,mo,xq.cmds,irq,xq.irq_empty,xq.polled_done,er,xq.stray);
 if(xq.failures)printf("PLJ110 MCQ IO: first failure tag=%u lba=%llu ocs=%u resp=%02x %02x %02x %02x %02x %02x %02x %02x failures=%u\n",
  xq.fail_tag,xq.fail_lba,xq.fail_ocs,xq.fail_resp[0],xq.fail_resp[1],xq.fail_resp[2],xq.fail_resp[3],
  xq.fail_resp[4],xq.fail_resp[5],xq.fail_resp[6],xq.fail_resp[7],xq.failures);
}
/* The worker samples now before scanning concurrently published tags. */
static int mcq_expired(uint64_t now,uint64_t start,uint64_t limit)
{
 return now>=start && now-start>=limit;
}
static void mcq_timeouts(uint64_t now)
{
 for(unsigned i=1;i<MCQ_TAGS;i++) {
  struct mcq_tag *t=&xq.tag[i];
  if(!__atomic_load_n(&t->busy,__ATOMIC_ACQUIRE)||__atomic_load_n(&t->done,__ATOMIC_ACQUIRE)||
     !mcq_expired(now,t->submit_us,t->timeout_us))continue;
  mcq_poll_all();
  if(__atomic_load_n(&t->done,__ATOMIC_ACQUIRE))continue;
  unsigned q=t->queue;
  /* The command still owns caller pages for DMA. Returning would let the
   * device write into memory the kernel reuses; stop the system instead. */
  xu.host.poisoned=1;xu.failed=true;xa.failed=true;
  panic("PLJ110 UFS MCQ: tag %u %s lba=%llu bytes=%u timed out after %llu us q=%u SQHP=%x SQTP=%x SQRTS=%x CQHP=%x CQTP=%x CQIS=%x IS=%x irq=%llu",
   i,t->writing?"write":"read",t->lba,t->bytes,now-t->submit_us,q,read32(NULL,MCQ_SQD(q)),
   read32(NULL,MCQ_SQD(q)+4),read32(NULL,MCQ_SQD(q)+0x10),read32(NULL,MCQ_CQD(q)),
   read32(NULL,MCQ_CQD(q)+4),read32(NULL,MCQ_CQIS(q)),read32(NULL,0x20),xq.irqs[q]);
 }
}
__attribute__((noreturn)) static void mcq_worker(void *arg,wait_result_t res)
{
 (void)arg;(void)res;
 xq.worker=current_thread();
 for(;;) {
  boolean_t o=mcq_spin(&xq_lock);
  struct mcq_tag *list=xq.done_head;xq.done_head=xq.done_tail=NULL;
  unsigned busy=xq.outstanding;
  if(!list) {
   /* Interrupts are the wake source; the short tick only covers a lost
    * interrupt while commands are outstanding (counted as polled). */
   assert_wait_timeout((event_t)&xq.done_head,THREAD_UNINT,busy?2000:100000,NSEC_PER_USEC);
   mcq_unspin(&xq_lock,o);
   thread_block(THREAD_CONTINUE_NULL);
   if(busy)mcq_poll_all();
   uint64_t now=now_us(NULL);mcq_timeouts(now);mcq_report(now);
   continue;
  }
  mcq_unspin(&xq_lock,o);
  while(list){struct mcq_tag *n=list->next;mcq_finish_tag(list);list=n;}
 }
}

/* Physical-segment cursor over the caller's buffer. */
struct mcq_cursor { const struct plj110u_segment *segs; unsigned n,i; uint32_t off; };
/* Fill up to want bytes of PRDs from the cursor; returns bytes taken
 * (a 4 KiB multiple: every segment boundary is 4 KiB aligned). */
static uint32_t mcq_take(struct mcq_cursor *c,uint32_t want,struct mcq_tag *t)
{
 uint32_t got=0;t->nseg=0;
 while(got<want&&c->i<c->n&&t->nseg<MCQ_PRD_MAX) {
  const struct plj110u_segment *s=&c->segs[c->i];
  uint32_t left=s->bytes-c->off,take=want-got;
  if(take>left)take=left;
  if(take>PLJ110U_PRD_SIZE)take=PLJ110U_PRD_SIZE;
  uint64_t pa=s->pa+c->off;
  if(t->nseg&&t->segs[t->nseg-1].pa+t->segs[t->nseg-1].bytes==pa&&t->segs[t->nseg-1].bytes+take<=PLJ110U_PRD_SIZE)
   t->segs[t->nseg-1].bytes+=take;
  else{t->segs[t->nseg].pa=pa;t->segs[t->nseg].bytes=take;t->nseg++;}
  got+=take;c->off+=take;
  if(c->off==s->bytes){c->i++;c->off=0;}
 }
 return got;
}
static void mcq_issue(struct mcq_tag *t,uint64_t lba,uint32_t count)
{
 unsigned i=(unsigned)(t-xq.tag);uint8_t *ucd=mcq_ucd(i);uint8_t utrd[32];
 memset(ucd,0,0x400+16U*t->nseg);
 ucd[0]=1;ucd[1]=t->writing?0x20:0x40;ucd[2]=t->lun;ucd[3]=MCQ_TASK_TAG(i);
 mcq_big32(ucd+12,t->bytes);
 uint8_t *cdb=ucd+16;
 if(lba<=UINT32_MAX&&count<=0xffffU&&count-1<=UINT32_MAX-lba) {
  cdb[0]=t->writing?0x2a:0x28;mcq_big32(cdb+2,(uint32_t)lba);cdb[7]=(uint8_t)(count>>8);cdb[8]=(uint8_t)count;
 }else {
  cdb[0]=t->writing?0x8a:0x88;mcq_big32(cdb+2,(uint32_t)(lba>>32));mcq_big32(cdb+6,(uint32_t)lba);mcq_big32(cdb+10,count);
 }
 uint8_t *prdt=ucd+0x400;
 for(unsigned s=0;s<t->nseg;s++) {
  mcq_put32(prdt+16*s,(uint32_t)t->segs[s].pa);mcq_put32(prdt+16*s+4,(uint32_t)(t->segs[s].pa>>32));
  mcq_put32(prdt+16*s+12,t->segs[s].bytes-1);
 }
 mcq_clean(mcq_ucd_pa(i),0x400+16U*t->nseg);
 for(unsigned s=0;s<t->nseg;s++) {
  if(t->writing)mcq_clean(t->segs[s].pa,t->segs[s].bytes);
  else mcq_flush(t->segs[s].pa,t->segs[s].bytes);
 }
 memset(utrd,0,sizeof(utrd));
 mcq_put32(utrd,(1U<<28)|((t->writing?1U:2U)<<25)|(1U<<24));mcq_put32(utrd+8,15);
 uint64_t pa=mcq_ucd_pa(i);
 mcq_put32(utrd+16,(uint32_t)pa);mcq_put32(utrd+20,(uint32_t)(pa>>32));
 mcq_put32(utrd+24,(128U<<16)|128U);mcq_put32(utrd+28,(256U<<16)|t->nseg);
 unsigned q=mcq_queue();__atomic_store_n(&t->queue,(uint8_t)q,__ATOMIC_RELAXED);t->lba=lba;
 boolean_t o=mcq_spin(xq_qlock[q]);
 t->timeout_us=MCQ_IO_TIMEOUT_US;t->submit_us=now_us(NULL);
 __atomic_store_n(&t->busy,1,__ATOMIC_RELEASE);
 mcq_submit_locked(q,utrd);mcq_unspin(xq_qlock[q],o);
}

int plj110_media_mcq_active(void){return xq.active&&!xu.failed;}
/* Asynchronous block I/O for the IOBlockStorageDevice windows. segs are the
 * caller's prepared physical pages (4 KiB aligned, 4 KiB multiples). 0: done()
 * runs exactly once later (worker thread or this thread). EAGAIN: nothing was
 * submitted, use the synchronous path. Other errno: nothing was submitted. */
int plj110_media_async(unsigned window,uint64_t offset,uint64_t length,int writing,
    const struct plj110u_segment *segs,unsigned nseg,void (*done)(void *,int,uint64_t),void *ctx)
{
 if(!plj110_media_mcq_active()||!media_window_ok(window)||!done||!segs||!nseg)return EAGAIN;
 /* Completions run on the worker; I/O issued from a completion must not
  * wait for a tag only the worker can free. Synchronous path instead. */
 if(current_thread()==xq.worker)return EAGAIN;
 uint64_t size=window?xa.bytes:xu.bytes;
 if(!length||offset>size||length>size-offset)return EINVAL;
 /* The block device is 512-byte: sub-4 KiB requests (superblock probes,
  * partial blocks) belong to the synchronous path, never an error. */
 if((offset&4095)||(length&4095))return EAGAIN;
 if(writing&&!(window?xa.writable:xu.writable))return EROFS;
 uint64_t sum=0;
 for(unsigned s=0;s<nseg;s++) {
  if(!segs[s].bytes||(segs[s].pa&4095)||(segs[s].bytes&4095)||
     (!(xq.cap&(1U<<24))&&segs[s].pa+segs[s].bytes-1>UINT32_MAX))return EAGAIN;
  sum+=segs[s].bytes;
 }
 if(sum!=length)return EAGAIN;
 const struct plj110u_extent *map=window?xa.extents:xu.extents;
 size_t n=window?xa.count:xu.extent_count;uint64_t blocks=size/4096;
 struct plj110u_host *gate=window?&xa.host:&xu.host;
 struct mcq_req *r=kalloc_data(sizeof(*r),Z_WAITOK|Z_ZERO);
 if(!r)return ENOMEM;
 r->done=done;r->ctx=ctx;r->pending=1;r->writing=writing?1:0;r->length=length;r->start_us=now_us(NULL);
 struct mcq_cursor c={segs,nseg,0,0};
 while(length&&!__atomic_load_n(&r->completion_error,__ATOMIC_ACQUIRE)&&!xu.failed) {
  uint64_t logical=offset/4096;size_t lo=0,hi=n;
  while(lo<hi){size_t mid=lo+(hi-lo)/2;if(map[mid].file<=logical)lo=mid+1;else hi=mid;}
  const struct plj110u_extent *item=lo?&map[lo-1]:NULL;
  uint64_t delta=item?logical-item->file:0;
  if(!item||delta>=item->count||item->file>blocks||item->count>blocks-item->file||
     item->part>=xu.partition.count||item->count>xu.partition.count-item->part){r->error=EINVAL;break;}
  uint64_t avail=(item->count-delta)*4096;
  uint32_t want=(uint32_t)(length<MCQ_CMD_MAX?length:MCQ_CMD_MAX);
  if(want>avail)want=(uint32_t)avail;
  uint64_t lba=xu.partition.first+item->part+delta;
  struct mcq_tag *t=mcq_tag_get();
  struct mcq_cursor save=c;
  uint32_t got=mcq_take(&c,want,t);
  if(!got||(got&4095)){c=save;mcq_tag_put(t);r->error=EINVAL;break;}
  if(writing) {
   lck_mtx_lock(&xq_map_lock);
   int g=plj110u_write_allowed(gate,2,lba,got/4096);
   lck_mtx_unlock(&xq_map_lock);
   if(g){mcq_tag_put(t);r->error=EPERM;break;}
  }
  t->req=r;t->bytes=got;t->lun=2;t->writing=writing?1:0;
  __atomic_add_fetch(&r->pending,1,__ATOMIC_ACQ_REL);
  mcq_issue(t,lba,got/4096);
  offset+=got;length-=got;
 }
 if(length&&!r->error)r->error=EIO; /* native I/O failed mid-request */
 if(r->error&&xq.refusals++<8)
  printf("PLJ110 MCQ IO: refused window=%u off=%llu len=%llu %s left=%llu error=%d\n",
   window,offset,r->length,writing?"write":"read",length,r->error);
 if(r->error&&length==r->length) {
  int e=r->error;kfree_data(r,sizeof(*r));return e==EINVAL||e==EPERM?e:EIO;
 }
 mcq_req_drop(r);
 return 0;
}

static int mcq_gic_bind(void)
{
 if(!xq.gic)xq.gic=(volatile uint32_t *)ml_io_map(MCQ_GICD,0x40000);
 if(!xq.gic)return ENOMEM;
 volatile uint32_t *g=xq.gic;const unsigned bank=MCQ_INTID0/32;
 uint32_t mask=0;for(unsigned q=0;q<xq.nq;q++)mask|=1U<<((MCQ_INTID0+q)%32);
 uint32_t cfg0=g[(0xc00U+4U*(MCQ_INTID0/16U))/4U],cfg1=g[(0xc00U+4U*((MCQ_INTID0+MCQ_NQ_MAX-1)/16U))/4U];
 uint32_t en=g[(0x100U+4U*bank)/4U],act=g[(0x300U+4U*bank)/4U];
 bool level=true;
 for(unsigned q=0;q<xq.nq;q++) {
  unsigned id=MCQ_INTID0+q;uint32_t c=g[(0xc00U+4U*(id/16U))/4U];
  if(c&(3U<<((id%16)*2)))level=false;
 }
 if((g[0]&0x12)!=0x12||(g[0]&(1U<<31))||(((g[1]&31)+1)*32)<=MCQ_INTID0+xq.nq||!level||((en|act)&mask)) {
  printf("PLJ110 UFS MCQ: GIC refused ctlr=%x typer=%x cfg=%x/%x enable=%x active=%x mask=%x\n",
   g[0],g[1],cfg0,cfg1,en,act,mask);
  return EBUSY;
 }
 uint64_t mpidr=__builtin_arm_rsr64("MPIDR_EL1")&0xff00ffffffULL;
 for(unsigned q=0;q<xq.nq;q++) {
  unsigned id=MCQ_INTID0+q;
  volatile uint64_t *route=(volatile uint64_t *)((uintptr_t)g+0x6000U+8U*id);
  volatile uint8_t *prio=(volatile uint8_t *)((uintptr_t)g+0x400U+id);
  xq.route_saved[q]=*route;xq.prio_saved[q]=*prio;
  *route=mpidr;*prio=0xa0;__asm__ volatile("dsb sy":::"memory");
  if(*route!=mpidr||*prio!=0xa0) {
   printf("PLJ110 UFS MCQ: GIC SPI%u route/priority not NS-writable route=%llx/%llx prio=%x\n",
    id-32,*route,mpidr,*prio);
   for(unsigned r=0;r<=q;r++) {
    unsigned rid=MCQ_INTID0+r;
    *(volatile uint64_t *)((uintptr_t)g+0x6000U+8U*rid)=xq.route_saved[r];
    *(volatile uint8_t *)((uintptr_t)g+0x400U+rid)=xq.prio_saved[r];
   }
   return EIO;
  }
 }
 return 0;
}
static void mcq_gic_enable(void)
{
 uint32_t mask=0;for(unsigned q=0;q<xq.nq;q++)mask|=1U<<((MCQ_INTID0+q)%32);
 xq.irq_owned=true;
 xq.gic[(0x100U+4U*(MCQ_INTID0/32U))/4U]=mask;__asm__ volatile("dsb sy":::"memory");
}
/* Reverse a switch that never completed a command; caller holds the mutex. */
static int mcq_revert(void)
{
 for(unsigned q=0;q<xq.nq;q++) {
  write32(NULL,MCQ_SQD(q)+8,1);
  for(unsigned i=0;i<500&&!(read32(NULL,MCQ_SQD(q)+0x10)&1);i++)delay_us(NULL,20);
 }
 for(unsigned q=0;q<xq.nq;q++){write32(NULL,xq.qbase+0x40U*q,0);write32(NULL,xq.qbase+0x40U*q+0x20,0);}
 write32(NULL,0x300,xq.memcfg_before);write32(NULL,0x160,xq.opt_before);write32(NULL,0x24,xq.ie_before);
 xu.host.io.mcq_submit=NULL;xa.host.io.mcq_submit=NULL;xl.host.io.mcq_submit=NULL;xq.legacy=false;
 return (read32(NULL,0x300)&1)?EIO:0;
}
/* The mutex is held from the reference read to the last check, so no
 * native write can land in between (the fast path is not active yet). */
static int mcq_selftest(void)
{
 if(!xq.reference)return ENXIO;
 uint8_t *buf=kalloc_data(sizeof(header_data),Z_WAITOK|Z_ZERO);if(!buf)return ENOMEM;
 int e=plj110u_image_read_mapped(&xu.host,2,&xu.partition,xu.extents,xu.extent_count,xu.bytes/4096,0,buf,sizeof(header_data));
 int same=!e&&!memcmp(buf,xq.reference,sizeof(header_data));
 kfree_data(buf,sizeof(header_data));
 return e?EIO:(same?0:EILSEQ);
}
static volatile int mcq_fast_done;static int mcq_fast_error;
static void mcq_fast_cb(void *ctx,int error,uint64_t bytes)
{
 (void)ctx;mcq_fast_error=error?error:(bytes!=sizeof(header_data)?EIO:0);
 __atomic_store_n(&mcq_fast_done,1,__ATOMIC_RELEASE);thread_wakeup((event_t)&mcq_fast_done);
}
/* One asynchronous fast-path read (tags 1+, per-tag UCD, caller pages,
 * interrupt completion through the worker) of the reference window. */
static int mcq_fast_selftest(void)
{
 vm_offset_t buf=0;const unsigned bytes=sizeof(header_data);
 if(kmem_alloc(kernel_map,&buf,bytes,KMA_DATA|KMA_ZERO,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS)return ENOMEM;
 struct plj110u_segment segs[sizeof(header_data)/4096];unsigned n=0;int e=0;
 for(unsigned off=0;off<bytes;off+=4096) {
  ppnum_t ppn=pmap_find_phys(kernel_pmap,(addr64_t)(buf+off));
  uint64_t pa=ptoa_64(ppn)+((buf+off)&PAGE_MASK);
  if(!ppn||(pa&4095)){e=EFAULT;break;}
  if(n&&segs[n-1].pa+segs[n-1].bytes==pa)segs[n-1].bytes+=4096;
  else{segs[n].pa=pa;segs[n].bytes=4096;n++;}
 }
 if(!e) {
  __atomic_store_n(&mcq_fast_done,0,__ATOMIC_RELEASE);
  e=plj110_media_async(0,0,bytes,0,segs,n,mcq_fast_cb,NULL);
 }
 if(!e) {
  uint64_t start=now_us(NULL);
  while(!__atomic_load_n(&mcq_fast_done,__ATOMIC_ACQUIRE)) {
   assert_wait_timeout((event_t)&mcq_fast_done,THREAD_UNINT,10000,NSEC_PER_USEC);
   if(__atomic_load_n(&mcq_fast_done,__ATOMIC_ACQUIRE)){clear_wait(current_thread(),THREAD_AWAKENED);break;}
   thread_block(THREAD_CONTINUE_NULL);
   if(now_us(NULL)-start>8000000ULL){e=ETIMEDOUT;break;}
  }
  if(!e)e=mcq_fast_error;
  if(!e&&memcmp((void *)buf,xq.reference,bytes))e=EILSEQ;
 }
 /* A timed-out command would have panicked in the worker; memory is idle. */
 if(e!=ETIMEDOUT)kmem_free(kernel_map,buf,bytes);
 return e;
}
void plj110_ufs_mcq_start(void)
{
 if(plj110_arg("plj110_ufs_mcq",1)==0){printf("PLJ110 UFS MCQ: off (plj110_ufs_mcq=0); legacy single slot\n");return;}
 int stage=0,error=0;unsigned depth=0;uint32_t ver=0;
 lck_mtx_lock(&plj110ufs_lock);
 stage=1;
 if(!xu.ready||xu.failed||xu.host.poisoned||xq.legacy){error=ENXIO;goto out;}
 xq.cap=read32(NULL,0);ver=read32(NULL,8);xq.mcqcap=read32(NULL,4);
 xq.memcfg_before=read32(NULL,0x300);xq.opt_before=read32(NULL,0x160);xq.ie_before=read32(NULL,0x24);
 stage=2;
 if(ver<0x400||!(xq.cap&(1U<<30))||(xq.memcfg_before&1)||read32(NULL,0x58)||read32(NULL,0x78)){error=ENODEV;goto out;}
 xq.qbase=((xq.mcqcap>>16)&0xffU)*0x200U;
 xq.nq=(xq.mcqcap&0xffU)+1U;if(xq.nq>MCQ_NQ_MAX)xq.nq=MCQ_NQ_MAX;
 stage=3;
 if(xq.qbase<0x400||xq.qbase+0x40U*xq.nq>0x5000||(xq.qbase<MCQ_CQIS(MCQ_NQ_MAX)+8&&xq.qbase+0x40U*xq.nq>MCQ_SQD(0))){error=ERANGE;goto out;}
 stage=4;
 {int qe=plj110u_device_queue_depth(&xu.host,&xq.device_depth);if(qe||!xq.device_depth){error=EIO;goto out;}}
 depth=xq.device_depth;if(depth>64)depth=64;if(depth>MCQ_TAGS)depth=MCQ_TAGS;
 if(depth<2){error=ERANGE;goto out;}
 xq.depth=depth;
 if(!xq.reference)xq.reference=kalloc_data(sizeof(header_data),Z_WAITOK|Z_ZERO);
 if(!xq.reference||plj110u_image_read_mapped(&xu.host,2,&xu.partition,xu.extents,xu.extent_count,
    xu.bytes/4096,0,xq.reference,sizeof(header_data))){error=EIO;goto out;}
 stage=5;
 if(!xq.dma) {
  if(kmem_alloc_contig(kernel_map,&xq.dma,MCQ_DMA_BYTES,PAGE_MASK,0,0,KMA_DATA|KMA_ZERO|KMA_PERMANENT,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS){xq.dma=0;error=ENOMEM;goto out;}
  ppnum_t first=pmap_find_phys(kernel_pmap,(addr64_t)xq.dma);if(!first){error=ENOMEM;goto out;}
  xq.pa=ptoa_64(first);
  for(unsigned off=0;off<MCQ_DMA_BYTES;off+=PAGE_SIZE)
   if(ptoa_64(pmap_find_phys(kernel_pmap,(addr64_t)(xq.dma+off)))!=xq.pa+off){error=ENOMEM;goto out;}
 }
 if(!(xq.cap&(1U<<24))&&xq.pa+MCQ_DMA_BYTES-1>UINT32_MAX){error=ERANGE;goto out;}
 memset((void *)xq.dma,0,MCQ_DMA_BYTES);mcq_flush(xq.pa,MCQ_DMA_BYTES);
 stage=6;
 if((error=mcq_gic_bind()))goto out;
 stage=7;
 /* ufshcd_mcq_enable + ufs_mtk_config_mcq + ufshcd_config_mcq order. */
 write32(NULL,0x300,xq.memcfg_before|1U);
 write32(NULL,0x160,read32(NULL,0x160)&~0xcU);
 write32(NULL,0x160,read32(NULL,0x160)|0x10U);
 write32(NULL,0x160,(read32(NULL,0x160)&~0xcU)|0x4U);
 write32(NULL,0x24,read32(NULL,0x24)|0x100000U);
 for(unsigned q=0;q<xq.nq;q++) {
  uint64_t sq=xq.pa+q*0x1000U,cq=sq+0x800U;unsigned cfg=xq.qbase+0x40U*q;
  write32(NULL,cfg+0x04,(uint32_t)sq);write32(NULL,cfg+0x08,(uint32_t)(sq>>32));
  write32(NULL,cfg+0x0c,MCQ_SQD(q));write32(NULL,cfg+0x10,MCQ_SQIS(q));
  write32(NULL,cfg+0x24,(uint32_t)cq);write32(NULL,cfg+0x28,(uint32_t)(cq>>32));
  write32(NULL,cfg+0x2c,MCQ_CQD(q));write32(NULL,cfg+0x30,MCQ_CQIS(q));
  xq.sq_tail[q]=xq.cq_head[q]=0;
  write32(NULL,MCQ_CQIS(q)+4,1);
  write32(NULL,cfg+0x20,(1U<<31)|(MCQ_ENTRIES*8U-1U));
  write32(NULL,cfg+0x00,(1U<<31)|(MCQ_ENTRIES*8U-1U)|(q<<16));
 }
 write32(NULL,0x380,(read32(NULL,0x380)&~(0x1ffU<<8))|((depth-1U)<<8));
 stage=8;
 for(unsigned q=0;q<xq.nq;q++) {
  unsigned cfg=xq.qbase+0x40U*q;
  if(!(read32(NULL,cfg)&(1U<<31))||!(read32(NULL,cfg+0x20)&(1U<<31))||read32(NULL,MCQ_SQD(q))||
     read32(NULL,MCQ_SQD(q)+4)||read32(NULL,MCQ_CQD(q))||read32(NULL,MCQ_CQD(q)+4)||(read32(NULL,MCQ_SQD(q)+0x10)&1)) {
   printf("PLJ110 UFS MCQ: queue %u not operational SQATTR=%x CQATTR=%x SQHP=%x SQTP=%x CQHP=%x CQTP=%x SQRTS=%x\n",
    q,read32(NULL,cfg),read32(NULL,cfg+0x20),read32(NULL,MCQ_SQD(q)),read32(NULL,MCQ_SQD(q)+4),
    read32(NULL,MCQ_CQD(q)),read32(NULL,MCQ_CQD(q)+4),read32(NULL,MCQ_SQD(q)+0x10));
   error=EIO;break;
  }
 }
 if(!error&&!(read32(NULL,0x300)&1))error=EIO;
 if(!error) {
  xq.free_mask=0;for(unsigned t=1;t<depth;t++)xq.free_mask|=1U<<t;
  xq.tag[0].busy=0;
  xu.host.io.mcq_submit=mcq_legacy_submit;xa.host.io.mcq_submit=mcq_legacy_submit;xl.host.io.mcq_submit=mcq_legacy_submit;
  xq.legacy=true;
  stage=9;error=mcq_selftest();   /* polled: SPIs still disabled */
 }
 if(error) {
  bool tag_idle=!xq.tag[0].busy;
  int r=tag_idle?mcq_revert():EBUSY;
  int legacy=(!r&&!xu.host.poisoned)?mcq_selftest():EIO;
  if(r||legacy){xu.host.poisoned=1;xu.failed=true;xa.failed=true;}
  printf("PLJ110 UFS MCQ: stage %d failed errno=%d; revert=%d legacy_check=%d%s\n",stage,error,r,legacy,
   (r||legacy)?" -> native I/O disabled":" -> legacy single slot kept");
  goto out;
 }
 stage=10;
 mcq_gic_enable();
 error=mcq_selftest();
 if(error){xu.host.poisoned=1;xu.failed=true;xa.failed=true;
  printf("PLJ110 UFS MCQ: interrupt self-test errno=%d after polled pass; native I/O disabled\n",error);goto out;}
 if(!xq.worker_started) {
  thread_t th;
  if(kernel_thread_start(mcq_worker,NULL,&th)!=KERN_SUCCESS){error=ENOMEM;goto out;}
  thread_deallocate(th);xq.worker_started=true;
 }
 xq.report_at=now_us(NULL)+5000000ULL;
 xq.active=true;stage=11;
 {
  int fe=mcq_fast_selftest();
  if(fe){xq.active=false;error=fe;
   printf("PLJ110 UFS MCQ: fast-path self-test errno=%d; async block I/O off, MCQ tag 0 transport kept\n",fe);}
  else stage=12;
 }
out:;
 uint64_t irq=0;for(unsigned q=0;q<xq.nq;q++)irq+=xq.irqs[q];
 lck_mtx_unlock(&plj110ufs_lock);
 printf("PLJ110 UFS MCQ: stage=%d errno=%d ver=%x cap=%08x mcqcap=%08x qcfg=0x%x queues=%u device_qdepth=%u tags=%u memcfg=%x opt=%x->%x ie=%x irq_selftest=%llu polled=%llu active=%d\n",
  stage,error,ver,xq.cap,xq.mcqcap,xq.qbase,xq.nq,xq.device_depth,xq.depth,read32(NULL,0x300),
  xq.opt_before,read32(NULL,0x160),read32(NULL,0x24),irq,xq.polled_done,xq.active);
}

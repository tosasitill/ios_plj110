/* SN220T NFC bring-up probe: IMPC parent + I2C14 gate + vendor init_hw
 * (soft reset + checked <=98kHz timing) + VEN/IRQ + FIFO CORE_RESET/
 * CORE_INIT. Default on, plj110_nfc=0 off. CoreNFC read-card only;
 * no Apple Pay/eSE. nfcd bridge is the next layer after CORE_INIT rsp.
 *
 * r2175 root cause of CORE_RESET errno=6 (ENXIO = STAT ACKERR/HS_NACK,
 * slave 0x28 not ACKing): (1) XNU delay() is microseconds, the old
 * probe cycled VEN with 10us edges vs the 15ms spec / 20ms Android
 * sn_nci wait, and polled STAT for 100us vs vendor 50ms; (2) I2C14
 * timing=0/multi=0 -- LK never initializes this controller, and no
 * init_hw (reset/IO/timing/EXT/DIV/DELAY_LEN) was ever run; camera's
 * vendor_reset note proves a clean NACK in exactly this state even
 * when powered/clocked/muxed; (3) the IMPC parent clock was never
 * checked, only the child gate bit3 was cleared. Pinmux was already
 * right on device (scl182=1 sda183=1 ven19=0 irq213=0). */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include "plj110_nfc_i2c14.h"
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern uint64_t mach_absolute_time(void);
extern void nanoseconds_to_absolutetime(uint64_t, uint64_t *);
extern void clock_delay_until(uint64_t);
extern int plj110_arg(const char *, int);
void plj110_nfc_init(void);
static vm_offset_t gpio_, i2c_, dma_, wrap_, top_;
static uint32_t last_stat_;
static uint32_t rr(vm_offset_t b,unsigned o){return *(volatile uint32_t*)(b+o);}
static void rw(vm_offset_t b,unsigned o,uint32_t v){*(volatile uint32_t*)(b+o)=v;__asm__ volatile("dsb sy":::"memory");}
static void sleep_ms(unsigned ms){
  uint64_t interval,deadline;
  nanoseconds_to_absolutetime((uint64_t)ms*1000000ULL,&interval);
  deadline=mach_absolute_time()+interval;
  clock_delay_until(deadline);
}
static unsigned pin_mode(unsigned p){return (rr(gpio_,0x300+(p/4)*16)>>((p%4)*8))&31;}
static int pin_mux(unsigned p,unsigned m){rw(gpio_,0x300+(p/4)*16+12,(16u|m)<<((p%4)*8));return pin_mode(p)==m?0:EIO;}
/* MT6993 GPIO banks (camera-proven): dir 0x000, dout 0x100, din 0x200. */
static int pin_bit(unsigned bank,unsigned p,unsigned v){unsigned o=bank+(p/32)*16;uint32_t bit=1u<<(p%32);rw(gpio_,o+(v?4:8),bit);return !!(rr(gpio_,o)&bit)==!!v?0:EIO;}
static unsigned pin_get(unsigned bank,unsigned p){return (rr(gpio_,bank+(p/32)*16)>>(p%32))&1;}
static void log_pins(const char *tag){
  printf("PLJ110 NFC: %s pinmux scl182=%u sda183=%u ven19=%u irq213=%u clkreq18=%u vbat15=%u "
    "dir ven=%u irq=%u dout ven=%u din irq=%u clkreq=%u vbat=%u scl=%u sda=%u\n",tag,
    pin_mode(182),pin_mode(183),pin_mode(19),pin_mode(213),pin_mode(18),pin_mode(15),
    pin_get(0x000,19),pin_get(0x000,213),pin_get(0x100,19),
    pin_get(0x200,213),pin_get(0x200,18),pin_get(0x200,15),
    pin_get(0x200,182),pin_get(0x200,183));
}
static void log_i2c(const char *tag){
  printf("PLJ110 NFC: %s gate_e00=%08x start=%x stat=%x ctrl=%x timing=%x low=%x ext=%x div=%x "
    "hs=%x sda=%x io=%x mis=%x multi=%x fifo=%x dma_en=%x\n",tag,rr(wrap_,0xe00),
    rr(i2c_,PLJ110NFC_START),rr(i2c_,PLJ110NFC_STAT),rr(i2c_,PLJ110NFC_CTRL),
    rr(i2c_,PLJ110NFC_TIMING),rr(i2c_,PLJ110NFC_LTIMING),rr(i2c_,PLJ110NFC_EXT),
    rr(i2c_,PLJ110NFC_DIV),rr(i2c_,PLJ110NFC_HS),rr(i2c_,PLJ110NFC_SDA),
    rr(i2c_,PLJ110NFC_IO),rr(i2c_,PLJ110NFC_MIS),rr(i2c_,PLJ110NFC_MULTI),
    rr(i2c_,PLJ110NFC_FIFO)&31,rr(dma_,PLJ110NFC_DMA_EN));
}
/* IMPC parent (camera WL bus shares it): top+0x110 byte0 = PDN|source,
 * FENC top+0x278 bit31 on, CKSTA top+0x338 bit29 busy. Borrow a running
 * parent; enable only if PDN set and every sibling child is gated.
 * Never disable it again (shared, no ownership lease). */
static int parent_clock(uint64_t *hz_out){
  for(int i=0;i<1000 && (rr(top_,0x338)&(1u<<29));i++)delay(10);
  if(rr(top_,0x338)&(1u<<29)){printf("PLJ110 NFC: parent CKSTA busy errno=%d\n",EBUSY);return EBUSY;}
  uint32_t cfg=rr(top_,0x110)&0xff, fenc=!!(rr(top_,0x278)&(1u<<31));
  uint32_t source=cfg&3, pcw=0;
  if(source){
    vm_offset_t pll=ml_io_map(source==2?0x1c213000:0x1c213100,0x100);
    if(!pll)return ENOMEM;
    if(!(rr(pll,0x34)&(1u<<4))){
      printf("PLJ110 NFC: parent source=%u PLL off cfg=%02x fenc=%u errno=%d\n",source,cfg,fenc,ENOTSUP);
      return ENOTSUP;
    }
    pcw=rr(pll,0x0c);
  }
  uint64_t hz=plj110nfc_source_hz(source,pcw);
  printf("PLJ110 NFC: parent cfg=%02x source=%u fenc=%u pcw=%08x source_hz=%llu gate_e00=%08x\n",
    cfg,source,fenc,pcw,(unsigned long long)hz,rr(wrap_,0xe00));
  if(!hz)return ENOTSUP;
  if(!fenc){
    uint32_t siblings=PLJ110NFC_GROUP_MASK&~PLJ110NFC_GATE_BIT;
    if(!(cfg&0x80) || (rr(wrap_,0xe00)&siblings)!=siblings){
      printf("PLJ110 NFC: parent off, cannot take (cfg=%02x siblings gated=%x/%x) errno=%d\n",
        cfg,rr(wrap_,0xe00)&siblings,siblings,EBUSY);
      return EBUSY;
    }
    rw(top_,0x118,1u<<7); /* CLK_CFG_16 CLR PDN, shift0 */
    for(int i=0;i<1000 && !(rr(top_,0x278)&(1u<<31));i++)delay(10);
    printf("PLJ110 NFC: parent enable fenc=%u cfg=%02x\n",
      !!(rr(top_,0x278)&(1u<<31)),rr(top_,0x110)&0xff);
    if(!(rr(top_,0x278)&(1u<<31)))return ETIMEDOUT;
  }
  *hz_out=hz; return 0;
}
/* Vendor mtk_i2c_init_hw (apdma_sync branch, camera-proven) + timing.
 * Caller proved START/DMA idle. FIFO mode: CTRL without DMA bits. */
static int init_hw(uint64_t hz){
  struct plj110nfc_timing t;
  if(!plj110nfc_timing_make(hz,&t)){
    printf("PLJ110 NFC: timing_make failed source_hz=%llu errno=%d\n",(unsigned long long)hz,ENOTSUP);
    return ENOTSUP;
  }
  rw(i2c_,PLJ110NFC_START,0);
  uint32_t st=rr(i2c_,PLJ110NFC_STAT); if(st)rw(i2c_,PLJ110NFC_STAT,st);
  rw(dma_,PLJ110NFC_DMA_RST,1); delay(10);        /* DMA_WARM_RST */
  rw(dma_,PLJ110NFC_DMA_RST,0); delay(10);        /* DMA_CLR_FLAG */
  rw(dma_,PLJ110NFC_DMA_RST,4|2);                 /* HANDSHAKE|HARD_RST */
  rw(i2c_,PLJ110NFC_SOFT_RST,0x20|1); delay(10);  /* HANDSHAKE|SOFT_RST */
  rw(dma_,PLJ110NFC_DMA_RST,0);
  rw(i2c_,PLJ110NFC_SOFT_RST,0);
  rw(i2c_,PLJ110NFC_IO,t.io);
  rw(i2c_,PLJ110NFC_TIMING,t.timing); rw(i2c_,PLJ110NFC_HS,t.hs);
  rw(i2c_,PLJ110NFC_LTIMING,t.low);   rw(i2c_,PLJ110NFC_EXT,t.ext);
  rw(i2c_,PLJ110NFC_DIV,t.div);       rw(i2c_,PLJ110NFC_MIS,t.mis);
  rw(i2c_,PLJ110NFC_SDA,t.sda);
  rw(i2c_,PLJ110NFC_CTRL,PLJ110NFC_CTRL_BASE);
  rw(i2c_,PLJ110NFC_MASK,0);
  rw(i2c_,PLJ110NFC_DELAY,PLJ110NFC_DELAY_LEN);
  rw(i2c_,PLJ110NFC_FIFO_CLR,1);
  printf("PLJ110 NFC: init_hw timing=%x low=%x ext=%x div=%x rate_bound=%u errno=0\n",
    t.timing,t.low,t.ext,t.div,plj110nfc_timing_rate(hz,&t));
  log_i2c("after init_hw");
  if(rr(i2c_,PLJ110NFC_STAT) || (rr(i2c_,PLJ110NFC_FIFO)&31))return EBUSY;
  return 0;
}
/* FIFO transfer, len<=16. rx!=NULL pure read (addr R bit), else write.
 * last_stat_ keeps the terminal STAT the old probe cleared before
 * logging (its stat=0 hid ACKERR vs HS_NACK). */
static int xfer(const uint8_t*tx,unsigned n,uint8_t*rx,unsigned rn){
  if(n>16||rn>16||(!tx&&!rx))return EINVAL;
  if((rr(i2c_,PLJ110NFC_START)&1)||(rr(dma_,PLJ110NFC_DMA_EN)&1))return EBUSY;
  rw(i2c_,PLJ110NFC_CTRL,PLJ110NFC_CTRL_BASE); rw(i2c_,PLJ110NFC_MASK,0);
  rw(i2c_,PLJ110NFC_ADDR94,plj110nfc_slave_reg(0x28,rx!=NULL));
  rw(i2c_,PLJ110NFC_LEN,rx?rn:n); rw(i2c_,PLJ110NFC_AUX,0); rw(i2c_,PLJ110NFC_TRANS,1);
  rw(i2c_,PLJ110NFC_FIFO_CLR,1);
  if(tx)for(unsigned i=0;i<n;i++)*(volatile uint8_t*)(i2c_+PLJ110NFC_DATA)=tx[i];
  __asm__ volatile("dsb sy":::"memory");
  if(tx && (rr(i2c_,PLJ110NFC_FIFO)&31)!=n){
    printf("PLJ110 NFC: xfer fifo load %u/%u errno=%d\n",rr(i2c_,PLJ110NFC_FIFO)&31,n,EIO);
    return EIO;
  }
  uint32_t st0=rr(i2c_,PLJ110NFC_STAT); if(st0)rw(i2c_,PLJ110NFC_STAT,st0);
  rw(i2c_,PLJ110NFC_START,(1u<<14)|1u);
  uint32_t st=0;
  for(unsigned waited=0;waited<PLJ110NFC_XFER_TIMEOUT_MS*1000;waited+=10){
    st=rr(i2c_,PLJ110NFC_STAT); if(st)break; delay(10);
  }
  last_stat_=st;
  if(!st){
    printf("PLJ110 NFC: xfer timeout rx=%u len=%u start=%x fifo=%u errno=%d\n",
      rx!=NULL,rx?rn:n,rr(i2c_,PLJ110NFC_START),rr(i2c_,PLJ110NFC_FIFO)&31,ETIMEDOUT);
    return ETIMEDOUT;
  }
  int e=(st&(PLJ110NFC_STAT_ACKERR|PLJ110NFC_STAT_HS_NACK))?ENXIO:
        (st&~PLJ110NFC_STAT_COMP)?EIO:0;
  if(!e&&rx)for(unsigned i=0;i<rn;i++)rx[i]=*(volatile uint8_t*)(i2c_+PLJ110NFC_DATA);
  rw(i2c_,PLJ110NFC_STAT,st); rw(i2c_,PLJ110NFC_FIFO_CLR,1); rw(i2c_,PLJ110NFC_START,0);
  if(e)printf("PLJ110 NFC: xfer rx=%u len=%u stat=%x errno=%d\n",rx!=NULL,rx?rn:n,st,e);
  return e;
}
static int read_pkt(uint8_t*buf,unsigned cap,unsigned*out,unsigned timeout_ms){
  unsigned waited=0;
  while(!pin_get(0x200,213)){
    if(waited>=timeout_ms)return ETIMEDOUT;
    sleep_ms(1); waited++;
  }
  int e=xfer(NULL,0,buf,3); if(e)return e;
  if(3u+buf[2]>cap)return EPROTO;
  if(buf[2]){e=xfer(NULL,0,buf+3,buf[2]);if(e)return e;}
  *out=3u+buf[2];
  printf("PLJ110 NFC: pkt len=%u %02x %02x %02x %02x irq_wait_ms=%u\n",
    *out,buf[0],buf[1],buf[2],*out>3?buf[3]:0,waited);
  return 0;
}
/* Android nfcc_hw_check sequence: VEN 1 -> 0 -> 1, 20ms per edge
 * (retry 50ms), then CORE_RESET, 10ms flush delay, RSP + NTF. */
static int ven_cycle(unsigned wait_ms){
  pin_bit(0x000,19,1); pin_bit(0x000,213,0);
  int e=pin_bit(0x100,19,1); sleep_ms(wait_ms);
  e|=pin_bit(0x100,19,0); sleep_ms(wait_ms);
  e|=pin_bit(0x100,19,1); sleep_ms(wait_ms);
  printf("PLJ110 NFC: VEN cycle wait_ms=%u errno=%d irq=%u clkreq=%u vbat=%u\n",
    wait_ms,e,pin_get(0x200,213),pin_get(0x200,18),pin_get(0x200,15));
  return e;
}
static int core_reset_init(void){
  uint8_t pkt[64]; unsigned len=0; int rsp=0,ntf=0,nci2=0;
  const uint8_t reset[4]={0x20,0x00,0x01,0x00};
  int e=xfer(reset,4,NULL,0);
  printf("PLJ110 NFC: CORE_RESET write errno=%d stat=%x\n",e,last_stat_);
  if(e)return e;
  sleep_ms(PLJ110NFC_RESET_RSP_DELAY_MS);
  for(int i=0;i<2 && !(rsp&&ntf);i++){
    e=read_pkt(pkt,sizeof(pkt),&len,PLJ110NFC_IRQ_TIMEOUT_MS);
    printf("PLJ110 NFC: CORE_RESET pkt%d errno=%d len=%u %02x %02x %02x\n",
      i,e,len,pkt[0],pkt[1],pkt[2]);
    if(e)return e;
    /* NCI 2.0 (SN220T): RSP 40 00 01 <status>, then CORE_RESET_NTF
     * 60 00 <len> <trigger> <cfg> <nci_ver> <mfr> ... (r2193 device:
     * 60 00 0a 02 ...). NCI 1.x RSP carries 3 bytes and no NTF. */
    if(len>=4&&pkt[0]==0x40&&pkt[1]==0){rsp=1;nci2=pkt[2]==1;if(pkt[3])return EIO;}
    else if(len>=3&&pkt[0]==0x60&&pkt[1]==0)ntf=1;
    else return EPROTO;
    if(ntf&&len>=8)printf("PLJ110 NFC: CORE_RESET_NTF trigger=%02x cfg=%02x nci=%02x mfr=%02x\n",
      pkt[3],pkt[4],pkt[5],pkt[6]);
  }
  printf("PLJ110 NFC: CORE_RESET rsp=%d ntf=%d nci2=%d\n",rsp,ntf,nci2);
  if(!rsp||(nci2&&!ntf))return EPROTO;
  /* NCI 2.0 CORE_INIT_CMD carries two feature bytes (Android libnfc-nci
   * nci_snd_core_init(NCI_VERSION_2_0): 20 01 02 00 00). */
  const uint8_t init1[3]={0x20,0x01,0x00}, init2[5]={0x20,0x01,0x02,0x00,0x00};
  e=nci2?xfer(init2,5,NULL,0):xfer(init1,3,NULL,0);
  printf("PLJ110 NFC: CORE_INIT write errno=%d stat=%x\n",e,last_stat_);
  if(e)return e;
  e=read_pkt(pkt,sizeof(pkt),&len,PLJ110NFC_IRQ_TIMEOUT_MS);
  printf("PLJ110 NFC: CORE_INIT rsp errno=%d len=%u %02x %02x %02x %02x (nfcd bridge next)\n",
    e,len,pkt[0],pkt[1],pkt[2],len>3?pkt[3]:0);
  if(e)return e;
  return (len>=4&&pkt[0]==0x40&&pkt[1]==1)?(pkt[3]?EIO:0):EPROTO;
}
static void nfc_thread(void*arg,wait_result_t w){
  (void)arg;(void)w; sleep_ms(2000);
  gpio_=ml_io_map(0x1002d000,0x1000); wrap_=ml_io_map(0x16300000,0x1000);
  i2c_=ml_io_map(0x162c0000,0x1000); dma_=ml_io_map(0x16510000,0x1000);
  top_=ml_io_map(0x1c210000,0x1000);
  if(!gpio_||!wrap_||!i2c_||!dma_||!top_){printf("PLJ110 NFC: map failed errno=%d\n",ENOMEM);return;}
  log_pins("entry"); log_i2c("entry");
  if((rr(i2c_,PLJ110NFC_START)&1)||(rr(dma_,PLJ110NFC_DMA_EN)&1)){
    printf("PLJ110 NFC: bus busy at entry errno=%d\n",EBUSY);return;
  }
  uint64_t hz=0; int e=parent_clock(&hz);
  if(e){printf("PLJ110 NFC: parent_clock errno=%d\n",e);return;}
  if(rr(wrap_,0xe00)&PLJ110NFC_GATE_BIT){
    rw(wrap_,PLJ110NFC_GATE_CLR_OFF,PLJ110NFC_GATE_BIT);
    for(int i=0;i<1000&&(rr(wrap_,0xe00)&PLJ110NFC_GATE_BIT);i++)delay(10);
    printf("PLJ110 NFC: clock gate bit3 %s e00=%08x\n",
      (rr(wrap_,0xe00)&PLJ110NFC_GATE_BIT)?"STILL GATED":"cleared",rr(wrap_,0xe00));
    if(rr(wrap_,0xe00)&PLJ110NFC_GATE_BIT)return;
  }
  unsigned ms=pin_mode(182),md=pin_mode(183);
  if(ms>1||md>1){printf("PLJ110 NFC: unknown SCL/SDA mode scl=%u sda=%u fail-closed errno=%d\n",ms,md,ENOTSUP);return;}
  if(!ms&&pin_mux(182,1)){printf("PLJ110 NFC: scl mux errno=%d\n",EIO);return;}
  if(!md&&pin_mux(183,1)){printf("PLJ110 NFC: sda mux errno=%d\n",EIO);return;}
  if(pin_mode(19)&&pin_mux(19,0)){printf("PLJ110 NFC: ven mux errno=%d\n",EIO);return;}
  if(pin_mode(213)&&pin_mux(213,0)){printf("PLJ110 NFC: irq mux errno=%d\n",EIO);return;}
  log_pins("muxed");
  for(int attempt=0;attempt<2;attempt++){
    e=init_hw(hz); if(e){printf("PLJ110 NFC: init_hw attempt=%d errno=%d\n",attempt,e);return;}
    e=ven_cycle(attempt?PLJ110NFC_VEN_WAIT_RETRY_MS:PLJ110NFC_VEN_WAIT_MS);
    if(e){printf("PLJ110 NFC: VEN attempt=%d errno=%d\n",attempt,e);return;}
    e=core_reset_init();
    printf("PLJ110 NFC: attempt=%d result errno=%d stat=%x\n",attempt,e,last_stat_);
    if(!e){printf("PLJ110 NFC: CORE_INIT ok, SN220T alive (nfcd bridge next)\n");return;}
    if(e!=ENXIO&&e!=ETIMEDOUT)return;
  }
}
void plj110_nfc_init(void){
  if(!plj110_arg("plj110_nfc",1))return;
  thread_t t; if(kernel_thread_start(nfc_thread,NULL,&t)==KERN_SUCCESS)thread_deallocate(t);
}

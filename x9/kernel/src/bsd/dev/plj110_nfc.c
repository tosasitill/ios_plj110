/* SN220T NFC bring-up probe: I2C14 clock gate + pinmux snapshot +
 * VEN/IRQ + FIFO CORE_RESET/INIT. Default on, plj110_nfc=0 off.
 * Fail-closed: unknown pin mode (>1) or busy START/APDMA -> log, no writes
 * beyond gate CLR. APDMA (>16B NCI) plan in plj110_nfc_i2c14.h, not enabled
 * until FIFO CORE_RESET response is device-proven. nfcd/CoreNFC bridge
 * is next layer (DSC: com.apple.nfcd + hwmanager present); no Apple Pay. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include "plj110_nfc_i2c14.h"
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern int plj110_arg(const char *, int);
void plj110_nfc_init(void);
static vm_offset_t gpio_, i2c_, dma_, wrap_;
static uint32_t rr(vm_offset_t b,unsigned o){return *(volatile uint32_t*)(b+o);}
static void rw(vm_offset_t b,unsigned o,uint32_t v){*(volatile uint32_t*)(b+o)=v;__asm__ volatile("dsb sy":::"memory");}
static unsigned pin_mode(unsigned p){return (rr(gpio_,0x300+(p/4)*16)>>((p%4)*8))&31;}
static int pin_mux(unsigned p,unsigned m){rw(gpio_,0x300+(p/4)*16+12,(16u|m)<<((p%4)*8));return pin_mode(p)==m?0:EIO;}
static int pin_bit(unsigned bank,unsigned p,unsigned v){unsigned o=bank+(p/32)*16;uint32_t bit=1u<<(p%32);rw(gpio_,o+(v?4:8),bit);return !!(rr(gpio_,o)&bit)==!!v?0:EIO;}
static unsigned pin_get(unsigned bank,unsigned p){return (rr(gpio_,bank+(p/32)*16)>>(p%32))&1;}
/* FIFO transfer, len<=16. rx!=NULL pure read (addr R bit), else write. */
static int xfer(const uint8_t*tx,unsigned n,uint8_t*rx,unsigned rn){
  if(n>16||rn>16||(!tx&&!rx))return EINVAL;
  if((rr(i2c_,PLJ110NFC_START)&1)||(rr(dma_,PLJ110NFC_DMA_EN)&1))return EBUSY;
  rw(i2c_,PLJ110NFC_CTRL,PLJ110NFC_CTRL_BASE); rw(i2c_,PLJ110NFC_MASK,0);
  rw(i2c_,PLJ110NFC_ADDR94,plj110nfc_slave_reg(0x28,rx!=NULL));
  rw(i2c_,PLJ110NFC_LEN,rx?rn:n); rw(i2c_,PLJ110NFC_AUX,0); rw(i2c_,PLJ110NFC_TRANS,1);
  rw(i2c_,PLJ110NFC_FIFO_CLR,1);
  if(tx)for(unsigned i=0;i<n;i++)*(volatile uint8_t*)(i2c_+PLJ110NFC_DATA)=tx[i];
  __asm__ volatile("dsb sy":::"memory");
  uint32_t st0=rr(i2c_,PLJ110NFC_STAT); if(st0)rw(i2c_,PLJ110NFC_STAT,st0);
  rw(i2c_,PLJ110NFC_START,(1u<<14)|1u);
  uint32_t st=0; for(int i=0;i<100;i++){st=rr(i2c_,PLJ110NFC_STAT);if(st)break;delay(1);}
  if(!st)return ETIMEDOUT;
  int e=(st&6)?ENXIO:0;
  if(!e&&rx)for(unsigned i=0;i<rn;i++)rx[i]=*(volatile uint8_t*)(i2c_+PLJ110NFC_DATA);
  rw(i2c_,PLJ110NFC_STAT,st); rw(i2c_,PLJ110NFC_FIFO_CLR,1); rw(i2c_,PLJ110NFC_START,0);
  return e;
}
static int read_pkt(uint8_t*buf,unsigned cap,unsigned*out){
  for(int i=0;i<1000;i++){if(pin_get(0x200,213))break;if(i==999)return ETIMEDOUT;delay(1);}
  int e=xfer(NULL,0,buf,3); if(e)return e;
  if(3u+buf[2]>cap)return EPROTO;
  if(buf[2]){e=xfer(NULL,0,buf+3,buf[2]);if(e)return e;}
  *out=3u+buf[2]; return 0;
}
static void nfc_thread(void*arg,wait_result_t w){
  (void)arg;(void)w; delay(2000);
  gpio_=ml_io_map(0x1002d000,0x1000); wrap_=ml_io_map(0x16300000,0x1000);
  i2c_=ml_io_map(0x162c0000,0x1000); dma_=ml_io_map(0x16510000,0x1000);
  if(!gpio_||!wrap_||!i2c_||!dma_){printf("PLJ110 NFC: map failed\n");return;}
  unsigned ms=pin_mode(182),md=pin_mode(183),mv=pin_mode(19),mi=pin_mode(213);
  uint32_t gate=rr(wrap_,0xe00);
  printf("PLJ110 NFC: pinmux scl182=%u sda183=%u ven19=%u irq213=%u gate_e00=%08x start=%x stat=%x timing=%x multi=%x dma_en=%x\n",
    ms,md,mv,mi,gate,rr(i2c_,PLJ110NFC_START),rr(i2c_,PLJ110NFC_STAT),rr(i2c_,PLJ110NFC_TIMING),rr(i2c_,PLJ110NFC_MULTI),rr(dma_,PLJ110NFC_DMA_EN));
  if(ms>1||md>1){printf("PLJ110 NFC: unknown SCL/SDA mode, fail-closed (need pinfunc)\n");return;}
  if(gate&0x8){rw(wrap_,PLJ110NFC_GATE_CLR_OFF,0x8);
    for(int i=0;i<1000&&(rr(wrap_,0xe00)&0x8);i++)delay(1);
    printf("PLJ110 NFC: clock gate bit3 %s e00=%08x\n",(rr(wrap_,0xe00)&0x8)?"STILL GATED":"cleared",rr(wrap_,0xe00));
    if(rr(wrap_,0xe00)&0x8)return;}
  if(!ms&&pin_mux(182,1)){printf("PLJ110 NFC: scl mux fail\n");return;}
  if(!md&&pin_mux(183,1)){printf("PLJ110 NFC: sda mux fail\n");return;}
  /* VEN19 output, IRQ213 input: dir bank 0x0? cam: dir snapshot only;
   * set/clr banks: dout 0x100? Use cam_pin_bit banks: 0x200=din.
   * Direction bank on MT6993 GPIO is +0x000 (dir), dout +0x100. */
  pin_bit(0x000,19,1); pin_bit(0x000,213,0);
  int e=pin_bit(0x100,19,0); delay(10); e|=pin_bit(0x100,19,1); delay(10);
  printf("PLJ110 NFC: VEN cycle errno=%d irq=%u\n",e,pin_get(0x200,213));
  uint8_t pkt[64]; unsigned len=0;
  const uint8_t reset[4]={0x20,0x00,0x01,0x00};
  e=xfer(reset,4,NULL,0); printf("PLJ110 NFC: CORE_RESET write errno=%d stat=%x\n",e,rr(i2c_,PLJ110NFC_STAT));
  if(e)return;
  e=read_pkt(pkt,sizeof(pkt),&len);
  printf("PLJ110 NFC: CORE_RESET rsp errno=%d len=%u %02x %02x %02x\n",e,len,pkt[0],pkt[1],pkt[2]);
  if(e||len<3||pkt[0]!=0x40||pkt[1]!=0)return;
  const uint8_t init[3]={0x20,0x01,0x00};
  e=xfer(init,3,NULL,0); if(!e)e=read_pkt(pkt,sizeof(pkt),&len);
  printf("PLJ110 NFC: CORE_INIT errno=%d len=%u %02x %02x %02x (nfcd bridge next)\n",e,len,pkt[0],pkt[1],pkt[2]);
}
void plj110_nfc_init(void){
  if(!plj110_arg("plj110_nfc",1))return;
  thread_t t; if(kernel_thread_start(nfc_thread,NULL,&t)==KERN_SUCCESS)thread_deallocate(t);
}

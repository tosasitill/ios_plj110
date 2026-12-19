#pragma once
/* MT6991 I2C14 (SN220T) register plan + bounded standard-mode timing.
 * Sources: live DT constants in plj110/nfc/sn220.h; OPPO i2c-mt65xx.c
 * (mt6991_compat, regs v3, apdma_sync init_hw, speed_ver=1 timing);
 * camera AP bus (plj110_camera_*.inc) gate CLR at wrap+0xe04, FIFO
 * pattern, IMPC parent clock (top+0x110 byte0, FENC bit31, CKSTA bit29).
 * Pure header: host-testable, no IOKit/MMIO.
 *
 * r2175 device truth: pinmux scl182=1 sda183=1 ven19=0 irq213=0,
 * gate_e00=1e -> bit3 cleared, but timing=0 multi=0: LK never uses
 * I2C14 (NFC + byb-hl7603@75), so the controller is uninitialized and
 * CORE_RESET NACKs (errno=6 ENXIO = STAT ACKERR/HS_NACK). init_hw +
 * a checked <=98kHz profile (DT asks 400kHz; SN220T also accepts
 * standard mode, and 98kHz is the conservative probe rate) is the fix
 * path; retime to 400kHz only after CORE_INIT rsp is device-proven. */
#include <stdint.h>
enum { PLJ110NFC_DATA=0x00, PLJ110NFC_SLAVE=0x04, PLJ110NFC_MASK=0x08, PLJ110NFC_STAT=0x0c,
  PLJ110NFC_CTRL=0x10, PLJ110NFC_LEN=0x14, PLJ110NFC_TRANS=0x18, PLJ110NFC_DELAY=0x1c,
  PLJ110NFC_TIMING=0x20, PLJ110NFC_START=0x24, PLJ110NFC_EXT=0x28, PLJ110NFC_LTIMING=0x2c,
  PLJ110NFC_HS=0x30, PLJ110NFC_IO=0x34, PLJ110NFC_FIFO_CLR=0x38, PLJ110NFC_SDA=0x3c,
  PLJ110NFC_AUX=0x44, PLJ110NFC_DIV=0x48, PLJ110NFC_SOFT_RST=0x50,
  PLJ110NFC_MULTI=0x8c, PLJ110NFC_MIS=0x90, PLJ110NFC_ADDR94=0x94,
  PLJ110NFC_FIFO=0xf4, PLJ110NFC_DEBUG=0xe8, PLJ110NFC_DCM=0xf88 };
/* NOTE slave addr reg: camera uses 0x94 (mt6991 aux), upstream 0x04 is
 * OFFSET_SLAVE_ADDR in generic map; camera-proven on this SoC is 0x94. */
enum { PLJ110NFC_DMA_INT_FLAG=0x00, PLJ110NFC_DMA_INT_EN=0x04, PLJ110NFC_DMA_EN=0x08,
  PLJ110NFC_DMA_RST=0x0c, PLJ110NFC_DMA_CON=0x18, PLJ110NFC_DMA_TX_ADDR=0x1c,
  PLJ110NFC_DMA_RX_ADDR=0x20, PLJ110NFC_DMA_TX_LEN=0x24, PLJ110NFC_DMA_RX_LEN=0x28,
  PLJ110NFC_DMA_TX_4G=0x54, PLJ110NFC_DMA_RX_4G=0x58 };
/* STAT bits (mt6991): COMP0 ACKERR1 HS_NACK2 ARB_LOST3 RS_TRANSFER4
 * CONFERR9. errno=6 (ENXIO) in the old probe meant ACKERR|HS_NACK. */
enum { PLJ110NFC_STAT_COMP=1u<<0, PLJ110NFC_STAT_ACKERR=1u<<1,
  PLJ110NFC_STAT_HS_NACK=1u<<2, PLJ110NFC_STAT_ARB=1u<<3,
  PLJ110NFC_STAT_RS=1u<<4, PLJ110NFC_STAT_CONFERR=1u<<9 };
#define PLJ110NFC_CTRL_BASE ((1u<<3)|(1u<<5))        /* CLK_EXT|ACKERR_DET */
#define PLJ110NFC_CTRL_DMA  (PLJ110NFC_CTRL_BASE|(1u<<2)|(1u<<8)|(1u<<9))
#define PLJ110NFC_FIFO_BYTES 16u
#define PLJ110NFC_GATE_CLR_OFF 0xe04u                 /* wrap base +0xe04 */
#define PLJ110NFC_GATE_BIT 0x8u                       /* i2c14 child gate */
#define PLJ110NFC_GROUP_MASK 0x0du                    /* IMPC children 0,2,3 */
#define PLJ110NFC_IO_OPEN_DRAIN 3u
#define PLJ110NFC_DELAY_LEN 2u
/* SN220T sequencing (OPPO sn_nci common.c): VEN wait 20ms per edge
 * (spec 15ms), CORE_RESET rsp read delay 10ms, rsp timeout 2000ms.
 * XNU delay() is MICROseconds: the old probe waited 10us, not 10ms. */
#define PLJ110NFC_VEN_WAIT_MS 20u
#define PLJ110NFC_VEN_WAIT_RETRY_MS 50u
#define PLJ110NFC_RESET_RSP_DELAY_MS 10u
#define PLJ110NFC_IRQ_TIMEOUT_MS 2000u
#define PLJ110NFC_XFER_TIMEOUT_MS 50u     /* vendor I2C_POLLING_TIMEOUT */
static inline int plj110nfc_use_dma(unsigned len){ return len>PLJ110NFC_FIFO_BYTES; }
/* APDMA con word: RX=1 TX=0, apdma_sync adds SKIP_CONFIG|ASYNC. */
static inline uint32_t plj110nfc_dma_con(int rx){
  return (rx?1u:0u)|(1u<<4)|(1u<<2); }
static inline uint32_t plj110nfc_slave_reg(uint8_t addr7,int rx){
  return ((uint32_t)addr7<<1)|(rx?1u:0u); }
/* IMPC parent sources: 26M, UNIVPLL/20, MAINPLL/16, UNIVPLL/10
 * (clk-mt6993.c; same math as plj110_i2c6_timing.h). pcw is the PLL
 * CON1 word; parent 0 must pass pcw=0. Returns 0 on rejection. */
static inline uint64_t plj110nfc_source_hz(uint32_t parent,uint32_t pcw){
  if(parent>3)return 0;
  if(!parent)return pcw?0:26000000;
  uint32_t fixed=parent==1?20u:parent==2?16u:10u;
  uint64_t div=(uint64_t)16384*(1u<<((pcw>>24)&7))*fixed;
  uint64_t hz=((uint64_t)(pcw&0x3fffff)*26000000+div-1)/div;
  return hz>=1000000 && hz<=500000000?hz:0;
}
struct plj110nfc_timing { uint32_t timing,low,ext,div,hs,sda,io,mis; };
/* Conservative encoded SCL rate UPPER bound, 0 = reject. Standard-mode
 * bounds: tHIGH>=4us, tLOW>=4.7us, EXT>=5us, rate<=100kHz. */
static inline uint32_t plj110nfc_timing_rate(uint64_t hz,
                                             const struct plj110nfc_timing *p){
  if(!p || hz<1000000 || hz>500000000 ||
     (p->timing&~0x073fu) || (p->low&~0x01ffu) || (p->ext&~0xff01u) ||
     (p->div&~0x1f1fu) || p->hs || p->sda || p->io!=3 || p->mis ||
     !(p->ext&1))return 0;
  uint32_t div=(p->div&31)+1;
  if(((p->div>>8)&31)+1!=div)return 0;
  uint32_t high=(((p->timing>>8)&7)+1)*((p->timing&63)+1);
  uint32_t low=(((p->low>>6)&7)+1)*((p->low&63)+1);
  if(high<2 || low<2)return 0;
  uint64_t period=(uint64_t)div*(high+low-1);
  if(hz>period*100000 || hz-1<(uint64_t)div*(high+low)*20000 ||
     (uint64_t)div*(high-1)*1000000<hz*4 ||
     (uint64_t)div*(low-1)*10000000<hz*47 ||
     (uint64_t)div*(p->ext>>8)*1000000<hz*5)return 0;
  return (uint32_t)((hz+period-1)/period);
}
static inline uint32_t plj110nfc_timing_factor(uint32_t n){
  for(uint32_t s=1;s<=8;s++)
    if(n%s==0 && n/s>=1 && n/s<=64)return (s<<8)|(n/s);
  return 0;
}
/* One complete checked <=98kHz profile before any register write. */
static inline int plj110nfc_timing_make(uint64_t hz,struct plj110nfc_timing *out){
  if(!out || hz<1000000 || hz>500000000)return 0;
  for(uint32_t div=1;div<=32;div++){
    uint32_t ext=(uint32_t)((hz*5+(uint64_t)div*1000000-1)/((uint64_t)div*1000000));
    if(ext>255)continue;
    uint32_t counts=(uint32_t)((hz+(uint64_t)div*98000-1)/((uint64_t)div*98000))+1;
    if(counts<4 || counts>1024)continue;
    uint32_t ideal=counts*45/100;
    for(uint32_t delta=0;delta<=counts/2;delta++)
      for(uint32_t side=0;side<2;side++){
        if(side && delta>ideal)continue;
        uint32_t high=side?ideal-delta:ideal+delta;
        if(high<2 || high>=counts-1 || high*1000<counts*410 ||
           high*1000>=counts*490)continue;
        uint32_t h=plj110nfc_timing_factor(high);
        uint32_t l=plj110nfc_timing_factor(counts-high);
        if(!h || !l)continue;
        struct plj110nfc_timing p={
          (((h>>8)-1)<<8)|((h&255)-1), (((l>>8)-1)<<6)|((l&255)-1),
          (ext<<8)|1, ((div-1)<<8)|(div-1), 0,0,PLJ110NFC_IO_OPEN_DRAIN,0 };
        uint32_t rate=plj110nfc_timing_rate(hz,&p);
        if(rate && rate<=98000){*out=p;return 1;}
      }
  }
  return 0;
}

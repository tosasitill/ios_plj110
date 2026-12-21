/* PLJ110 modem (MediaTek MD1, gen 6299 "MOLY.NR17") bring-up, stage 1.
 *
 * Goal: the lower half of a QcomBaseband-style bridge. QcomBaseband talks QMI
 * to a Qualcomm modem over QRTR/IPA; on MT6993 the modem speaks CCCI over
 * CCIF (control/AT/FSD ring buffers) + DPMAIF (IP data). Before any protocol
 * work we must prove that XNU can power the MD and receive its first message.
 *
 * Source contract (OPPO kernel_device_modules-6.12):
 *   eccci/fsm/md_sys1_platform.c  md_start_platform / md_cd_power_on / md_cd_let_md_go
 *   eccci/fsm/ccci_fsm.c          fsm_routine_start (HS1 -> runtime data -> HS2)
 *   eccci/hif/ccci_hif_ccif.c     ccif_start / ccci_reset_ccif_hw / md_ccif_sram_rx_work
 * Captured PLJ110 DT (.local/plj110/modem/live.dts):
 *   mddriver: load-md-stage="bl2_ext_load_md", power-flow-config=0x10 (DPSW only),
 *             ccci-ctrl-mtcmos=1, md-generation=0x189b, ap-plat-info=0x1b51 (6993)
 *   ccifdriver: AP 0x142c0000, MD 0x142c1000, reset 0x1443f000+0xf30 bit 20 (ver 2),
 *             sram 0x200, clk free-run
 * Android ccci_dump of the same boot (.local/plj110/modem/ccci_dump.txt):
 *   MTCMOS ON ret=0 -> vmodem 815 mV -> rf_pmic_lp -> MD_KERNEL_BOOT_UP
 *   (boot_slave=1) -> runtime data 147 ms later (HS1) -> READY at 9.64 s.
 *   md1_rf_voter_enable runs after MTCMOS (mt6661-3@3 / mt6661-6@6 exist).
 *
 * BL2 loaded and verified md1img into the md_mem_usage mblocks; the shim
 * drops every live reserved-memory range from XNU's RAM map, so the MD
 * image and the AP/MD shared memory (0xec000000 nc, 0xf0000000 c) are not
 * XNU pages. Nothing here writes DRAM.
 *
 * plj110_modem=0  off (default)
 * plj110_modem=1  read-only probe: LK tag table, TF-A MD status, CCIF registers
 * plj110_modem=2  + power on (TF-A SMCs only), let MD go, wait for HS1 in CCIF
 *               SRAM and dump it. No runtime data is sent, so the MD will
 *               time out waiting for HS2 and assert; that is expected here.
 * plj110_modem=4  stage 3: stage 2 plus kernel RPC (ch32), RAM-backed FSD (ch14),
 *               sysmsg replies; listen 120 s. See plj110_modem_s3.inc.
 * plj110_modem=3  stage 2: before boot-up parse the LK smem tables, clear nc smem,
 *               build the CCISM ringbufs; after HS1 write the AP runtime data
 *               (58 features, Android algorithm) + AP query into CCIF SRAM,
 *               ring H2D_SRAM, then poll the rings for HS2 -> READY and log
 *               every MD packet for 30 s. Nothing answers FSD/RPC yet, so the
 *               MD may assert later; that is stage 3.
 */

#define PLJ110MD_SIP_CCCI 0xc2000505ull   /* MTK_SIP_KERNEL_CCCI_CONTROL: SMC64 fast SiP 0x505 */
/* CCCI_SECURE_REQ_ID (inc/modem_secure_base.h) */
#define PLJ110MD_CLOCK_REQUEST 5
#define PLJ110MD_POWER_CONFIG 6
#define PLJ110MD_FLIGHT_MODE_SET 7
#include "plj110_voice_smem.h"
#include "plj110_modem_bridge.h"
#include "plj110_voice_usip.h"
#include "plj110_voice_sph.h"
#include "plj110_voice_bbdev.h"

#define PLJ110MD_CCIF_CLK_REQUEST 14
#define PLJ110MD_CCIF_CLK_RELEASE 15
#define PLJ110MD_MTCMOS_ENABLE 18
#define PLJ110MD_MTCMOS_FAIL_DUMP 20
/* MD_POWER_CONFIG_ID */
#define PLJ110MD_KERNEL_BOOT_UP 0
#define PLJ110MD_CHECK_FLAG 2
#define PLJ110MD_CHECK_DONE 3
#define PLJ110MD_BOOT_STATUS 4
#define PLJ110MD_LK_SET_DPSW 9

#define PLJ110MD_LK_TAG_PA 0xbffd0000ull
#define PLJ110MD_CCIF_AP_PA 0x142c0000ull
#define PLJ110MD_CCIF_MD_PA 0x142c1000ull
#define PLJ110MD_CCIF_RST_PA 0x1443f000ull
#define PLJ110MD_CCIF_RST_OFF 0xf30u
#define PLJ110MD_CCIF_RST_BIT 20u
#define PLJ110MD_SRAM_SIZE 0x200u

/* APCCIF registers (hif/ccif_hif_reg.h) */
#define PLJ110MD_CON 0x00
#define PLJ110MD_BUSY 0x04
#define PLJ110MD_START 0x08
#define PLJ110MD_TCHNUM 0x0c
#define PLJ110MD_RCHNUM 0x10
#define PLJ110MD_ACK 0x14
#define PLJ110MD_IRQ0_MASK 0x20
#define PLJ110MD_IRQ1_MASK 0x24
#define PLJ110MD_CHDATA 0x100
#define PLJ110MD_D2H_SRAM 15u
#define PLJ110MD_FEATURE_QUERY 0x49434343u  /* MD_FEATURE_QUERY_PATTERN "CCCI" */

static vm_offset_t plj110md_ap,plj110md_md;
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr,vm_size_t size);
extern void ml_io_unmap(vm_offset_t addr,vm_size_t size);
extern void read_random(void *buffer,u_int numbytes);

static uint64_t plj110md_smc(uint64_t req,uint64_t a2,uint64_t a3,uint64_t out[4]) {
 register uint64_t x0 __asm__("x0")=PLJ110MD_SIP_CCCI;
 register uint64_t x1 __asm__("x1")=req;
 register uint64_t x2 __asm__("x2")=a2;
 register uint64_t x3 __asm__("x3")=a3;
 register uint64_t x4 __asm__("x4")=0;
 register uint64_t x5 __asm__("x5")=0;
 register uint64_t x6 __asm__("x6")=0;
 register uint64_t x7 __asm__("x7")=0;
 __asm__ volatile("smc #0":"+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3),"+r"(x4),"+r"(x5),"+r"(x6),"+r"(x7)::"memory");
 if(out){out[0]=x0;out[1]=x1;out[2]=x2;out[3]=x3;}
 return x0;
}
static uint32_t plj110md_rd(vm_offset_t b,unsigned off){return *(volatile uint32_t *)(b+off);}
static void plj110md_wr(vm_offset_t b,unsigned off,uint32_t v){*(volatile uint32_t *)(b+off)=v;__asm__ volatile("dsb sy":::"memory");}
static void plj110md_sleep_ms(unsigned ms){delay_for_interval(ms,1000*NSEC_PER_USEC);}

/* LK/BL2 tag table (ccci_util_lib_fo.c lk_tag_inf_parsing_to_args_table).
 * Header layout comes from "ccci,modem_info_v2"; on this LK the table sits
 * at 0xbffd0000, 0x1a10 bytes, 0x1c tags (Android INIT LOG). v2 tag = 64-byte
 * name + data_offset + data_size + next_tag_offset. Print names and sizes so
 * the next stage can take smem_layout/ccb_info/md_mem from here instead of
 * hard-coding them. */
static vm_offset_t plj110md_tag;
static void plj110md_dump_tags(void) {
 vm_offset_t t=plj110md_tag=ml_io_map(PLJ110MD_LK_TAG_PA,0x4000);
 if(!t){printf("PLJ110 MODEM: tag map failed\n");return;}
 unsigned off=0;
 for(unsigned i=0;i<0x1c && off<0x3f00;i++){
  char name[65];
  for(unsigned k=0;k<64;k++)name[k]=*(volatile char *)(t+off+k);
  name[64]=0;
  uint32_t doff=plj110md_rd(t,off+64),dsz=plj110md_rd(t,off+68),next=plj110md_rd(t,off+72);
  uint32_t w0=doff+4<=0x4000?plj110md_rd(t,doff&~3u):0,w1=doff+8<=0x4000?plj110md_rd(t,(doff&~3u)+4):0;
  printf("PLJ110 MODEM: tag %2u '%s' data@0x%x size %u [%08x %08x] next 0x%x\n",i,name,doff,dsz,w0,w1,next);
  if(next<=off||next>=0x4000)break;
  off=next;
 }
 /* Full table (0x1a10 bytes on this LK) so stage 2 can be written from data:
  * smem_layout, ccb_info, md mem/MPU, nc/c smem item lists. */
 for(unsigned o=0;o<0x1a20;o+=32)
  printf("PLJ110 MODEM: TAGHEX +%04x: %08x %08x %08x %08x %08x %08x %08x %08x\n",o,
   plj110md_rd(t,o),plj110md_rd(t,o+4),plj110md_rd(t,o+8),plj110md_rd(t,o+12),plj110md_rd(t,o+16),plj110md_rd(t,o+20),plj110md_rd(t,o+24),plj110md_rd(t,o+28));
}

static void plj110md_ccif_dump(const char *when) {
 printf("PLJ110 MODEM: CCIF %s AP con=%08x busy=%08x start=%08x rch=%08x mask0=%08x mask1=%08x | MD busy=%08x start=%08x rch=%08x\n",
  when,plj110md_rd(plj110md_ap,PLJ110MD_CON),plj110md_rd(plj110md_ap,PLJ110MD_BUSY),plj110md_rd(plj110md_ap,PLJ110MD_START),plj110md_rd(plj110md_ap,PLJ110MD_RCHNUM),
  plj110md_rd(plj110md_ap,PLJ110MD_IRQ0_MASK),plj110md_rd(plj110md_ap,PLJ110MD_IRQ1_MASK),
  plj110md_rd(plj110md_md,PLJ110MD_BUSY),plj110md_rd(plj110md_md,PLJ110MD_START),plj110md_rd(plj110md_md,PLJ110MD_RCHNUM));
}
static void plj110md_sram_dump(vm_offset_t b,const char *which,unsigned bytes) {
 for(unsigned o=0;o<bytes;o+=32)
  printf("PLJ110 MODEM: SRAM %s +%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n",which,o,
   plj110md_rd(b,PLJ110MD_CHDATA+o),plj110md_rd(b,PLJ110MD_CHDATA+o+4),plj110md_rd(b,PLJ110MD_CHDATA+o+8),plj110md_rd(b,PLJ110MD_CHDATA+o+12),
   plj110md_rd(b,PLJ110MD_CHDATA+o+16),plj110md_rd(b,PLJ110MD_CHDATA+o+20),plj110md_rd(b,PLJ110MD_CHDATA+o+24),plj110md_rd(b,PLJ110MD_CHDATA+o+28));
}

static void plj110md_status(const char *when) {
 uint64_t r[4];
 plj110md_smc(PLJ110MD_POWER_CONFIG,PLJ110MD_CHECK_DONE,0,r);
 printf("PLJ110 MODEM: %s CHECK_DONE a0=%llx (0=BROM pass)\n",when,r[0]);
 plj110md_smc(PLJ110MD_POWER_CONFIG,PLJ110MD_CHECK_FLAG,0,r);
 printf("PLJ110 MODEM: %s CHECK_FLAG %llx %llx %llx %llx\n",when,r[0],r[1],r[2],r[3]);
 plj110md_smc(PLJ110MD_POWER_CONFIG,PLJ110MD_BOOT_STATUS,0,r);
 printf("PLJ110 MODEM: %s BOOT_STATUS %llx %llx %llx %llx (expect boot-status-value 544300f1 when up)\n",when,r[0],r[1],r[2],r[3]);
}

/* ccif_start: hw reset (clears busy/wch/irq, not SRAM), clear both SRAMs. */
static void plj110md_ccif_reset(void) {
 vm_offset_t rst=ml_io_map(PLJ110MD_CCIF_RST_PA,0x1000);
 if(rst){
  plj110md_wr(rst,PLJ110MD_CCIF_RST_OFF,1u<<PLJ110MD_CCIF_RST_BIT);
  plj110md_wr(rst,PLJ110MD_CCIF_RST_OFF+4,1u<<PLJ110MD_CCIF_RST_BIT);
 } else printf("PLJ110 MODEM: CCIF reset map failed\n");
 for(unsigned o=0;o<PLJ110MD_SRAM_SIZE;o+=4){plj110md_wr(plj110md_ap,PLJ110MD_CHDATA+o,0);plj110md_wr(plj110md_md,PLJ110MD_CHDATA+o,0);}
}


/* ---- MT6661 rails over PMIF SWINF2 (same channel/lock as touch + gauge) ----
 * spmi-dev-mask 0x55a8: SID3/SID5 on PMIF-P 0x1c018000, SID6 on PMIF-M 0x1c01a000.
 * mt6661-regulator.h: BUCK1 (vmodem, SID6) vosel 0x240 en 0x1487 da 0x14c5;
 * BUCK3 (vdigrf, SID6) 0x242/0x1587/0x15c5; BUCK6 (vsram, SID5) 0x245/0x1707/0x1745;
 * vosel = uV/5000. Both vmodem and vsram are regulator-always-on in the DT, so on
 * Android the regulator core keeps them enabled; XNU has no regulator driver.
 * 112.txt: MTCMOS_ENABLE returned PWR_ACK fail (0xfffffff1) 50 times. */
extern int PLJ110PMIFAcquire(void);
extern void PLJ110PMIFRelease(void);
static vm_offset_t plj110md_pmif_m,plj110md_pmif_p;
static vm_offset_t plj110md_bus(unsigned sid){return (0x55a8u>>sid)&1?plj110md_pmif_p:plj110md_pmif_m;}
static int plj110md_pmif_wait(vm_offset_t b,unsigned state){
 for(unsigned i=0;i<10000;i++){uint32_t v=plj110md_rd(b,0x8a8);if(((v>>1)&7)==state)return (v&(1u<<18))?-1:0;delay(1);}
 return -1;
}
/* 113.txt: after one failed PMIF-P write the error bit stayed set and every
 * later SID3/SID5 access failed. Clear it (VLDCLR) before a single retry. */
static void plj110md_pmif_clear(vm_offset_t b){
 if(!b||PLJ110PMIFAcquire())return;
 plj110md_wr(b,0x8a4,1);delay(10);PLJ110PMIFRelease();
}
static int plj110md_pmic_rd(unsigned sid,unsigned addr,uint8_t *val){
 vm_offset_t b=plj110md_bus(sid);int rc=-1;
 if(!b||PLJ110PMIFAcquire())return -1;
 if(!plj110md_pmif_wait(b,0)){
  plj110md_wr(b,0x880,(3u<<30)|(sid<<24)|addr);
  if(!plj110md_pmif_wait(b,6)){*val=(uint8_t)plj110md_rd(b,0x894);plj110md_wr(b,0x8a4,1);rc=plj110md_pmif_wait(b,0);}
 }
 PLJ110PMIFRelease();return rc;
}
static int plj110md_pmic_wr_once(unsigned sid,unsigned addr,uint8_t val);
static int plj110md_pmic_wr(unsigned sid,unsigned addr,uint8_t val){
 int rc=plj110md_pmic_wr_once(sid,addr,val);
 if(rc){plj110md_pmif_clear(plj110md_bus(sid));rc=plj110md_pmic_wr_once(sid,addr,val);
  printf("PLJ110 MODEM: PMIC SID%u %04x write retried after error clear rc=%d sta=%08x\n",sid,addr,rc,plj110md_rd(plj110md_bus(sid),0x8a8));}
 return rc;
}
static int plj110md_pmic_wr_once(unsigned sid,unsigned addr,uint8_t val){
 /* whitelist: vosel/en of the three MD rails and the three MD RF voter SET regs */
 int ok=(sid==6&&(addr==0x240||addr==0x1487||addr==0x242||addr==0x1808||addr==0x1788))||
        (sid==5&&(addr==0x245||addr==0x1707))||(sid==3&&addr==0x1788)||
        /* md1_set_rf_pmic_lp: BUCK3/5/6 en, LNC0_8, LN60_5, LN60_7, LNC0_9, PMRC_CON0, LNC0_S_11/12, LNC0_10 */
        (sid==6&&(addr==0x1587||addr==0x1687||addr==0x1707||addr==0x2087||addr==0x1f87||addr==0x2047||
                  addr==0x20c7||addr==0x190||addr==0x2107||addr==0x2147||addr==0x2007));
 vm_offset_t b=plj110md_bus(sid);int rc=-1;
 if(!ok||!b||PLJ110PMIFAcquire())return -1;
 if(!plj110md_pmif_wait(b,0)){
  plj110md_wr(b,0x884,val);plj110md_wr(b,0x880,(3u<<30)|(1u<<29)|(sid<<24)|addr);rc=plj110md_pmif_wait(b,0);
 }
 PLJ110PMIFRelease();return rc;
}
struct plj110md_rail{const char *name;unsigned sid,vosel,en,da;uint8_t target;int must_on;};
static const struct plj110md_rail plj110md_rails[]={
 {"vmodem(6_buck1)",6,0x240,0x1487,0x14c5,163,1},   /* 815000 uV */
 /* vsram: Android's DPSW flow never writes it (113.txt: 0x93 = 735 mV, on);
  * target 0x93 keeps it untouched. A write to SID5 0x245 failed on PMIF-P. */
 {"vsram(5_buck6)",5,0x245,0x1707,0x1745,0x93,0},
 {"vdigrf(6_buck3)",6,0x242,0x1587,0x15c5,140,0},   /* 700000 uV, DPSW sets voltage only */
};
static void plj110md_rails_dump(const char *when){
 for(unsigned i=0;i<sizeof(plj110md_rails)/sizeof(plj110md_rails[0]);i++){
  const struct plj110md_rail *r=&plj110md_rails[i];uint8_t id=0,v=0,en=0,da=0;
  int e=plj110md_pmic_rd(r->sid,8,&id)|plj110md_pmic_rd(r->sid,r->vosel,&v)|plj110md_pmic_rd(r->sid,r->en,&en)|plj110md_pmic_rd(r->sid,r->da,&da);
  printf("PLJ110 MODEM: rail %s %s SID%u hwcid=%02x vosel=%02x(%u uV) en=%02x da=%02x%s\n",when,r->name,r->sid,id,v,v*5000u,en,da,e?" (PMIF error)":"");
 }
}
/* Bring the always-on MD rails up the way the Linux regulator core would. */
static void plj110md_rails_on(void){
 for(unsigned i=0;i<sizeof(plj110md_rails)/sizeof(plj110md_rails[0]);i++){
  const struct plj110md_rail *r=&plj110md_rails[i];uint8_t v=0,en=0;
  if(plj110md_pmic_rd(r->sid,r->vosel,&v)||plj110md_pmic_rd(r->sid,r->en,&en))continue;
  if(v!=r->target){int rc=plj110md_pmic_wr(r->sid,r->vosel,r->target);printf("PLJ110 MODEM: rail %s vosel %02x -> %02x rc=%d\n",r->name,v,r->target,rc);}
  if(r->must_on&&!(en&1)){int rc=plj110md_pmic_wr(r->sid,r->en,(uint8_t)(en|1));printf("PLJ110 MODEM: rail %s enable %02x -> %02x rc=%d\n",r->name,en,en|1,rc);plj110md_sleep_ms(1);}
 }
}
/* md1_rf_voter_enable (step 5, after MTCMOS on 6993): VOTER_MD_BIT into
 * SID3 BUCK5_VOTER0_CON0_SET, SID6 BUCK6_VOTER0_CON0_SET, SID6 BUCK5_VOTER0_CON0_SET. */
static void plj110md_rf_voters(void){
 int a=plj110md_pmic_wr(3,0x1788,0x8),b=plj110md_pmic_wr(6,0x1808,0x8),c=plj110md_pmic_wr(6,0x1788,0x8);
 printf("PLJ110 MODEM: RF voters VS1=%d VS2_2=%d VS3_2=%d\n",a,b,c);
}

/* md1_set_rf_pmic_lp (md_sys1_platform.c, ap_plat 6993, first power on; Android
 * logged "[POWER ON] md1_set_rf_pmic_lp done"). 115.txt without it: MD EE
 * 49 ms after runtime data, offender DIGRF1st in digrf_platform/md99/src/digrf_mipi.c.
 * Supplies (live.dts mddriver -> mt6661-6 regulators): vdigrf BUCK3, vs3-2 BUCK5,
 * vs2-2 BUCK6, vsram-digrf LNC0_8, vrfio12 LN60_5, vrfio18 LNC0_9, va10 LN60_7,
 * vrf09 LNC0_S_11, vrf12 LNC0_S_12, vrf18 LNC0_10. DT ranges are wide, so the
 * regulator core only sets the EN bit (bit 0); voltages stay at PMIC defaults.
 * chipid sw_ver = 1 (B0, atag,chipid) -> clear LN60_7 EN instead of enabling va10. */
#define PLJ110MD_SET_RF_PMIC_LP 10
static void plj110md_ldo_on(const char *name,unsigned addr){
 uint8_t v=0;int rc=plj110md_pmic_rd(6,addr,&v);
 if(rc){printf("PLJ110 MODEM: RF %s %04x read failed\n",name,addr);return;}
 int w=0;if(!(v&1))w=plj110md_pmic_wr(6,addr,(uint8_t)(v|1));
 uint8_t a=0;plj110md_pmic_rd(6,addr,&a);
 printf("PLJ110 MODEM: RF %s en %04x %02x -> %02x%s\n",name,addr,v,a,w?" (write failed)":"");
}
static int plj110md_rf_step(unsigned step,unsigned us){
 uint64_t r[4];plj110md_smc(PLJ110MD_POWER_CONFIG,PLJ110MD_SET_RF_PMIC_LP,step,r);
 printf("PLJ110 MODEM: RF tfa step %u a0=%llx\n",step,r[0]);
 if(us)delay(us);
 return r[0]==step?0:-1;
}
static void plj110md_rf_pmic_lp(void){
 plj110md_ldo_on("vdigrf(buck3)",0x1587);
 plj110md_ldo_on("vs3_2(buck5)",0x1687);
 plj110md_ldo_on("vs2_2(buck6)",0x1707);
 if(plj110md_rf_step(1,200))return;
 plj110md_ldo_on("vsram_digrf(lnc0_8)",0x2087);
 plj110md_ldo_on("vrfio12(ln60_5)",0x1f87);
 {uint8_t v=0;if(!plj110md_pmic_rd(6,0x2047,&v)){int w=(v&1)?plj110md_pmic_wr(6,0x2047,(uint8_t)(v&~1u)):0;printf("PLJ110 MODEM: RF ln60_7(va10) B0 clear en %02x rc=%d\n",v,w);}}
 if(plj110md_rf_step(2,200))return;
 plj110md_ldo_on("vrfio18(lnc0_9)",0x20c7);
 if(plj110md_rf_step(3,500))return;
 uint8_t pm=0;
 if(plj110md_pmic_rd(6,0x190,&pm)){printf("PLJ110 MODEM: RF PMRC_CON0 read failed\n");return;}
 int w1=plj110md_pmic_wr(6,0x190,(uint8_t)(pm&0xef));
 if(plj110md_rf_step(4,0))return;
 int w2=plj110md_pmic_wr(6,0x190,(uint8_t)(pm|0x10));
 printf("PLJ110 MODEM: RF PMRC_CON0 %02x mask rc=%d restore rc=%d\n",pm,w1,w2);
 plj110md_ldo_on("vrf09(lnc0_s_11)",0x2107);
 plj110md_ldo_on("vrf12(lnc0_s_12)",0x2147);
 plj110md_ldo_on("vrf18(lnc0_10)",0x2007);
 if(plj110md_rf_step(5,200))return;
 printf("PLJ110 MODEM: RF md1_set_rf_pmic_lp done\n");
}

/* md_cd_topclkgen_on: cksys_top (ccci-topckgen) +0 clear bits 8,9 (Android read back 0). */
static void plj110md_topclk(void){
 vm_offset_t ck=ml_io_map(0x1c210000,0x1000);
 if(!ck){printf("PLJ110 MODEM: topckgen map failed\n");return;}
 uint32_t v=plj110md_rd(ck,0);
 if(v&0x300)plj110md_wr(ck,0,v&~0x300u);
 printf("PLJ110 MODEM: topckgen md1_clk_mod %08x -> %08x\n",v,plj110md_rd(ck,0));
}

/* md_cd_power_on for power-flow-config=0x10 + md_cd_let_md_go (gen > 6295). */
static int plj110md_power_on(void) {
 uint64_t r[4];
 plj110md_smc(PLJ110MD_CCIF_CLK_REQUEST,0,0,r);
 printf("PLJ110 MODEM: CCIF_CLK_REQUEST a0=%llx\n",r[0]);
 plj110md_ccif_reset();
 plj110md_ccif_dump("after-reset");
 plj110md_rails_dump("before");
 plj110md_rails_on();
 plj110md_rails_dump("after-on");
 plj110md_topclk();
 plj110md_smc(PLJ110MD_FLIGHT_MODE_SET,0,0,r);
 printf("PLJ110 MODEM: FLIGHT_MODE_SET(0) %llx %llx %llx %llx\n",r[0],r[1],r[2],r[3]);
 /* ccci_md_mtcmos_on: a0 bit for PWR_ACK fail -> retry with arg 1 up to 50 ms */
 plj110md_smc(PLJ110MD_MTCMOS_ENABLE,0,0,r);
 unsigned tries=0;
 /* md_sys1_platform.h: ON_PWR_ACK_FAIL 0xfffffff1, EMI_BUS_PROT_FAIL 0xfffffff3 */
 while(r[0]&&tries<50){
  uint32_t a=(uint32_t)r[0];
  printf("PLJ110 MODEM: MTCMOS_ENABLE a0=%llx retry %u\n",r[0],tries);
  if(a==0xfffffff3u||(a&0xfffffff1u)!=0xfffffff1u)break;  /* EMI protect / unknown: stop */
  plj110md_sleep_ms(1);
  plj110md_smc(PLJ110MD_MTCMOS_ENABLE,1,0,r);
  tries++;
 }
 printf("PLJ110 MODEM: MTCMOS_ENABLE final a0=%llx after %u retries\n",r[0],tries);
 if(r[0]){
  plj110md_rails_dump("mtcmos-fail");
  plj110md_smc(PLJ110MD_MTCMOS_FAIL_DUMP,1,0,NULL);  /* MTCMOS_ON_FAIL_DUMP */
  return -1;
 }
 /* md_cd_dpsw_setting: SMC(0) / vmodem 815 mV (already set by plj110md_rails_on) / SMC(1). */
 plj110md_smc(PLJ110MD_POWER_CONFIG,PLJ110MD_LK_SET_DPSW,0,r);
 printf("PLJ110 MODEM: DPSW(0) a0=%llx DPSW_CTRL=%llx\n",r[0],r[3]);
 plj110md_sleep_ms(1);
 plj110md_smc(PLJ110MD_POWER_CONFIG,PLJ110MD_LK_SET_DPSW,1,r);
 printf("PLJ110 MODEM: DPSW(1) a0=%llx DPSW_CTRL=%llx\n",r[0],r[3]);
 plj110md_rf_voters();
 /* step 6: md1_set_rf_pmic_lp when !md_first_power_on, i.e. on the first power on */
 plj110md_rf_pmic_lp();
 plj110md_smc(PLJ110MD_POWER_CONFIG,PLJ110MD_KERNEL_BOOT_UP,0,r);
 printf("PLJ110 MODEM: KERNEL_BOOT_UP ret=%llu boot_status_0=%llu boot_status_1=%llu boot_slave=%llu (Android: 0 0 0 1)\n",
  r[0],r[1],r[2],r[3]);
 return 0;
}

/* Poll for D2H_SRAM (channel 15) = HS1; IRQ wiring comes with stage 2. */
static int plj110md_wait_hs1(void) {
 uint64_t t0=mach_absolute_time();
 uint32_t seen=0;
 for(unsigned ms=0;ms<15000;ms+=5){
  uint32_t ch=plj110md_rd(plj110md_ap,PLJ110MD_RCHNUM);
  if(ch&~seen){
   uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time()-t0,&ns);
   printf("PLJ110 MODEM: RCHNUM %08x at %llu ms\n",ch,ns/1000000);
   seen|=ch;
  }
  if(ch&(1u<<PLJ110MD_D2H_SRAM)){
   plj110md_wr(plj110md_ap,PLJ110MD_ACK,1u<<PLJ110MD_D2H_SRAM);
   uint32_t d0=plj110md_rd(plj110md_ap,PLJ110MD_CHDATA),d1=plj110md_rd(plj110md_ap,PLJ110MD_CHDATA+4),
            chw=plj110md_rd(plj110md_ap,PLJ110MD_CHDATA+8),rsv=plj110md_rd(plj110md_ap,PLJ110MD_CHDATA+12),
            head=plj110md_rd(plj110md_ap,PLJ110MD_CHDATA+16);
   printf("PLJ110 MODEM: HS1 header data0=%08x data1=%08x ch/seq=%08x reserved=%08x head=%08x %s\n",
    d0,d1,chw,rsv,head,head==PLJ110MD_FEATURE_QUERY?"(MD feature query OK)":"(unexpected pattern)");
   plj110md_sram_dump(plj110md_ap,"AP",PLJ110MD_SRAM_SIZE);
   plj110md_status("after-HS1");
   return 0;
  }
  plj110md_sleep_ms(5);
 }
 printf("PLJ110 MODEM: no HS1 within 15 s\n");
 plj110md_ccif_dump("hs1-timeout");
 plj110md_sram_dump(plj110md_ap,"AP",0x60);
 plj110md_sram_dump(plj110md_md,"MD",0x60);
 plj110md_status("hs1-timeout");
 return -1;
}

/* ======================= stage 2: runtime data -> HS2 =======================
 * plj110_modem=3. Mirrors what the Android eccci driver does between ccif_start and
 * READY (OPPO kernel_device_modules-6.12):
 *   ccci_util_md_mem.c  LK "nc_smem_layout"/"c_smem_layout" tag -> region table
 *                       (hash = last entry per id; md view = md_offset+0x40000000)
 *   ap_md_mem.c         init_smem_regions (static table order, md_phy carried
 *                       over for ids the LK table lacks), post_cfg_for_ccb,
 *                       first-boot clear of every region without SMF_NCLR_FIRST
 *   ccci_hif_ccif.c     16 normal + 16 exception ringbufs in CCISM_MCU(_EXP),
 *                       gen>=6298 sizes; ccif_sram_layout (dl hdr, MD query,
 *                       up hdr, AP query) at APCCIF_CHDATA; send = BUSY+TCHNUM
 *   ccci_fsm.c          ccci_md_prepare_runtime_data / config_ap_side_feature
 *   modem_sys1.c        md_cd_send_runtime_data_v2 (v2_1 when MULTI_MD_MPU)
 *   ccci_ringbuf.c      packet = AABBAABB,len | ccci_header+payload | CCDDEEFF x2
 * Values Android computed from sources XNU does not have are copied from the
 * Android ccci_dump of this phone (.local/plj110/modem/ccci_dump.txt) and marked.
 * HS2 = CCCI_CONTROL_RX packet with data[1]=MD_INIT_START_BOOT(0) and
 * reserved != MD_INIT_CHK_ID (ccci_fsm_recv_control_packet). */

#define PLJ110MD_NC_PA 0xec000000ull       /* ap_md_nc_smem, smem_layout tag */
#define PLJ110MD_NC_SIZE 0x140000u
#define PLJ110MD_SMEM_MAX 47               /* SMEM_USER_MAX */
#define PLJ110MD_CHK_ID 0x5555ffffu        /* MD_INIT_CHK_ID */
#define PLJ110MD_AP_QUERY 0x43434349u      /* AP_FEATURE_QUERY_PATTERN */

static vm_offset_t plj110md_nc;            /* write-combine map of the whole nc smem */
struct plj110md_reg{int exists,in_lk;uint32_t md,size,ap_off,flags;};
static struct plj110md_reg plj110md_regs[PLJ110MD_SMEM_MAX];
static uint32_t plj110md_nc_total,plj110md_c_total,plj110md_c_md,plj110md_nc_md,plj110md_img_size;
static uint64_t plj110md_bank0;   /* LK md_bank0_base: moves every boot (113 1e0430000, 114 1e0a60000) */

static uint32_t plj110md_m32(uint32_t off){return *(volatile uint32_t *)(plj110md_nc+off);}
static void plj110md_w32(uint32_t off,uint32_t v){*(volatile uint32_t *)(plj110md_nc+off)=v;}
static void plj110md_zero(uint32_t off,uint32_t size){for(uint32_t o=0;o+4<=size;o+=4)plj110md_w32(off+o,0);}

static int plj110md_tag_find(const char *want,uint32_t *doff,uint32_t *dsz){
 if(!plj110md_tag)return -1;
 unsigned off=0;
 for(unsigned i=0;i<0x1c&&off<0x3f00;i++){
  unsigned k=0;
  for(;k<64;k++){char c=*(volatile char *)(plj110md_tag+off+k);if(c!=want[k])break;if(!c){k=64;break;}}
  uint32_t next=plj110md_rd(plj110md_tag,off+72);
  if(k==64){*doff=plj110md_rd(plj110md_tag,off+64);*dsz=plj110md_rd(plj110md_tag,off+68);return 0;}
  if(next<=off||next>=0x4000)break;
  off=next;
 }
 return -1;
}

/* rt_smem_region_lk_fmt: u64 ap_phy, u64 ap_vir, {int id, ap_offset, size, align, flags, md_offset} */
struct plj110md_cr{uint64_t pa;uint32_t sz;int id;};
static struct plj110md_cr plj110md_crs[8];
static unsigned plj110md_ncr;
static volatile uint32_t *plj110md_cmap[8];
static int plj110md_lk_table(const char *name,const char *numname,int cached,uint32_t *total,uint32_t *md0){
 uint32_t doff,dsz,noff,nsz;
 if(plj110md_tag_find(name,&doff,&dsz)||plj110md_tag_find(numname,&noff,&nsz)){printf("PLJ110 MODEM: S2 tag %s missing\n",name);return -1;}
 uint32_t n=plj110md_rd(plj110md_tag,noff);
 if(n*40>dsz){printf("PLJ110 MODEM: S2 %s n=%u size %u mismatch\n",name,n,dsz);return -1;}
 *total=0;
 for(uint32_t i=0;i<n;i++){
  uint32_t e=doff+i*40;
  uint64_t ap=plj110md_rd(plj110md_tag,e)|((uint64_t)plj110md_rd(plj110md_tag,e+4)<<32);
  int id=(int)plj110md_rd(plj110md_tag,e+16);
  uint32_t apo=plj110md_rd(plj110md_tag,e+20),sz=plj110md_rd(plj110md_tag,e+24),fl=plj110md_rd(plj110md_tag,e+32),mdo=plj110md_rd(plj110md_tag,e+36);
  if(cached&&plj110md_ncr<8)plj110md_crs[plj110md_ncr++]=(struct plj110md_cr){ap,sz,id};
  if(i==0)*md0=mdo+0x40000000u;
  *total+=sz;
  if(id>=0&&id<PLJ110MD_SMEM_MAX){
   struct plj110md_reg *r=&plj110md_regs[id];
   r->in_lk=1;r->md=mdo+0x40000000u;r->size=sz;r->flags=fl;r->ap_off=cached?0xffffffffu:apo;
   if(!cached&&ap!=PLJ110MD_NC_PA+apo)printf("PLJ110 MODEM: S2 nc id %d ap %llx != base+%x\n",id,ap,apo);
  }
  printf("PLJ110 MODEM: S2 %s[%2u] id=%2d ap=%llx md=%08x size=%06x flags=%x\n",cached?"c ":"nc",i,id,ap,mdo+0x40000000u,sz,fl);
 }
 return 0;
}

/* ap_md_mem.c md1_noncacheable_tbl / md1_cacheable_tbl order (BIGDATA ids are
 * #ifdef MTK_TC10_FEATURE_BIG_DATA, off on this build). */
static const uint8_t plj110md_nc_order[]={10,27,31,34,12,13,37,18,14,15,33,0,16,4,7,8,9,19,20,40,41,11,23,29,30,42};
static const uint8_t plj110md_c_order[]={22,32,1,2,3,5,6,46,28,24};
static const uint8_t plj110md_nclr_first[]={34,19,20,41,23,29,42,22,24};   /* SMF_NCLR_FIRST */

static void plj110md_regions_emulate(const uint8_t *ord,unsigned n){
 uint32_t md=0;  /* init_smem_regions: md_phy keeps the last found value */
 for(unsigned i=0;i<n;i++){
  struct plj110md_reg *r=&plj110md_regs[ord[i]];
  r->exists=1;
  if(r->in_lk)md=r->md;else{r->md=md;r->size=0;}
 }
}


/* ---- USIP voice EMI owner (L5) ----
 * Lifetime for the id 24 speech EMI region, mirroring Android's
 * mtk-usip owner (usip_get_addr / usip_mmap): the descriptor comes
 * from this boot's LK tables (plj110md_crs AP pa + plj110md_regs MD view),
 * the first pin maps the region write-combine like the other
 * cacheable SMEM regions, and the last release unmaps it. The region
 * is never cleared (SMF_NCLR_FIRST) and never read or written by this
 * owner; the pin only qualifies the address for a future consumer.
 * Everything here is inert unless plj110_voice_usip=1 (default off):
 * with the gate off the owner is not even bound. */
static struct plj110_voice_usip plj110md_vusip;
static volatile uint32_t *plj110md_vusip_map;

static int plj110md_voice_usip_bind(void){
 for(unsigned i=0;i<plj110md_ncr;i++){
  struct plj110md_cr *c=&plj110md_crs[i];
  if(c->id!=(int)PLJ110_VOICE_SMEM_ID)continue;
  int rc=plj110_voice_usip_bind(&plj110md_vusip,c->pa,c->sz,plj110md_regs[PLJ110_VOICE_SMEM_ID].md);
  if(rc)printf("PLJ110 VOICE: usip bind rejected rc=%d pa=%llx size=%x\n",rc,c->pa,c->sz);
  return rc;
 }
 printf("PLJ110 VOICE: usip id%u absent from cacheable LK table; owner unbound\n",
        PLJ110_VOICE_SMEM_ID);
 return -1;
}

/* Take a pin on the EMI region; maps on the first pin. Returns the VA
 * while pinned, or 0 when the gate is off / the owner is unbound /
 * the map failed. No region content is accessed. */
static volatile uint32_t *plj110md_voice_usip_acquire(void){
 /* plj110_call_probe pins per call (observation only); plj110_voice_usip keeps
  * the boot-lifetime pin. Either gate admits the map. */
 if(plj110_arg("plj110_voice_usip",0)!=1&&plj110_arg("plj110_call_probe",0)<1)return 0;
 int rc=plj110_voice_usip_acquire(&plj110md_vusip);
 if(rc==0)return plj110md_vusip_map;
 if(rc<0)return 0;
 uint32_t sz=(plj110md_vusip.size+0xfff)&~0xfffu;
 volatile uint32_t *m=(volatile uint32_t *)ml_io_map_wcomb((vm_offset_t)plj110md_vusip.pa,sz);
 if(!m){plj110_voice_usip_map_done(&plj110md_vusip,0);
  printf("PLJ110 VOICE: usip map failed pa=%llx size=%x\n",plj110md_vusip.pa,sz);return 0;}
 plj110md_vusip_map=m;
 plj110_voice_usip_map_done(&plj110md_vusip,1);
 printf("PLJ110 VOICE: usip emi pinned pa=%llx size=%x md=%08x (map only, no access)\n",
        plj110md_vusip.pa,plj110md_vusip.size,plj110md_vusip.md_view);
 return m;
}

static void plj110md_voice_usip_release(void){
 if(plj110_voice_usip_release(&plj110md_vusip)!=1)return;
 ml_io_unmap((vm_offset_t)plj110md_vusip_map,(plj110md_vusip.size+0xfff)&~0xfffu);
 plj110md_vusip_map=0;
 plj110_voice_usip_unmap_done(&plj110md_vusip);
 printf("PLJ110 VOICE: usip emi unpinned and unmapped pa=%llx\n",plj110md_vusip.pa);
}

/* ---- call-audio probe (plj110_call_probe=1|2, default off) ----
 * Observation only (plj110_call_probe.h): CCCI per-channel RX counters
 * (CCCI_PCM_RX counts only, never packet heads), USIP EMI
 * statistics through the L5 owner's pin (plj110_call_probe binds it; level 1
 * reads only AP_USIP_PARAMETER, the part Android's HAL itself accesses;
 * level 2 adds ADSP_PHONECALL/SMARTPA), and the media AFE software state.
 * Never transmits, writes EMI, or touches AFE/ADSP registers. */
#include "plj110_call_probe.h"
#include "plj110_speaker_afe.h"
static uint32_t plj110md_ch_rx[PLJ110CP_CH];          /* modem thread only writes */
/* SPC/CCCI speech channel (Android ccci_aud: TX ch5/q0, RX ch4/q0,
 * eccci port_cfg.c md_ccci_ports). RX counted/logged by the modem
 * thread in plj110md_spc_rx; SpeechOn TX is requested from the QMI
 * thread via pending and sent by the modem thread (q0 is shared with
 * sysmsg and plj110md_tx has no lock). */
static uint32_t plj110md_spc_rx_pkts;
static uint32_t plj110md_spc_pending;   /* 0 none, PLJ110MD_SPC_ON / PLJ110MD_SPC_OFF */
#define PLJ110MD_SPC_ON 1u
#define PLJ110MD_SPC_OFF 2u
static unsigned plj110md_spc_pend_sim,plj110md_spc_pend_id;
static struct plj110_call_probe plj110md_cp;
static LCK_GRP_DECLARE(plj110md_cp_grp,"plj110_call_probe");
static LCK_MTX_DECLARE(plj110md_cp_lock,&plj110md_cp_grp);
static volatile uint32_t *plj110md_cp_emi;

static void plj110md_cp_snapshot(const char *tag,int level){
 uint32_t now[PLJ110CP_CH],d[16][2];
 for(unsigned c=0;c<PLJ110CP_CH;c++)now[c]=__atomic_load_n(&plj110md_ch_rx[c],__ATOMIC_RELAXED);
 unsigned n=plj110cp_channel_deltas(&plj110md_cp,now,d,16);
 char line[192];unsigned lp=0;line[0]=0;
 for(unsigned i=0;i<n&&lp+24<sizeof(line);i++)
  lp+=(unsigned)snprintf(line+lp,sizeof(line)-lp," ch%u+%u",d[i][0],d[i][1]);
 struct plj110_speaker_afe_status s;bzero(&s,sizeof(s));
 int se=plj110_speaker_afe_status(&s);
 printf("PLJ110 CALLPROBE: %s call#%u sim%u id%u state%u | ccci_aud rx total %u | rx deltas:%s | afe %s prepared=%u running=%u memif=%u\n",
  tag,plj110md_cp.calls,plj110md_cp.sim+1,plj110md_cp.id,plj110md_cp.state,now[PLJ110CP_CCCI_PCM_RX],
  n?line:" none",se?"n/a":"sw",s.prepared,s.running,s.memif);
 if(!plj110md_cp_emi){
  if(!strcmp(tag,"start"))printf("PLJ110 CALLPROBE: usip emi not pinned (owner unbound or map failed); EMI not observed\n");
  return;
 }
 static const char *const name[3]={"param","phonecall","smartpa"};
 for(unsigned k=0;k<(level>=2?3u:1u);k++){
  uint32_t off=0,size=0;
  if(plj110_voice_usip_subrange((enum plj110_voice_usip_sub)k,&off,&size))continue;
  struct plj110cp_region r;
  plj110cp_region_stat(plj110md_cp_emi+off/4,size/4,&r);
  const char *delta="baseline";
  if(plj110md_cp.emi_valid&(1u<<k))
   delta=(r.signature!=plj110md_cp.emi[k].signature||r.nonzero!=plj110md_cp.emi[k].nonzero)?"CHANGED":"same";
  else plj110md_cp.emi_start[k]=r;
  printf("PLJ110 CALLPROBE: emi %s +%x/%x nonzero=%u sig=%08x first=%x %s%s\n",name[k],off,size,
   r.nonzero,r.signature,r.first_nonzero,delta,
   (!strcmp(tag,"end")&&(plj110md_cp.emi_start[k].signature!=r.signature))?" (differs from call start)":"");
  plj110md_cp.emi[k]=r;plj110md_cp.emi_valid|=1u<<k;
 }
}

/* CallList46 publication hook (PLJ110Calls.inc). sim is 0-based. */
void plj110_md_call_probe(unsigned sim,unsigned id,unsigned ios_state){
 int level=plj110_arg("plj110_call_probe",0);
 if(level<1)return;
 lck_mtx_lock(&plj110md_cp_lock);
 for(int pass=0;pass<2;pass++){
  enum plj110cp_action a=plj110cp_observe(&plj110md_cp,sim,id,ios_state);
  if(a==PLJ110CP_START){plj110md_cp_emi=plj110md_voice_usip_acquire();plj110md_cp_snapshot("start",level);}
  else if(a==PLJ110CP_SNAP)plj110md_cp_snapshot("state",level);
  else if(a==PLJ110CP_END){
   plj110md_cp_snapshot("end",level);
   if(plj110md_cp_emi){plj110md_voice_usip_release();plj110md_cp_emi=0;}
   continue;   /* a different call may start on the same observation */
  }
  break;
 }
 lck_mtx_unlock(&plj110md_cp_lock);
}

/* Called by the serial QMI owner outside MD and QMUX locks. Do not
 * sample abandoned memory, fabricate an END event, or drop a boot pin. */
void plj110_md_call_probe_cancel(void){
 lck_mtx_lock(&plj110md_cp_lock);
 if(plj110md_cp_emi){plj110md_voice_usip_release();plj110md_cp_emi=0;}
 unsigned calls=plj110md_cp.calls;
 bzero(&plj110md_cp,sizeof(plj110md_cp));plj110md_cp.calls=calls;
 lck_mtx_unlock(&plj110md_cp_lock);
}

static int plj110md_smem_init(void){
 for(unsigned i=0;i<PLJ110MD_SMEM_MAX;i++)plj110md_regs[i]=(struct plj110md_reg){0};
 if(plj110md_lk_table("nc_smem_layout","nc_smem_layout_num",0,&plj110md_nc_total,&plj110md_nc_md))return -1;
 if(plj110md_lk_table("c_smem_layout","c_smem_layout_num",1,&plj110md_c_total,&plj110md_c_md))return -1;
 {uint32_t o,z;
  if(!plj110md_tag_find("md_bank0_base",&o,&z)&&z>=8)plj110md_bank0=plj110md_rd(plj110md_tag,o)|((uint64_t)plj110md_rd(plj110md_tag,o+4)<<32);
  if(!plj110md_tag_find("md1img",&o,&z)&&z>=4)plj110md_img_size=plj110md_rd(plj110md_tag,o);
  printf("PLJ110 MODEM: S2 md bank0 %llx img_size %x\n",plj110md_bank0,plj110md_img_size);}
 plj110md_regions_emulate(plj110md_nc_order,sizeof(plj110md_nc_order));
 plj110md_regions_emulate(plj110md_c_order,sizeof(plj110md_c_order));
 /* post_cfg_for_ccb with md1_ccb_gear_ver=1 (live.dts) -> 1 MiB control part */
 struct plj110md_reg *ccb=&plj110md_regs[1];
 uint32_t ccb_size=ccb->size,ctrl=0x100000,raw=ccb_size>ctrl?ccb_size-ctrl:0;
 if(!raw)ctrl=0;
 for(unsigned id=5;id<=6;id++){plj110md_regs[id].size=raw;plj110md_regs[id].md=ccb->md+(raw?ctrl:0);}
 printf("PLJ110 MODEM: S2 nc total %x md %08x | c total %x md %08x | CCB %08x+%x raw %08x+%x\n",
  plj110md_nc_total,plj110md_nc_md,plj110md_c_total,plj110md_c_md,ccb->md,ccb_size,plj110md_regs[5].md,raw);
 plj110md_nc=ml_io_map_wcomb(PLJ110MD_NC_PA,PLJ110MD_NC_SIZE);
 if(!plj110md_nc){printf("PLJ110 MODEM: S2 nc smem map failed\n");return -1;}
 /* first boot: clear every nc region without SMF_NCLR_FIRST (cacheable regions
  * are left alone; Android clears them through its own wc mapping) */
 uint32_t cleared=0;
 for(unsigned i=0;i<sizeof(plj110md_nc_order);i++){
  unsigned id=plj110md_nc_order[i];int keep=0;
  for(unsigned k=0;k<sizeof(plj110md_nclr_first);k++)if(plj110md_nclr_first[k]==id)keep=1;
  struct plj110md_reg *r=&plj110md_regs[id];
  if(keep||!r->in_lk||!r->size||r->ap_off+r->size>PLJ110MD_NC_SIZE)continue;
  plj110md_zero(r->ap_off,r->size);cleared+=r->size;
 }
 printf("PLJ110 MODEM: S2 cleared %x bytes of nc smem\n",cleared);
 /* libccci_util ccci_ccb_init_users() (run by ccci_mdinit BEFORE the MD boots, disassembled from the Android
  * vendor lib): for every ccb_configs_table_1M entry it fills a 64-byte buffer_header in the CCB control region:
  * dl half  [+0x14]=page size [+0x18]=buffer size [+0x1c]=0x1100ffee, ul half the same at +0x34/+0x38/+0x3c;
  * everything else zero. The MD's ccci_shm_srv reads these (a zero header -> ccci_shm_bm.c:633 / dhl_channel_ccb.c:200). */
 {
  static const uint32_t cfg[20][4]={   /* dl_page, ul_page, dl_buf, ul_buf (port_smem.c ccb_configs_table_1M) */
   {1024,1024,1024*16,1024*16},{20*1024,128,1024*20*6,128},{512,1024,512*296,1024*32},{512,128,512*8,128},
   {128,128,128,128},{128,128,128,128},{128,128,128,128},{128,128,128,128},{128,128,128,128},{128,128,128,128},
   {128,128,128,128},{128,128,128,128},{128,128,128,128},{128,128,128,128},{128,128,128,128},{128,128,128,128},
   {128,128,128,128},{128,128,128,128*3},{512,1024,512*32,1024*16},{65*1024,65*1024,65*1024*4,65*1024*4}};
  struct plj110md_reg *cc=&plj110md_regs[4];
  if(cc->in_lk&&cc->ap_off+20*64<=PLJ110MD_NC_SIZE&&cc->size>=20*64){
   for(unsigned e=0;e<20;e++){
    uint32_t o=cc->ap_off+e*64;
    for(unsigned w=0;w<16;w++)plj110md_w32(o+w*4,0);
    plj110md_w32(o+0x14,cfg[e][0]);plj110md_w32(o+0x18,cfg[e][2]);plj110md_w32(o+0x1c,0x1100ffeeu);
    plj110md_w32(o+0x34,cfg[e][1]);plj110md_w32(o+0x38,cfg[e][3]);plj110md_w32(o+0x3c,0x1100ffeeu);
   }
   printf("PLJ110 MODEM: S2 CCB control headers initialised (20 entries at nc+%x)\n",cc->ap_off);
  }else printf("PLJ110 MODEM: S2 CCB control region missing/too small (%x)\n",cc->size);
 }
 /* clear_smem_region(first_boot) also wipes the cacheable regions (CCB etc.) except
  * the NCLR_FIRST ones (CONSYS id22, USIP id24): Android left stale CCB/DHL state there */
 uint32_t cc=0;
 for(unsigned i=0;i<plj110md_ncr;i++){
  struct plj110md_cr *c=&plj110md_crs[i];
  if(c->id==22||c->id==24||!c->sz||(c->pa&0xfff))continue;
  /* ml_io_map VA is a permanent 8 MiB io_submap (123.txt panic: an 11.5 MiB map failed in kmem_alloc):
  * only wipe the first 1 MiB of each region, which is the CCB control part */
  uint32_t sz=c->sz>0x100000?0x100000:c->sz;
  volatile uint64_t *m=(volatile uint64_t *)ml_io_map_wcomb((vm_offset_t)c->pa,(sz+0xfff)&~0xfffu);
  if(!m){printf("PLJ110 MODEM: S2 c smem %llx map failed\n",c->pa);continue;}
  plj110md_cmap[i]=(volatile uint32_t *)m;
  for(uint32_t o=0;o<sz/8;o++)m[o]=0;
  __asm__ volatile("dsb sy":::"memory");
  cc+=sz;
 }
 printf("PLJ110 MODEM: S2 cleared %x bytes of cacheable smem\n",cc);
 if(plj110_arg("plj110_voice_diag",0)==1){
  /* Observation only (plj110_voice_diag=1, default off): report the USIP
   * voice-EMI descriptor this boot's LK tables produced. No mapping,
   * clearing or granting is added or changed by this block. */
  struct plj110md_reg *vr=&plj110md_regs[PLJ110_VOICE_SMEM_ID];
  struct plj110_voice_smem_desc vd;struct plj110_voice_smem_report vrp;
  vd.md_view=vr->md;vd.size=vr->size;vd.flags=vr->flags;vd.ap_off=vr->ap_off;
  vd.in_lk=vr->in_lk;vd.exists=vr->exists;vd.nclr_first=0;
  for(unsigned k=0;k<sizeof(plj110md_nclr_first);k++)
   if(plj110md_nclr_first[k]==PLJ110_VOICE_SMEM_ID)vd.nclr_first=1;
  plj110_voice_smem_evaluate(&vd,&vrp);
  printf("PLJ110 VOICE: smem id%u present=%d android_match=%d md=%08x size=%x flags=%x ap_off=%x in_lk=%d exists=%d nclr_first=%d; observation only\n",
   PLJ110_VOICE_SMEM_ID,vrp.present,vrp.android_match,vrp.md_view,vrp.size,
   vrp.flags,vd.ap_off,vd.in_lk,vd.exists,vd.nclr_first);
 }
 if(plj110_arg("plj110_voice_usip",0)==1){
  /* L5 owner bring-up (plj110_voice_usip=1, default off): bind this boot's
   * LK descriptor and take the boot-lifetime pin, mirroring Android's
   * probe-time usip_get_addr(). The AD50 frames are only constructed
   * and logged here -- there is no voice IPI transport owner in this
   * tree, so nothing is submitted to the DSP. */
  if(plj110md_voice_usip_bind()==0&&plj110md_voice_usip_acquire()){
   uint8_t frame[PLJ110_VOICE_USIP_AD50_FRAME];
   if(plj110_voice_usip_ad50_build(&plj110md_vusip,PLJ110_VOICE_USIP_SCENE_MAIN,frame)==0)
    printf("PLJ110 VOICE: usip AD50 scene0 constructed (not submitted) addr=%llx len=%x\n",
           plj110md_vusip.pa+PLJ110_VOICE_USIP_CALL_OFF,
           (unsigned)(PLJ110_VOICE_USIP_CALL_SIZE+PLJ110_VOICE_USIP_SMARTPA_SIZE));
   if(plj110_voice_usip_ad50_build(&plj110md_vusip,PLJ110_VOICE_USIP_SCENE_SUB,frame)==0)
    printf("PLJ110 VOICE: usip AD50 scene19 constructed (not submitted; Android DT config=3 sets CORE_SEPARATE)\n");
  }
 }
 else{
  /* Default: record the LK descriptor only (no map, no pin, no AD50
   * construction) so the per-call voice report can state the owner
   * state truthfully. Mapping/pinning stays behind the gates above. */
  (void)plj110md_voice_usip_bind();
 }
 return 0;
}

/* Voice data-plane owner state at each published call transition.
 * SpeechOn (MD 0x2f20/type25) rides CCCI ch5/q0 (ccci_aud) with the
 * host-tested sph_info body in Android's pinned wire form (r2202); it is
 * sent once per connected call and SpeechOff (2f21) at its end, default
 * on (plj110_speech_on=0 disables); the ch4 af20/af21 replies are the
 * acceptance test. AD50 frames are
 * constructed only while the USIP owner is qualified (bound+mapped+
 * pinned, e.g. under plj110_call_probe) and are never submitted: there
 * is no voice IPI transport owner. Hostless_Speech has no AFE owner and
 * the Baseband Voice registry has no qualified PCM provider, so the
 * HAL device cannot be presented. The report makes each layer's state
 * visible in one PLJ110 CALL line per transition instead of merging
 * them into a single no-sound attribution. */
static struct plj110_voice_bbdev_registry plj110md_bbdev;
void plj110_md_call_voice_report(unsigned sim,unsigned id,unsigned ios_state,unsigned direction){
 static struct {bool valid;unsigned sim,id,state,direction;} last;
 static struct {bool sent;unsigned sim,id;} speech;
 if(last.valid&&last.sim==sim&&last.id==id&&last.state==ios_state&&last.direction==direction)return;
 last.valid=true;last.sim=sim;last.id=id;last.state=ios_state;last.direction=direction;
 bool speech_gate=plj110_arg("plj110_speech_on",1)!=0;
 if(ios_state==9){
  if(speech.sent&&speech_gate)__atomic_store_n(&plj110md_spc_pending,PLJ110MD_SPC_OFF,__ATOMIC_RELEASE);
  else __atomic_store_n(&plj110md_spc_pending,0,__ATOMIC_RELAXED);
  speech.sent=false;}
 else if(ios_state==3&&speech_gate&&
         !(speech.sent&&speech.sim==sim&&speech.id==id)){
  speech.sent=true;speech.sim=sim;speech.id=id;
  plj110md_spc_pend_sim=sim;plj110md_spc_pend_id=id;
  __atomic_store_n(&plj110md_spc_pending,PLJ110MD_SPC_ON,__ATOMIC_RELEASE);
 }
 uint8_t body[PLJ110_VOICE_SPH_SIZE];
 plj110_voice_sph_build(&PLJ110_VOICE_SPH_PLJ110_MO,body);
 uint32_t sum=0;for(unsigned i=0;i<sizeof(body);i++)sum=sum*33u+body[i];
 const char *ad50="owner-unbound";
 if(plj110md_vusip.bound){
  uint8_t frame[PLJ110_VOICE_USIP_AD50_FRAME];
  ad50=plj110_voice_usip_ad50_build(&plj110md_vusip,PLJ110_VOICE_USIP_SCENE_MAIN,frame)==0?
   "constructed-not-submitted(no voice IPI transport)":
   "bound-not-qualified(no pin; plj110_call_probe=1 pins per call)";
 }
 printf("PLJ110 CALL: voice data-plane sim%u id%u state%u dir%u | speech_on=%s sph_sum=%08x spc_rx=%u | ad50=%s | hostless=no-owner | bbdev=%s\n",
  sim+1,id,ios_state,direction,
  !speech_gate?"not-sent(plj110_speech_on=0)":ios_state==3?"SpeechOn-queued(2f20)":ios_state==9?"SpeechOff-queued(2f21)":"idle",
  sum,__atomic_load_n(&plj110md_spc_rx_pkts,__ATOMIC_RELAXED),ad50,
  plj110_voice_bbdev_ingress_open(&plj110md_bbdev)?"provider-registered":"no-provider(no PCM supplier)");
}

/* ---- ringbufs ---- */
#define PLJ110MD_QN 16
static const uint16_t plj110md_rxq_k[PLJ110MD_QN]={80,80,40,80,20,20,48,0,8,16};   /* rx_queue_buffer_size_up_98 (KiB) */
static const uint16_t plj110md_txq_k[PLJ110MD_QN]={128,40,8,40,20,20,48,0,8,16};
static const uint16_t plj110md_rxe_k[PLJ110MD_QN]={12,32,8,0,0,0,8};               /* rx/tx_exp_buffer_size_up_95 */
struct plj110md_q{uint32_t ctl,rx,tx;};   /* ctl = nc offset of struct ccci_ringbuf */
static struct plj110md_q plj110md_q[PLJ110MD_QN],plj110md_qe[PLJ110MD_QN];
#define PLJ110MD_RB_CTL 40u               /* CCCI_RINGBUF_CTL_LEN = 8 + 24 + 8 */

static uint32_t plj110md_ring_create(uint32_t off,uint32_t rx,uint32_t tx,struct plj110md_q *q){
 uint32_t len=PLJ110MD_RB_CTL+rx+tx;
 plj110md_zero(off,len);
 plj110md_w32(off,0xee0000eeu);plj110md_w32(off+4,0xee0000eeu);
 plj110md_w32(off+len-4,0xff0000ffu);plj110md_w32(off+len-8,0xff0000ffu);
 q->ctl=off+8;q->rx=rx;q->tx=tx;
 plj110md_w32(q->ctl+0,0);plj110md_w32(q->ctl+4,0);plj110md_w32(q->ctl+8,rx);
 plj110md_w32(q->ctl+12,0);plj110md_w32(q->ctl+16,0);plj110md_w32(q->ctl+20,tx);
 return len;
}
static int plj110md_rings_init(void){
 struct plj110md_reg *n=&plj110md_regs[19],*e=&plj110md_regs[20];
 if(!n->in_lk||!e->in_lk||n->ap_off+n->size>PLJ110MD_NC_SIZE||e->ap_off+e->size>PLJ110MD_NC_SIZE){printf("PLJ110 MODEM: S2 CCISM regions missing\n");return -1;}
 plj110md_zero(n->ap_off,n->size);plj110md_zero(e->ap_off,e->size);
 uint32_t off=0;
 for(unsigned i=0;i<PLJ110MD_QN;i++){
  uint32_t len=PLJ110MD_RB_CTL+plj110md_rxq_k[i]*1024u+plj110md_txq_k[i]*1024u;
  if(off+len>n->size){printf("PLJ110 MODEM: S2 CCISM_MCU too small (%x)\n",n->size);return -1;}
  off+=plj110md_ring_create(n->ap_off+off,plj110md_rxq_k[i]*1024u,plj110md_txq_k[i]*1024u,&plj110md_q[i]);
 }
 n->size=off;   /* md_ccif_normal_ring_buf_init: ccism->size = total_smem_size */
 uint32_t eo=0;
 for(unsigned i=0;i<PLJ110MD_QN;i++)
  eo+=plj110md_ring_create(e->ap_off+eo,plj110md_rxe_k[i]*1024u,plj110md_rxe_k[i]*1024u,&plj110md_qe[i]);
 printf("PLJ110 MODEM: S2 rings normal %x/%x (q0 rx %x tx %x) exp %x/%x\n",off,0xb4400u,plj110md_q[0].rx,plj110md_q[0].tx,eo,e->size);
 return 0;
}

static void plj110md_ring_copy(uint32_t buf,uint32_t len,uint32_t pos,uint8_t *dst,uint32_t n){
 for(uint32_t i=0;i<n;i++){dst[i]=*(volatile uint8_t *)(plj110md_nc+buf+pos);if(++pos>=len)pos=0;}
}
/* ccci_ringbuf_readable + read + move_rpointer on the RX half. Returns payload
 * length (header included), 0 if empty, <0 on a corrupt ring. */
static int plj110md_ring_read(struct plj110md_q *q,uint8_t *out,uint32_t cap,uint32_t *plen){
 uint32_t rd=plj110md_m32(q->ctl),wr=plj110md_m32(q->ctl+4),len=q->rx,buf=q->ctl+24;
 if(!len)return 0;
 if(rd>=len||wr>=len)return -1;
 uint32_t size=wr>=rd?wr-rd:wr+len-rd;
 if(size<16+16)return 0;
 uint32_t h[2],f[2];
 plj110md_ring_copy(buf,len,rd,(uint8_t *)h,8);
 if(h[0]!=0xaabbaabbu)return -2;
 uint32_t pkg=h[1],ccif=(8+pkg+8+7)&~7u;
 if(ccif>size)return 0;
 uint32_t fp=rd+ccif-8;if(fp>=len)fp-=len;
 plj110md_ring_copy(buf,len,fp,(uint8_t *)f,8);
 if(f[0]!=0xccddeeffu||f[1]!=0xccddeeffu)return -3;
 uint32_t dp=rd+8;if(dp>=len)dp-=len;
 plj110md_ring_copy(buf,len,dp,out,pkg<cap?pkg:cap);
 uint32_t nr=rd+ccif;if(nr>=len)nr-=len;
 __asm__ volatile("dmb sy":::"memory");
 plj110md_w32(q->ctl,nr);
 *plen=pkg;
 return 1;
}

/* ---- runtime data ---- */
enum{PLJ110F_NOT_EXIST=0,PLJ110F_NOT=1,PLJ110F_MUST=2,PLJ110F_OPT=3,PLJ110F_BACK=4};
/* config_ap_side_feature for this build: FEATURE_SCP_CCCI_SUPPORT on, TC10 /
 * FAST_HEADER / AP_MD_SECURE / TC1_CUSTOMER_VAL / SYNC_C2K_MEID off, no PHY
 * capture/SIB, no UDC, no AMMS POS, no MD_DATA region, gen 6299. */
static const uint8_t plj110md_ap_mask[64]={
 [0]=2,[1]=2,[2]=2,[3]=1,[4]=1,[5]=2,[6]=2,[7]=2,[8]=2,[9]=2,[10]=2,[11]=2,[12]=2,[13]=3,
 [14]=2,[15]=2,[16]=2,[17]=2,[18]=2,[19]=2,[20]=2,[21]=1,[24]=1,[25]=2,[26]=2,[27]=2,[28]=2,
 [29]=1,[30]=2,[31]=3,[32]=3,[33]=1,[34]=1,[35]=3,[36]=2,[37]=1,[38]=3,[45]=2,[49]=1,
 [54]=3,[55]=3,[56]=3,[57]=3};
/* mediatek,spm-resource-setting setting-value-table (live.dts) */
static const uint32_t plj110md_spm_tbl[14]={0x53504d00,0x8b1,0xa0,0x8b7,0x01,0x8b1,0x01,0x8b2,0x01,0x1f5,0x01,0x16f,0x1a5,0x1c9};

static uint32_t plj110md_rt_off,plj110md_rt_pos;
static void plj110md_rt_append(uint8_t id,uint8_t sup,uint32_t len,const uint32_t *data){
 plj110md_w32(plj110md_rt_off+plj110md_rt_pos,id|((uint32_t)sup<<8));
 plj110md_w32(plj110md_rt_off+plj110md_rt_pos+4,len);
 plj110md_rt_pos+=8;
 if(data){for(uint32_t i=0;i<len/4;i++)plj110md_w32(plj110md_rt_off+plj110md_rt_pos+i*4,data[i]);plj110md_rt_pos+=len;}
}
static void plj110md_rt_shm(uint8_t id,uint8_t sup,unsigned user){
 uint32_t d[2]={0,0};
 if(user<PLJ110MD_SMEM_MAX&&plj110md_regs[user].exists){d[0]=plj110md_regs[user].md;d[1]=plj110md_regs[user].size;}
 plj110md_rt_append(id,sup,8,d);
}
static inline uint64_t plj110md_cntvct(void){uint64_t v;__asm__ volatile("isb; mrs %0, cntvct_el0":"=r"(v));return v;}

/* returns 0 when every MD MUST feature was satisfied */
static int plj110md_prepare_runtime(const uint8_t md_ft[64]){
 struct plj110md_reg *rt=&plj110md_regs[14];
 if(!rt->in_lk||rt->size<0x1000){printf("PLJ110 MODEM: S2 runtime region missing\n");return -1;}
 plj110md_rt_off=rt->ap_off;plj110md_rt_pos=0;
 plj110md_zero(plj110md_rt_off,0x1000);
 int bad=0;
 char line[200];unsigned lp=0;
 for(unsigned i=0;i<64;i++){
  uint8_t mm=md_ft[i]&15,mv=md_ft[i]>>4,am=plj110md_ap_mask[i],av=(i==11&&mv==1)?1:0;
  if(i<32&&(((uint32_t)plj110_arg("plj110_md_nof",0)>>i)&1))am=PLJ110F_NOT;   /* experiment: AP says NOT_SUPPORT for these features */
  uint8_t sm=mm,sv=mv;   /* NOT_EXIST / MUST: copy MD's byte */
  if(mm==PLJ110F_MUST&&am<PLJ110F_MUST){printf("PLJ110 MODEM: S2 feature %u is MUST on MD but not on AP\n",i);bad=1;}
  if(mm==PLJ110F_OPT){if(mv==av&&am>=PLJ110F_MUST){sm=PLJ110F_MUST;sv=av;}else{sm=PLJ110F_NOT;sv=av;}}
  else if(mm==PLJ110F_BACK){if(mv>=av){sm=PLJ110F_MUST;sv=av;}else{sm=PLJ110F_NOT;sv=av;}}
  uint8_t sup=(uint8_t)(sm|(sv<<4));
  lp+=snprintf(line+lp,sizeof(line)-lp," %u:%x%x>%x%x",i,mv,mm,sv,sm);
  if((i&15)==15){printf("PLJ110 MODEM: S2 ft%s\n",line);lp=0;}
  if(sm!=PLJ110F_MUST){plj110md_rt_append((uint8_t)i,sup,0,NULL);continue;}
  uint32_t d[8]={0};
  switch(i){
  case 0:   /* BOOT_INFO: CCCI_CONTROL_RX, booting_start_id 0xf0000 and ADC "EVB" as Android logged */
   d[0]=0;d[1]=0xf0000;d[2]=0;d[3]=0;plj110md_rt_append(i,sup,16,d);break;
  case 1:   /* EXCEPTION_SHARE_MEMORY: MDCCCI_DBG, CCCI_EE_SMEM_TOTAL_SIZE */
   if(plj110md_regs[12].exists){d[0]=plj110md_regs[12].md;d[1]=64*1024;plj110md_rt_append(i,sup,8,d);}break;
  case 2:  plj110md_rt_shm(i,sup,19);break;    /* CCIF_SHARE_MEMORY = CCISM_MCU (ring total) */
  case 3:  plj110md_rt_shm(i,sup,21);break;
  case 4:  plj110md_rt_shm(i,sup,17);break;
  case 14: plj110md_rt_shm(i,sup,16);break;    /* CCISM_SCP */
  case 15:  /* CCB: ctrl region + CCB data base/size (0xDF000 = Android CCB user 1..3 total) */
   if(plj110md_regs[4].exists){d[0]=plj110md_regs[4].md;d[1]=plj110md_regs[4].size;}
   d[2]=plj110md_regs[1].md;d[3]=0xdf000;plj110md_rt_append(i,sup,16,d);break;
  case 16: plj110md_rt_shm(i,sup,5);break;     /* RAW_DHL */
  case 25: plj110md_rt_shm(i,sup,11);break;    /* LWA */
  case 49: if(plj110md_regs[42].exists&&plj110md_regs[42].size)plj110md_rt_shm(i,sup,42);break;
  case 27: plj110md_rt_append(i,sup,0,NULL);break;   /* MULTI_MD_MPU */
  case 17: plj110md_rt_shm(i,sup,7);break;
  case 18: plj110md_rt_shm(i,sup,8);break;
  case 5: case 6: case 8: case 19: plj110md_rt_append(i,sup,16,d);break;
  case 7: read_random(&d[0],4);plj110md_rt_append(i,sup,16,d);break;
  case 9: d[0]=0;d[1]=0x79;plj110md_rt_append(i,sup,16,d);break;   /* sbp 0, wmid 0x79 (Android log) */
  case 10: d[0]=3;plj110md_rt_append(i,sup,16,d);break;            /* seq check + MD status polling */
  case 11: {
   clock_sec_t sec;clock_usec_t usec;clock_get_calendar_microtime(&sec,&usec);
   uint64_t s64=(uint64_t)sec,cnt=plj110md_cntvct();
   d[0]=(uint32_t)s64;d[1]=(uint32_t)(s64>>32);d[2]=0;d[3]=0;
   if(sv==1){d[4]=(uint32_t)usec;d[5]=0;d[6]=(uint32_t)cnt;d[7]=(uint32_t)(cnt>>32);plj110md_rt_append(i,sup,32,d);}
   else plj110md_rt_append(i,sup,16,d);
   break;}
  case 12: plj110md_rt_append(i,sup,16,d);break;   /* C2K flags 0 (unlwtg, no 'C') */
  case 13: d[0]=(uint32_t)plj110md_bank0;d[1]=plj110md_img_size;plj110md_rt_append(i,sup,8,d);break; /* img_info[IMG_MD]: bank0 phy (u32) + img size */
  case 20: d[0]=3584-16;plj110md_rt_append(i,sup,4,d);break;     /* NET_RX_BUF - ccci_header */
  case 26: plj110md_rt_shm(i,sup,9);break;
  case 28: plj110md_rt_shm(i,sup,20);break;
  case 29: plj110md_rt_append(i,sup,8,d);break;    /* SIB: addr 0 size 0 */
  case 34: d[0]=plj110md_regs[27].md;d[1]=plj110md_regs[27].size;d[2]=plj110md_regs[28].md;d[3]=plj110md_regs[28].size;plj110md_rt_append(i,sup,16,d);break;
  case 30: plj110md_rt_shm(i,sup,22);break;
  case 31: plj110md_rt_shm(i,sup,24);break;
  case 32: plj110md_rt_append(i,sup,4,d);break;    /* MTEE 0 */
  case 33: plj110md_rt_shm(i,sup,29);break;
  case 35: plj110md_rt_shm(i,sup,31);break;
  case 56: plj110md_rt_shm(i,sup,33);break;
  case 57: plj110md_rt_shm(i,sup,0);break;
  case 36: plj110md_rt_shm(i,sup,32);break;
  case 38: {   /* MD_MEM_AP_VIEW_INF: bank0, bank4 nc, bank4 c (Android: md MemStart / smem_layout / csmem) */
   uint32_t m[12]={0,0x1e000000u,(uint32_t)plj110md_bank0,(uint32_t)(plj110md_bank0>>32), 0x40000000u,PLJ110MD_NC_SIZE,(uint32_t)PLJ110MD_NC_PA,0,
                   0x42000000u,plj110md_c_total,0xf0000000u,0};
   plj110md_rt_append(i,sup,48,m);break;}
  case 45: plj110md_rt_shm(i,sup,41);break;
  case 54: plj110md_rt_append(i,sup,sizeof(plj110md_spm_tbl),plj110md_spm_tbl);break;
  case 55: plj110md_rt_shm(i,sup,46);break;
  default: break;   /* Android appends nothing either */
  }
 }
 printf("PLJ110 MODEM: S2 AP runtime data %u bytes at md %08x\n",plj110md_rt_pos,rt->md);
 for(uint32_t o=0;o<plj110md_rt_pos;o+=32)
  printf("PLJ110 MODEM: RT +%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n",o,
   plj110md_m32(plj110md_rt_off+o),plj110md_m32(plj110md_rt_off+o+4),plj110md_m32(plj110md_rt_off+o+8),plj110md_m32(plj110md_rt_off+o+12),
   plj110md_m32(plj110md_rt_off+o+16),plj110md_m32(plj110md_rt_off+o+20),plj110md_m32(plj110md_rt_off+o+24),plj110md_m32(plj110md_rt_off+o+28));
 return bad;
}

/* ccif_hif_fill_rt_header + config_ap_runtime_data_v2_1 into CCIF SRAM, then H2D_SRAM */
static void plj110md_send_runtime(void){
 const unsigned up=0xf0,q=0x100;    /* sizeof(ccci_header)+sizeof(md_query_ap_feature) */
 uint32_t rt_md=plj110md_regs[14].md;
 plj110md_wr(plj110md_ap,PLJ110MD_CHDATA+up,0);
 plj110md_wr(plj110md_ap,PLJ110MD_CHDATA+up+4,16+156);
 plj110md_wr(plj110md_ap,PLJ110MD_CHDATA+up+8,1);              /* CCCI_CONTROL_TX, seq 0 */
 plj110md_wr(plj110md_ap,PLJ110MD_CHDATA+up+12,PLJ110MD_CHK_ID);
 uint32_t v[39]={0};
 v[0]=PLJ110MD_AP_QUERY;
 v[1]=0x1000;                 /* feature_set[1] = mask 0, version 1 */
 v[17]=2;                     /* MULTI_MD_MPU_SUPPORT */
 v[18]=rt_md;v[19]=0x800;v[20]=rt_md+0x800;v[21]=0x800;
 v[22]=plj110md_nc_md;v[23]=plj110md_nc_total;v[24]=plj110md_c_md;v[25]=plj110md_c_total;
 v[38]=PLJ110MD_AP_QUERY;
 for(unsigned i=0;i<39;i++)plj110md_wr(plj110md_ap,PLJ110MD_CHDATA+q+i*4,v[i]);
 uint32_t busy=plj110md_rd(plj110md_ap,PLJ110MD_BUSY);
 if(busy&(1u<<PLJ110MD_D2H_SRAM))printf("PLJ110 MODEM: S2 H2D_SRAM busy %08x\n",busy);
 else{plj110md_wr(plj110md_ap,PLJ110MD_BUSY,1u<<PLJ110MD_D2H_SRAM);plj110md_wr(plj110md_ap,PLJ110MD_TCHNUM,PLJ110MD_D2H_SRAM);}
 printf("PLJ110 MODEM: S2 runtime data sent: rt md %08x nc mpu %08x+%x c mpu %08x+%x start=%08x\n",
  rt_md,plj110md_nc_md,plj110md_nc_total,plj110md_c_md,plj110md_c_total,plj110md_rd(plj110md_ap,PLJ110MD_START));
}


/* mdee_dumper_v6 (gen>=6299): struct ex_overview_t at the start of MDSS_DBG */
static uint8_t plj110md_b8(uint32_t off){return *(volatile uint8_t *)(plj110md_nc+off);}
static uint32_t plj110md_u32u(uint32_t off){return plj110md_b8(off)|(plj110md_b8(off+1)<<8)|(plj110md_b8(off+2)<<16)|((uint32_t)plj110md_b8(off+3)<<24);}
static void plj110md_str(uint32_t off,unsigned max,char *out){unsigned i=0;for(;i<max;i++){char c=(char)plj110md_b8(off+i);if(!c)break;out[i]=(c>=32&&c<127)?c:'.';}out[i]=0;}
static void plj110md_ee_decode(const char *when){
 struct plj110md_reg *ss=&plj110md_regs[13],*cc=&plj110md_regs[12];
 if(!ss->in_lk||!cc->in_lk)return;
 uint32_t b=ss->ap_off;char str[260];
 printf("PLJ110 MODEM: EE[%s] seqerr=%08x overview_verno=%u core_num=%u\n",when,plj110md_u32u(cc->ap_off+0x34),plj110md_u32u(b),plj110md_u32u(b+4));
 for(unsigned c=0;c<5;c++){plj110md_str(b+8+c*12,11,str);printf("PLJ110 MODEM: EE core %u '%s' offender=%u\n",c,str,plj110md_b8(b+8+c*12+11));}
 uint32_t e=b+0x44;
 unsigned type=plj110md_b8(e)|(plj110md_b8(e+1)<<8),cls=plj110md_b8(e+3);
 printf("PLJ110 MODEM: EE ex_type=0x%x fmt=%u class=%u (0 assert,1 fatal,2 custom) elm=%u vpe=%u tc=%u\n",type,plj110md_b8(e+2),cls,plj110md_b8(e+4),plj110md_b8(e+5),plj110md_b8(e+6));
 plj110md_str(e+8,256,str);
 printf("PLJ110 MODEM: EE assert file='%s' line=%u p=%08x %08x %08x lr=%08x\n",str,plj110md_u32u(e+8+256),plj110md_u32u(e+8+260),plj110md_u32u(e+8+264),plj110md_u32u(e+8+268),plj110md_u32u(e+8+272));
 char off8[9];plj110md_str(e+8+12,8,off8);plj110md_str(e+8+0x34,200,str);
 printf("PLJ110 MODEM: EE fatal code=%08x %08x %08x offender='%s' status=%08x sp=%08x pc=%08x lr=%08x addr=%08x cause=%08x file='%s'\n",
  plj110md_u32u(e+8),plj110md_u32u(e+12),plj110md_u32u(e+16),off8,plj110md_u32u(e+8+0x1c),plj110md_u32u(e+8+0x20),plj110md_u32u(e+8+0x24),plj110md_u32u(e+8+0x28),plj110md_u32u(e+8+0x2c),plj110md_u32u(e+8+0x30),str);
 for(uint32_t o=0;o<0x180;o+=32)
  printf("PLJ110 MODEM: MDSS +%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n",o,plj110md_m32(b+o),plj110md_m32(b+o+4),plj110md_m32(b+o+8),plj110md_m32(b+o+12),plj110md_m32(b+o+16),plj110md_m32(b+o+20),plj110md_m32(b+o+24),plj110md_m32(b+o+28));
 for(uint32_t o=0;o<0x80;o+=32)
  printf("PLJ110 MODEM: MDCCCI +%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n",o,plj110md_m32(cc->ap_off+o),plj110md_m32(cc->ap_off+o+4),plj110md_m32(cc->ap_off+o+8),plj110md_m32(cc->ap_off+o+12),plj110md_m32(cc->ap_off+o+16),plj110md_m32(cc->ap_off+o+20),plj110md_m32(cc->ap_off+o+24),plj110md_m32(cc->ap_off+o+28));
 if(when[0]=='A'){   /* ALLQ_RESET: peek at the other shared regions the MD may have been using */
  static const uint8_t ids[]={31,16,12};
  for(unsigned k=0;k<sizeof(ids);k++){
   struct plj110md_reg *r=&plj110md_regs[ids[k]];
   if(!r->in_lk||r->ap_off==0xffffffffu||r->ap_off+0x40>PLJ110MD_NC_SIZE)continue;
   for(uint32_t o=0;o<0x40;o+=32)
    printf("PLJ110 MODEM: REG%u +%02x: %08x %08x %08x %08x %08x %08x %08x %08x\n",ids[k],o,plj110md_m32(r->ap_off+o),plj110md_m32(r->ap_off+o+4),plj110md_m32(r->ap_off+o+8),plj110md_m32(r->ap_off+o+12),plj110md_m32(r->ap_off+o+16),plj110md_m32(r->ap_off+o+20),plj110md_m32(r->ap_off+o+24),plj110md_m32(r->ap_off+o+28));
  }
 }
 if(when[0]=='A'){   /* CCB control headers (guard 0xddbbccaa) are written by the MD itself: how far did it get? */
  struct plj110md_reg *r=&plj110md_regs[4];
  if(r->in_lk&&r->ap_off+0x400<=PLJ110MD_NC_SIZE)
   for(uint32_t o=0;o<0x200;o+=32)
    printf("PLJ110 MODEM: CCBCTRL +%03x: %08x %08x %08x %08x %08x %08x %08x %08x\n",o,plj110md_m32(r->ap_off+o),plj110md_m32(r->ap_off+o+4),plj110md_m32(r->ap_off+o+8),plj110md_m32(r->ap_off+o+12),plj110md_m32(r->ap_off+o+16),plj110md_m32(r->ap_off+o+20),plj110md_m32(r->ap_off+o+24),plj110md_m32(r->ap_off+o+28));
  for(unsigned k=0;k<plj110md_ncr;k++)if(plj110md_cmap[k]){
   volatile uint32_t *c=plj110md_cmap[k];
   printf("PLJ110 MODEM: CSMEM[%u] pa %llx +00: %08x %08x %08x %08x %08x %08x %08x %08x\n",k,plj110md_crs[k].pa,c[0],c[1],c[2],c[3],c[4],c[5],c[6],c[7]);

   {uint32_t sz=plj110md_crs[k].sz>0x100000?0x100000:plj110md_crs[k].sz,nz=0,shown=0;
    for(uint32_t w=0;w<sz/4;w++)if(c[w]){nz++;if(shown<6){printf("PLJ110 MODEM: CSMEM[%u] nonzero +%x = %08x\n",k,w*4,c[w]);shown++;}}
    printf("PLJ110 MODEM: CSMEM[%u] nonzero words in first %x bytes: %u\n",k,sz,nz);}
  }
 }
 /* printable strings anywhere in MDSS_DBG (assert text, task names) */
 unsigned ns=0;
 for(uint32_t o=0;o<ss->size&&ns<40;){
  unsigned n=0;while(o+n<ss->size&&n<200){uint8_t c=plj110md_b8(b+o+n);if(c<32||c>126)break;n++;}
  if(n>=6){plj110md_str(b+o,n,str);str[n<259?n:259]=0;printf("PLJ110 MODEM: EE str +%04x '%s'\n",o,str);ns++;}
  o+=n+1;
 }
}
static void plj110md_send_ch(unsigned ch){
 uint32_t busy=plj110md_rd(plj110md_ap,PLJ110MD_BUSY);
 if(busy&(1u<<ch)){printf("PLJ110 MODEM: ch%u busy %08x\n",ch,busy);return;}
 plj110md_wr(plj110md_ap,PLJ110MD_BUSY,1u<<ch);plj110md_wr(plj110md_ap,PLJ110MD_TCHNUM,ch);
}

static int plj110md_serve,plj110md_clk_released;
extern void plj110_baseband_start(void);
extern void plj110_baseband_prepare(void);
extern void plj110_dpmaif_boot_start(void);
#include "plj110_modem_s3.inc"

/* Poll RCHNUM, drain rings, log every packet; HS2 -> READY, then keep
 * listening so stage 3 knows which ports the MD opens first (FSD, RPC...). */
static void plj110md_listen(unsigned ms_total,int serve){
 uint64_t t0=mach_absolute_time();
 int ready=0,exp=0;unsigned pk=0,ready_ms=0;uint32_t hi_seen=0;
 unsigned report_ms=0;
 static uint8_t pkt[PLJ110MD_PKT_MAX];
 for(;;){
  uint64_t elapsed_ns;absolutetime_to_nanoseconds(mach_absolute_time()-t0,&elapsed_ns);
  if(ms_total&&elapsed_ns/1000000>=ms_total)break;
  unsigned ms=(unsigned)(elapsed_ns/1000000);
  uint32_t ch=plj110md_rd(plj110md_ap,PLJ110MD_RCHNUM);
  if(ch)plj110md_wr(plj110md_ap,PLJ110MD_ACK,ch);
  if(ch>>16){
   if(serve){plj110at_bridge_online(0);plj110mi_online(0);}
   uint64_t ens;absolutetime_to_nanoseconds(mach_absolute_time()-t0,&ens);
   printf("PLJ110 MODEM: S2 exception RCHNUM %08x at %u ms\n",ch,(unsigned)(ens/1000000));
   plj110md_tx_report("exception");
   hi_seen|=ch>>16;
   /* ccci_fsm_ee.c md_cd_exception */
   if(ch&(1u<<16)){plj110md_ee_decode("EX_INIT");plj110md_send_ch(16);printf("PLJ110 MODEM: EE -> H2D_EXCEPTION_ACK\n");}
   if(ch&(1u<<18)){
    for(unsigned qi=0;qi<PLJ110MD_QN;qi++){plj110md_w32(plj110md_qe[qi].ctl,0);plj110md_w32(plj110md_qe[qi].ctl+4,0);plj110md_w32(plj110md_qe[qi].ctl+12,0);plj110md_w32(plj110md_qe[qi].ctl+16,0);}
    exp=1;plj110md_send_ch(17);printf("PLJ110 MODEM: EE -> H2D_EXCEPTION_CLEARQ_ACK, switched to exception rings\n");
   }
   if(ch&(1u<<19)){plj110md_status("ALLQ_RESET");plj110md_ee_decode("ALLQ_RESET");}
  }
  for(unsigned qi=0;qi<PLJ110MD_QN;qi++){
   for(int guard=0;guard<64;guard++){
    uint32_t len=0;struct plj110md_q *qq=exp?&plj110md_qe[qi]:&plj110md_q[qi];
    int r=plj110md_ring_read(qq,pkt,sizeof(pkt),&len);
    if(r==0)break;
    uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time()-t0,&ns);
    if(r<0){printf("PLJ110 MODEM: S2 %sq%u ring error %d rd=%x wr=%x\n",exp?"exp ":"",qi,r,plj110md_m32(qq->ctl),plj110md_m32(qq->ctl+4));
     if(serve&&!exp&&qi==5)plj110mi_online(0);
     plj110md_w32(qq->ctl,plj110md_m32(qq->ctl+4));break;}
    if(len<16){if(serve&&!exp&&qi==5)plj110mi_online(0);continue;}
    uint32_t *h=(uint32_t *)pkt;
    unsigned chn=h[2]&0xffff,seq=(h[2]>>16)&0x7fff;
    pk++;
    if(chn<PLJ110CP_CH)__atomic_fetch_add(&plj110md_ch_rx[chn],1,__ATOMIC_RELAXED);
    if(plj110cp_packet_head_allowed(chn)&&(pk<=400&&(pk<=60||(chn!=14&&chn!=32))||(chn!=14&&chn!=32&&pk<=3000)))
     printf("PLJ110 MODEM: PKT %u ms %sq%u len %u ch %u seq %u d0=%08x d1=%08x rsv=%08x | %08x %08x %08x %08x\n",
      (unsigned)(ns/1000000),exp?"exp ":"",qi,len,chn,seq,h[0],h[1],h[3],
      len>16?h[4]:0,len>20?h[5]:0,len>24?h[6]:0,len>28?h[7]:0);
    if(serve&&!exp)plj110md_s3_rx(qi,chn,pkt,len);
    if(!ready&&chn==0&&h[1]==0&&h[3]!=PLJ110MD_CHK_ID){
     ready=1;plj110md_assert_bit=0;ready_ms=ms;
     if(serve){plj110at_bridge_online(1);plj110mi_online(1);}
     plj110md_smc(PLJ110MD_CCIF_CLK_RELEASE,0,0,NULL);printf("PLJ110 MODEM: CCIF_CLK_RELEASE after READY\n");plj110md_clk_released=1;
     plj110_baseband_start();   /* iOS-side bridge (PLJ110Baseband.cpp), boot-arg plj110_bb=1 */
     printf("PLJ110 MODEM: HS2 -> READY at %u ms (q%u, reserved=%08x)\n",(unsigned)(ns/1000000),qi,h[3]);
     plj110md_status("READY");
     plj110md_tx_report("READY");
     plj110fs_usage("READY");
    }
   }
  }
  if(ready&&serve&&!hi_seen)plj110md_ready_tick(ms-ready_ms);
  if(ms-report_ms>=5000){
   report_ms=ms;
   printf("PLJ110 MODEM: S2 listen %u ms ready=%d packets=%u rch=%08x\n",ms,ready,pk,plj110md_rd(plj110md_ap,PLJ110MD_RCHNUM));
   plj110md_status("listen");
   plj110md_tx_report("listen");
  }
  plj110md_sleep_ms(2);
 }
 printf("PLJ110 MODEM: S2 listen end ready=%d packets=%u exception_bits=%x\n",ready,pk,hi_seen);
 if(serve){plj110at_bridge_online(0);plj110mi_online(0);}
 if(hi_seen)plj110md_ee_decode("end");
 if(!ready){plj110md_ccif_dump("no-hs2");plj110md_sram_dump(plj110md_ap,"AP",0x80);}
}

static void plj110md_stage2(void){
 uint8_t md_ft[64];
 for(unsigned i=0;i<64;i+=4){
  uint32_t w=plj110md_rd(plj110md_ap,PLJ110MD_CHDATA+0x14+i);
  md_ft[i]=(uint8_t)w;md_ft[i+1]=(uint8_t)(w>>8);md_ft[i+2]=(uint8_t)(w>>16);md_ft[i+3]=(uint8_t)(w>>24);
 }
 uint32_t tail=plj110md_rd(plj110md_ap,PLJ110MD_CHDATA+0x54);
 if(tail!=PLJ110MD_FEATURE_QUERY)printf("PLJ110 MODEM: S2 MD query tail %08x (expected 49434343)\n",tail);
 int bad=plj110md_prepare_runtime(md_ft);
 if(bad<0)return;
 plj110md_send_runtime();
 /* Cellular is a persistent service, not a four-minute diagnostic capture. */
 plj110md_listen(plj110md_serve&&plj110_arg("plj110_bb",0)?0:plj110md_serve?240000:30000,plj110md_serve);
}

static void plj110md_thread(void *arg,wait_result_t wr) {
 (void)wr;
 int mode=(int)(uintptr_t)arg;
 printf("PLJ110 MODEM: build=rev252ij-md fs128-qmi-at-dpmaif-mipc1-ipv4-wds-ram4g-opmode-ltesysinfo-reglog-lteonly-ecsq-csgclose-exitlog-rootgrow+dualsim-uim3+nrsysinfo+ccgate+nrsig mode=%d bb=%d\n",mode,plj110_arg("plj110_bb",0));
 printf("PLJ110 MODEM: stage-1 bring-up mode=%d\n",mode);
 plj110md_pmif_m=ml_io_map(0x1c01a000,0x1000);
 plj110md_pmif_p=ml_io_map(0x1c018000,0x1000);
 plj110md_serve=mode>=4;
 plj110md_gpio=ml_io_map(0x1002d000,0x1000);
 plj110md_ap=ml_io_map(PLJ110MD_CCIF_AP_PA,0x1000);
 plj110md_md=ml_io_map(PLJ110MD_CCIF_MD_PA,0x1000);
 if(!plj110md_ap||!plj110md_md){printf("PLJ110 MODEM: CCIF map failed\n");goto out;}
 plj110md_dump_tags();
 plj110md_status("probe");
 plj110md_ccif_dump("probe");
 plj110md_sram_dump(plj110md_ap,"AP",0x40);
 if(mode>=3&&plj110md_smem_init()==0&&plj110md_rings_init()==0)printf("PLJ110 MODEM: S2 smem + rings ready\n");
 else if(mode>=3){printf("PLJ110 MODEM: S2 smem setup failed, staying at stage 1\n");mode=2;}
 if(mode>=2){
  if(plj110md_serve)plj110fs_preload();
  if(plj110md_serve)plj110md_sim_pinmux();
  /* ccci_hif_state_notification(BOOT_WAITING_FOR_HS1): Android starts the
   * DPMAIF HIF right after the MD is released and before HS1, so the MD's
   * own DPMAIF setup sees a ready AP side (Android live dump: MD-programmed
   * legacy PIT/HPC mode; ours were 0 when DPMAIF started after READY). */
  if(plj110md_power_on()==0){
   if(plj110md_serve)plj110_dpmaif_boot_start();
   if(plj110md_wait_hs1()==0&&mode>=3)plj110md_stage2();
  }
  if(!plj110md_clk_released)plj110md_smc(PLJ110MD_CCIF_CLK_RELEASE,0,0,NULL);
 }
out:
 printf("PLJ110 MODEM: stage-1 done\n");
 thread_terminate(current_thread());
}

static void plj110_modem_start(void) {
 static int started;
 int mode=plj110_arg("plj110_modem",0);
 if(started||mode<=0)return;
 started=1;
 if(mode>=4)plj110_baseband_prepare();
 thread_t t;
 if(kernel_thread_start(plj110md_thread,(void *)(uintptr_t)mode,&t)==KERN_SUCCESS)thread_deallocate(t);
}

/* ---- MD DHL log observation (stage 1) ------------------------------------
 * libccci_util ccci_ccb_register/read_get/read_done (Android vendor lib,
 * disassembled 2026-11-11, .local/plj110/work/mdlog-20261111/ccb.dis):
 *  ctrl header per CCB buffer = 64 B in nc smem (regs[4]): DL half +0x00,
 *  UL half +0x20; +0x08 release idx, +0x0c read idx, +0x10 write idx,
 *  +0x14 page size, +0x18 buffer size, +0x1c magic 0x1100ffee.
 *  Data: CCB data region (c smem regs[1], first 0xDF000) holds, per buffer in
 *  table order, DL then UL. Page = {u32 0x22222222, u32 len, payload}.
 *  DHL entries 0..3 = ctrl / exception / BUF(PS) log / CMD.
 * Stage 1 only reports whether the MD produces DHL output by itself and
 * consumes it (read = release = write), like read_get+read_done. No UL/command
 * is written to the MD. */
static int plj110mdl_running;
static void plj110mdl_poll_stage1(void);
void plj110_md_log_poll(void){
 if(plj110_arg("plj110_mdlog",1)&&!plj110mdl_running){
  extern void plj110mdl_start(void);plj110mdl_start();
 }
 if(!plj110mdl_running)plj110mdl_poll_stage1();
 else {extern void plj110mdl_report(void);plj110mdl_report();}
}
static void plj110mdl_poll_stage1(void){
 static const uint32_t dl[4]={1024*16,1024*20*6,512*296,512*8},ul[4]={1024*16,128,1024*32,128};
 static uint32_t last_wr[4],seen[4];static uint64_t pages[4];static unsigned polls;
 struct plj110md_reg *cc=&plj110md_regs[4];
 if(!plj110md_nc||!cc->in_lk||cc->ap_off+4*64>PLJ110MD_NC_SIZE)return;
 volatile uint32_t *data=NULL;
 for(unsigned k=0;k<plj110md_ncr;k++)if(plj110md_crs[k].id==1)data=plj110md_cmap[k]; /* last id-1 c region = md 42200000, the CCB data base given to the MD (rt case 15) */
 polls++;
 uint32_t base=0;
 for(unsigned e=0;e<4;e++){
  uint32_t h=cc->ap_off+e*64;
  uint32_t rel=plj110md_m32(h+8),rd=plj110md_m32(h+0xc),wr=plj110md_m32(h+0x10),pg=plj110md_m32(h+0x14),bs=plj110md_m32(h+0x18),mg=plj110md_m32(h+0x1c);
  uint32_t urd=plj110md_m32(h+0x2c),uwr=plj110md_m32(h+0x30);
  uint32_t n=pg?bs/pg:0;
  int ok=mg==0x1100ffeeu&&pg&&bs==dl[e]&&n;
  if(!seen[e]||wr!=last_wr[e]||!(polls%20))
   printf("PLJ110 MDLOG: DHL%u DL rel %u rd %u wr %u page %u buf %u magic %08x UL rd %u wr %u pages-consumed %llu%s\n",
    e,rel,rd,wr,pg,bs,mg,urd,uwr,pages[e],ok?"":" (header not as configured)");
  seen[e]=1;last_wr[e]=wr;
  if(ok&&data&&wr<n&&rd<n&&wr!=rd&&base+bs<=0x100000){
   uint32_t o=base+rd*pg,m=data[o/4],len=data[o/4+1];
   uint32_t w[12];for(unsigned i=0;i<12;i++)w[i]=(o+8+i*4+4<=base+bs)?data[o/4+2+i]:0;
   printf("PLJ110 MDLOG: DHL%u page %u magic %08x len %u: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
    e,rd,m,len,w[0],w[1],w[2],w[3],w[4],w[5],w[6],w[7],w[8],w[9],w[10],w[11]);
   pages[e]+=(wr+n-rd)%n;
   plj110md_w32(h+0xc,wr);plj110md_w32(h+8,wr);
   __asm__ volatile("dsb sy":::"memory");
  }
  base+=dl[e]+ul[e];
 }
}

/* ---- MD DHL log capture (stage 2) -----------------------------------------
 * Start protocol replayed from the Android emdlogger capture (LD_PRELOAD on
 * ccci_ccb_write_done/read_get, .local/plj110/android-mdlog-20261111/ccbhook.txt):
 * SPLM frames on DHL buf0 UL: 59 00 | u16 len | u32 param | dir | id | token |
 * xor(b0..b10) + payload. Minimal start = 0x05{03000000} RESET_SPLM_STATE,
 * 0x0f{00000000}, 0x00{01000000} AP_LOGGING_IS_READY, 0x20{01 03} configure,
 * then the 292 B filter DHL frame on buf2 UL. UL ring (libccci write_alloc /
 * write_done): hdr+0x20: +0 guard 0xddbbccaa (MD), +4 alloc, +8 MD release,
 * +0x10 write; page = {0x22222222, len, payload}; doorbell = CCIF ch7
 * (AP_MD_CCB_WAKEUP) via BUSY/TCHNUM like md_ccif_send.
 * The MD then streams ~3.7 MB/s into buf2 DL (148 KB ring = ~40 ms), so a
 * dedicated thread drains every 2 ms into a 64 MiB RAM ring; 10 s after the
 * first ACT (plj110_md_log_mark) the ring is written once, oldest first, to
 * /private/var/plj110-mdlog.bin (pull_ios_logs.py --paths private/var/plj110-mdlog.bin). */
static const uint8_t plj110mdl_filter[292]={0xac,0xca,0xef,0x10,0x14,0x01,0x00,0x00,0x10,0xa0,0x00,0x00,0xa8,0x6b,0xef,0x10,0x17,0x08,0x00,0x00,0xac,0xdb,0xcf,0xe5,0x16,0x0c,0x01,0x00,0x00,0x37,0x00,0x37,0x44,0x65,0x66,0x61,0x75,0x6c,0x74,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xbd,0xdb,0x33,0x03};
static const uint32_t plj110mdl_dl[4]={1024*16,1024*20*6,512*296,512*8},plj110mdl_ul[4]={1024*16,128,1024*32,128};
static uint32_t plj110mdl_ring_size=128u<<20; /* 128 MiB, falls back to 64 MiB */
#define PLJ110MDL_RING plj110mdl_ring_size
static uint8_t *plj110mdl_ring;static uint64_t plj110mdl_total,plj110mdl_pages[4],plj110mdl_bad,plj110mdl_full,plj110mdl_mark_total;
static uint64_t plj110mdl_mark_ms,plj110mdl_saved_total;static int plj110mdl_saved,plj110mdl_save_err=-1,plj110mdl_frozen;
static unsigned plj110mdl_token,plj110mdl_splm_rx,plj110mdl_ul_err;
static volatile uint32_t *plj110mdl_data;
/* Stage 3: buf2 DL pages are descriptors; the trace bodies stay in RAW DHL
 * (regs[5]: md 0x42300000, AP pa = CCB c-region pa + 1 MiB, 10 MiB). 230's
 * capture showed each entry 0x4c bytes before an embedded DHL frame header
 * {0x10efcaac, len, flags, ck}: hdr-0x4c type 1, hdr-0x48 RAW offset,
 * hdr-0x28 len (== header len), hdr-0x08 0x10. Small frames carry their body
 * inline after the header. Records written to the ring = header + body. */
static volatile uint8_t *plj110mdl_raw;static uint32_t plj110mdl_raw_size;
static uint64_t plj110mdl_desc,plj110mdl_inline,plj110mdl_rawbytes,plj110mdl_badent;static unsigned plj110mdl_shown;
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr,vm_size_t size,unsigned int flags);
static void plj110mdl_put(const volatile uint8_t *p,uint32_t n,int vol){
 if(plj110mdl_frozen||!plj110mdl_ring)return;
 for(uint32_t i=0;i<n;i++)plj110mdl_ring[(plj110mdl_total+i)%PLJ110MDL_RING]=vol?p[i]:((const uint8_t *)(uintptr_t)p)[i];
 plj110mdl_total+=n;
}
static void plj110mdl_page2(volatile uint32_t *w,uint32_t len){
 uint8_t pg[512];if(len>sizeof(pg))len=sizeof(pg);
 for(uint32_t i=0;i<len;i+=4){uint32_t v=w[2+i/4];for(unsigned k=0;k<4&&i+k<len;k++)pg[i+k]=(uint8_t)(v>>(8*k));}
 for(uint32_t p=0;p+16<=len;){
  uint32_t m=pg[p]|pg[p+1]<<8|pg[p+2]<<16|(uint32_t)pg[p+3]<<24;
  if(m!=0x10efcaacu){p+=4;continue;}
  uint32_t fl=pg[p+4]|pg[p+5]<<8|pg[p+6]<<16|(uint32_t)pg[p+7]<<24;
  if(p>=0x4c){
   const uint8_t *e=pg+p-0x4c;
   uint32_t ty=e[0]|e[1]<<8|e[2]<<16|(uint32_t)e[3]<<24,off=e[4]|e[5]<<8|e[6]<<16|(uint32_t)e[7]<<24;
   uint32_t ln=e[0x24]|e[0x25]<<8|e[0x26]<<16|(uint32_t)e[0x27]<<24;
   if(ty==1&&ln==fl&&ln){
    if(plj110mdl_raw&&off<plj110mdl_raw_size&&ln<=plj110mdl_raw_size){
     plj110mdl_put(pg+p,16,0);
     uint32_t a=plj110mdl_raw_size-off<ln?plj110mdl_raw_size-off:ln;
     plj110mdl_put(plj110mdl_raw+off,a,1);if(a<ln)plj110mdl_put(plj110mdl_raw,ln-a,1);
     plj110mdl_desc++;plj110mdl_rawbytes+=ln;
     if(plj110mdl_shown<6){plj110mdl_shown++;volatile const uint8_t *b=plj110mdl_raw+off;
      printf("PLJ110 MDLOG: desc off %x len %x flags %02x%02x%02x%02x body %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",off,ln,pg[p+11],pg[p+10],pg[p+9],pg[p+8],
       b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);}
    }else plj110mdl_badent++;
    p+=16;continue;
   }
  }
  if(fl<=len-p-16){plj110mdl_put(pg+p,16+fl,0);plj110mdl_inline++;p+=16+fl;continue;}
  plj110mdl_badent++;p+=16;
 }
}
extern int plj110_mdlog_save(const char *path,const void *a,uint64_t an,const void *b,uint64_t bn);
static uint64_t plj110mdl_ms(void){uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000000;}
static uint32_t plj110mdl_base(unsigned e,int ul){uint32_t b=0;for(unsigned i=0;i<e;i++)b+=plj110mdl_dl[i]+plj110mdl_ul[i];return b+(ul?plj110mdl_dl[e]:0);}
static int plj110mdl_ul_put(unsigned e,const uint8_t *p,uint32_t len){
 uint32_t h=plj110md_regs[4].ap_off+e*64+0x20;
 uint32_t guard=plj110md_m32(h),a=plj110md_m32(h+4),rel=plj110md_m32(h+8),pg=plj110md_m32(h+0x14),bs=plj110md_m32(h+0x18),mg=plj110md_m32(h+0x1c);
 if(guard!=0xddbbccaau||mg!=0x1100ffeeu||!pg||bs!=plj110mdl_ul[e]||len+8>pg)return -1;
 uint32_t n=bs/pg;if(a>=n||((a+1)%n)==rel)return -2;
 uint32_t o=plj110mdl_base(e,1)+a*pg;
 volatile uint32_t *w=plj110mdl_data+o/4;w[0]=0x11111111u;
 for(uint32_t i=0;i<(len+3)/4;i++){uint32_t v=0;for(unsigned k=0;k<4&&i*4+k<len;k++)v|=(uint32_t)p[i*4+k]<<(8*k);w[2+i]=v;}
 w[1]=len;__asm__ volatile("dsb sy":::"memory");w[0]=0x22222222u;__asm__ volatile("dsb sy":::"memory");
 plj110md_w32(h+4,(a+1)%n);plj110md_w32(h+0x10,(a+1)%n);__asm__ volatile("dsb sy":::"memory");
 if(!(plj110md_rd(plj110md_ap,PLJ110MD_BUSY)&(1u<<7))){plj110md_wr(plj110md_ap,PLJ110MD_BUSY,1u<<7);plj110md_wr(plj110md_ap,PLJ110MD_TCHNUM,7);}
 return 0;
}
static int plj110mdl_splm(uint8_t id,uint32_t param,const uint8_t *pl,uint16_t n){
 uint8_t f[64];if(n>52)return -3;
 f[0]=0x59;f[1]=0;f[2]=(uint8_t)n;f[3]=(uint8_t)(n>>8);f[4]=(uint8_t)param;f[5]=(uint8_t)(param>>8);f[6]=(uint8_t)(param>>16);f[7]=(uint8_t)(param>>24);
 f[8]=0;f[9]=id;f[10]=(uint8_t)(++plj110mdl_token);f[11]=0;for(unsigned i=0;i<11;i++)f[11]^=f[i];
 for(unsigned i=0;i<n;i++)f[12+i]=pl[i];
 int r=plj110mdl_ul_put(0,f,12u+n);
 printf("PLJ110 MDLOG: SPLM tx id 0x%02x param %u len %u token %u -> %d\n",id,param,n,plj110mdl_token,r);
 if(r)plj110mdl_ul_err++;
 return r;
}
static void plj110mdl_drain(unsigned e){
 uint32_t h=plj110md_regs[4].ap_off+e*64;
 uint32_t rd=plj110md_m32(h+0xc),wr=plj110md_m32(h+0x10),pg=plj110md_m32(h+0x14),bs=plj110md_m32(h+0x18);
 if(!pg||bs!=plj110mdl_dl[e])return;
 uint32_t n=bs/pg;if(rd>=n||wr>=n||rd==wr)return;
 if(((wr+1)%n)==rd)plj110mdl_full++;
 uint32_t base=plj110mdl_base(e,0);
 while(rd!=wr){
  volatile uint32_t *w=plj110mdl_data+(base+rd*pg)/4;uint32_t m=w[0],len=w[1];
  if(m!=0x22222222u||len>pg-8){plj110mdl_bad++;}
  else if(e==2)plj110mdl_page2(w,len);else if(e==0&&plj110mdl_splm_rx<60&&len>=12){
   uint32_t w0=w[0+2],w1=w[1+2],w2=w[2+2];char t[49];unsigned tl=0;
   for(uint32_t i=12;i<len&&tl<48;i++){uint8_t c=(uint8_t)(w[2+i/4]>>(8*(i%4)));t[tl++]=(c>=32&&c<127)?(char)c:'.';}
   t[tl]=0;plj110mdl_splm_rx++;
   printf("PLJ110 MDLOG: SPLM rx len %u hdr %08x %08x %08x \"%s\"\n",len,w0,w1,w2,t);
  }
  plj110mdl_pages[e]++;rd=(rd+1)%n;
 }
 plj110md_w32(h+0xc,rd);plj110md_w32(h+8,rd);__asm__ volatile("dsb sy":::"memory");
}
static void plj110mdl_thread(void *arg,wait_result_t wr){
 (void)arg;(void)wr;
 printf("PLJ110 MDLOG: capture thread started, ring %u MiB\n",PLJ110MDL_RING>>20);
 static const uint8_t p05[4]={3,0,0,0},p0f[4]={0,0,0,0},p00[4]={1,0,0,0},p20[2]={1,3};
 int r=plj110mdl_splm(0x05,0,p05,4);delay(20000);plj110mdl_drain(0);
 r|=plj110mdl_splm(0x0f,0,p0f,4);delay(20000);plj110mdl_drain(0);
 r|=plj110mdl_splm(0x00,0,p00,4);delay(20000);plj110mdl_drain(0);
 r|=plj110mdl_splm(0x20,0,p20,2);delay(20000);plj110mdl_drain(0);
 int fr=plj110mdl_ul_put(2,plj110mdl_filter,sizeof(plj110mdl_filter));
 printf("PLJ110 MDLOG: filter frame (292 B) on buf2 UL -> %d; start sequence %s\n",fr,(r||fr)?"had errors":"sent");
 for(;;){
  for(unsigned e=0;e<4;e++)plj110mdl_drain(e);
  uint64_t now=plj110mdl_ms();
  if(plj110mdl_mark_ms&&!plj110mdl_saved&&now>=plj110mdl_mark_ms+5000){
   plj110mdl_frozen=1;uint64_t tot=plj110mdl_total,keep=tot<PLJ110MDL_RING?tot:PLJ110MDL_RING,start=tot-keep,so=start%PLJ110MDL_RING;
   uint64_t an=keep<PLJ110MDL_RING-so?keep:PLJ110MDL_RING-so;
   printf("PLJ110 MDLOG: saving %llu bytes (stream offset %llu..%llu, ACT mark at %llu) to /private/var/plj110-mdlog.bin\n",keep,start,tot,plj110mdl_mark_total);
   uint64_t t0=plj110mdl_ms();
   plj110mdl_save_err=plj110_mdlog_save("/private/var/plj110-mdlog.bin",plj110mdl_ring+so,an,plj110mdl_ring,keep-an);
   plj110mdl_saved=1;plj110mdl_saved_total=tot;
   printf("PLJ110 MDLOG: save -> %d in %llu ms\n",plj110mdl_save_err,plj110mdl_ms()-t0);
  }
  delay(2000);
 }
}
void plj110mdl_start(void){
 static int tried;
 struct plj110md_reg *cc=&plj110md_regs[4];
 if(tried||!plj110md_nc||!plj110md_ap||!cc->in_lk||cc->ap_off+4*64>PLJ110MD_NC_SIZE)return;
 for(unsigned k=0;k<plj110md_ncr;k++)if(plj110md_crs[k].id==1)plj110mdl_data=plj110md_cmap[k];
 if(!plj110mdl_data)return;
 uint32_t h=cc->ap_off;
 uint64_t rawpa=0;for(unsigned k=0;k<plj110md_ncr;k++)if(plj110md_crs[k].id==1&&plj110md_crs[k].sz>0x100000)rawpa=plj110md_crs[k].pa+0x100000;
 if(plj110md_m32(h+0x20)!=0xddbbccaau||plj110md_m32(h+0x1c)!=0x1100ffeeu)return; /* MD has not claimed the CCB yet */
 tried=1;
 vm_offset_t va=0;
 if(kmem_alloc(kernel_map,&va,PLJ110MDL_RING,KMA_DATA|KMA_ZERO,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS){
  plj110mdl_ring_size=64u<<20;va=0;
  if(kmem_alloc(kernel_map,&va,PLJ110MDL_RING,KMA_DATA|KMA_ZERO,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS){printf("PLJ110 MDLOG: ring alloc failed\n");return;}
 }
 plj110mdl_ring=(uint8_t *)va;
 if(rawpa&&plj110md_regs[5].size){
  plj110mdl_raw=(volatile uint8_t *)ml_io_map_unmappable((vm_offset_t)rawpa,plj110md_regs[5].size,0x6u /* VM_WIMG_WCOMB */);
  plj110mdl_raw_size=plj110mdl_raw?plj110md_regs[5].size:0;
 }
 printf("PLJ110 MDLOG: RAW DHL pa %llx size %x mapped %d\n",rawpa,plj110md_regs[5].size,plj110mdl_raw!=NULL);
 thread_t t;
 if(kernel_thread_start(plj110mdl_thread,NULL,&t)==KERN_SUCCESS){thread_deallocate(t);plj110mdl_running=1;}
}
void plj110mdl_report(void){
 static unsigned n;if((n++%3))return; /* every ~9 s */
 printf("PLJ110 MDLOG: captured %llu bytes (desc %llu raw %llu inline %llu badent %llu) pages %llu/%llu/%llu/%llu bad %llu full-seen %llu splm-rx %u ul-err %u mark %llu saved %d err %d\n",
  plj110mdl_total,plj110mdl_desc,plj110mdl_rawbytes,plj110mdl_inline,plj110mdl_badent,plj110mdl_pages[0],plj110mdl_pages[1],plj110mdl_pages[2],plj110mdl_pages[3],plj110mdl_bad,plj110mdl_full,plj110mdl_splm_rx,plj110mdl_ul_err,plj110mdl_mark_total,plj110mdl_saved,plj110mdl_save_err);
}
void plj110_md_log_mark(const char *what){
 if(!plj110mdl_running||plj110mdl_mark_ms)return;
 plj110mdl_mark_ms=plj110mdl_ms();plj110mdl_mark_total=plj110mdl_total;
 printf("PLJ110 MDLOG: mark %s at stream offset %llu\n",what,plj110mdl_total);
}

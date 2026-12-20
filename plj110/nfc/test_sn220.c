#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "sn220_transport.h"
/* NCI 2.0 as the r2193 SN220T answered: CORE_RESET_RSP 40 00 01 00,
 * CORE_RESET_NTF 60 00 0a 02 ... (13B), CORE_INIT_RSP */
static uint8_t rsp[3][16]={{0x40,0,1,0},
  {0x60,0,10,2,0,0x20,0,0,0,0,0,0,0},{0x40,1,1,0}};
static uint8_t init_cmd[8]; static unsigned init_len;
static int rd_idx, ven_seq[8], ven_n;
static unsigned delays[16]; static int delay_n;
static int ven(void*c,int l){(void)c;ven_seq[ven_n++]=l;return 0;}
static int irq(void*c){(void)c;return 1;}
static int wr(void*c,const uint8_t*b,unsigned n){(void)c;assert(n>=3&&b[0]==0x20);
 if(b[1]==1&&n<=sizeof(init_cmd)){memcpy(init_cmd,b,n);init_len=n;}return 0;}
static int rd(void*c,uint8_t*b,unsigned n){
 (void)c; static unsigned off;
 if(n==3){memcpy(b,rsp[rd_idx],3);off=3;return 0;}
 memcpy(b,rsp[rd_idx]+off,n);rd_idx++;return 0;}
static void dly(void*c,unsigned ms){(void)c;delays[delay_n++]=ms;}
int main(void){
 /* live-DT constants (live.dtb /aliases i2c14, nq@28 nxp,sn-nci) */
 assert(SN220_I2C14_BASE==0x162c0000u && SN220_I2C14_APDMA_BASE==0x16510000u);
 assert(SN220_I2C14_SCL_GPIO==182u && SN220_I2C14_SDA_GPIO==183u);
 assert(SN220_I2C14_GATE_REG==0x16300e00u && SN220_I2C14_GATE_BIT==0x8u);
 assert(SN220_I2C_ADDR==0x28 && SN220_GPIO_IRQ==213 && SN220_GPIO_VEN==19);
 assert(SN220_VEN_WAIT_MS==20 && SN220_RESET_RSP_DELAY_MS==10);
 struct sn220_io io={0,ven,irq,wr,rd,dly}; unsigned stage=0;
 assert(sn220_bringup(&io,&stage)==SN220_OK && stage==4);
 /* NCI 2.0 CORE_INIT carries two feature bytes */
 assert(init_len==5 && init_cmd[2]==2 && init_cmd[3]==0 && init_cmd[4]==0);
 /* Android VEN sequence 1->0->1, 20ms edges, then 10ms rsp flush */
 assert(ven_n==3 && ven_seq[0]==1 && ven_seq[1]==0 && ven_seq[2]==1);
 assert(delay_n==4 && delays[0]==20 && delays[1]==20 && delays[2]==20
        && delays[3]==10);
 printf("sn220 ok\n"); return 0;}

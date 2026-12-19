#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "sn220_transport.h"
static uint8_t rsp[2][8]={{0x40,0,1,0},{0x40,1,1,0}};
static int rd_idx, ven_seq[4], ven_n;
static int ven(void*c,int l){(void)c;ven_seq[ven_n++]=l;return 0;}
static int irq(void*c){(void)c;return 1;}
static int wr(void*c,const uint8_t*b,unsigned n){(void)c;assert(n>=3&&b[0]==0x20);return 0;}
static int rd(void*c,uint8_t*b,unsigned n){
 (void)c; static unsigned off;
 if(n==3){memcpy(b,rsp[rd_idx],3);off=3;return 0;}
 memcpy(b,rsp[rd_idx]+off,n);rd_idx++;return 0;}
static void dly(void*c,unsigned ms){(void)c;(void)ms;}
int main(void){
 /* live-DT constants (live.dtb /aliases i2c14, nq@28 nxp,sn-nci) */
 assert(SN220_I2C14_BASE==0x162c0000u && SN220_I2C14_APDMA_BASE==0x16510000u);
 assert(SN220_I2C14_SCL_GPIO==182u && SN220_I2C14_SDA_GPIO==183u);
 assert(SN220_I2C14_GATE_REG==0x16300e00u && SN220_I2C14_GATE_BIT==0x8u);
 assert(SN220_I2C_ADDR==0x28 && SN220_GPIO_IRQ==213 && SN220_GPIO_VEN==19);
 struct sn220_io io={0,ven,irq,wr,rd,dly}; unsigned stage=0;
 assert(sn220_bringup(&io,&stage)==SN220_OK && stage==4);
 assert(ven_n==2 && ven_seq[0]==0 && ven_seq[1]==1);
 printf("sn220 ok\n"); return 0;}

#include <stdio.h>
#include <assert.h>
#include "../kernel/src/bsd/dev/plj110_nfc_i2c14.h"
int main(void){
  assert(PLJ110NFC_ADDR94==0x94 && PLJ110NFC_LTIMING==0x2c && PLJ110NFC_HS==0x30);
  assert(PLJ110NFC_SDA==0x3c && PLJ110NFC_MIS==0x90 && PLJ110NFC_IO==0x34);
  assert((PLJ110NFC_STAT_ACKERR|PLJ110NFC_STAT_HS_NACK)==6); /* errno=6 */
  assert(plj110nfc_slave_reg(0x28,0)==0x50 && plj110nfc_slave_reg(0x28,1)==0x51);
  assert(plj110nfc_source_hz(0,0)==26000000 && plj110nfc_source_hz(0,1)==0);
  assert(plj110nfc_source_hz(4,0)==0);
  assert(plj110nfc_source_hz(1,96u*16384u)==2496000000ULL/20);
  struct plj110nfc_timing t;
  const uint64_t srcs[]={26000000,124800000,249600000,312000000,100000000};
  for(unsigned i=0;i<sizeof(srcs)/sizeof(srcs[0]);i++){
    assert(plj110nfc_timing_make(srcs[i],&t));
    uint32_t r=plj110nfc_timing_rate(srcs[i],&t);
    assert(r && r<=98000);
  }
  struct plj110nfc_timing zero={0,0,0,0,0,0,0,0};
  assert(plj110nfc_timing_rate(26000000,&zero)==0); /* r2175 timing=0 */
  assert(PLJ110NFC_VEN_WAIT_MS==20 && PLJ110NFC_XFER_TIMEOUT_MS==50);
  printf("i2c14 ok\n"); return 0;
}

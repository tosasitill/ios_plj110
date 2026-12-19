#include "nci.h"
#include <assert.h>
#include <stdio.h>
int main(void){uint8_t b[16];size_t n=nci_core_reset(b);
 assert(n==4&&b[0]==0x20&&b[1]==0&&b[2]==1&&b[3]==0);
 n=nci_core_init(b);assert(n==3&&b[0]==0x20&&b[1]==1);
 uint8_t r[4]={0x40,0,1,0};assert(nci_is_rsp(r,4,0,0));
 puts("nci ok");return 0;}

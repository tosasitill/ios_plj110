#pragma once
#include <stdint.h>
#include <stddef.h>
#define NCI_HDR 3
static inline size_t nci_cmd(uint8_t gid,uint8_t oid,const uint8_t*p,uint8_t n,uint8_t*out){
 out[0]=0x20|gid; out[1]=oid; out[2]=n;
 for(int i=0;i<n;i++)out[3+i]=p[i];
 return 3+n;
}
static inline size_t nci_core_reset(uint8_t*out){uint8_t p=0;return nci_cmd(0,0,&p,1,out);}
static inline size_t nci_core_init(uint8_t*out){return nci_cmd(0,1,0,0,out);}
/* NCI 2.0 CORE_INIT_CMD: two feature-enable bytes (libnfc-nci sends 00 00). */
static inline size_t nci2_core_init(uint8_t*out){const uint8_t f[2]={0,0};return nci_cmd(0,1,f,2,out);}
static inline int nci_is_rsp(const uint8_t*b,size_t n,uint8_t gid,uint8_t oid){
 return n>=3 && b[0]==(0x40|gid) && b[1]==oid;
}
static inline int nci_is_ntf(const uint8_t*b,size_t n,uint8_t gid,uint8_t oid){
 return n>=3 && b[0]==(0x60|gid) && b[1]==oid;
}

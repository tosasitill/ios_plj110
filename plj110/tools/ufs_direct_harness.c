/* Host-only modeled UFSHCI for the KERNEL copy of the UFS transport
 * (plj110/kernel/src/bsd/dev/plj110_ufs), covering P1 read-only direct DMA:
 * scattered caller-buffer segments, bounce fallback, and bounce pre-clean
 * removal. The shim copy keeps its own harness (ufs_harness.c). Not a PHY,
 * link, SMMU or cache emulator: sync/direct_sync only count bytes, and the
 * device model copies through the PRDT exactly as programmed. */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <assert.h>
#include "ufs_ro.h"

#define DMA_PA 0x140100000ULL
#define ARENA_BYTES 0x200000U
#define ARENA_PAGE 16384U
#define ARENA_PAGES (ARENA_BYTES / ARENA_PAGE)
#define ARENA_PA_BASE 0x200000000ULL

static struct {
 uint32_t regs[256]; uint64_t clock; int mode; /* 1 seg-fail 2 bad-sum 3 timeout 4 contiguous */
 unsigned writes, commands, forbidden;
 uint8_t dma[PLJ110U_DMA_SIZE] __attribute__((aligned(16384)));
 uint8_t device_dma[PLJ110U_DMA_SIZE];
 uint8_t arena[ARENA_BYTES] __attribute__((aligned(16384)));
 uint8_t disk[0x200000]; size_t disk_size; uint64_t blocks;
 struct plj110u_host host;
 uint64_t sync_data_pre, sync_data_post, direct_sync_pre, direct_sync_post;
 uint64_t last_prdt_pa0; unsigned last_prdt_count;
} fake;

static uint32_t little(const uint8_t *p){return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static uint32_t big(const uint8_t *p){return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3];}
static void put(uint8_t *p,uint32_t v){for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(v>>(8*i));}
static void putbig(uint8_t *p,uint32_t v){for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(v>>(24-8*i));}

/* Scattered physical layout: page i lives at permuted slot (i*37)%128. */
static uint64_t arena_pa(unsigned page)
{ return ARENA_PA_BASE + (uint64_t)(fake.mode==4 ? page : (page*37)%ARENA_PAGES) * ARENA_PAGE; }
static uint8_t *pa_to_ptr(uint64_t pa)
{
 if(pa>=DMA_PA && pa<DMA_PA+PLJ110U_DMA_SIZE) return fake.device_dma+(pa-DMA_PA);
 for(unsigned i=0;i<ARENA_PAGES;i++) {
  uint64_t base=arena_pa(i);
  if(pa>=base && pa<base+ARENA_PAGE) return fake.arena+i*ARENA_PAGE+(pa-base);
 }
 return NULL;
}

static uint32_t read32(void *c,unsigned o){(void)c;return fake.regs[o/4];}
static void write32(void *c,unsigned o,uint32_t v)
{
 (void)c; fake.writes++;
 if(o==0x20){fake.regs[o/4]&=~v;return;}
 if(o==0x5c){if(fake.mode!=3)fake.regs[0x58/4]&=v;return;}
 if(o!=0x24&&o!=0x50&&o!=0x54&&o!=0x58&&o!=0x60){fake.forbidden++;return;}
 fake.regs[o/4]=v; if(o!=0x58||!v)return;
 fake.commands++; if(fake.mode==3)return; /* doorbell never clears */
 uint8_t *tr=fake.device_dma,*cmd=tr+0x1000,*response=tr+0x1200,*prdt=tr+PLJ110U_PRDT_OFFSET;
 uint8_t *cdb=cmd+16; uint32_t bytes=big(cmd+12); unsigned lun=cmd[2];
 unsigned prds=little(tr+28)&0xffff;
 fake.last_prdt_count=prds;
 fake.last_prdt_pa0=prds?little(prdt)|(uint64_t)little(prdt+4)<<32:0;
 uint64_t total=0;
 for(unsigned i=0;i<prds;i++) total+=little(prdt+i*16+12)+1;
 if(total!=bytes||(bytes&&!prds)){fake.forbidden++;return;}
 memset(response,0,512); response[0]=0x21; response[2]=(uint8_t)lun; response[3]=cmd[3]; put(tr+8,0);
 if(cdb[0]==0x12){ /* inquiry: 36 bytes through bounce */
  uint8_t *data=pa_to_ptr(fake.last_prdt_pa0);
  if(!data){fake.forbidden++;return;}
  memset(data,0,36); memcpy(data+8,"PLJ110 DIRECT TEST              ",28);
 }else if(cdb[0]==0x9e){
  uint8_t *data=pa_to_ptr(fake.last_prdt_pa0);
  if(!data){fake.forbidden++;return;}
  uint64_t last=fake.blocks-1;
  putbig(data,(uint32_t)(last>>32)); putbig(data+4,(uint32_t)last); putbig(data+8,4096);
 }else if(cdb[0]==0x28||cdb[0]==0x88||cdb[0]==0x2a||cdb[0]==0x8a){
  int iswrite=cdb[0]==0x2a||cdb[0]==0x8a;
  uint64_t lba=(cdb[0]==0x28||cdb[0]==0x2a)?big(cdb+2):(uint64_t)big(cdb+2)<<32|big(cdb+6);
  if(lba*4096>fake.disk_size||bytes>fake.disk_size-lba*4096){response[7]=2;}
  else {
   uint32_t done=0;
   for(unsigned i=0;i<prds;i++) {
    uint64_t pa=little(prdt+i*16)|(uint64_t)little(prdt+i*16+4)<<32;
    uint32_t len=little(prdt+i*16+12)+1;
    /* A segment may span arena pages only when physically contiguous;
     * copy page-piece by page-piece through the PA map. */
    while(len) {
     uint8_t *ptr=pa_to_ptr(pa);
     if(!ptr){fake.forbidden++;return;}
     uint32_t room=(uint32_t)(ARENA_PAGE-(pa&(ARENA_PAGE-1)));
     if(pa>=DMA_PA&&pa<DMA_PA+PLJ110U_DMA_SIZE)room=len;
     uint32_t take=len<room?len:room;
     if(iswrite)memcpy(fake.disk+lba*4096+done,ptr,take);
     else memcpy(ptr,fake.disk+lba*4096+done,take);
     pa+=take; done+=take; len-=take;
    }
   }
  }
 }else if(cdb[0]!=0x35&&cdb[0]!=0){fake.forbidden++;return;}
 fake.regs[0x58/4]=0; fake.regs[0x20/4]|=1;
}
static void syncbuf(void *c,unsigned o,size_t n,int to_cpu)
{
 (void)c; assert(o<=PLJ110U_DMA_SIZE && n<=PLJ110U_DMA_SIZE-o);
 if(o==PLJ110U_DATA_OFFSET){ if(to_cpu)fake.sync_data_post+=n; else fake.sync_data_pre+=n; }
 if(to_cpu)memcpy(fake.dma+o,fake.device_dma+o,n);
 else memcpy(fake.device_dma+o,fake.dma+o,n);
}
/* Mirror of the kernel adapter's translation over the arena. */
static int direct_segments(void *c,const void *dst,uint32_t bytes,struct plj110u_segment *segs,unsigned max,unsigned *count)
{
 (void)c; *count=0;
 if(fake.mode==1)return -1;
 const uint8_t *p=dst;
 if(p<fake.arena||p+bytes>fake.arena+ARENA_BYTES)return -1;
 uint32_t remaining=bytes; uintptr_t off=(uintptr_t)(p-fake.arena);
 while(remaining) {
  unsigned page=(unsigned)(off/ARENA_PAGE), page_off=(unsigned)(off%ARENA_PAGE);
  uint32_t take=remaining<ARENA_PAGE-page_off?remaining:ARENA_PAGE-page_off;
  uint64_t pa=arena_pa(page)+page_off; uint32_t piece=take;
  while(piece) {
   if(*count&&segs[*count-1].pa+segs[*count-1].bytes==pa&&segs[*count-1].bytes<PLJ110U_PRD_SIZE) {
    uint32_t room=PLJ110U_PRD_SIZE-segs[*count-1].bytes;
    uint32_t add=piece<room?piece:room;
    segs[*count-1].bytes+=add; pa+=add; piece-=add;
   }else{
    if(*count>=max)return -1;
    uint32_t add=piece<PLJ110U_PRD_SIZE?piece:PLJ110U_PRD_SIZE;
    segs[*count].pa=pa; segs[*count].bytes=add; (*count)++; pa+=add; piece-=add;
   }
  }
  off+=take; remaining-=take;
 }
 if(fake.mode==2&&*count)segs[0].bytes-=64; /* corrupt sum: must fall back */
 return *count?0:-1;
}
static void direct_sync(void *c,uint64_t pa,size_t n,int to_cpu)
{
 (void)c; (void)pa;
 if(to_cpu)fake.direct_sync_post+=n; else fake.direct_sync_pre+=n;
}
static uint64_t now(void *c){(void)c;return fake.clock;}
static void delay(void *c,unsigned us){(void)c;fake.clock+=us;}

void test_reset(void)
{
 memset(&fake,0,sizeof(fake));
 fake.regs[0]=1U<<24; fake.regs[2]=0x400;
 fake.regs[0x24/4]=0x777; fake.regs[0x30/4]=3; fake.regs[0x34/4]=1;
 fake.regs[0x50/4]=0x90000000; fake.regs[0x60/4]=1;
 fake.blocks=512;
}
void test_mode(int n){fake.mode=n;}
unsigned test_commands(void){return fake.commands;}
unsigned test_forbidden(void){return fake.forbidden;}
uint8_t *test_arena(void){return fake.arena;}
int test_open(int direct)
{
 struct plj110u_io io={.read32=read32,.write32=write32,.sync=syncbuf,.now_us=now,
  .delay_us=delay,.direct_segments=direct_segments,.direct_sync=direct_sync};
 int e=plj110u_open(&fake.host,&io,fake.dma,DMA_PA,1);
 if(!e)fake.host.direct_enabled=direct!=0;
 return e;
}
int test_capacity(unsigned lun){return plj110u_capacity(&fake.host,lun);}
int test_inquiry(unsigned lun,void *out,size_t n){return plj110u_inquiry(&fake.host,lun,out,n);}
int test_read(unsigned lun,uint64_t lba,uint32_t count,void *out)
{return plj110u_read(&fake.host,lun,lba,count,out);}
void test_disk(const void *data,size_t n,uint64_t blocks)
{assert(n<=sizeof(fake.disk));memcpy(fake.disk,data,n);fake.disk_size=n;fake.blocks=blocks;}
int test_image_mapped(unsigned lun,const struct plj110u_partition *p,const struct plj110u_extent *map,
 size_t n,uint64_t blocks,uint64_t offset,void *out,size_t length)
{return plj110u_image_read_mapped(&fake.host,lun,p,map,n,blocks,offset,out,length);}
int test_bind_write(unsigned lun,const struct plj110u_partition *p,const struct plj110u_extent *m,size_t n,uint64_t blocks)
{return plj110u_bind_extent_writes(&fake.host,lun,p,m,n,blocks);}
int test_write_image(uint64_t offset,const void *src,size_t n)
{return plj110u_image_write(&fake.host,offset,src,n);}
void test_disk_copy(void *out,size_t size){assert(size<=sizeof(fake.disk));memcpy(out,fake.disk,size);}
uint64_t test_direct_cmds(void){return fake.host.io_direct_commands;}
uint64_t test_direct_bytes(void){return fake.host.io_direct_bytes;}
uint64_t test_bounce_read_cmds(void){return fake.host.io_bounce_read_commands;}
uint64_t test_fallbacks(void){return fake.host.io_direct_fallbacks;}
uint64_t test_sync_data_pre(void){return fake.sync_data_pre;}
uint64_t test_sync_data_post(void){return fake.sync_data_post;}
uint64_t test_direct_sync_pre(void){return fake.direct_sync_pre;}
uint64_t test_direct_sync_post(void){return fake.direct_sync_post;}
uint64_t test_last_prdt_pa0(void){return fake.last_prdt_pa0;}
unsigned test_last_prdt_count(void){return fake.last_prdt_count;}
unsigned test_poisoned(void){return fake.host.poisoned;}

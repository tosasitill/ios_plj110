/* PLJ110 native extent-backed UFS root. Media-read-only first implementation.
 * Direct-LK shim initializes MT6993; kernel only attaches to a ready, idle,
 * coherent host with existing SMMU bypass. Default-on late scaling never resets
 * the controller/PHY and retains its shared VCORE/high-clock prerequisites.
 * Source transport is shared with tested PLJ110 shim, isolated from plj110_ufs.c.
 */
#if defined(ARM64_BOARD_CONFIG_PLJ110)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <miscfs/devfs/devfs.h>
#include <kern/locks.h>
#include <kern/clock.h>
extern int plj110_arg(const char *name, int def);
#include <kern/thread.h>
#include <sys/kernel.h>
#include <machine/machine_routines.h>
#include <arm/caches_internal.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <arm64/plj110_early.h>
#include <libkern/libkern.h>
#include "plj110_ufs/ufs_ro.h"
#include "plj110_ufs/ufs_hs.h"
#include "plj110_ufs/ufs_platform.h"
#include "plj110_ufs/sha256.h"
extern ppnum_t pmap_find_phys(pmap_t,addr64_t);
extern vm_offset_t ml_io_map(vm_offset_t,vm_size_t);
#define PLJ110_EXT_MAX 16384U
static struct {
 struct plj110u_host host;
 struct plj110u_partition partition;
 struct plj110u_extent extents[PLJ110_EXT_MAX];
 unsigned extent_count;
 uint64_t bytes,header_bytes;
 uint8_t header_sha[32],volume_uuid[8];
 vm_offset_t hci,smmu,wdt,dma;
 uint64_t dma_pa,frequency;
 uint64_t read_calls,read_bytes,read_us,report_at;
 int bmajor,cmajor;
 unsigned sector;
 dev_t device;
 bool ready,failed,writable,mutable;
 uint64_t write_bytes,write_calls,write_us,lock_wait_us;
 unsigned write_trace_count;
 uint64_t class_bytes[4][2], class_report_us;
} xu;
/* APFS container window (2026-11-28, plj110_apfs=1). A second pinned+immutable
 * file in userdata, mapped by /chosen plj110-ufs-apfs-{bytes,extents} and listed
 * exactly in plj110-ufs-protected-extents. Reads go through the root host with
 * the window's own extent map; writes use a bookkeeping copy of the root host
 * bound to the window's extents only (same pattern as the disk log). Never
 * initializes hardware and never touches the root window. */
#define PLJ110_APFS_EXT_MAX 8192U
static struct {
 struct plj110u_host host;
 struct plj110u_extent extents[PLJ110_APFS_EXT_MAX];
 unsigned count;
 uint64_t bytes;
 bool ready,failed,writable;
} xa;
static LCK_GRP_DECLARE(plj110ufs_grp,"plj110_ufs");
static LCK_MTX_DECLARE(plj110ufs_lock,&plj110ufs_grp);
static uint8_t header_data[65536];
static int high_platform_check(void *);
static void pet(void){if(xu.wdt)*(volatile uint32_t *)(xu.wdt+8)=0x1971;}
static uint32_t read32(void *ctx,unsigned off){(void)ctx;return *(volatile uint32_t *)(xu.hci+off);}
static void write32(void *ctx,unsigned off,uint32_t value)
{(void)ctx;*(volatile uint32_t *)(xu.hci+off)=value;__asm__ volatile("dsb sy":::"memory");}
static uint64_t counter(void){uint64_t ticks;__asm__ volatile("mrs %0,cntpct_el0":"=r"(ticks));return ticks;}
static uint64_t now_us(void *ctx)
{(void)ctx;uint64_t ticks=counter();return ticks/xu.frequency*1000000+(ticks%xu.frequency)*1000000/xu.frequency;}
static void delay_us(void *ctx,unsigned us)
{
 (void)ctx;uint64_t start=counter(),ticks=xu.frequency*us/1000000;
 pet();while(counter()-start<ticks)__asm__ volatile("yield");
}
static void sync_dma(void *ctx,unsigned off,size_t bytes,int cpu)
{
 (void)ctx;
 if(off>PLJ110U_DMA_SIZE||bytes>PLJ110U_DMA_SIZE-off)panic("PLJ110 UFS DMA sync bounds");
 if(cpu)flush_dcache64(xu.dma_pa+off,(unsigned)bytes,TRUE);
 else clean_dcache64(xu.dma_pa+off,(unsigned)bytes,TRUE);
 __asm__ volatile("dsb sy":::"memory");
}
/* Direct-read segments: translate the caller's kernel buffer page by page,
 * merging physically contiguous runs and capping each PRD at 256 KiB. Any
 * page the kernel pmap cannot resolve (non-kernel VA) falls back to bounce;
 * the buffer stays mapped by the caller (buf_map / media descriptor) for the
 * whole synchronous command under the transport mutex. */
static int direct_segments(void *ctx,const void *dst,uint32_t bytes,struct plj110u_segment *segs,unsigned max,unsigned *count)
{
 (void)ctx;*count=0;
 uintptr_t va=(uintptr_t)dst;uint32_t remaining=bytes;
 while(remaining) {
  unsigned page_off=(unsigned)(va&(PAGE_SIZE-1));
  uint32_t take=remaining<PAGE_SIZE-page_off?remaining:(uint32_t)(PAGE_SIZE-page_off);
  ppnum_t ppn=pmap_find_phys(kernel_pmap,(addr64_t)(va&~(uintptr_t)(PAGE_SIZE-1)));
  if(!ppn)return -1;
  uint64_t pa=ptoa_64(ppn)+page_off;uint32_t piece=take;
  while(piece) {
   if(*count&&segs[*count-1].pa+segs[*count-1].bytes==pa&&segs[*count-1].bytes<PLJ110U_PRD_SIZE) {
    uint32_t room=PLJ110U_PRD_SIZE-segs[*count-1].bytes;
    uint32_t add=piece<room?piece:room;
    segs[*count-1].bytes+=add;pa+=add;piece-=add;
   }else {
    if(*count>=max)return -1;
    uint32_t add=piece<PLJ110U_PRD_SIZE?piece:PLJ110U_PRD_SIZE;
    segs[*count].pa=pa;segs[*count].bytes=add;(*count)++;pa+=add;piece-=add;
   }
  }
  va+=take;remaining-=take;
 }
 return *count?0:-1;
}
static void direct_sync(void *ctx,uint64_t pa,size_t bytes,int cpu)
{
 (void)ctx;(void)cpu;
 /* Both directions flush (clean+invalidate): before DMA it drops dirty lines
  * whose writeback would clobber device data; after DMA it drops any line
  * refilled while the device owned the buffer. No memcpy remains. */
 flush_dcache64(pa,(unsigned)bytes,TRUE);
 __asm__ volatile("dsb sy":::"memory");
}
static int prop(DTEntry node,const char *key,void *out,unsigned length)
{
 const void *p=NULL;unsigned n=0;
 if(SecureDTGetProperty(node,key,&p,&n)!=kSuccess||n!=length)return EINVAL;
 memcpy(out,p,n);return 0;
}
static int manifest(void)
{
 DTEntry chosen;uint64_t abi[6],part[2];uint8_t guid[16];const void *runs=NULL;unsigned bytes=0;
 if(SecureDTLookupEntry(NULL,"/chosen",&chosen)!=kSuccess||
    prop(chosen,"plj110-ufs-native-ready",abi,sizeof(abi))||abi[0]!=1||abi[1]!=0x16810000||
    abi[2]!=0x5000||abi[3]!=0x14900000||abi[4]!=0x63||abi[5]!=1||
    prop(chosen,"plj110-ufs-root-bytes",&xu.bytes,sizeof(xu.bytes))||!xu.bytes||(xu.bytes&4095)||
    xu.bytes>(64ULL<<30)||prop(chosen,"plj110-ufs-root-partition",part,sizeof(part))||
    prop(chosen,"plj110-ufs-root-guid",guid,sizeof(guid))||
    prop(chosen,"plj110-ufs-root-header-sha256",xu.header_sha,32)||
    prop(chosen,"plj110-ufs-root-header-bytes",&xu.header_bytes,8)||xu.header_bytes!=sizeof(header_data)||
    prop(chosen,"plj110-ufs-root-volume-uuid",xu.volume_uuid,8)||
    SecureDTGetProperty(chosen,"plj110-ufs-root-extents",&runs,&bytes)!=kSuccess||!bytes||
    bytes%sizeof(struct plj110u_extent)||bytes/sizeof(struct plj110u_extent)>PLJ110_EXT_MAX)return EINVAL;
 xu.partition.first=part[0];xu.partition.count=part[1];memcpy(xu.partition.guid,guid,16);
 xu.extent_count=bytes/sizeof(struct plj110u_extent);memcpy(xu.extents,runs,bytes);
 if(plj110u_extent_validate(xu.extents,xu.extent_count,xu.bytes/4096,xu.partition.count))return EINVAL;
 return 0;
}
static int bopen(dev_t dev,int flags,int type,struct proc *p)
{(void)dev;(void)type;(void)p;return (!xu.ready||xu.failed)?ENXIO:((flags&FWRITE)&&!xu.writable)?EROFS:0;}
static int bclose(dev_t dev,int flags,int type,struct proc *p)
{(void)dev;(void)flags;(void)type;(void)p;return 0;}
static void strategy(buf_t bp)
{
 /* Snapshot only while holding the transport mutex; console output must
  * not serialize unrelated root/modem/log requests behind UART/USB. */
 struct {
  bool ready,classes;
  uint64_t read_bytes,read_calls,read_us,write_bytes,write_calls,write_us;
  uint64_t commands,rd,wr,device_us,command_us,max_us,lock_us,polls,range_steps;
  uint64_t direct_cmds,direct_bytes,bounce_read_cmds,direct_fallbacks;
  uint64_t class_bytes[4][2];
 } report={0};
 unsigned failed_ocs=0,failed_phase=0;
 int error=0;caddr_t address=NULL;uint32_t count=buf_count(bp);bool trace_write=false;uint64_t traced_bytes=0;buf_setresid(bp,count);
 bool reading=buf_flags(bp)&B_READ;
 /* buf vnode is valid until biodone; VSWAP is authoritative, executor isn't.
  * Categories are exclusive: swap / other page IO / named vnode / no vnode. */
 vnode_t io_vnode=buf_vnode(bp);
 unsigned io_class=io_vnode && vnode_isswap(io_vnode)?0:
     (buf_flags(bp)&B_PAGEIO)?1:io_vnode?2:3;
 if(!reading&&!xu.writable){error=EROFS;goto done;}
 if(!xu.ready||xu.failed){error=ENXIO;goto done;}
 daddr64_t block=buf_blkno(bp);
 if(block<0||(uint64_t)block>UINT64_MAX/xu.sector){error=EINVAL;goto done;}
 uint64_t offset=(uint64_t)block*xu.sector;
 if(offset>xu.bytes||count>xu.bytes-offset){error=EINVAL;goto done;}
 if(!count)goto done;
 if(buf_map(bp,&address)){error=EIO;goto done;}
 uint64_t lock_start=now_us(NULL);
 lck_mtx_lock(&plj110ufs_lock);xu.lock_wait_us+=now_us(NULL)-lock_start;
 if(xu.failed){lck_mtx_unlock(&plj110ufs_lock);buf_unmap(bp);error=ENXIO;goto done;}
 pet();uint64_t started=now_us(NULL);
 int result=reading?plj110u_image_read_mapped(&xu.host,2,&xu.partition,xu.extents,xu.extent_count,xu.bytes/4096,offset,address,count):
                    plj110u_image_write(&xu.host,offset,address,count);
 if(!result)xu.class_bytes[io_class][reading?0:1]+=count;
 if(reading){xu.read_us+=now_us(NULL)-started;xu.read_calls++;if(!result)xu.read_bytes+=count;}
 else if(!result){xu.write_us+=now_us(NULL)-started;xu.write_calls++;xu.write_bytes+=count;
  if(xu.write_trace_count<32 && xu.write_bytes>=((uint64_t)xu.write_trace_count+1)*(64ULL<<20)){xu.write_trace_count++;trace_write=true;traced_bytes=xu.write_bytes;}
 }
 /* P0 decomposition capture: one report after 4MiB, then once per 16MiB of
  * reads (was 64MiB; console dropped the lines before they were ever seen).
  * No per-read log. */
 if(xu.read_bytes>=xu.report_at) {
  report.ready=true;
  report.read_bytes=xu.read_bytes;report.read_calls=xu.read_calls;report.read_us=xu.read_us;
  report.write_bytes=xu.write_bytes;report.write_calls=xu.write_calls;report.write_us=xu.write_us;
  report.commands=xu.host.io_commands;report.rd=xu.host.io_read_bytes;report.wr=xu.host.io_write_bytes;
  report.device_us=xu.host.io_device_us;report.command_us=xu.host.io_total_us;
  report.max_us=xu.host.io_max_device_us;report.lock_us=xu.lock_wait_us;
  report.polls=xu.host.io_poll_count;report.range_steps=xu.host.io_write_range_steps;
  report.direct_cmds=xu.host.io_direct_commands;report.direct_bytes=xu.host.io_direct_bytes;
  report.bounce_read_cmds=xu.host.io_bounce_read_commands;report.direct_fallbacks=xu.host.io_direct_fallbacks;
  xu.report_at=xu.read_bytes+(16ULL<<20);
  uint64_t report_us=now_us(NULL);
  if(report_us-xu.class_report_us>=10000000) {
   xu.class_report_us=report_us;report.classes=true;
   memcpy(report.class_bytes,xu.class_bytes,sizeof(report.class_bytes));
  }
 }
 if(result) {
  error=EIO;failed_ocs=xu.host.last_ocs;failed_phase=xu.host.failure_phase;
  if(xu.host.poisoned)xu.failed=true;
 }else buf_setresid(bp,0);
 lck_mtx_unlock(&plj110ufs_lock);buf_unmap(bp);
 if(result)printf("PLJ110 UFS %s failed status=%d offset=0x%llx count=%u OCS=%u phase=%u\n",
    reading?"read":"write",result,offset,count,failed_ocs,failed_phase);
 if(report.ready) {
  printf("PLJ110 UFS IO: bytes=%llu calls=%llu io_us=%llu KiB/s=%llu (includes DMA/CPU, excludes console)\n",
    report.read_bytes,report.read_calls,report.read_us,
    report.read_us?report.read_bytes*1000000/report.read_us/1024:0);
  printf("PLJ110 UFS detail: cmds=%llu rd=%llu wr=%llu device_us=%llu command_us=%llu cpu_us=%llu max_device_us=%llu lock_us=%llu\n",
    report.commands,report.rd,report.wr,report.device_us,report.command_us,
    report.command_us>report.device_us?report.command_us-report.device_us:0,report.max_us,report.lock_us);
  printf("PLJ110 UFS CPU: polls=%llu write_range_steps=%llu write_calls=%llu write_bytes=%llu write_us=%llu avg_cmd_bytes=%llu direct_cmds=%llu direct_bytes=%llu bounce_read_cmds=%llu direct_fallbacks=%llu\n",
    report.polls,report.range_steps,report.write_calls,report.write_bytes,report.write_us,
    report.commands?(report.rd+report.wr)/report.commands:0,
    report.direct_cmds,report.direct_bytes,report.bounce_read_cmds,report.direct_fallbacks);
  if(report.classes)printf("PLJ110 IO CLASS bytes: swap=%llu/%llu page=%llu/%llu vnode=%llu/%llu unknown=%llu/%llu (read/write, root only)\n",
    report.class_bytes[0][0],report.class_bytes[0][1],report.class_bytes[1][0],report.class_bytes[1][1],
    report.class_bytes[2][0],report.class_bytes[2][1],report.class_bytes[3][0],report.class_bytes[3][1]);
 }
 if(trace_write){
  const char *vname=io_vnode?vnode_getname(io_vnode):NULL;
  printf("PLJ110 WRITE VNODE: class=%u flags=%08x name=%s offset=%llu count=%u\n",
    io_class,buf_flags(bp),vname?vname:"(none)",offset,count);
  if(vname)vnode_putname(vname);
  char exec[32]={0},ownername[32]={0};proc_t owner=buf_proc(bp);int ownerpid=owner?proc_pid(owner):-1;
  proc_selfname(exec,sizeof(exec));if(ownerpid>=0)proc_name(ownerpid,ownername,sizeof(ownername));
  printf("PLJ110 WRITE TRACE root_bytes=%llu offset=%llu count=%u executor=%s executor_pid=%d buf_owner=%s buf_owner_pid=%d (executor may be a flusher)\n",traced_bytes,offset,count,exec,proc_selfpid(),ownerpid>=0?ownername:"unknown",ownerpid);
 }
 done:if(error)buf_seterror(bp,error);buf_biodone(bp);
}
static int ioctl_common(u_long command,caddr_t data,int character)
{
 uint32_t *u=(uint32_t *)data;uint64_t *q=(uint64_t *)data;
 switch(command) {
 case DKIOCGETBLOCKSIZE:*u=xu.sector;return 0;
 case DKIOCSETBLOCKSIZE:
  if(character)return ENODEV;
  if(*u<512||*u>4096||(*u&(*u-1)))return EINVAL;
  xu.sector=*u;return 0;
 case DKIOCGETPHYSICALBLOCKSIZE:*u=4096;return 0;
 case DKIOCGETBLOCKCOUNT:*q=xu.bytes/xu.sector;return 0;
 case DKIOCISWRITABLE:*u=xu.ready&&xu.writable&&!xu.failed;return 0;
 /* MT6993 UFS is solid-state: HFS must not relocate files as for rotating disks. */
 case DKIOCISSOLIDSTATE:*u=1;return 0;
 case DKIOCSYNCHRONIZE:case DKIOCSYNCHRONIZECACHE: {
  lck_mtx_lock(&plj110ufs_lock);
  /* Late scaling can poison while a caller waits here. Never turn the
   * revoked write gate into a successful readonly/no-op cache flush. */
  if(!xu.ready||xu.failed){lck_mtx_unlock(&plj110ufs_lock);return ENXIO;}
  if(!xu.writable){lck_mtx_unlock(&plj110ufs_lock);return 0;}
  pet();int error=plj110u_sync_image(&xu.host);
  if(xu.host.poisoned)xu.failed=true;
  lck_mtx_unlock(&plj110ufs_lock);return error?EIO:0;
 }
 case DKIOCGETMAXBLOCKCOUNTREAD:*q=xu.host.data_limit/xu.sector;return 0;
 case DKIOCGETMAXBLOCKCOUNTWRITE:*q=xu.writable?xu.host.data_limit/xu.sector:0;return 0;
 case DKIOCGETMAXSEGMENTCOUNTREAD:case DKIOCGETMAXSEGMENTCOUNTWRITE:*q=1;return 0;
 default:return ENOTTY;
 }
}
static int bioctl(dev_t d,u_long c,caddr_t data,int f,struct proc *p)
{(void)d;(void)f;(void)p;return ioctl_common(c,data,0);}
static int cioctl(dev_t d,u_long c,caddr_t data,int f,struct proc *p)
{(void)d;(void)f;(void)p;return ioctl_common(c,data,1);}
static int psize(dev_t d){(void)d;return xu.bytes/xu.sector>INT_MAX?0:(int)(xu.bytes/xu.sector);}
static int rawread(dev_t d,struct uio *u,int f)
{(void)f;return physio(strategy,NULL,d,B_READ,minphys,u,(int)xu.sector);}
static int rawwrite(dev_t d,struct uio *u,int f)
{(void)f;if(!xu.writable)return EROFS;return physio(strategy,NULL,d,B_WRITE,minphys,u,(int)xu.sector);}
static const struct bdevsw bdev={.d_open=bopen,.d_close=bclose,.d_strategy=strategy,.d_ioctl=bioctl,.d_dump=eno_dump,.d_psize=psize,.d_type=D_DISK};
static const struct cdevsw cdev={.d_open=bopen,.d_close=bclose,.d_read=rawread,.d_write=rawwrite,.d_ioctl=cioctl,.d_stop=eno_stop,.d_reset=eno_reset,.d_ttys=NULL,.d_select=eno_select,.d_mmap=eno_mmap,.d_strategy=eno_strat,.d_reserved_1=eno_getc,.d_reserved_2=eno_putc,.d_type=D_DISK};
/* Two gates: explicit ufsrw and the new-file ADT contract. Check every
 * reservation before granting any media write. Old manifests have no gate. */
static int enable_writes(void)
{
 uint32_t requested=0;PE_parse_boot_argn("ufsrw",&requested,sizeof(requested));
 if(!requested)return 0;
 DTEntry chosen;uint64_t contract[2];const void *raw=NULL;unsigned bytes=0;
 if(SecureDTLookupEntry(NULL,"/chosen",&chosen)!=kSuccess||
    prop(chosen,"plj110-ufs-root-write-contract",contract,sizeof(contract))||
    contract[0]!=1||contract[1]!=xu.bytes||
    SecureDTGetProperty(chosen,"plj110-ufs-protected-extents",&raw,&bytes)!=kSuccess||
    !bytes||bytes%16||bytes/16>32768)return EPERM;
 const uint8_t *entries=raw;
 for(unsigned i=0;i<bytes/16;i++) {
  uint64_t p,n;memcpy(&p,entries+i*16,8);memcpy(&n,entries+i*16+8,8);
  if(!n||p>=xu.partition.count||n>xu.partition.count-p)return EPERM;
  for(unsigned j=0;j<xu.extent_count;j++) {
   const struct plj110u_extent *e=&xu.extents[j];
   if(e->part<p+n&&p<e->part+e->count)return EPERM;
  }
 }
 int error=plj110u_bind_extent_writes(&xu.host,2,&xu.partition,xu.extents,xu.extent_count,xu.bytes/4096);
 if(error)return EPERM;
 xu.writable=true;return 0;
}
/* PLJ110 dedicated disk log: source ring copied by a sleepable thread, never from
 * console/IRQ context. Separate preallocated file, same serialized idle host.
 * Does not reset, reboot, mount filesystems or write outside its bound map. */
#define PLJ110_LOG_EXT_MAX 16U
static struct {
 struct plj110u_host host;
 struct plj110u_extent extents[PLJ110_LOG_EXT_MAX];
 unsigned extent_count;
 uint64_t bytes,first,total,seq;
 bool ready,started;
 int channel;
 uint8_t data[65536],header[4096];
} xl;
extern uint32_t plj110_log_copy(uint64_t *,char *,uint32_t);
static void log_put64(uint8_t *p,uint64_t x)
{for(unsigned i=0;i<8;i++)p[i]=(uint8_t)(x>>(i*8));}
static void log_put32(uint8_t *p,uint32_t x)
{for(unsigned i=0;i<4;i++)p[i]=(uint8_t)(x>>(i*8));}
static int log_flush_locked(void)
{
 if(!xl.ready||!xu.ready||xu.failed)return 0;
 uint64_t capacity=xl.bytes-4096;bool changed=false;int error=0;
 for(unsigned round=0;round<64;round++) {
  uint64_t next=xl.total;
  uint32_t n=plj110_log_copy(&next,(char *)xl.data,sizeof(xl.data));
  if(!n)break;
  uint64_t start=next-n;
  if(start!=xl.total)xl.first=start;
  size_t first=(size_t)(capacity-start%capacity);if(first>n)first=n;
  error=plj110u_image_write(&xl.host,4096+start%capacity,xl.data,first);
  if(!error&&first<n)error=plj110u_image_write(&xl.host,4096,xl.data+first,n-first);
  if(error)break;
  xl.total=next;if(xl.total-xl.first>capacity)xl.first=xl.total-capacity;
  changed=true;
 }
 if(!error&&changed) {
  /* Publish a new cursor only after payload reaches the device. */
  error=plj110u_sync_image(&xl.host);
  if(!error) {
   bzero(xl.header,sizeof(xl.header));memcpy(xl.header,"PLJ110UFSLOG",8);
   log_put32(xl.header+8,1);log_put32(xl.header+12,4096);
   log_put64(xl.header+16,capacity);log_put64(xl.header+24,xl.first);
   log_put64(xl.header+32,xl.total);log_put64(xl.header+40,++xl.seq);
   log_put32(xl.header+48,plj110u_crc32(0,xl.header,48));
   error=plj110u_image_write(&xl.host,0,xl.header,sizeof(xl.header));
   if(!error)error=plj110u_sync_image(&xl.host);
  }
 }
 if(error) {
  xl.ready=false;
  if(xl.host.poisoned){xu.host.poisoned=1;xu.failed=true;}
 }
 return error;
}
void plj110_ufs_log_flush(void)
{
 if(!xl.ready)return;
 lck_mtx_lock(&plj110ufs_lock);pet();int error=log_flush_locked();lck_mtx_unlock(&plj110ufs_lock);
 if(error)printf("PLJ110 disk log: stopped errno=%d OCS=%u phase=%u\n",error,xl.host.last_ocs,xl.host.failure_phase);
}
static void log_thread(void *argument,wait_result_t result)
{
 (void)argument;(void)result;
 while(xl.ready) {
  plj110_ufs_log_flush();
  (void)tsleep(&xl.channel,PZERO,"plj110disklog",hz*2);
 }
}
static int log_prepare(void)
{
 DTEntry chosen;uint64_t bytes=0;const void *raw=NULL;unsigned n=0;
 if(!xu.writable||SecureDTLookupEntry(NULL,"/chosen",&chosen)!=kSuccess||
    prop(chosen,"plj110-ufs-log-bytes",&bytes,8))return 0; /* Sidecar is opt-in. */
 if(bytes<(128U<<10)||bytes>(16U<<20)||(bytes&4095)||
    SecureDTGetProperty(chosen,"plj110-ufs-log-extents",&raw,&n)!=kSuccess||
    !n||n%sizeof(struct plj110u_extent)||n/sizeof(struct plj110u_extent)>PLJ110_LOG_EXT_MAX)return EINVAL;
 xl.bytes=bytes;xl.extent_count=n/sizeof(struct plj110u_extent);memcpy(xl.extents,raw,n);
 if(plj110u_extent_validate(xl.extents,xl.extent_count,bytes/4096,xu.partition.count))return EINVAL;
 for(unsigned i=0;i<xl.extent_count;i++) {
  const struct plj110u_extent *a=&xl.extents[i];
  for(unsigned j=0;j<xu.extent_count;j++) {
   const struct plj110u_extent *b=&xu.extents[j];
   if(a->part<b->part+b->count&&b->part<a->part+a->count)return EPERM;
  }
 }
 const void *protected=NULL;unsigned protected_bytes=0;
 if(SecureDTGetProperty(chosen,"plj110-ufs-protected-extents",&protected,&protected_bytes)!=kSuccess||
    !protected_bytes||protected_bytes%16||protected_bytes/16>32768)return EINVAL;
 for(unsigned j=0;j<protected_bytes/16;j++) {
  uint64_t p,count;memcpy(&p,(const uint8_t *)protected+j*16,8);memcpy(&count,(const uint8_t *)protected+j*16+8,8);
  if(!count||p>=xu.partition.count||count>xu.partition.count-p)return EPERM;
  for(unsigned i=0;i<xl.extent_count;i++) {
   const struct plj110u_extent *a=&xl.extents[i];
   /* Root's exclusion list contains the exact sidecar extents as well. */
   if(p==a->part&&count==a->count)continue;
   if(a->part<p+count&&p<a->part+a->count)return EPERM;
  }
 }
 /* Copy transport bookkeeping, not controller ownership. Both views use the
  * same DMA aperture and mutex. No plj110u_open/close/list programming is done. */
 xl.host=xu.host;xl.host.write_enabled=0;
 int error=plj110u_bind_extent_writes(&xl.host,2,&xu.partition,xl.extents,xl.extent_count,bytes/4096);
 if(error)return EINVAL;
 xl.ready=true;return 0;
}
static void log_start(void)
{
 if(!xl.ready||xl.started)return;
 xl.started=true;
 printf("PLJ110 disk log: dedicated %llu KiB, %u extents, flush every2s, no automatic reset\n",xl.bytes/1024,xl.extent_count);
 /* Capture the early boot ring before root mounting can fail. */
 plj110_ufs_log_flush();
 thread_t thread;
 if(kernel_thread_start(log_thread,NULL,&thread)==KERN_SUCCESS)thread_deallocate(thread);
 else printf("PLJ110 disk log: periodic thread unavailable; explicit flush remains enabled\n");
}

static int initialize(void)
{
 if(!plj110_early_is()||manifest())return ENXIO;
 __asm__ volatile("mrs %0,cntfrq_el0":"=r"(xu.frequency));if(!xu.frequency)return ENXIO;
 xu.hci=ml_io_map(0x16810000,0x5000);xu.smmu=ml_io_map(0x14900000,0x1000);xu.wdt=ml_io_map(0x1c010000,PAGE_SIZE);
 if(!xu.hci||!xu.smmu||!xu.wdt)return ENOMEM;
 uint32_t cr0=*(volatile uint32_t *)(xu.smmu+0x20),ack=*(volatile uint32_t *)(xu.smmu+0x24),gbpa=*(volatile uint32_t *)(xu.smmu+0x44);
 if((cr0&1)||(ack&1)||(gbpa&((1U<<31)|(1U<<20)))){printf("PLJ110 UFS: DMA bypass changed cr0=%x ack=%x gbpa=%x\n",cr0,ack,gbpa);return ENXIO;}
 if((read32(0,0x34)&1)==0||(read32(0,0x30)&3)!=3||read32(0,0x58)||read32(0,0x78)||read32(0,0x60)&1){printf("PLJ110 UFS: no ready idle shim handoff\n");return ENXIO;}
 if((read32(0,0x2308)&3)!=3)return ENXIO;
 if(kmem_alloc_contig(kernel_map,&xu.dma,PLJ110U_DMA_SIZE,PAGE_MASK,0,0,KMA_DATA|KMA_ZERO|KMA_PERMANENT,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS)return ENOMEM;
 ppnum_t first=pmap_find_phys(kernel_pmap,(addr64_t)xu.dma);if(!first)return ENOMEM;
 xu.dma_pa=ptoa_64(first);
 for(unsigned off=0;off<PLJ110U_DMA_SIZE;off+=PAGE_SIZE)
  if(ptoa_64(pmap_find_phys(kernel_pmap,(addr64_t)(xu.dma+off)))!=xu.dma_pa+off)return ENOMEM;
 struct plj110u_io io={.context=NULL,.read32=read32,.write32=write32,.sync=sync_dma,
  .now_us=now_us,.delay_us=delay_us,.direct_segments=direct_segments,.direct_sync=direct_sync,
  .platform_check=high_platform_check};
 int result=plj110u_open(&xu.host,&io,(void *)xu.dma,xu.dma_pa,1);
 if(result){printf("PLJ110 UFS: native attach failed %d\n",result);return ENXIO;}
 /* Full 2 MiB bounce window (8 PRDs) by default; plj110_ufs_xfer_kb=1024
  * restores the previous cap. Invalid input never silently rounds up. */
 int xfer_kb=plj110_arg("plj110_ufs_xfer_kb",PLJ110U_DEFAULT_DATA_SIZE/1024);
 if(xfer_kb<64||xfer_kb>2048||(xfer_kb&(xfer_kb-1)))return EINVAL;
 xu.host.data_limit=(uint32_t)xfer_kb*1024;
 /* P1 read-only direct DMA default-on; plj110_ufs_direct=0 rolls back to
  * bounce+memcpy for every read. Writes always bounce. Armed only after
  * initialize completes (below), so GPT/header verification reads stay on
  * the proven bounce path and first direct reads are strategy/media. */
 int direct_wanted=plj110_arg("plj110_ufs_direct",1)!=0;
 printf("PLJ110 UFS transport: max_xfer=%u KiB PRD_max=%u KiB slots=1 short_poll=2us bounce retained on timeout direct_read=%s\n",
    xu.host.data_limit/1024,PLJ110U_PRD_SIZE/1024,direct_wanted?"on":"off (plj110_ufs_direct=0)");
 int require_hs=0;
 if((require_hs=plj110_arg("plj110_ufs_hs",1))==1){
  struct plj110u_hs_state hs={0};uint32_t pa[6]={0};
  int mode_error=plj110u_hs_read(&io,&hs,pa);
  printf("PLJ110 UFS LINK: status=%d mode=0x%x TX_G%u RX_G%u TX_lanes=%u RX_lanes=%u series=%u\n",
    mode_error,pa[0],pa[1],pa[2],pa[3],pa[4],pa[5]);
  if(mode_error||!plj110u_hs_valid(pa))return ENXIO;
 }
 struct plj110u_partition expected=xu.partition,actual;
 if(plj110u_capacity(&xu.host,2)||plj110u_gpt_find(&xu.host,2,"userdata",&actual)||actual.first!=expected.first||actual.count!=expected.count||memcmp(actual.guid,expected.guid,16))return ENXIO;
 xu.partition=actual;
 if(plj110u_image_read(&xu.host,2,&xu.partition,xu.extents,xu.extent_count,xu.bytes/4096,0,header_data,sizeof(header_data)))return EIO;
 struct sha256 hash;uint8_t digest[32];sha256_init(&hash);sha256_update(&hash,header_data,sizeof(header_data));sha256_final(&hash,digest);
 DTEntry chosen;const void *write_contract=NULL;unsigned contract_bytes=0;
 if(SecureDTLookupEntry(NULL,"/chosen",&chosen)!=kSuccess)return EINVAL;
 if(SecureDTGetProperty(chosen,"plj110-ufs-root-write-contract",&write_contract,&contract_bytes)==kSuccess) {
  uint64_t contract[2];if(contract_bytes!=sizeof(contract))return EINVAL;
  memcpy(contract,write_contract,sizeof(contract));
  if(contract[0]!=1||contract[1]!=xu.bytes)return EINVAL;
  xu.mutable=true;
 }
 if((!xu.mutable&&memcmp(digest,xu.header_sha,32))||memcmp(header_data+1128,xu.volume_uuid,8))return EINVAL;
 uint32_t block=(uint32_t)header_data[1064]<<24|(uint32_t)header_data[1065]<<16|(uint32_t)header_data[1066]<<8|header_data[1067];
 uint32_t blocks=(uint32_t)header_data[1068]<<24|(uint32_t)header_data[1069]<<16|(uint32_t)header_data[1070]<<8|header_data[1071];
 /* 2026-11-10: a mutable root may carry an appended extension file (manifest
  * extension_policy); the HFS stays at its old size until plj110_rootgrow=1 runs
  * hfs_extendfs. Read-only roots still require an exact match. */
 const uint64_t fs_bytes=(uint64_t)block*blocks;
 if(header_data[1024]!='H'||(header_data[1025]!='X'&&header_data[1025]!='+')||!fs_bytes||
    (xu.mutable?fs_bytes>xu.bytes:fs_bytes!=xu.bytes))return EINVAL;
 if(fs_bytes!=xu.bytes)printf("PLJ110 UFS NATIVE ROOT: HFS %llu MiB on a %llu MiB device (extension not yet grown into; plj110_rootgrow=1)\n",fs_bytes>>20,xu.bytes>>20);
 int write_error=enable_writes();if(write_error){printf("PLJ110 UFS: write contract rejected errno=%d\n",write_error);return write_error;}
 xu.sector=512;xu.bmajor=bdevsw_add(-1,&bdev);if(xu.bmajor<0)return ENXIO;
 xu.cmajor=cdevsw_add_with_bdev(-1,&cdev,xu.bmajor);if(xu.cmajor<0)return ENXIO;
 xu.device=makedev(xu.bmajor,0);xu.report_at=4ULL<<20;
 xu.host.direct_enabled=direct_wanted!=0;xu.ready=true;
 int log_error=log_prepare();if(log_error){printf("PLJ110 disk log contract rejected errno=%d\n",log_error);xu.ready=false;return log_error;}
 devfs_make_node(xu.device,DEVFS_BLOCK,UID_ROOT,GID_OPERATOR,xu.writable?0640:0440,"ufsroot0");
 devfs_make_node(makedev(xu.cmajor,0),DEVFS_CHAR,UID_ROOT,GID_OPERATOR,xu.writable?0640:0440,"rufsroot0");
 printf("PLJ110 UFS NATIVE ROOT: LUN2, %llu MiB, %u extents, 512-byte sectors, %s; DMA=0x%llx\n",xu.bytes>>20,xu.extent_count,xu.writable?"read-write (dedicated extent copy)":"read-only",xu.dma_pa);
 int high=plj110_arg("ug",PLJ110U_DEFAULT_HIGH_GEAR);
 if(high==4||high==5)printf("PLJ110 UFS HIGH: requested G%d, pending late DVFSRC setup (shim remains G3)\n",high);
 else if(high)printf("PLJ110 UFS HIGH: invalid ug=%d; high scaling disabled\n",high);
 /* The legacy plj110_ufs_init path exits early on PLJ110. Start input here,
  * once the native root has completed initialization and threads are usable. */
 extern void plj110_touch_init_ext(void);
 plj110_touch_init_ext();
 extern void plj110_torch_init(void);
 plj110_torch_init();
 extern void plj110_camera_init(void);
 plj110_camera_init();
 extern void plj110_vdec_init(void);
 plj110_vdec_init();
 extern void plj110_vcp_boot_init(void);
 plj110_vcp_boot_init();
 extern void plj110_vdec_bringup(void);
 plj110_vdec_bringup();
 extern void plj110_vcp_probe_init(void);
 plj110_vcp_probe_init();
 extern void plj110_microphone_init(void);
 plj110_microphone_init();
 extern void plj110_haptic_init(void);
 plj110_haptic_init();
 extern void plj110_nfc_init(void);
 plj110_nfc_init();
 return 0;
}
/* Read-only query; never initializes hardware from an exec path. */
boolean_t plj110_ufs_root_writable(void)
{
 return xu.ready && xu.writable && !xu.failed;
}
boolean_t plj110_ufs_root_active(void)
{
 return xu.ready && !xu.failed;
}

/* APFS P0 media accessors for the IOKit storage publication
 * (iokit/Kernel/arm/PLJ110Storage.cpp). Byte-granular transport over
 * the same host/extents the strategy path uses, under the same mutex
 * and with the same ready/failed/writable gating; poison still marks
 * the device failed. The BSD block device above is unaffected. */
/* window 0 = root extent window, window 1 = APFS container window. */
static bool media_window_ok(unsigned window)
{
 if(!xu.ready||xu.failed)return false;
 if(window==0)return true;
 return window==1&&xa.ready&&!xa.failed;
}
static void media_poison_check(struct plj110u_host *host)
{
 if(host->poisoned||xu.host.poisoned){xu.host.poisoned=1;xu.failed=true;xa.failed=true;}
}
int plj110_media_info(unsigned window,uint64_t *bytes,int *writable)
{
 if(!media_window_ok(window))return ENXIO;
 if(bytes)*bytes=window?xa.bytes:xu.bytes;
 if(writable)*writable=(window?xa.writable:xu.writable)?1:0;
 return 0;
}
static struct {
 uint64_t rd_calls,rd_bytes,rd_us,rd_max_us;
 uint64_t wr_calls,wr_bytes,wr_us,wr_max_us;
 uint64_t sync_calls,sync_us,sync_max_us;
 uint64_t lock_wait_us,report_at_us;
} xm;
static bool media_report_take(uint64_t now,typeof(xm) *snap)
{
 if(now<xm.report_at_us)return false;
 if(!xm.rd_calls&&!xm.wr_calls&&!xm.sync_calls)return false;
 *snap=xm;bzero(&xm,sizeof(xm));xm.report_at_us=now+5000000ULL;
 return true;
}
static void media_report_print(const typeof(xm) *s)
{
 printf("PLJ110 MEDIA IO(5s): rd=%llu/%lluKiB/%lluus(max=%llu) wr=%llu/%lluKiB/%lluus(max=%llu) sync=%llu/%lluus(max=%llu) lock=%lluus\n",
  s->rd_calls,s->rd_bytes>>10,s->rd_us,s->rd_max_us,
  s->wr_calls,s->wr_bytes>>10,s->wr_us,s->wr_max_us,
  s->sync_calls,s->sync_us,s->sync_max_us,s->lock_wait_us);
}
int plj110_media_read(unsigned window,uint64_t offset,void *data,size_t length)
{
 if(!media_window_ok(window))return ENXIO;
 uint64_t size=window?xa.bytes:xu.bytes;
 if(!data||offset>size||length>size-offset)return EINVAL;
 if(!length)return 0;
 uint64_t l0=now_us(NULL);
 lck_mtx_lock(&plj110ufs_lock);
 uint64_t t0=now_us(NULL);xm.lock_wait_us+=t0-l0;
 if(!media_window_ok(window)){lck_mtx_unlock(&plj110ufs_lock);return ENXIO;}
 pet();
 int result=window?
  plj110u_image_read_mapped(&xu.host,2,&xu.partition,xa.extents,xa.count,xa.bytes/4096,offset,data,length):
  plj110u_image_read_mapped(&xu.host,2,&xu.partition,xu.extents,xu.extent_count,xu.bytes/4096,offset,data,length);
 uint64_t t1=now_us(NULL),dt=t1-t0;
 xm.rd_calls++;xm.rd_bytes+=length;xm.rd_us+=dt;if(dt>xm.rd_max_us)xm.rd_max_us=dt;
 typeof(xm) snap;bool emit=media_report_take(t1,&snap);
 media_poison_check(&xu.host);
 lck_mtx_unlock(&plj110ufs_lock);
 if(emit)media_report_print(&snap);
 return result?EIO:0;
}
int plj110_media_write(unsigned window,uint64_t offset,const void *data,size_t length)
{
 if(!media_window_ok(window))return ENXIO;
 uint64_t size=window?xa.bytes:xu.bytes;
 if(!data||offset>size||length>size-offset)return EINVAL;
 if(!(window?xa.writable:xu.writable))return EROFS;
 if(!length)return 0;
 uint64_t l0=now_us(NULL);
 lck_mtx_lock(&plj110ufs_lock);
 uint64_t t0=now_us(NULL);xm.lock_wait_us+=t0-l0;
 if(!media_window_ok(window)){lck_mtx_unlock(&plj110ufs_lock);return ENXIO;}
 pet();
 struct plj110u_host *host=window?&xa.host:&xu.host;
 int result=plj110u_image_write(host,offset,data,length);
 uint64_t t1=now_us(NULL),dt=t1-t0;
 xm.wr_calls++;xm.wr_bytes+=length;xm.wr_us+=dt;if(dt>xm.wr_max_us)xm.wr_max_us=dt;
 typeof(xm) snap;bool emit=media_report_take(t1,&snap);
 media_poison_check(host);
 lck_mtx_unlock(&plj110ufs_lock);
 if(emit)media_report_print(&snap);
 return result?EIO:0;
}
int plj110_media_sync(unsigned window)
{
 if(!media_window_ok(window))return ENXIO;
 if(!(window?xa.writable:xu.writable))return 0;
 uint64_t l0=now_us(NULL);
 lck_mtx_lock(&plj110ufs_lock);
 uint64_t t0=now_us(NULL);xm.lock_wait_us+=t0-l0;
 if(!media_window_ok(window)){lck_mtx_unlock(&plj110ufs_lock);return ENXIO;}
 struct plj110u_host *host=window?&xa.host:&xu.host;
 pet();int error=plj110u_sync_image(host);
 uint64_t t1=now_us(NULL),dt=t1-t0;
 xm.sync_calls++;xm.sync_us+=dt;if(dt>xm.sync_max_us)xm.sync_max_us=dt;
 typeof(xm) snap;bool emit=media_report_take(t1,&snap);
 media_poison_check(host);
 lck_mtx_unlock(&plj110ufs_lock);
 if(emit)media_report_print(&snap);
 return error?EIO:0;
}
int plj110_ufs_rootdev_ext(dev_t *device)
{
 if(xu.failed)return ENXIO;
 if(!xu.ready) {
  int error=initialize();
  if(error) {
   xu.failed=true;
   int stopped=plj110u_close(&xu.host);
   printf("PLJ110 UFS native root init failed errno=%d OCS=%u phase=%u cleanup=%d; DMA allocation retained\n",error,xu.host.last_ocs,xu.host.failure_phase,stopped);
   return error;
  }
 }
 log_start();
 /* APFS P0: optionally publish the extent window as an IOKit block
  * storage device so IOStorageFamily can attach an IOMedia (the APFS
  * container scheme matches on IOMedia). Gated by plj110_iomedia=1,
  * default off: the publication runs after the BSD root is fully
  * initialized, and the rd=/mountroot path above and below is
  * unchanged whether or not it runs. */
 if(plj110_arg("plj110_iomedia",0)) {
  extern void plj110_storage_publish(void);
  plj110_storage_publish();
 }
 /* APFS on userdata: publish the separate container window (never the
  * root window) when plj110_apfs=1. Any contract failure leaves the window
  * unpublished; the root path is unaffected either way. */
 if(plj110_arg("plj110_apfs",0)) {
  extern int plj110_apfs_prepare(void);
  extern void plj110_storage_publish_window(unsigned window);
  if(plj110_apfs_prepare()==0)plj110_storage_publish_window(1);
 }
 *device=xu.device;return 0;
}
#endif

/* Dedicated mailbox slices are read-only to XNU. Host writes are restricted to
 * pinned extents and occur only while Android owns the controller. */
#include "plj110_update_map.h"
static bool plj110_update_map_ready;
int plj110_update_read(uint64_t offset, void *data, size_t length)
{
 if(!xu.ready || xu.failed || !data || offset>PLJ110_UPDATE_BLOCKS*4096 ||
    length>PLJ110_UPDATE_BLOCKS*4096-offset)return EINVAL;
 lck_mtx_lock(&plj110ufs_lock);
 int error=0;
 if(!plj110_update_map_ready) {
 error=plj110u_extent_validate(plj110_update_extents,sizeof(plj110_update_extents)/sizeof(plj110_update_extents[0]),PLJ110_UPDATE_BLOCKS,xu.partition.count);
 DTEntry chosen;const void *raw=NULL;unsigned bytes=0;
 if(!error && (SecureDTLookupEntry(NULL,"/chosen",&chosen)!=kSuccess ||
    SecureDTGetProperty(chosen,"plj110-ufs-protected-extents",&raw,&bytes)!=kSuccess || bytes%16))error=EINVAL;
 for(unsigned i=0;!error && i<sizeof(plj110_update_extents)/sizeof(plj110_update_extents[0]);i++) {
  const struct plj110u_extent *a=&plj110_update_extents[i];bool reserved=false;
  for(unsigned j=0;j<xu.extent_count;j++) {
   const struct plj110u_extent *b=&xu.extents[j];
   if(a->part<b->part+b->count && b->part<a->part+a->count){error=EPERM;break;}
  }
  for(unsigned j=0;!error && j<bytes/16;j++) {
   uint64_t p,n;memcpy(&p,(const uint8_t*)raw+j*16,8);memcpy(&n,(const uint8_t*)raw+j*16+8,8);
   if(p==a->part && n==a->count){reserved=true;continue;}
   if(a->part<p+n && p<a->part+a->count){error=EPERM;break;}
  }
  if(!reserved)error=EPERM;
 }
 if(!error)plj110_update_map_ready=true;
 }
 if(!error){pet();error=plj110u_image_read_mapped(&xu.host,2,&xu.partition,plj110_update_extents,sizeof(plj110_update_extents)/sizeof(plj110_update_extents[0]),PLJ110_UPDATE_BLOCKS,offset,data,length);}
 if(xu.host.poisoned)xu.failed=true;
 lck_mtx_unlock(&plj110ufs_lock);
 return error?EIO:0;
}

/* Optional independent BBFW reservation. Its map is in the same frozen ADT as
 * the root map, is excluded from root/log/plugin writes, and has NO write API.
 * File names and content hashes are a separate built-in consumer manifest. */
#define PLJ110_BBFW_EXT_MAX 256U
static struct {
 struct plj110u_extent extents[PLJ110_BBFW_EXT_MAX];
 unsigned count;
 uint64_t bytes,payload;
 bool ready;
} xbf;
static int bbfw_map_prepare(void)
{
 DTEntry chosen;const void *raw=NULL,*reserved=NULL;unsigned bytes=0,reserved_bytes=0;
 if(SecureDTLookupEntry(NULL,"/chosen",&chosen)!=kSuccess||
    prop(chosen,"plj110-ufs-bbfw-bytes",&xbf.bytes,8)||
    prop(chosen,"plj110-ufs-bbfw-payload-bytes",&xbf.payload,8))return ENOENT;
 if(xbf.bytes<4096||xbf.bytes>(96ULL<<20)||(xbf.bytes&4095)||xbf.payload<16||xbf.payload>xbf.bytes||
    SecureDTGetProperty(chosen,"plj110-ufs-bbfw-extents",&raw,&bytes)!=kSuccess||!bytes||
    bytes%sizeof(struct plj110u_extent)||bytes/sizeof(struct plj110u_extent)>PLJ110_BBFW_EXT_MAX||
    SecureDTGetProperty(chosen,"plj110-ufs-protected-extents",&reserved,&reserved_bytes)!=kSuccess||
    !reserved_bytes||reserved_bytes%16||reserved_bytes/16>32768)return EINVAL;
 xbf.count=bytes/sizeof(struct plj110u_extent);memcpy(xbf.extents,raw,bytes);
 if(plj110u_extent_validate(xbf.extents,xbf.count,xbf.bytes/4096,xu.partition.count))return EINVAL;
 for(unsigned i=0;i<xbf.count;i++){
  const struct plj110u_extent *a=&xbf.extents[i];bool found=false;
  for(unsigned j=0;j<xu.extent_count;j++){
   const struct plj110u_extent *b=&xu.extents[j];
   if(a->part<b->part+b->count&&b->part<a->part+a->count)return EPERM;
  }
  for(unsigned j=0;j<sizeof(plj110_update_extents)/sizeof(plj110_update_extents[0]);j++){
   const struct plj110u_extent *b=&plj110_update_extents[j];
   if(a->part<b->part+b->count&&b->part<a->part+a->count)return EPERM;
  }
  for(unsigned j=0;j<xl.extent_count;j++){
   const struct plj110u_extent *b=&xl.extents[j];
   if(a->part<b->part+b->count&&b->part<a->part+a->count)return EPERM;
  }
  for(unsigned j=0;j<reserved_bytes/16;j++){
   uint64_t p,n;memcpy(&p,(const uint8_t *)reserved+j*16,8);memcpy(&n,(const uint8_t *)reserved+j*16+8,8);
   if(!n||p>=xu.partition.count||n>xu.partition.count-p)return EINVAL;
   if(p==a->part&&n==a->count){found=true;continue;}
   if(a->part<p+n&&p<a->part+a->count)return EPERM;
  }
  if(!found)return EPERM;
 }
 xbf.ready=true;return 0;
}
int plj110_bbfw_read(uint64_t offset,void *data,size_t length)
{
 if(!xu.ready||xu.failed||!data||length>256u*1024u)return EINVAL;
 lck_mtx_lock(&plj110ufs_lock);
 int error=xbf.ready?0:bbfw_map_prepare();
 if(!error&&(offset>xbf.payload||length>xbf.payload-offset))error=EINVAL;
 if(!error){pet();if(plj110u_image_read_mapped(&xu.host,2,&xu.partition,xbf.extents,xbf.count,xbf.bytes/4096,offset,data,length))error=EIO;}
 if(xu.host.poisoned)xu.failed=true;
 lck_mtx_unlock(&plj110ufs_lock);return error;
}

/* APFS container window contract. Called once, after the root window is
 * ready, with the controller already owned. Validates the frozen map against
 * every other reservation, then (only if the root itself is writable) binds a
 * write view to exactly these extents. Refuses to publish unless block 0 of
 * the window is an APFS container superblock. */
static bool overlaps(const struct plj110u_extent *a,uint64_t p,uint64_t n)
{return a->part<p+n&&p<a->part+a->count;}
static int apfs_prepare_locked(void)
{
 DTEntry chosen;const void *raw=NULL,*reserved=NULL;unsigned n=0,rn=0;uint64_t bytes=0;
 if(SecureDTLookupEntry(NULL,"/chosen",&chosen)!=kSuccess||prop(chosen,"plj110-ufs-apfs-bytes",&bytes,8))return ENOENT;
 if(bytes<(64ULL<<20)||bytes>(64ULL<<30)||(bytes&4095)||
    SecureDTGetProperty(chosen,"plj110-ufs-apfs-extents",&raw,&n)!=kSuccess||!n||
    n%sizeof(struct plj110u_extent)||n/sizeof(struct plj110u_extent)>PLJ110_APFS_EXT_MAX||
    SecureDTGetProperty(chosen,"plj110-ufs-protected-extents",&reserved,&rn)!=kSuccess||
    !rn||rn%16||rn/16>32768)return EINVAL;
 xa.count=n/sizeof(struct plj110u_extent);memcpy(xa.extents,raw,n);xa.bytes=bytes;
 if(plj110u_extent_validate(xa.extents,xa.count,bytes/4096,xu.partition.count))return EINVAL;
 for(unsigned i=0;i<xa.count;i++){
  const struct plj110u_extent *a=&xa.extents[i];bool found=false;
  for(unsigned j=0;j<xu.extent_count;j++)if(overlaps(a,xu.extents[j].part,xu.extents[j].count))return EPERM;
  for(unsigned j=0;j<xl.extent_count;j++)if(overlaps(a,xl.extents[j].part,xl.extents[j].count))return EPERM;
  for(unsigned j=0;j<sizeof(plj110_update_extents)/sizeof(plj110_update_extents[0]);j++)
   if(overlaps(a,plj110_update_extents[j].part,plj110_update_extents[j].count))return EPERM;
  /* The root's exclusion list must carry the exact window extents; any
   * other protected run (bbfw, log, mailbox) must not intersect it. */
  for(unsigned j=0;j<rn/16;j++){
   uint64_t p,c;memcpy(&p,(const uint8_t *)reserved+j*16,8);memcpy(&c,(const uint8_t *)reserved+j*16+8,8);
   if(!c||p>=xu.partition.count||c>xu.partition.count-p)return EINVAL;
   if(p==a->part&&c==a->count){found=true;continue;}
   if(overlaps(a,p,c))return EPERM;
  }
  if(!found)return EPERM;
 }
 pet();
 if(plj110u_image_read_mapped(&xu.host,2,&xu.partition,xa.extents,xa.count,bytes/4096,0,header_data,4096))return EIO;
 if(memcmp(header_data+32,"NXSB",4))return EFTYPE;
 xa.writable=false;
 if(xu.writable){
  xa.host=xu.host;xa.host.write_enabled=0;
  if(plj110u_bind_extent_writes(&xa.host,2,&xu.partition,xa.extents,xa.count,bytes/4096))return EINVAL;
  xa.writable=true;
 }
 return 0;
}
int plj110_apfs_prepare(void)
{
 static bool attempted;
 if(xa.ready)return 0;
 if(attempted||!xu.ready||xu.failed)return ENXIO;
 attempted=true;
 lck_mtx_lock(&plj110ufs_lock);
 int error=xu.failed?ENXIO:apfs_prepare_locked();
 if(xu.host.poisoned)xu.failed=true;
 if(!error&&!xu.failed)xa.ready=true;
 lck_mtx_unlock(&plj110ufs_lock);
 if(error)printf("PLJ110 APFS window: contract rejected errno=%d; not publishing\n",error);
 else printf("PLJ110 APFS window: %llu MiB, %u extents, %s\n",xa.bytes>>20,xa.count,xa.writable?"read-write":"read-only");
 return error;
}

/* Read-only access to a named GPT partition on LUN2 (modem DRDI image for the
 * baseband bring-up). Waits are the caller's job: returns ENXIO until the native
 * root controller is up. Only SCSI READ is issued. */
static const struct plj110u_partition *part_find_locked(const char *name,int *error)
{
 static struct {struct plj110u_partition p;char name[24];} cache[8];
 unsigned slot=0;
 for(;slot<8 && cache[slot].name[0];slot++)if(!strcmp(cache[slot].name,name))break;
 if(slot==8)slot=7;   /* cache full: reuse the last slot */
 if(strcmp(cache[slot].name,name)) {
  struct plj110u_partition p;
  if(xu.host.block_size[2]!=4096 || plj110u_gpt_find(&xu.host,2,name,&p)){*error=ENOENT;return NULL;}
  cache[slot].p=p;strlcpy(cache[slot].name,name,sizeof(cache[slot].name));
 }
 return &cache[slot].p;
}
int plj110_ufs_read_part_ext(const char *name, uint64_t offset, void *data, size_t length)
{
 if(!xu.ready || xu.failed || !name || !data || strlen(name)>=24)return ENXIO;
 lck_mtx_lock(&plj110ufs_lock);
 int error=0;
 pet();
 uint8_t *bounce=xu.host.dma+PLJ110U_DATA_OFFSET;
 const struct plj110u_partition *part=part_find_locked(name,&error);
 if(!error && (offset>part->count*4096ULL || length>part->count*4096ULL-offset))error=EINVAL;
 uint8_t *out=data;
 while(!error && length) {
  uint64_t blk=offset/4096;uint32_t skip=(uint32_t)(offset%4096);
  size_t take=length;if(take>xu.host.data_limit-skip)take=xu.host.data_limit-skip;
  uint32_t nblk=(uint32_t)((skip+take+4095)/4096);
  pet();
  if(plj110u_read(&xu.host,2,part->first+blk,nblk,bounce)){error=EIO;break;}
  size_t n=(size_t)nblk*4096-skip;if(n>length)n=length;
  memcpy(out,bounce+skip,n);out+=n;offset+=n;length-=n;
 }
 if(xu.host.poisoned)xu.failed=true;
 lck_mtx_unlock(&plj110ufs_lock);
 return error;
}

/* Whole-partition read-only copy in kernel memory (modem NV partitions are <= 96 MiB), so the
 * modem FSD answers from RAM instead of queueing behind the root disk (126.txt: a 75 ms stall
 * on the first protect2 access made the MD assert). Returns NULL until the controller is up. */
const void *plj110_ufs_load_part(const char *name, uint64_t *bytes)
{
 static struct {char name[24];void *mem;uint64_t bytes;} loaded[8];
 if(!xu.ready || xu.failed || !name || strlen(name)>=24)return NULL;
 for(unsigned i=0;i<8;i++)if(loaded[i].mem&&!strcmp(loaded[i].name,name)){if(bytes)*bytes=loaded[i].bytes;return loaded[i].mem;}
 unsigned slot=8;
 for(unsigned i=0;i<8;i++)if(!loaded[i].mem){slot=i;break;}
 if(slot==8)return NULL;
 int error=0;uint64_t size=0;
 lck_mtx_lock(&plj110ufs_lock);
 const struct plj110u_partition *part=part_find_locked(name,&error);
 if(part)size=part->count*4096ULL;
 lck_mtx_unlock(&plj110ufs_lock);
 if(!size || size>(256ULL<<20))return NULL;
 vm_offset_t mem=0;
 if(kmem_alloc(kernel_map,&mem,(vm_size_t)size,KMA_DATA|KMA_ZERO,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS)return NULL;
 for(uint64_t off=0;off<size;off+=xu.host.data_limit){
  size_t n=size-off>xu.host.data_limit?xu.host.data_limit:(size_t)(size-off);
  if(plj110_ufs_read_part_ext(name,off,(void *)(mem+off),n)){kmem_free(kernel_map,mem,(vm_size_t)size);return NULL;}
 }
 strlcpy(loaded[slot].name,name,sizeof(loaded[slot].name));loaded[slot].mem=(void *)mem;loaded[slot].bytes=size;
 printf("PLJ110 UFS: loaded partition %s (%llu KiB) into kernel memory\n",name,size>>10);
 if(bytes)*bytes=size;
 return (void *)mem;
}

/* Zeroed kernel memory for the modem file service's write overlay. NULL on failure. */
void *plj110_big_alloc(size_t bytes)
{
 vm_offset_t mem=0;
 if(kmem_alloc(kernel_map,&mem,(vm_size_t)bytes,KMA_DATA|KMA_ZERO,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS)return NULL;
 return (void *)mem;
}

#include "plj110_ufs_high.inc"

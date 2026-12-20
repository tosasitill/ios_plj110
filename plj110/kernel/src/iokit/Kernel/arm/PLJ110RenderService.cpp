/* SPDX-License-Identifier: MIT */
#include "PLJ110RenderKernel.h"
#include "PLJ110RenderMemory.h"
#include "PLJ110Surface.h"
#include "PLJ110RenderPageTable.h"
#include "PLJ110RenderABIv2.h"
#include <IOKit/IOUserClient.h>
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
extern "C" int kernel_sysctlbyname(const char *name,void *oldp,size_t *oldlenp,void *newp,size_t newlen);
extern "C" int plj110_arg(const char *name, int def);
extern "C" int render_v2_copyin(uint64_t uaddr, void *kaddr, size_t len) __asm__("_copyin");
extern "C" uint32_t plj110_render_group_mode(void);        /* PLJ110RenderEngine.inc */
extern "C" uint64_t plj110_render_tiler_heap_limit(void);
#include "PLJ110ScanoutPool.h"   /* Phase 5 scan-out pool (PLJ110Framebuffer.cpp) */
#include <kern/clock.h>
#include <mach/mach_vm.h>
#include <mach/vm_region.h>
#include <vm/vm_map.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
extern "C" vm_map_address_t phystokv(uint64_t pa);
#include <vm/memory_types.h>
extern "C" unsigned int pmap_cache_attributes(ppnum_t pn);
extern "C" int plj110_render_memlimit(task_t owner);
/* A fresh write-combined BO's pages were zero-filled by the VM through the
 * cacheable physical aperture. Whether those lines were written back before
 * the pages turned non-cacheable is not something to rely on: with this
 * allocation the first 3-stream job hung on a sync object (stream 2 WAIT
 * 0xc1000000), consistent with the GPU reading stale DRAM, and a dirty line
 * evicted later would overwrite GPU results. Clean+invalidate every line of
 * the BO's physical pages by DC CIVAC through the physical aperture (the
 * maintenance applies to the PA whatever the alias), not through
 * flush_dcache64, which some XNU configurations compile to a no-op.
 * Afterwards DRAM holds the zeros and no CPU cache holds the pages. */
static bool render_wc_scrub(IOMemoryDescriptor *m,uint64_t bytes) {
 uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
 const uint64_t line=4ULL<<((ctr>>16)&15);
 __asm__ volatile("dsb sy":::"memory");
 for(uint64_t off=0;off<bytes;) {
  IOByteCount span=0;uint64_t pa=m->getPhysicalSegment(off,&span,kIOMemoryMapperNone);
  if(!pa||!span||(pa&(line-1)))return false;
  if(span>bytes-off)span=bytes-off;
  uint64_t va=phystokv(pa);if(!va)return false;
  for(uint64_t at=va;at<va+span;at+=line)__asm__ volatile("dc civac, %0"::"r"(at):"memory");
  off+=span;
 }
 __asm__ volatile("dsb sy":::"memory");
 return true;
}
static const PLJ110RenderEngine *render_engine;
static bool render_published;
extern "C" { int plj110_render_payload_ready=0; }
/* Teardown ownership: live userclient -> retry queue/worker -> released OR
 * quarantine. Lists use the context itself, so allocation failure in free()
 * cannot discard its only pointer. The leaf queue lock is NEVER held across
 * drain, c->lock, owner, MMIO, or resource release. An uncertain context stays
 * reachable in quarantine for this boot and is never blindly retried. */
static IOLock *render_retire_lock;
static PLJ110RenderContext *render_retire_queue,*render_retire_quarantine;
static uint64_t render_retire_pending,render_retire_held,render_retire_released;
static bool render_retire_running;
static void render_context_release(PLJ110RenderContext *c) {
 for(auto &r:c->resources)if(r.memory) {
  if(r.cache_mapping){r.cache_mapping->release();r.cache_mapping=nullptr;}
  if(r.prepared)r.memory->complete(r.memory->getDirection());
  r.memory->release();
 }
 if(c->owner)task_deallocate(c->owner);
 if(c->lock)IOLockFree(c->lock);
 if(c->submit_lock)IOLockFree(c->submit_lock);
 IOFree(c,sizeof(*c));
}
static void render_context_defer(PLJ110RenderContext *c,PLJ110RenderCloseResult result) {
 /* Initialized before service registration; free of a partially initialized
  * client without engine_open uses direct release and needs no queue. */
 const int pid=c->owner?pid_from_task(c->owner):-1;
 const uint32_t attempts=c->retire_attempts;
 uint64_t pending,held;
 IOLockLock(render_retire_lock);
 if(result==PLJ110RenderCloseRetry) {
  const uint32_t delay=attempts<4?250:attempts<8?1000:5000;
  clock_interval_to_deadline(delay,NSEC_PER_MSEC,&c->retire_at);
  c->retire_next=render_retire_queue;render_retire_queue=c;render_retire_pending++;
  IOLockWakeup(render_retire_lock,&render_retire_queue,false);
 }else {
  c->retire_next=render_retire_quarantine;render_retire_quarantine=c;render_retire_held++;
 }
 pending=render_retire_pending;held=render_retire_held;
 IOLockUnlock(render_retire_lock);
 /* The queue owns c now; even logging must use only captured scalars. */
 if(result!=PLJ110RenderCloseRetry||attempts<=1||!(attempts%64))
  IOLog("PLJ110 RENDER RETIRE: pid=%d %s attempts=%u pending=%llu quarantine=%llu;context/prepared resources tracked,no reset\n",
   pid,result==PLJ110RenderCloseRetry?"deferred safe busy":"quarantined uncertain",attempts,pending,held);
}
[[noreturn]] static void render_retire_worker(void *,wait_result_t) {
 for(;;) {
  IOLockLock(render_retire_lock);
  PLJ110RenderContext *c=nullptr;
  for(;;) {
   PLJ110RenderContext **next=nullptr;
   for(auto **p=&render_retire_queue;*p;p=&(*p)->retire_next)
    if(!next||(*p)->retire_at<(*next)->retire_at)next=p;
   if(!next){IOLockSleep(render_retire_lock,&render_retire_queue,THREAD_UNINT);continue;}
   if((*next)->retire_at>mach_absolute_time()) {
    IOLockSleepDeadline(render_retire_lock,&render_retire_queue,(*next)->retire_at,THREAD_UNINT);continue;
   }
   c=*next;*next=c->retire_next;c->retire_next=nullptr;render_retire_pending--;break;
  }
  IOLockUnlock(render_retire_lock);
  /* No queue/context/owner lock while waiting for the async worker. close
   * internally joins c->lock after drain, then owns the whole teardown. */
  if(c->retire_attempts!=UINT32_MAX)c->retire_attempts++;
  PLJ110RenderCloseResult result=render_engine->context_close(c);
  if(result!=PLJ110RenderCloseDone){render_context_defer(c,result);continue;}
  const int pid=c->owner?pid_from_task(c->owner):-1;
  const uint32_t attempts=c->retire_attempts;
  render_context_release(c);
  IOLockLock(render_retire_lock);const uint64_t released=++render_retire_released;IOLockUnlock(render_retire_lock);
  IOLog("PLJ110 RENDER RETIRE: pid=%d released attempts=%u total=%llu;CSG/AS detached before resource release\n",pid,attempts,released);
 }
}
static bool render_retire_start() {
 if(render_retire_running)return true;
 render_retire_lock=IOLockAlloc();if(!render_retire_lock)return false;
 thread_t thread;
 if(kernel_thread_start(render_retire_worker,nullptr,&thread)!=KERN_SUCCESS) {
  IOLockFree(render_retire_lock);render_retire_lock=nullptr;return false;
 }
 thread_deallocate(thread);render_retire_running=true;
 IOLog("PLJ110 RENDER RETIRE: worker ready;safe busy retry,uncertain quarantine,no lost context pointers\n");
 return true;
}
/* Frontend cache scope (rev252bx/by, PLJ110RenderScope). One entry per (task,
 * host address): regs counts registrations (the import is frontend-tracked),
 * refs counts pending command buffers (Acquire) or HoldAll (address 0).
 * Every operation matches by address only (rev252bx matched bytes too, so a
 * length mismatch leaked entries until the table filled; 87.txt). An Acquire of
 * an unknown address creates a placeholder (regs 0) so its Release finds it.
 * Only regs>0 entries may justify a skip; any refs>0 overlap forbids one. A full
 * table refuses (frontend then holds all). Entries go at regs==refs==0 or when
 * the task's scope client closes. */
namespace {
struct RenderScopeEntry { task_t task; uint64_t address,bytes; uint32_t regs,refs; bool used; };
constexpr unsigned render_scope_capacity=1024;
RenderScopeEntry render_scope[render_scope_capacity];
IOLock *render_scope_lock;
uint64_t render_scope_stats[6];   /* registers, refused, unregister misses, placeholders, holds, used now */
IOLock *render_scope_lock_get() {
 if(!render_scope_lock) {
  IOLock *l=IOLockAlloc();
  if(l&&!OSCompareAndSwapPtr(nullptr,l,(void * volatile *)&render_scope_lock))IOLockFree(l);
 }
 return render_scope_lock;
}
IOReturn render_scope_op(task_t task,const PLJ110RenderScopeRequest &q) {
 IOLock *l=render_scope_lock_get();if(!l)return kIOReturnNoMemory;
 if(q.abi!=PLJ110_RENDER_ABI)return kIOReturnBadArgument;
 const bool hold=q.operation==PLJ110ScopeHoldAll||q.operation==PLJ110ScopeReleaseAll;
 if(!hold&&(!q.address||!q.bytes||q.address+q.bytes<q.address))return kIOReturnBadArgument;
 const uint64_t address=hold?0:q.address,bytes=hold?0:q.bytes;
 IOReturn kr=kIOReturnSuccess;
 IOLockLock(l);
 RenderScopeEntry *found=nullptr,*empty=nullptr;
 for(auto &e:render_scope) {
  if(e.used&&e.task==task&&e.address==address){found=&e;break;}
  if(!e.used&&!empty)empty=&e;
 }
 auto create=[&](uint32_t regs,uint32_t refs)->bool {
  if(!empty){render_scope_stats[1]++;return false;}
  *empty={task,address,bytes,regs,refs,true};found=empty;render_scope_stats[5]++;return true;
 };
 auto drop=[&]() {if(found&&!found->regs&&!found->refs){*found={};render_scope_stats[5]--;}};
 switch(q.operation) {
 case PLJ110ScopeRegister:
  render_scope_stats[0]++;
  if(!found){if(!create(1,0))kr=kIOReturnNoResources;break;}
  if(found->regs!=UINT32_MAX)found->regs++;
  if(bytes>found->bytes)found->bytes=bytes;
  break;
 case PLJ110ScopeUnregister:
  if(!found||!found->regs){render_scope_stats[2]++;break;}
  found->regs--;drop();break;
 case PLJ110ScopeAcquire: case PLJ110ScopeHoldAll:
  if(hold)render_scope_stats[4]++;
  if(!found){if(!hold)render_scope_stats[3]++;if(!create(0,1))kr=kIOReturnNoResources;break;}
  if(found->refs!=UINT32_MAX)found->refs++;
  if(bytes>found->bytes)found->bytes=bytes;
  break;
 case PLJ110ScopeRelease: case PLJ110ScopeReleaseAll:
  if(found&&found->refs){found->refs--;drop();}
  break;
 default:kr=kIOReturnBadArgument;
 }
 IOLockUnlock(l);
 return kr;
}
void render_scope_task_gone(task_t task) {
 IOLock *l=render_scope_lock_get();if(!l)return;
 IOLockLock(l);
 for(auto &e:render_scope)if(e.used&&e.task==task){e={};render_scope_stats[5]--;}
 IOLockUnlock(l);
}
}
bool plj110_render_scope_enabled(void) {
 static int on=-1;
 if(on<0){int v=0;on=PE_parse_boot_argn("plj110_cache_scope",&v,sizeof(v))&&v?1:0;}
 return on==1;
}
void plj110_render_scope_stats(uint64_t out[6]) {
 IOLock *l=render_scope_lock_get();if(!l){bzero(out,6*sizeof(uint64_t));return;}
 IOLockLock(l);memcpy(out,render_scope_stats,sizeof(render_scope_stats));IOLockUnlock(l);
}
unsigned plj110_render_scope_snapshot(task_t task,PLJ110RenderScopeView *out,unsigned cap,bool *hold) {
 *hold=false;
 IOLock *l=render_scope_lock_get();if(!l){*hold=true;return 0;}
 unsigned n=0;
 IOLockLock(l);
 /* Once any request was refused (table full), an acquire or HoldAll may have
  * been lost: never skip again this boot. */
 if(render_scope_stats[1])*hold=true;
 for(auto &e:render_scope) {
  if(!e.used||e.task!=task)continue;
  if(!e.address){if(e.refs)*hold=true;continue;}
  if(n==cap){*hold=true;break;}
  out[n++]={e.address,e.address+((e.bytes+16383)&~16383ULL),e.refs,e.regs};
 }
 IOLockUnlock(l);
 return n;
}

/* Observations only: each lookup locks the map independently, so this is not
 * an atomic snapshot and must never be used to authorize an import. Inspect
 * every bounded submap level because each parent's protection also matters. */
static void render_import_regions(task_t owner,uint64_t address,uint64_t bytes,uint32_t flags) {
 static uint32_t refusals;
 uint32_t ticket=__atomic_load_n(&refusals,__ATOMIC_RELAXED);
 do {if(ticket>=8)return;}
 while(!__atomic_compare_exchange_n(&refusals,&ticket,ticket+1,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED));
 vm_map_t map=get_task_map_reference(owner);
 if(!map) {IOLog("PLJ110 RENDER IMPORT VM: owner pid=%d no map\n",pid_from_task(owner));return;}
 uint64_t at=address,end=address+bytes;
 IOLog("PLJ110 RENDER IMPORT VM: sample=%u owner_pid=%d caller_pid=%d start=%llx bytes=%llu flags=%x non-atomic\n",
  ticket,pid_from_task(owner),proc_selfpid(),(unsigned long long)address,(unsigned long long)bytes,flags);
 unsigned spans=0;
 while(at<end&&spans<12) {
  uint64_t next=end;
  bool valid=true;
  bool leaf=false;
  for(unsigned level=0;level<8;level++) {
   mach_vm_address_t start=at;mach_vm_size_t size=0;
   natural_t depth=level;
   vm_region_submap_short_info_data_64_t info={};
   mach_msg_type_number_t count=VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
   kern_return_t kr=mach_vm_region_recurse(map,&start,&size,&depth,
    (vm_region_recurse_info_t)&info,&count);
   IOLog("PLJ110 RENDER IMPORT VM: sample=%u offset=%llu level=%u kr=%x start=%llx size=%llu depth=%u prot=%x max=%x submap=%u tag=%u\n",
    ticket,(unsigned long long)(at-address),level,kr,
    (unsigned long long)start,(unsigned long long)size,depth,info.protection,info.max_protection,info.is_submap,info.user_tag);
   if(kr!=KERN_SUCCESS||start>at||!size||start+size<start||start+size<=at) {valid=false;break;}
   if(start+size<next)next=start+size;
   if(!info.is_submap) {leaf=true;break;}
  }
  spans++;
  if(!valid||!leaf||next<=at)break;
  at=next;
 }
 IOLog("PLJ110 RENDER IMPORT VM: sample=%u covered=%llu of=%llu spans=%u%s\n",ticket,
  (unsigned long long)(at-address),(unsigned long long)bytes,spans,at<end?" incomplete":"");
 vm_map_deallocate(map);
}
static bool render_import_is_ro_immutable(task_t owner,uint64_t address,uint64_t bytes) {
 if(!owner||!bytes||address+bytes<address)return false;
 vm_map_t map=get_task_map_reference(owner);
 if(!map)return false;
 uint64_t at=address,end=address+bytes;
 bool ok=true;
 unsigned spans=0;
 while(at<end&&spans<32) {
  uint64_t next=end;
  bool leaf=false;
  for(unsigned level=0;level<8;level++) {
   mach_vm_address_t start=at;mach_vm_size_t size=0;
   natural_t depth=level;
   vm_region_submap_short_info_data_64_t info={};
   mach_msg_type_number_t count=VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
   kern_return_t kr=mach_vm_region_recurse(map,&start,&size,&depth,
    (vm_region_recurse_info_t)&info,&count);
   if(kr!=KERN_SUCCESS||start>at||!size||start+size<start||start+size<=at){ok=false;break;}
   if(start+size<next)next=start+size;
   if(!info.is_submap) {
    if((info.protection&VM_PROT_WRITE)||(info.max_protection&VM_PROT_WRITE))ok=false;
    leaf=true;break;
   }
  }
  spans++;
  if(!ok||!leaf||next<=at){ok=false;break;}
  at=next;
 }
 if(at<end)ok=false;
 vm_map_deallocate(map);
 return ok;
}
/* Invoked by the existing accelerator's caller-scoped property lookup.
 * Desktop discovery may precede the async GPU worker: wait for actual service
 * registration, without holding the GPU owner lock or creating a fake device. */
extern "C" bool plj110_render_discovery_ready(void) {
 int mode=0;
 if(!__atomic_load_n(&plj110_render_payload_ready,__ATOMIC_ACQUIRE)||
    (mode=plj110_arg("plj110_metal_render",1))!=1)return false;
 for(unsigned ms=0;ms<10000;ms++) {
  if(__atomic_load_n(&render_published,__ATOMIC_ACQUIRE))return true;
  IOSleep(1);
 }
 IOLog("PLJ110 RENDER DISCOVERY: native service not registered within10s;no device returned\n");
 return false;
}
static bool render_caps_ready(PLJ110RenderCaps *caps) {
 if(!render_engine||!render_engine->caps||!render_engine->submit||!render_engine->wait||
    !render_engine->group_create||!render_engine->group_destroy||!render_engine->cache||
    !render_engine->timestamp||!render_engine->quiesce||!render_engine->context_open||
    !render_engine->context_close||!render_engine->map||!render_engine->unmap)return false;
 bzero(caps,sizeof(*caps));
 if(!render_engine->caps(caps))return false;
 unsigned required=PLJ110RenderBufferObjects|PLJ110RenderHostImport|PLJ110RenderCSFSubmit|PLJ110RenderTiler|PLJ110RenderFragment;
 return caps->abi==PLJ110_RENDER_ABI&&caps->bytes==sizeof(*caps)&&caps->gpu_id==0xe8800010ULL&&
  caps->host_page_bytes==16384&&caps->max_streams==3&&caps->max_mappings==PLJ110_RENDER_MAX_MAPPINGS&&
  (caps->capabilities&required)==required&&caps->va_start==PLJ110_RENDER_MIN_VA&&caps->va_end==PLJ110_RENDER_MAX_VA&&
  caps->max_buffer_bytes==PLJ110_RENDER_BUFFER_LIMIT&&caps->max_client_bytes==PLJ110_RENDER_CLIENT_LIMIT;
}
class PLJ110RenderUserClient : public IOUserClient {
 OSDeclareDefaultStructors(PLJ110RenderUserClient);
 PLJ110RenderContext *context=nullptr;
 static bool good_flags(uint32_t flags) {return flags&&(flags&~7u)==0&&(!(flags&4u)||!(flags&2u));}
 void footprint(const char *phase) {
  if(!context||!context->owner)return;
  static uint64_t fp_logs=0;
  bool always=(phase[0]=='o'||phase[0]=='b'||phase[0]=='s'); /* open / budget / soft */
  if(!always&&++fp_logs>8&&(fp_logs&255))return;
  IOLog("PLJ110 RENDER FOOTPRINT: phase=%s pid=%d native_bytes=%llu footprint=%llu limit=%llu;task ledger,native allocation bytes separate\n",
   phase,pid_from_task(context->owner),(unsigned long long)context->allocated_bytes,
   (unsigned long long)get_task_phys_footprint(context->owner),
   (unsigned long long)get_task_phys_footprint_limit(context->owner));
 }
 /* Kernel-side budget. The caps keep reporting PLJ110_RENDER_CLIENT_LIMIT, which
  * plugins built before this change require to be exactly 512 MiB; enforcement
  * may be larger. backboardd reached 512 MiB within a minute of animations and
  * never recovered from the refusals (no desktop until reboot). Write-combined
  * BOs need no CPU maintenance, so a larger budget does not lengthen submits.
  * plj110_gpu_client_mb=<MiB> overrides; never below the reported limit. */
 static uint64_t client_budget() {
  static uint64_t budget;
  if(!budget) {
   uint32_t mb=1024;PE_parse_boot_argn("plj110_gpu_client_mb",&mb,sizeof(mb));
   uint64_t bytes=(uint64_t)mb<<20;
   budget=bytes<PLJ110_RENDER_CLIENT_LIMIT?PLJ110_RENDER_CLIENT_LIMIT:bytes;
  }
  return budget;
 }
 /* Soft backpressure (2026-11-28): at 7/8 of the budget, large native
  * allocations are refused early with the same recoverable NoMemory the
  * hard cap uses, while small allocations keep the last 1/8 as runway.
  * plj110_gpu_soft_budget=0 disables. See the refusal site for the evidence. */
 static bool soft_budget_enabled() {
  static int enabled=-1;
  if(enabled<0){int arg=1;PE_parse_boot_argn("plj110_gpu_soft_budget",&arg,sizeof(arg));enabled=arg!=0;}
  return enabled!=0;
 }
 /* Memory-pressure notes (2026-11-29). backboardd's GPU set grows until the
  * soft line and stays there (484: old30s 868 MiB, 3,256 OutOfMemory texture
  * refusals; 486: 1,454 in 25 s of app open/close), because the budget is
  * this driver's own policy and the system never reaches memory pressure,
  * so QuartzCore's DISPATCH_SOURCE_TYPE_MEMORYPRESSURE handler (imported by
  * 20H392 QuartzCore) never runs. At 3/4 of the budget the owner gets
  * NOTE_MEMORYSTATUS_PRESSURE_WARN (at most every 10 s); a soft refusal
  * sends CRITICAL (at most every 5 s). Delivery uses the targeted
  * kern.memorystatus_vm_pressure_send sysctl from a kernel thread (root
  * credential), which only marks that pid's EVFILT_MEMORYSTATUS knotes.
  * 487: all four notes returned 1 ("none registered": backboardd holds no
  * EVFILT_MEMORYSTATUS knote), so the notes are opt-in (plj110_gpu_pressure=1). */
 static bool pressure_notes_enabled() {
  static int enabled=-1;
  if(enabled<0){int arg=0;PE_parse_boot_argn("plj110_gpu_pressure",&arg,sizeof(arg));enabled=arg!=0;}
  return enabled!=0;
 }
 static void pressure_worker(thread_call_param_t,thread_call_param_t param) {
  uint64_t value=(uint64_t)(uintptr_t)param;
  int error=kernel_sysctlbyname("kern.memorystatus_vm_pressure_send",nullptr,nullptr,&value,sizeof(value));
  IOLog("PLJ110 RENDER MEM: pressure note pid=%d level=%s errno=%d\n",(int)(value&0xffffffffu),
   (value>>32)==4?"critical":"warn",error);
 }
 void pressure_note(bool critical) {
  if(!pressure_notes_enabled()||!context->owner)return;
  static thread_call_t call;
  thread_call_t worker=__atomic_load_n(&call,__ATOMIC_ACQUIRE);
  if(!worker) {
   thread_call_t made=thread_call_allocate_with_options(&pressure_worker,nullptr,THREAD_CALL_PRIORITY_KERNEL,0);
   if(!made)return;
   thread_call_t expected=nullptr;
   if(!__atomic_compare_exchange_n(&call,&expected,made,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)){thread_call_free(made);worker=expected;}
   else worker=made;
  }
  uint64_t now=mach_absolute_time(),gap=0;
  nanoseconds_to_absolutetime(critical?5000000000ULL:10000000000ULL,&gap);
  if(context->pressure_at&&now-context->pressure_at<gap)return;
  context->pressure_at=now;context->pressure_notes++;
  const int pid=pid_from_task(context->owner);
  if(pid<=0)return;
  const uint64_t value=(uint64_t)(uint32_t)pid|((uint64_t)(critical?4u:2u)<<32);
  thread_call_enter1(worker,(thread_call_param_t)(uintptr_t)value);
 }
 static bool map_headroom_enabled() {
  static int enabled=-1;
  if(enabled<0){int arg=1;PE_parse_boot_argn("plj110_gpu_map_headroom",&arg,sizeof(arg));enabled=arg!=0;}
  return enabled!=0;
 }
 static bool write_combined_bos() {
  static int enabled=-1;
  if(enabled<0){int arg=1;PE_parse_boot_argn("plj110_bo_wc",&arg,sizeof(arg));enabled=arg!=0;}
  return enabled!=0;
 }
 /* Every 2 s per client (and on a budget refusal): what is alive, how much
  * came and went, and how much has stayed for 30 s or more, to tell a leak
  * from a high working set. */
 void live_report(const char *why,bool force) {
  uint64_t now=mach_absolute_time(),period=0,old=0;
  nanoseconds_to_absolutetime(2000000000ULL,&period);nanoseconds_to_absolutetime(30000000000ULL,&old);
  if(!force&&context->live_report_at&&now-context->live_report_at<period)return;
  context->live_report_at=now;
  uint32_t count=0,wc=0,imported=0,aged=0,big=0;uint64_t bytes=0,wc_bytes=0,imported_bytes=0,aged_bytes=0;
  const uint32_t hw=context->resource_high_water<=PLJ110_RENDER_KERNEL_MAPPINGS?context->resource_high_water:PLJ110_RENDER_KERNEL_MAPPINGS;
  for(uint32_t ri=0;ri<hw;ri++){const auto &r=context->resources[ri];if(!r.memory)continue;
   count++;bytes+=r.bytes;
   if(r.write_combined){wc++;wc_bytes+=r.bytes;}
   if(r.imported){imported++;imported_bytes+=r.bytes;}
   if(r.created&&now-r.created>=old){aged++;aged_bytes+=r.bytes;}
   if(r.bytes>=(8u<<20))big++;
  }
  IOLog("PLJ110 RENDER LIVE: pid=%d why=%s resources=%u MiB=%llu wc=%u/%lluMiB imported=%u/%lluMiB big8M=%u old30s=%u/%lluMiB "
   "window alloc=%u/%lluMiB release=%u/%lluMiB mappings=%u budget=%lluMiB soft=%u pressure=%u headroom=%u\n",
   pid_from_task(context->owner),why,count,bytes>>20,wc,wc_bytes>>20,imported,imported_bytes>>20,big,aged,aged_bytes>>20,
   context->window_allocs,context->window_alloc_bytes>>20,context->window_releases,context->window_release_bytes>>20,
   context->mapping_count,client_budget()>>20,context->soft_refusals,context->pressure_notes,context->headroom_refusals);
  context->window_allocs=context->window_releases=0;context->window_alloc_bytes=context->window_release_bytes=0;
  if(count>=1024||strcmp(why,"periodic"))live_shape(now,old);
 }
 /* 489 diagnosis: backboardd leaked ~1,600 small native BOs in 2 s (avg ~92
  * KiB) and filled the 4,096-entry map table with no byte-budget pressure.
  * Classify every live native (non-imported) resource by size and by what
  * the kernel can tell about its owner: GPU-executable (shader/command
  * memory), CPU-exposed (mapped to userspace at least once: PanVK private
  * pools, host-visible runtime blocks) or GPU-only. Each cell prints
  * live(old30s). Log only, no policy. */
 void live_shape(uint64_t now,uint64_t old) {
  static const uint64_t limit[6]={16384ULL,65536ULL,262144ULL,1ULL<<20,4ULL<<20,~0ULL};
  uint32_t live[6][3]={},aged[6][3]={};
  for(auto &r:context->resources)if(r.memory&&!r.imported) {
   unsigned b=0;while(b<5&&r.bytes>limit[b])b++;
   const unsigned k=(r.flags&PLJ110RenderGPUExecute)?0:r.cpu_exposed?1:2;
   live[b][k]++;if(r.created&&now-r.created>=old)aged[b][k]++;
  }
  IOLog("PLJ110 RENDER LIVE-SHAPE: pid=%d exec/cpu/gpu live(old30s) "
   "le16K=%u/%u/%u(%u/%u/%u) le64K=%u/%u/%u(%u/%u/%u) le256K=%u/%u/%u(%u/%u/%u) "
   "le1M=%u/%u/%u(%u/%u/%u) le4M=%u/%u/%u(%u/%u/%u) gt4M=%u/%u/%u(%u/%u/%u)\n",
   pid_from_task(context->owner),
   live[0][0],live[0][1],live[0][2],aged[0][0],aged[0][1],aged[0][2],
   live[1][0],live[1][1],live[1][2],aged[1][0],aged[1][1],aged[1][2],
   live[2][0],live[2][1],live[2][2],aged[2][0],aged[2][1],aged[2][2],
   live[3][0],live[3][1],live[3][2],aged[3][0],aged[3][1],aged[3][2],
   live[4][0],live[4][1],live[4][2],aged[4][0],aged[4][1],aged[4][2],
   live[5][0],live[5][1],live[5][2],aged[5][0],aged[5][1],aged[5][2]);
 }
 PLJ110RenderResource *resource(uint32_t handle) {
  const uint32_t hw=context->resource_high_water<=PLJ110_RENDER_KERNEL_MAPPINGS?context->resource_high_water:PLJ110_RENDER_KERNEL_MAPPINGS;
  for(uint32_t ri=0;ri<hw;ri++){auto &r=context->resources[ri];if(r.memory&&r.handle==handle)return &r;}
  return nullptr;
 }
 bool mapping_exists(PLJ110RenderResource *r) {
  for(unsigned i=0;i<context->mapping_count;i++)if(context->mappings[i].resource==r)return true;
  return false;
 }
 bool stream_mapped(const PLJ110RenderStream &stream) {
  if(stream.index>=3||stream.reserved||!stream.bytes||(stream.gpu_address&7)||(stream.bytes&7)||stream.bytes>(1u<<20))return false;
  for(unsigned i=0;i<context->mapping_count;i++) {
   const auto &m=context->mappings[i];
   if((m.flags&PLJ110RenderGPURead)&&stream.gpu_address>=m.address&&
      stream.gpu_address-m.address<=m.bytes&&stream.bytes<=m.bytes-(stream.gpu_address-m.address))return true;
  }
  return false;
 }
 /* Phase 5: a scan-out slot granted by the display owner becomes a resource of this context.
  * Physical LK-reservation memory: never CPU-exposed (clientMemoryForType refuses it), never
  * counted against the client budget, no CPU cache maintenance (no CPU alias holds its lines);
  * GPU MAP/UNMAP as usual. The handle is the one the pool entry was registered under. */
 IOReturn scanout_adopt(const PLJ110ScanoutGrant &g,uint32_t handle) {
  if(handle!=context->next_handle+1)return kIOReturnInternalError;
  unsigned slot=0;while(slot<PLJ110_RENDER_KERNEL_MAPPINGS&&context->resources[slot].memory)slot++;
  if(slot==PLJ110_RENDER_KERNEL_MAPPINGS)return kIOReturnNoResources;
  IOMemoryDescriptor *memory=IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)g.phys,(IOByteCount)g.bytes,kIODirectionInOut);
  if(!memory)return kIOReturnNoMemory;
  if(memory->getLength()!=g.bytes){memory->release();return kIOReturnInternalError;}
  IOReturn kr=memory->prepare(kIODirectionInOut);
  if(kr!=kIOReturnSuccess){memory->release();return kr;}
  context->next_handle=handle;
  IOLockLock(context->submit_lock);
  auto &r=context->resources[slot];bzero(&r,sizeof(r));
  r.memory=memory;r.bytes=g.bytes;r.handle=handle;r.flags=PLJ110RenderGPURead|PLJ110RenderGPUWrite;r.prepared=true;
  r.initial_cache_clean=true;r.write_combined=true;r.created=mach_absolute_time();r.scanout=true;
  if(slot+1>context->resource_high_water)context->resource_high_water=slot+1;
  IOLockUnlock(context->submit_lock);
  IOLog("PLJ110 RENDER SCANOUT: pid=%d handle=%u slot=%u pa=%llx bytes=%llu %ux%u stride=%u\n",pid_from_task(context->owner),
   handle,g.slot,(unsigned long long)g.phys,(unsigned long long)g.bytes,g.width,g.height,g.stride);
  return kIOReturnSuccess;
 }
 void scanout_drop(PLJ110RenderResource *r) {
  if(r->prepared)r->memory->complete(kIODirectionInOut);
  r->memory->release();
  IOLockLock(context->submit_lock);
  bzero(r,sizeof(*r));
  while(context->resource_high_water>0&&!context->resources[context->resource_high_water-1].memory)context->resource_high_water--;
  IOLockUnlock(context->submit_lock);
 }
#include "PLJ110RenderV2.inc"
 IOReturn operation(uint32_t selector,IOExternalMethodArguments *a) {
  /* A scope client has no engine context: decide before drain() or any lookup. */
  if(context->scope_only||selector==PLJ110RenderScope) {
   if(!context->scope_only||selector!=PLJ110RenderScope)return kIOReturnUnsupported;
   if(a->structureInputSize!=sizeof(PLJ110RenderScopeRequest)||a->structureOutputSize)return kIOReturnBadArgument;
   PLJ110RenderScopeRequest q;memcpy(&q,a->structureInput,sizeof(q));
   return render_scope_op(context->owner,q);
  }
  /* Async submission: queued jobs of this context still need their page-table
   * mappings, groups and resources, and a v1 submit must not overtake them.
   * drain() drops/retakes context->lock while it waits. */
  if(render_engine->drain&&(selector==PLJ110RenderUnmap||selector==PLJ110RenderRelease||
     selector==PLJ110RenderDestroyGroup||selector==PLJ110RenderSubmit))render_engine->drain(context);
  if(selector==PLJ110RenderGetCaps) {
   PLJ110RenderCaps caps;
   if(a->structureInputSize||a->structureOutputSize!=sizeof(caps))return kIOReturnBadArgument;
   if(!render_caps_ready(&caps))return kIOReturnNotReady;
   memcpy(a->structureOutput,&caps,sizeof(caps));return kIOReturnSuccess;
  }
  if(context->disabled) {
   IOLog("PLJ110 RENDER CLIENT: disabled operation=%u exposed=%u\n",selector,context->exposed);
   return kIOReturnNotReady;
  }
  if(selector==PLJ110RenderAllocate||selector==PLJ110RenderImportHost) {
   if(a->structureInputSize!=sizeof(PLJ110RenderAllocation)||a->structureOutputSize!=sizeof(PLJ110RenderBuffer))return kIOReturnBadArgument;
   const auto &request=*(const PLJ110RenderAllocation *)a->structureInput;
   if(request.abi!=PLJ110_RENDER_ABI||!good_flags(request.flags)||!request.bytes||(request.bytes&16383)||
      request.bytes>PLJ110_RENDER_BUFFER_LIMIT) {
    IOLog("PLJ110 RENDER MEM: refuse size=%llu used=%llu limit=%llu buffer_limit=%llu flags=%x abi=%x\n",
      (unsigned long long)request.bytes,(unsigned long long)context->allocated_bytes,(unsigned long long)PLJ110_RENDER_CLIENT_LIMIT,(unsigned long long)PLJ110_RENDER_BUFFER_LIMIT,request.flags,request.abi);
    return kIOReturnBadArgument;
   }
   if(request.bytes>=(4u<<20)) {
    static uint64_t big_allocs=0;
    if(++big_allocs<=8||!(big_allocs&255))
     IOLog("PLJ110 RENDER MEM: alloc size=%llu used=%llu count=%llu\n",(unsigned long long)request.bytes,(unsigned long long)context->allocated_bytes,big_allocs);
   }
   if(selector==PLJ110RenderAllocate&&request.host_address)return kIOReturnBadArgument;
   if(selector==PLJ110RenderImportHost&&(!request.host_address||(request.host_address&16383)||request.host_address+request.bytes<request.host_address||
      request.host_address>=0x0000800000000000ULL||request.bytes>0x0000800000000000ULL-request.host_address))return kIOReturnBadArgument;
   // Soft backpressure: refuse a large native allocation (the >=4 MiB
   // heap-block class) once it would cross 7/8 of the budget, with the
   // same recoverable NoMemory as the hard cap below. A-image evidence
   // (2026-11-28): at the hard cap, 99% of 331 refusals were >=8 MiB
   // heap-block requests and the frontend absorbed them for 47 s before
   // one left a resource path with no fallback; meanwhile the old set
   // (old30s 649 MiB) is never returned, so the hard cap is a cliff, not
   // a signal the heap can act on early. The soft line is that signal -
   // and where a frontend purge-on-OOM engages once heap aging lands -
   // while small allocations keep the final 1/8 as runway. Imports are
   // exempt: they alias existing surfaces, they do not grow the heap.
   if(selector==PLJ110RenderAllocate&&soft_budget_enabled()&&request.bytes>=(4u<<20)) {
    uint64_t soft=client_budget()*7/8;
    if(context->allocated_bytes>=soft||request.bytes>soft-context->allocated_bytes) {
     if(context->soft_refusals<4||context->soft_refusals%128==0)
      IOLog("PLJ110 RENDER MEM: soft-budget size=%llu used=%llu soft=%llu limit=%llu;no handle published,recoverable\n",
       (unsigned long long)request.bytes,(unsigned long long)context->allocated_bytes,(unsigned long long)soft,(unsigned long long)client_budget());
     context->soft_refusals++;
     pressure_note(true);
     live_report("soft-budget",false);
     return kIOReturnNoMemory;
    }
   }
   // Budget exhaustion is not a malformed request or a lost GPU. Nothing has
   // been pinned, published or exposed yet: userspace may free and retry.
   if(context->allocated_bytes>client_budget()||request.bytes>client_budget()-context->allocated_bytes) {
    IOLog("PLJ110 RENDER MEM: budget size=%llu used=%llu limit=%llu;no handle published,recoverable\n",
     (unsigned long long)request.bytes,(unsigned long long)context->allocated_bytes,(unsigned long long)client_budget());
    live_report("budget",true);
    return kIOReturnNoMemory;
   }
   // Map headroom (487, 2026-11-29): under the soft line the frontend fell
   // back to ~1,720 64-KiB slabs in 2 s; mappings reached 4,070/4,096 and the
   // next live Map found no free page table (table_limit 1152, never pruned
   // while attached) and returned NoMemory. PanVK treats a Map failure as
   // fatal (device poisoned -> EIO -> backboardd DeviceLost). Refuse the
   // allocation or import instead, which PanVK and the frontend already
   // handle as a recoverable OutOfMemory. plj110_gpu_map_headroom=0 disables.
   if(map_headroom_enabled()) {
    const unsigned tables_free=context->page_table?plj110_render_vm_tables_free(context->page_table):PLJ110_RENDER_TABLE_HEADROOM;
    if(context->mapping_count+PLJ110_RENDER_MAPPING_HEADROOM>=PLJ110_RENDER_KERNEL_MAPPINGS||tables_free<PLJ110_RENDER_TABLE_HEADROOM) {
     if(context->headroom_refusals<4||context->headroom_refusals%128==0)
      IOLog("PLJ110 RENDER MEM: map-headroom size=%llu mappings=%u/%u tables_free=%u;no handle published,recoverable\n",
       (unsigned long long)request.bytes,context->mapping_count,PLJ110_RENDER_KERNEL_MAPPINGS,tables_free);
     context->headroom_refusals++;
     live_report("map-headroom",false);
     return kIOReturnNoMemory;
    }
   }
   unsigned slot=0;while(slot<PLJ110_RENDER_KERNEL_MAPPINGS&&context->resources[slot].memory)slot++;
   if(slot==PLJ110_RENDER_KERNEL_MAPPINGS||context->next_handle==UINT32_MAX) {
    IOLog("PLJ110 RENDER MEM: no slot for size=%llu used=%llu\n",(unsigned long long)request.bytes,(unsigned long long)context->allocated_bytes);
    return kIOReturnNoResources;
   }
   // Direction is from the device's perspective: Out pins pages for GPU reads.
   // Never downgrade a requested write here. The caller must retry explicitly
   // with GPURead after a no-handle protection refusal, and retain that grant.
   IODirection direction=selector==PLJ110RenderImportHost&&!(request.flags&PLJ110RenderGPUWrite)?
    kIODirectionOut:kIODirectionInOut;
   const bool wc=selector==PLJ110RenderAllocate&&write_combined_bos();
   IOMemoryDescriptor *memory=selector==PLJ110RenderAllocate?
    (wc?IOBufferMemoryDescriptor::inTaskWithOptions(TASK_NULL,
      kIODirectionInOut|kIOMemoryMapperNone|kIOMemoryPageable|kIOMapWriteCombineCache,request.bytes,16384):
     IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,kIODirectionInOut|kIOMemoryKernelUserShared,request.bytes,16384)):
    IOMemoryDescriptor::withAddressRange(request.host_address,request.bytes,direction,context->owner);
   if(!memory) {
    IOLog("PLJ110 RENDER MEM: kernel allocation failed size=%llu used=%llu\n",(unsigned long long)request.bytes,(unsigned long long)context->allocated_bytes);
    return kIOReturnNoMemory;
   }
   if(memory->getLength()!=request.bytes) {
    IOLog("PLJ110 RENDER MEM: descriptor length mismatch op=%u requested=%llu actual=%llu\n",selector,
     (unsigned long long)request.bytes,(unsigned long long)memory->getLength());
    memory->release();return kIOReturnBadArgument;
   }
   IOReturn kr=memory->prepare(direction);
   if(kr!=kIOReturnSuccess) {
    const bool expected_ro=(selector==PLJ110RenderImportHost&&kr==KERN_PROTECTION_FAILURE&&(request.flags&PLJ110RenderGPUWrite));
    static uint64_t ro_refusals=0;
    const bool log_it=!expected_ro||(++ro_refusals<=4||!(ro_refusals&255));
    if(log_it) {
     IOLog("PLJ110 RENDER IMPORT: prepare refused op=%u host=%llx bytes=%llu kr=%x count=%llu;no handle published\n",
      selector,(unsigned long long)request.host_address,(unsigned long long)request.bytes,kr,expected_ro?ro_refusals:0ULL);
     if(selector==PLJ110RenderImportHost&&kr==KERN_PROTECTION_FAILURE)
      render_import_regions(context->owner,request.host_address,request.bytes,request.flags);
    }
    memory->release();
    return selector==PLJ110RenderImportHost&&kr==KERN_PROTECTION_FAILURE?kIOReturnNotPermitted:kr;
   }
   // A write-combined BO has no kernel mapping; its pageable pages come from
   // the VM zero-filled. Scrub them once (render_wc_scrub) instead of bzero.
   if(selector==PLJ110RenderAllocate&&!wc)bzero(((IOBufferMemoryDescriptor *)memory)->getBytesNoCopy(),request.bytes);
   if(wc) {
    if(!render_wc_scrub(memory,request.bytes)) {
     IOLog("PLJ110 RENDER MEM: write-combined scrub failed size=%llu;no handle published\n",(unsigned long long)request.bytes);
     memory->complete(direction);memory->release();return kIOReturnNoMemory;
    }
    static unsigned told;
    if(told<4) {
     told++;
     IOByteCount span=0;uint64_t pa=memory->getPhysicalSegment(0,&span,kIOMemoryMapperNone);
     IOLog("PLJ110 RENDER WC: size=%llu first_pa=%llx wimg=%x (VM_WIMG_WCOMB=6 expected)\n",
      (unsigned long long)request.bytes,(unsigned long long)pa,pa?pmap_cache_attributes((ppnum_t)(pa>>PAGE_SHIFT)):0xffffffffu);
    }
   }
   /* An imported host range whose every physical page is write-combined
    * (e.g. PLJ110Surface IOSurfaces) has no cacheable alias: the WIMG mode is
    * per physical page and shared by all its mappings. Treat it like a WC BO
    * and skip per-submission CIVAC (rev246: ~82 MB cleaned and ~47 MB
    * invalidated per job across all imports). One cacheable page keeps the
    * full maintenance. Boot token plj110iw disables this. */
   bool import_wc=false;
   if(selector==PLJ110RenderImportHost) {
    static int off=-1;if(off<0){int v=0;off=PE_parse_boot_argn("plj110iw",&v,sizeof(v))?1:0;}
    import_wc=!off;
    for(uint64_t at=0;import_wc&&at<request.bytes;) {
     IOByteCount span=0;uint64_t pa=memory->getPhysicalSegment(at,&span,kIOMemoryMapperNone);
     if(!pa||!span){import_wc=false;break;}
     if(span>request.bytes-at)span=request.bytes-at;
     for(uint64_t page=pa&~((uint64_t)PAGE_MASK);page<pa+span;page+=PAGE_SIZE)
      if((pmap_cache_attributes((ppnum_t)(page>>PAGE_SHIFT))&VM_WIMG_MASK)!=VM_WIMG_WCOMB){import_wc=false;break;}
     at+=span;
    }
    static uint64_t imports=0,wc_imports=0,wc_bytes=0,cached_bytes=0;
    imports++;if(import_wc){wc_imports++;wc_bytes+=request.bytes;}else cached_bytes+=request.bytes;
    if(imports<=4||!(imports&63))
     IOLog("PLJ110 RENDER IMPORT WC: imports=%llu wc=%llu wc_bytes=%llu cached_bytes=%llu last=%llu/%s%s\n",imports,wc_imports,wc_bytes,cached_bytes,
      (unsigned long long)request.bytes,import_wc?"wc":"cached",off?" (plj110iw: skip disabled)":"");
   }
   uint32_t handle=++context->next_handle;
  IOLockLock(context->submit_lock);
   context->resources[slot]={memory,request.bytes,handle,request.flags,true,selector==PLJ110RenderImportHost,false,selector==PLJ110RenderImportHost};
   context->resources[slot].write_combined=wc||import_wc;
   context->resources[slot].initial_cache_clean=wc||import_wc;
   context->resources[slot].created=mach_absolute_time();
   context->resources[slot].host_address=selector==PLJ110RenderImportHost?request.host_address:0;
   context->resources[slot].surface_id=0;
   context->resources[slot].ro_immutable=false;
   if(slot+1>context->resource_high_water)context->resource_high_water=slot+1;
   if(selector==PLJ110RenderImportHost&&!import_wc) {
    static int lc=-1;
    if(lc<0){int v=0;lc=PE_parse_boot_argn("plj110lc",&v,sizeof(v))&&v==1?1:0;
     IOLog("PLJ110 RENDER LC: IOSurface lock-protocol cache maintenance %s (plj110lc)\n",lc?"ON":"off");}
    if(lc)context->resources[slot].surface_id=plj110_surface_mapping_id(context->owner,request.host_address,request.bytes);
   }
  IOLockUnlock(context->submit_lock);
  if(selector==PLJ110RenderImportHost&&!import_wc&&!(request.flags&PLJ110RenderGPUWrite)&&
     !context->resources[slot].surface_id&&
     render_import_is_ro_immutable(context->owner,request.host_address,request.bytes)) {
   PLJ110RenderCacheRequest clean_once={PLJ110_RENDER_ABI,handle,PLJ110RenderClean,0,0,request.bytes};
   if(plj110_render_memory_cache(context,&context->resources[slot],&clean_once)==kIOReturnSuccess) {
    IOLockLock(context->submit_lock);
    context->resources[slot].ro_immutable=true;
    context->resources[slot].initial_cache_clean=true;
    IOLockUnlock(context->submit_lock);
    static uint64_t ro_cnt=0,ro_bytes=0;
    ro_cnt++;ro_bytes+=request.bytes;
    if(ro_cnt<=4||!(ro_cnt&63))
     IOLog("PLJ110 RENDER IMPORT RO: immutable=%llu total_bytes=%llu last=%llu;cleaned once at import\n",
      ro_cnt,ro_bytes,(unsigned long long)request.bytes);
   }
  }
   context->allocated_bytes+=request.bytes;
   context->window_allocs++;context->window_alloc_bytes+=request.bytes;
   if(selector==PLJ110RenderAllocate&&context->allocated_bytes>=client_budget()*3/4)pressure_note(false);
   live_report("periodic",false);
   if(request.bytes>=(4u<<20))footprint(selector==PLJ110RenderImportHost?"import":"allocate");
   PLJ110RenderBuffer reply={PLJ110_RENDER_ABI,handle,handle,request.flags,request.bytes};
   memcpy(a->structureOutput,&reply,sizeof(reply));return kIOReturnSuccess;
  }
  if(selector==PLJ110RenderRelease) {
   if(a->structureInputSize!=sizeof(PLJ110RenderHandle)||a->structureOutputSize)return kIOReturnBadArgument;
   const auto &request=*(const PLJ110RenderHandle *)a->structureInput;auto *r=resource(request.handle);
   if(request.abi!=PLJ110_RENDER_ABI||!r)return kIOReturnBadArgument;
   if(r->scanout)return kIOReturnNotPermitted;   /* RELEASE_SCANOUT returns the slot to the display pool */
   if(context->exposed||mapping_exists(r))return kIOReturnBusy;
   if(r->cache_mapping){r->cache_mapping->release();r->cache_mapping=nullptr;}
   if(r->prepared)r->memory->complete(r->memory->getDirection());
   r->memory->release();context->allocated_bytes-=r->bytes;
   context->window_releases++;context->window_release_bytes+=r->bytes;
  IOLockLock(context->submit_lock);
  bzero(r,sizeof(*r));
  while(context->resource_high_water>0&&!context->resources[context->resource_high_water-1].memory)context->resource_high_water--;
  IOLockUnlock(context->submit_lock);
  return kIOReturnSuccess;
  }
  if(selector==PLJ110RenderMap||selector==PLJ110RenderUnmap) {
   if(a->structureInputSize!=sizeof(PLJ110RenderMapping)||a->structureOutputSize)return kIOReturnBadArgument;
   const auto &request=*(const PLJ110RenderMapping *)a->structureInput;auto *r=resource(request.handle);
   if(request.abi!=PLJ110_RENDER_ABI||!r||request.reserved||!good_flags(request.flags)||
      (request.flags&~r->flags)||!request.bytes||((request.buffer_offset|request.gpu_address|request.bytes)&4095)||
      request.buffer_offset>r->bytes||request.bytes>r->bytes-request.buffer_offset||
      request.gpu_address<PLJ110_RENDER_MIN_VA||request.gpu_address>=PLJ110_RENDER_MAX_VA||request.bytes>PLJ110_RENDER_MAX_VA-request.gpu_address)return kIOReturnBadArgument;
   if(context->exposed)return kIOReturnBusy;
   if(selector==PLJ110RenderUnmap) {
    for(unsigned i=0;i<context->mapping_count;i++) {
     auto &m=context->mappings[i];
     if(m.resource==r&&m.offset==request.buffer_offset&&m.address==request.gpu_address&&m.bytes==request.bytes&&m.flags==request.flags) {
      IOReturn kr=render_engine->unmap(context,&m);
      if(kr!=kIOReturnSuccess)return kr;
      IOLockLock(context->submit_lock);m=context->mappings[--context->mapping_count];IOLockUnlock(context->submit_lock);
      return kIOReturnSuccess;
     }
    }
    return kIOReturnBadArgument;
   }
   if(context->mapping_count==PLJ110_RENDER_KERNEL_MAPPINGS)return kIOReturnNoResources;
   for(unsigned i=0;i<context->mapping_count;i++) {
    const auto &m=context->mappings[i];
    if(request.gpu_address<m.address+m.bytes&&m.address<request.gpu_address+request.bytes)return kIOReturnBadArgument;
   }
   for(uint64_t offset=0;offset<request.bytes;) {
    IOByteCount span=0;uint64_t pa=r->memory->getPhysicalSegment(request.buffer_offset+offset,&span,kIOMemoryMapperNone);
    uint64_t step=span;
    if(step>request.bytes-offset)step=request.bytes-offset;
    step&=~4095ULL;
    if(!pa||(pa&4095)||step<4096||pa>=(1ULL<<40)||step>(1ULL<<40)-pa||
       (pa<0xfc910000ULL+5120u*2760u&&pa+step>0xfc910000ULL))return kIOReturnBadArgument;
    offset+=step;
   }
   PLJ110RenderVMEntry entry={r,request.buffer_offset,request.gpu_address,request.bytes,request.flags};
   IOReturn kr=render_engine->map(context,&entry);
   if(kr!=kIOReturnSuccess)return kr;
   IOLockLock(context->submit_lock);context->mappings[context->mapping_count++]=entry;IOLockUnlock(context->submit_lock);
   return kIOReturnSuccess;
  }
  if(selector==PLJ110RenderCache) {
   if(a->structureInputSize!=sizeof(PLJ110RenderCacheRequest)||a->structureOutputSize)return kIOReturnBadArgument;
   const auto &request=*(const PLJ110RenderCacheRequest *)a->structureInput;auto *r=resource(request.handle);
   if(request.abi!=PLJ110_RENDER_ABI||!r||request.reserved||!request.operation||(request.operation&~3u)||!request.bytes||
      ((request.offset|request.bytes)&(PLJ110_RENDER_CACHE_ATOM-1))||
      request.offset>r->bytes||request.bytes>r->bytes-request.offset||context->exposed)return kIOReturnBadArgument;
   return render_engine->cache(context,r,&request);
  }
  if(selector==PLJ110RenderCreateGroup) {
   if(a->structureInputSize!=sizeof(PLJ110RenderGroup)||a->structureOutputSize!=sizeof(PLJ110RenderGroup))return kIOReturnBadArgument;
   const auto &request=*(const PLJ110RenderGroup *)a->structureInput;
   PLJ110RenderCaps caps;if(!render_caps_ready(&caps))return kIOReturnNotReady;
   if(request.abi!=PLJ110_RENDER_ABI||request.handle||request.reserved||request.stream_count!=3||request.priority>1||
      !request.compute_mask||!request.fragment_mask||!request.tiler_mask||request.tiler_mask!=1||
      ((request.compute_mask|request.fragment_mask)&~caps.shader_present)||
      !request.max_compute||request.max_compute>__builtin_popcountll(request.compute_mask)||
      !request.max_fragment||request.max_fragment>__builtin_popcountll(request.fragment_mask)||request.max_tiler!=1||
      !request.tiler_heap_bytes||request.tiler_heap_bytes>PLJ110_RENDER_BUFFER_LIMIT||(request.tiler_heap_bytes&4095))return kIOReturnBadArgument;
   IOReturn kr=render_engine->group_create(context,&request,(PLJ110RenderGroup *)a->structureOutput);
   if(kr==kIOReturnSuccess)IOLog("PLJ110 RENDER GROUP: created pid=%d group=%u three CS streams\n",proc_selfpid(),((PLJ110RenderGroup *)a->structureOutput)->handle);
   return kr;
  }
  if(selector==PLJ110RenderDestroyGroup) {
   if(a->structureInputSize!=sizeof(PLJ110RenderHandle)||a->structureOutputSize)return kIOReturnBadArgument;
   const auto &request=*(const PLJ110RenderHandle *)a->structureInput;
   if(request.abi!=PLJ110_RENDER_ABI||!request.handle)return kIOReturnBadArgument;
   return render_engine->group_destroy(context,request.handle);
  }
  if(selector==PLJ110RenderSubmit) {
   if(a->structureInputSize!=sizeof(PLJ110RenderSubmission)||a->structureOutputSize!=sizeof(PLJ110RenderCompletion))return kIOReturnBadArgument;
   PLJ110RenderSubmission request;memcpy(&request,a->structureInput,sizeof(request));
   if(request.abi!=PLJ110_RENDER_ABI||!request.group||!request.stream_count||request.stream_count>3||request.flags||
      !request.submission_id||context->next_submission==UINT64_MAX||request.submission_id!=context->next_submission+1)return kIOReturnBadArgument;
   unsigned seen=0;
   for(unsigned i=0;i<request.stream_count;i++) {
    if(!stream_mapped(request.streams[i])||(seen&(1u<<request.streams[i].index)))return kIOReturnBadArgument;
    seen|=1u<<request.streams[i].index;
   }
   context->next_submission=request.submission_id;
   IOReturn kr=render_engine->submit(context,&request,(PLJ110RenderCompletion *)a->structureOutput);
   if(kr!=kIOReturnSuccess)IOLog("PLJ110 RENDER SUBMIT: failed pid=%d group=%u id=%llu kr=%x exposed=%u\n",proc_selfpid(),request.group,request.submission_id,kr,context->exposed);
   if(context->exposed)context->disabled=true; /* DMA lifetime unresolved: no retry. */
   return kr;
  }
  if(selector==PLJ110RenderSubmitAsync) {
   if(!render_engine->submit_async)return kIOReturnUnsupported;
   if(a->structureInputSize!=sizeof(PLJ110RenderSubmission)||a->structureOutputSize!=sizeof(PLJ110RenderCompletion))return kIOReturnBadArgument;
   PLJ110RenderSubmission request;memcpy(&request,a->structureInput,sizeof(request));
   if(request.abi!=PLJ110_RENDER_ABI||!request.group||!request.stream_count||request.stream_count>3||request.flags||
      !request.submission_id||context->next_submission==UINT64_MAX||request.submission_id!=context->next_submission+1)return kIOReturnBadArgument;
   unsigned seen=0;
   for(unsigned i=0;i<request.stream_count;i++) {
    if(!stream_mapped(request.streams[i])||(seen&(1u<<request.streams[i].index)))return kIOReturnBadArgument;
    seen|=1u<<request.streams[i].index;
   }
   context->next_submission=request.submission_id;
   IOReturn kr=render_engine->submit_async(context,&request,(PLJ110RenderCompletion *)a->structureOutput);
   if(kr!=kIOReturnSuccess)IOLog("PLJ110 RENDER SUBMIT ASYNC: refused pid=%d group=%u id=%llu kr=%x\n",proc_selfpid(),request.group,request.submission_id,kr);
   return kr;
  }
  if(selector==PLJ110RenderWait) {
   if(a->structureInputSize!=sizeof(PLJ110RenderWaitRequest)||a->structureOutputSize!=sizeof(PLJ110RenderCompletion))return kIOReturnBadArgument;
   const auto &request=*(const PLJ110RenderWaitRequest *)a->structureInput;
   if(request.abi!=PLJ110_RENDER_ABI||!request.group||!request.submission_id||request.submission_id>context->next_submission||request.timeout_ns>10000000000ULL)return kIOReturnBadArgument;
   return render_engine->wait(context,&request,(PLJ110RenderCompletion *)a->structureOutput);
  }
  if(selector==PLJ110RenderTimestamp) {
   if(a->structureInputSize||a->structureOutputSize!=sizeof(uint64_t))return kIOReturnBadArgument;
   return render_engine->timestamp((uint64_t *)a->structureOutput);
  }
  if(selector>=PLJ110_RENDER_OPERATION_V2_SUBMIT_PLAN&&selector<=PLJ110_RENDER_OPERATION_V2_RELEASE_SCANOUT)return operation_v2(selector,a);
  return kIOReturnUnsupported;
 }
public:
 bool initWithTask(task_t task,void *security,UInt32 type,OSDictionary *props) APPLE_KEXT_OVERRIDE {
  /* 528: PosterBoard / mediaserverd / AegirPoster opens were refused intermittently with one log line for every
   * cause; name the cause (caller pid is the opening task). */
  if(type>PLJ110_RENDER_SCOPE_CLIENT){IOLog("PLJ110 RENDER CLIENT: refuse pid=%d why=type %u\n",proc_selfpid(),type);return false;}
  /* kIOClientPrivilegeForeground only reports task_is_gpu_denied(), which
   * RunningBoard sets on backgrounded processes. Refusing the open makes
   * MTLCreateSystemDefaultDevice return nil, and system code does not expect
   * that: r2192 PosterBoard aborted on an uncaught NSException right after
   * "refuse why=not foreground". Apple's GPU drivers create the device and
   * apply background policy to work, not to the open, so allow it here. */
  IOReturn privilege=clientHasPrivilege(task,kIOClientPrivilegeForeground);
  if(privilege!=kIOReturnSuccess){
   static unsigned told;
   if(++told<=16||told%256==0) {
    char caller[32]={0};proc_selfname(caller,sizeof(caller));
    IOLog("PLJ110 RENDER CLIENT: open while gpu-denied allowed pid=%d caller=%s type=%u kr=0x%x\n",
     proc_selfpid(),caller,type,privilege);
   }
  }
  if(!IOUserClient::initWithTask(task,security,type,props))return false;
  context=(PLJ110RenderContext *)IOMallocZero(sizeof(PLJ110RenderContext));if(!context)return false;
  context->lock=IOLockAlloc();if(!context->lock)return false;
  context->submit_lock=IOLockAlloc();if(!context->submit_lock)return false;
  context->owner=task;task_reference(task);
  if(type==PLJ110_RENDER_SCOPE_CLIENT) {
   /* No GPU context, no memory limit, no resources: only PLJ110RenderScope. */
   if(!render_scope_lock_get())return false;
   context->scope_only=true;
   char caller[32]={0};proc_selfname(caller,sizeof(caller));
   IOLog("PLJ110 RENDER CLIENT: opened caller=%s pid=%d cache-scope client (plj110_cache_scope=%d)\n",caller,proc_selfpid(),
    plj110_render_scope_enabled()?1:0);
   return true;
  }
  PLJ110RenderCaps caps;if(!render_caps_ready(&caps)){IOLog("PLJ110 RENDER CLIENT: refuse pid=%d why=caps not ready\n",proc_selfpid());return false;}
  if(plj110_render_memlimit(task)!=0){IOLog("PLJ110 RENDER CLIENT: refuse pid=%d why=memlimit\n",proc_selfpid());return false;}
  {IOReturn okr=render_engine->context_open(context);
   if(okr!=kIOReturnSuccess){IOLog("PLJ110 RENDER CLIENT: refuse pid=%d why=context_open kr=0x%x\n",proc_selfpid(),okr);return false;}}
  context->engine_open=true;
  char caller[32]={0};proc_selfname(caller,sizeof(caller));
  IOLog("PLJ110 RENDER CLIENT: opened caller=%s pid=%d real context\n",caller,proc_selfpid());footprint("open");return true;
 }
 IOReturn clientClose(void) APPLE_KEXT_OVERRIDE {if(!isInactive())terminate();return kIOReturnSuccess;}
 void free(void) APPLE_KEXT_OVERRIDE {
  if(context&&context->scope_only) {
   render_scope_task_gone(context->owner);
   render_context_release(context);context=nullptr;
  }
  if(context) {
   /* Phase 5: pending flips of this context drop and the display returns to the framebuffer
    * before any resource goes; LK slot memory itself is never freed. */
   plj110_scanout_owner_gone((uintptr_t)context);
   footprint("close");
   PLJ110RenderCloseResult result=context->engine_open?render_engine->context_close(context):PLJ110RenderCloseDone;
   if(result==PLJ110RenderCloseDone)render_context_release(context);
   else render_context_defer(context,result);
   context=nullptr;   /* released, or ownership transferred to a tracked list */
  }
  IOUserClient::free();
 }
 IOReturn clientMemoryForType(UInt32 type,IOOptionBits *options,IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE {
  if(!context||!options||!memory||!type||current_task()!=context->owner)return kIOReturnBadArgument;   /* rev252ck: no per-call foreground check */
  IOLockLock(context->lock);auto *r=resource(type);
  if(!r||r->scanout||context->disabled||context->exposed){IOLockUnlock(context->lock);return kIOReturnBadArgument;}
  if(!r->cpu_exposed) {
   // A formerly GPU-only allocation can be mapped later. The synchronous
   // submit has already suspended/flushed/detached the GPU; acquire its bytes
   // BEFORE handing out any CPU alias. CIVAC also preserves initial bzero on
   // an allocation that has not reached its first submission yet.
   PLJ110RenderCacheRequest cache={PLJ110_RENDER_ABI,r->handle,PLJ110RenderClean|PLJ110RenderInvalidate,0,0,r->bytes};
   IOReturn kr=render_engine->cache(context,r,&cache);
   if(kr!=kIOReturnSuccess){IOLockUnlock(context->lock);return kr;}
   // Do not undo this on failed mapping or unmap: duplicate VM mappings and
   // direct contents writes are not observable through the transport.
   r->cpu_exposed=true;
  }
  r->memory->retain();*memory=r->memory;
  // Read-only host imports must not acquire a writable CPU alias through the
  // raw userclient mapping API either. Driver-owned executable BOs were pinned
  // InOut and still need writable CPU mappings to upload their instructions.
  *options=r->memory->getDirection()==kIODirectionOut?kIOMapReadOnly:0;
  // Preserve the allocation's cache contract explicitly for every user view.
  // Submission skips CPU maintenance for these BOs; a default/cacheable view
  // would make that skip invalid. Host imports keep their existing mode.
  // A/B (boot-arg token plj110r1): pre-efef710 default-cache user views.
  static int default_views=-1;
  if(default_views<0){int v=0;default_views=PE_parse_boot_argn("plj110r1",&v,sizeof(v))?1:0;}
  if(r->write_combined&&!default_views)*options|=kIOMapWriteCombineCache;
  IOLockUnlock(context->lock);return kIOReturnSuccess;
 }
 IOReturn externalMethod(uint32_t selector,IOExternalMethodArguments *args,IOExternalMethodDispatch *,OSObject *,void *) APPLE_KEXT_OVERRIDE {
  /* rev252ck: foreground privilege is checked when the client opens (initWithTask), not on every call: a process
   * that left the foreground had its next call (94.txt: op 5 Unmap) refused kIOReturnNotPrivileged, which poisons
   * PanVK's device. The caller must still be the owning task. Logged (first 8) to name such processes. */
  if(!context||!args||!context->lock||current_task()!=context->owner)return kIOReturnNotPrivileged;
  if(clientHasPrivilege(current_task(),kIOClientPrivilegeForeground)!=kIOReturnSuccess) {
   static unsigned logged;
   if(logged<8){logged++;char caller[32]={0};proc_selfname(caller,sizeof(caller));
    IOLog("PLJ110 RENDER CLIENT: %s pid=%d op=%u without foreground privilege;allowed (owner task)\n",caller,proc_selfpid(),selector);}
  }
  /* v2 SubmitPlan (136 B) is the largest input record; PLJ110RenderCaps (160 B) the largest output. */
  if(args->structureInputSize>(sizeof(PLJ110RenderSubmitPlan)>sizeof(PLJ110RenderSubmission)?sizeof(PLJ110RenderSubmitPlan):sizeof(PLJ110RenderSubmission))||
     args->structureOutputSize>sizeof(PLJ110RenderCaps)||
     args->scalarInputCount||args->scalarOutputCount||args->structureInputDescriptor||args->structureOutputDescriptor||
     (args->structureInputSize&&!args->structureInput)||(args->structureOutputSize&&!args->structureOutput))return kIOReturnBadArgument;
  if(args->structureOutputSize)bzero(args->structureOutput,args->structureOutputSize);
  if(selector==PLJ110RenderFenceWait) {
   /* Never hold the context lock while waiting: the worker needs it to run
    * this context's queued jobs, and the submitting thread keeps submitting. */
   if(!render_engine->fence_wait)return kIOReturnUnsupported;
   if(args->structureInputSize!=sizeof(PLJ110RenderWaitRequest)||args->structureOutputSize!=sizeof(PLJ110RenderCompletion))return kIOReturnBadArgument;
   PLJ110RenderWaitRequest request;memcpy(&request,args->structureInput,sizeof(request));
   IOLockLock(context->lock);
   bool ok=request.abi==PLJ110_RENDER_ABI&&request.group&&request.submission_id&&
    request.submission_id<=context->next_submission&&request.timeout_ns<=10000000000ULL&&!context->disabled;
   bool disabled=context->disabled;
   IOLockUnlock(context->lock);
   if(!ok)return disabled?kIOReturnNotReady:kIOReturnBadArgument;
   return render_engine->fence_wait(context,&request,(PLJ110RenderCompletion *)args->structureOutput);
  }
  if(selector==PLJ110_RENDER_OPERATION_V2_SUBMIT_PLAN) {
   /* v2 SubmitPlan: ranges -> plj110dc deferred cleans, streams -> the unchanged v1 submission
    * (SubmitAsync when the engine has it, else the synchronous Submit). PLJ110RenderV2.inc. */
   PLJ110RenderSubmission inner;IOReturn kr=submit_plan_prepare(args,&inner);
   if(kr!=kIOReturnSuccess)return kr;
   IOExternalMethodArguments v1=*args;v1.structureInput=&inner;v1.structureInputSize=sizeof(inner);
   return externalMethod(render_engine->submit_async?PLJ110RenderSubmitAsync:PLJ110RenderSubmit,&v1,nullptr,nullptr,nullptr);
  }
  if(selector==PLJ110RenderSubmitAsync&&!context->scope_only&&context->submit_lock&&render_engine->submit_async_try&&
     render_engine->async_wait_room&&render_engine->async_lockfree&&render_engine->async_lockfree()) {
   /* plj110sl: same validation as the locked path, under submit_lock only (it
    * also guards next_submission and the mappings registry). Never sleep
    * holding submit_lock: a map/unmap thread may hold c->lock and want it
    * while the worker needs c->lock to make FIFO room. */
   if(args->structureInputSize!=sizeof(PLJ110RenderSubmission)||args->structureOutputSize!=sizeof(PLJ110RenderCompletion))return kIOReturnBadArgument;
   PLJ110RenderSubmission request;memcpy(&request,args->structureInput,sizeof(request));
   for(;;) {
    IOLockLock(context->submit_lock);
    bool ok=request.abi==PLJ110_RENDER_ABI&&request.group&&request.stream_count&&request.stream_count<=3&&!request.flags&&
     request.submission_id&&context->next_submission!=UINT64_MAX&&request.submission_id==context->next_submission+1;
    unsigned seen=0;
    for(unsigned i=0;ok&&i<request.stream_count;i++) {
     if(!stream_mapped(request.streams[i])||(seen&(1u<<request.streams[i].index)))ok=false;
     else seen|=1u<<request.streams[i].index;
    }
    if(!ok){IOLockUnlock(context->submit_lock);return kIOReturnBadArgument;}
    if(context->disabled){IOLockUnlock(context->submit_lock);return kIOReturnNotReady;}
    IOReturn kr=render_engine->submit_async_try(context,&request);
    if(kr==kIOReturnNoSpace){IOLockUnlock(context->submit_lock);render_engine->async_wait_room(context);continue;}
    if(kr==kIOReturnSuccess) {
     context->next_submission=request.submission_id;
     *(PLJ110RenderCompletion *)args->structureOutput={PLJ110_RENDER_ABI,0,request.group,0,request.submission_id,0,0,0,0};
    }
    IOLockUnlock(context->submit_lock);
    if(kr!=kIOReturnSuccess)IOLog("PLJ110 RENDER SUBMIT ASYNC: refused (lock-free) pid=%d group=%u id=%llu kr=%x\n",proc_selfpid(),request.group,request.submission_id,kr);
    return kr;
   }
  }
  if(selector==PLJ110RenderCache) {
   /* rev252cn (plj110dc): a deferred clean record takes no context lock either -
    * it only appends to the engine's per-context list, and the submitting
    * thread must never wait behind the worker's in-flight job. Everything
    * else (inline maintenance) keeps the locked path below. */
   if(args->structureInputSize==sizeof(PLJ110RenderCacheRequest)&&!args->structureOutputSize) {
    const auto &request=*(const PLJ110RenderCacheRequest *)args->structureInput;
    if(request.abi==PLJ110_RENDER_ABI&&request.operation==(PLJ110RenderClean|PLJ110RenderDefer)) {
     if(!render_engine->cache_defer)return kIOReturnUnsupported;
     return render_engine->cache_defer(context,&request);
    }
    if(!context->scope_only&&context->submit_lock&&request.abi==PLJ110_RENDER_ABI&&!request.reserved&&
       request.operation&&!(request.operation&~3u)&&request.bytes&&
       !((request.offset|request.bytes)&(PLJ110_RENDER_CACHE_ATOM-1))) {
     IOLockLock(context->submit_lock);
     auto *r=resource(request.handle);
     const bool wc_ok=r&&r->write_combined&&request.offset<=r->bytes&&request.bytes<=r->bytes-request.offset;
     IOLockUnlock(context->submit_lock);
     if(wc_ok) {
      __asm__ volatile("dsb oshst":::"memory");
      return kIOReturnSuccess;
     }
    }
   }
  }
  IOLockLock(context->lock);
  IOReturn kr=operation(selector,args);IOLockUnlock(context->lock);return kr;
 }
};
OSDefineMetaClassAndStructors(PLJ110RenderUserClient,IOUserClient);
class PLJ110Render : public IOService {
 OSDeclareDefaultStructors(PLJ110Render);
public:
 IOReturn newUserClient(task_t task,void *security,UInt32 type,OSDictionary *props,IOUserClient **handler) APPLE_KEXT_OVERRIDE {
  if(!handler)return kIOReturnBadArgument;
  *handler=nullptr;
  auto *client=new PLJ110RenderUserClient;if(!client)return kIOReturnNoMemory;
  /* A denied init may return before IORegistryEntry has its reserved state.
   * Never call getProvider() on that object. Detach only after attach succeeds. */
  if(!client->initWithTask(task,security,type,props)) {
   IOLog("PLJ110 RENDER CLIENT: init refused pid=%d type=%u;release before attach\n",proc_selfpid(),type);
   client->release();return kIOReturnNotPrivileged;
  }
  if(!client->attach(this)) {
   IOLog("PLJ110 RENDER CLIENT: attach refused pid=%d\n",proc_selfpid());
   client->release();return kIOReturnNotPrivileged;
  }
  if(!client->start(this)) {
   IOLog("PLJ110 RENDER CLIENT: start refused pid=%d\n",proc_selfpid());
   client->detach(this);client->release();return kIOReturnNotPrivileged;
  }
  *handler=client;return kIOReturnSuccess;
 }
};
OSDefineMetaClassAndStructors(PLJ110Render,IOService);
/* Phase 5 (PLJ110ScanoutPool.h). Called by the framebuffer under the scan-out pool lock for a context
 * that is still in the pool, i.e. not yet past plj110_scanout_owner_gone() in free(): the
 * context memory is alive. Only two atomics are read; no context lock. */
extern "C" bool plj110_render_context_state(uintptr_t owner,uint64_t *completed,bool *failed) {
 const PLJ110RenderContext *c=(const PLJ110RenderContext *)owner;
 if(!c||!completed||!failed)return false;
 *completed=__atomic_load_n(&c->completed_submission,__ATOMIC_ACQUIRE);
 *failed=__atomic_load_n(&c->disabled,__ATOMIC_ACQUIRE);
 return true;
}
extern "C" int plj110_render_gpu_timestamp(uint64_t *out) {
 if(!out||!render_engine||!render_engine->timestamp)return kIOReturnNotReady;
 return render_engine->timestamp(out);
}
extern "C" void plj110_render_install(const PLJ110RenderEngine *engine) {if(!render_engine&&!render_published)render_engine=engine;}
extern "C" void plj110_render_publish(void) {
 if(render_published)return;PLJ110RenderCaps caps;if(!render_caps_ready(&caps))return;
 if(!render_retire_start()){IOLog("PLJ110 RENDER SERVICE: retirement worker unavailable;not publishing\n");return;}
 auto *service=new PLJ110Render;IOService *root=IOService::getServiceRoot();
 if(!service||!root||!service->init()||!service->attach(root)||!service->start(root)) {
  if(service){if(service->getProvider()==root)service->detach(root);service->release();}return;
 }
 service->setName(PLJ110_RENDER_SERVICE);service->setProperty("PLJ110RenderABI",PLJ110_RENDER_ABI,32);service->setProperty("PLJ110RenderReady",true);
 service->setProperty("PLJ110RenderCapabilities",caps.capabilities,32);service->registerService(kIOServiceSynchronous);
 __atomic_store_n(&render_published,true,__ATOMIC_RELEASE);
 IOLog("PLJ110 RENDER SERVICE: registered caps=0x%x;native Metal discovery allowed after guarded payload deployment\n",caps.capabilities);
}

/* SPDX-License-Identifier: MIT */
#include "PLJ110RenderMemory.h"
#include <kern/task.h>
#include <kern/cpu_data.h>
#include <libkern/libkern.h>
#include <vm/memory_types.h>
extern "C" unsigned int pmap_cache_attributes(ppnum_t);
extern "C" void pmap_set_cache_attributes(ppnum_t,unsigned int);

/* UniXNU NativeAdrenoReassertWriteCombined, adapted to retained 16 KiB
 * IOMemoryDescriptors. Never alter host imports: only driver-owned WC BOs
 * qualify. Creation-time mode is not proof that later views kept that mode.
 * pmap's attribute transition synchronizes cacheable lines before WC use. */
IOReturn plj110_render_memory_reassert_wc(PLJ110RenderContext *c,uint64_t *checked,uint64_t *reset) {
 if(!c||!checked||!reset||c->disabled||c->exposed)return kIOReturnNotReady;
 *checked=*reset=0;
 for(auto &r:c->resources)if(r.memory&&r.write_combined) {
  if(r.imported||r.scanout)continue;   // write-combined host imports keep their own pages' mode; scan-out slots are LK memory outside the VM
  if(!r.prepared||(r.bytes&(PAGE_SIZE-1)))return kIOReturnBadArgument;
  for(uint64_t off=0;off<r.bytes;) {
   IOByteCount bytes=0;
   uint64_t pa=r.memory->getPhysicalSegment(off,&bytes,kIOMemoryMapperNone);
   if(bytes>r.bytes-off)bytes=r.bytes-off;
   if(!pa||!bytes||((pa|bytes)&(PAGE_SIZE-1))||pa+bytes<pa)return kIOReturnBadArgument;
   for(uint64_t at=pa;at<pa+bytes;at+=PAGE_SIZE) {
    ppnum_t page=(ppnum_t)(at>>PAGE_SHIFT);++*checked;
    if((pmap_cache_attributes(page)&VM_WIMG_MASK)!=VM_WIMG_WCOMB) {
     pmap_set_cache_attributes(page,VM_WIMG_WCOMB);++*reset;
     if((pmap_cache_attributes(page)&VM_WIMG_MASK)!=VM_WIMG_WCOMB)return kIOReturnNotReady;
    }
   }
   off+=bytes;
  }
 }
 __asm__ volatile("dsb sy":::"memory");
 return kIOReturnSuccess;
}
IOReturn plj110_render_memory_open(PLJ110RenderContext *c) {
 if(!c||c->page_table||c->exposed||c->disabled)return kIOReturnBadArgument;
 c->page_table=plj110_render_vm_create();return c->page_table?kIOReturnSuccess:kIOReturnNoMemory;
}
bool plj110_render_memory_close(PLJ110RenderContext *c) {
 if(!c||c->exposed)return false;
 if(!plj110_render_vm_destroy(c->page_table))return false;
 c->page_table=nullptr;return true;
}
IOReturn plj110_render_memory_map(PLJ110RenderContext *c,const PLJ110RenderVMEntry *entry) {
 if(!c||!c->page_table||c->disabled)return kIOReturnNotReady;
 if(c->exposed)return kIOReturnBusy;
 return plj110_render_vm_map(c->page_table,entry);
}
IOReturn plj110_render_memory_unmap(PLJ110RenderContext *c,const PLJ110RenderVMEntry *entry) {
 if(!c||!c->page_table||c->disabled)return kIOReturnNotReady;
 if(c->exposed)return kIOReturnBusy;
 return plj110_render_vm_unmap(c->page_table,entry);
}
extern "C" vm_map_address_t phystokv(uint64_t pa);
/* rev252ck: maintain [begin, end) of a prepared (wired) descriptor through the kernel's physical aperture, one
 * physical segment at a time, 64 KiB per preemption-off run. Used when a host import's kernel alias cannot be made
 * (94.txt: createMappingInTask failed in a submission -> kIOReturnNoMemory -> PanVK device lost). The pages are
 * ordinary RAM wired by prepare(); data-cache maintenance by VA on the aperture alias reaches the same lines. */
static IOReturn plj110_render_cache_physical(PLJ110RenderResource *r,uint64_t begin,uint64_t end,uint32_t operation) {
 uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
 const uint64_t line=4ULL<<((ctr>>16)&15);
 for(uint64_t at=begin;at<end;) {
  IOByteCount seg=0;uint64_t pa=r->memory->getPhysicalSegment(at,&seg,kIOMemoryMapperNone);
  if(!pa||!seg)return kIOReturnBadArgument;
  uint64_t bytes=end-at;if(bytes>seg)bytes=seg;
  for(uint64_t done=0;done<bytes;) {
   uint64_t chunk=bytes-done;if(chunk>(64u<<10))chunk=64u<<10;
   uint64_t va=phystokv(pa+done);if(!va)return kIOReturnBadArgument;
   uint64_t a=va&~(line-1),e=va+chunk;
   disable_preemption();
   __asm__ volatile("dsb sy":::"memory");
   for(;a<e;a+=line) {
    if(operation==(PLJ110RenderClean|PLJ110RenderInvalidate))__asm__ volatile("dc civac, %0"::"r"(a):"memory");
    else if(operation==PLJ110RenderClean)__asm__ volatile("dc cvac, %0"::"r"(a):"memory");
    else __asm__ volatile("dc ivac, %0"::"r"(a):"memory");
   }
   __asm__ volatile("dsb sy":::"memory");
   enable_preemption();
   done+=chunk;
  }
  at+=bytes;
 }
 return kIOReturnSuccess;
}
IOReturn plj110_render_memory_cache_spans(PLJ110RenderContext *c,PLJ110RenderResource *r,
 const PLJ110RenderCacheSpan *spans,unsigned count,uint32_t operation,uint64_t *completed_bytes) {
 if(!c||!r||!r->memory||!r->prepared||!completed_bytes||count>PLJ110_RENDER_KERNEL_MAPPINGS||
    (count&&!spans)||!operation||(operation&~3u))return kIOReturnBadArgument;
 *completed_bytes=0;
 if(c->disabled)return kIOReturnNotReady;if(c->exposed)return kIOReturnBusy;
 if(!count)return kIOReturnSuccess;
 uint64_t total=0,prior_end=0;
 for(unsigned i=0;i<count;i++) {
  const auto &span=spans[i];
  if(span.begin>=span.end||span.end>r->bytes||
     ((span.begin|span.end)&(PLJ110_RENDER_CACHE_ATOM-1))||
     (i&&span.begin<prior_end))return kIOReturnBadArgument;
  total+=span.end-span.begin;prior_end=span.end;
 }
 /* A write-combined BO's lines never enter a CPU cache (no cacheable alias:
  * the memory entry's cache mode covers the pages and every view), and it
  * has no kernel mapping to address anyway: nothing to maintain. */
 if(r->write_combined) {
  r->initial_cache_clean=true;*completed_bytes=total;return kIOReturnSuccess;
 }
 /* Prefault: the cache loop below runs with preemption disabled, where a
  * lazily populated kernel alias of task memory cannot take a page fault. */
 IOOptionBits options=kIOMapAnywhere|kIOMapPrefault;
 if(r->memory->getDirection()==kIODirectionOut)options|=kIOMapReadOnly;
 /* Native BOs already have a descriptor-owned kernel alias. Do not repeatedly
  * create/destroy VM mappings for every small explicit upload and submission.
  * Host imports retain their real pinned descriptor and permission-checked
  * temporary alias; no snapshot/copy can replace no-copy or IOSurface memory. */
 IOMemoryMap *mapping=nullptr;
 uint64_t address=0,length=r->memory->getLength();
 if(r->imported) {
  mapping=r->cache_mapping;
  if(!mapping) {
   mapping=r->memory->createMappingInTask(kernel_task,0,options);
   if(!mapping) {
    static unsigned logged;
    if(logged<16){logged++;IOLog("PLJ110 RENDER CACHE: kernel alias of import handle=%u bytes=%llu failed;physical-aperture maintenance\n",
     r->handle,(unsigned long long)r->bytes);}
    for(unsigned i=0;i<count;i++) {
     IOReturn kr=plj110_render_cache_physical(r,spans[i].begin,spans[i].end,operation);
     if(kr!=kIOReturnSuccess)return kr;
    }
    *completed_bytes=total;return kIOReturnSuccess;
   }
   address=mapping->getAddress();length=mapping->getLength();
   if(!address||(address&(PLJ110_RENDER_CACHE_ATOM-1))||length<r->bytes||address+length<address) {
    mapping->release();return kIOReturnBadArgument;
   }
   /* A host import's kernel alias maps another task's wired pages and may
    * still lack PTEs (pan220 panicked: DC CIVAC translation fault at the first
    * line of an imported 14 MB IOSurface). Fault every wired page in ONCE when
    * the persistent kernel mapping is created (while preemption is enabled);
    * the pages stay wired and PTEs remain valid until r->cache_mapping is
    * released, avoiding 9M+ redundant page walks that pulled lines into L1/L2
    * right before DC CIVAC evicted them. */
   for(uint64_t at=0;at<r->bytes;at+=PAGE_SIZE)
    (void)*(volatile const uint8_t *)(address+at);
   r->cache_mapping=mapping;
  } else {
   address=mapping->getAddress();length=mapping->getLength();
  }
 }else address=(uint64_t)((IOBufferMemoryDescriptor *)r->memory)->getBytesNoCopy();
 if(!address||(address&(PLJ110_RENDER_CACHE_ATOM-1))||length<r->bytes||address+length<address) {
  if(mapping){mapping->release();r->cache_mapping=nullptr;}return kIOReturnBadArgument;
 }

 /* Adapted from UniXNU Adreno740 8638683: close each bounded run's DSB
  * on the same CPU as its DC instructions. Cacheability/coherency is NOT
  * inferred. One batch spans only one descriptor; aliases across resources
  * are never deduplicated. 64KiB cap bounds preemption-off latency. */
 unsigned index=0;uint64_t cursor=spans[0].begin,runs=0;
 while(index<count) {
  disable_preemption();
  uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
  uint64_t line=4ULL<<((ctr>>16)&15);
  if(line>PLJ110_RENDER_CACHE_ATOM||PLJ110_RENDER_CACHE_ATOM%line||(address&(line-1))) {
   enable_preemption();return kIOReturnNotAligned;
  }
  uint64_t budget=64u<<10;
  __asm__ volatile("dsb sy":::"memory");
  while(index<count&&budget) {
   uint64_t bytes=spans[index].end-cursor;
   if(bytes>budget)bytes=budget;
   uint64_t begin=address+cursor,end=begin+bytes;
#define PLJ110_CACHE_LINES(instruction) do { \
 uint64_t at=begin; \
 for(;end-at>=4*line;at+=4*line) { \
  __asm__ volatile(instruction ", %0\n\t" instruction ", %1\n\t" \
                   instruction ", %2\n\t" instruction ", %3" \
   ::"r"(at),"r"(at+line),"r"(at+2*line),"r"(at+3*line):"memory"); \
 } \
 for(;at<end;at+=line)__asm__ volatile(instruction ", %0"::"r"(at):"memory"); \
} while(0)
   if(operation==(PLJ110RenderClean|PLJ110RenderInvalidate)) { PLJ110_CACHE_LINES("dc civac"); }
   else if(operation==PLJ110RenderClean) { PLJ110_CACHE_LINES("dc cvac"); }
   else { PLJ110_CACHE_LINES("dc ivac"); }
#undef PLJ110_CACHE_LINES
   budget-=bytes;cursor+=bytes;
   if(cursor==spans[index].end&&++index<count)cursor=spans[index].begin;
  }
  __asm__ volatile("dsb sy":::"memory");
  enable_preemption();runs++;
 }
 if((operation&PLJ110RenderClean)&&total==r->bytes&&spans[0].begin==0)
  r->initial_cache_clean=true;
 *completed_bytes=total;
 /* Existing owner/context serialization covers this telemetry. Count phase
  * barriers versus old one-pair-per-range behavior; runs may be GREATER for
  * large buffers because CPU migration safety takes priority. */
 static uint64_t batches=0,range_total=0,run_total=0;
 range_total+=count;run_total+=runs;
 if(++batches%8192==0)IOLog("PLJ110 RENDER cache-batch: batches=%llu ranges=%llu bounded_runs=%llu;64KiB CPU-pinned runs,no cache bytes omitted\n",batches,range_total,run_total);
 return kIOReturnSuccess;
}
IOReturn plj110_render_memory_cache(PLJ110RenderContext *c,PLJ110RenderResource *r,const PLJ110RenderCacheRequest *request) {
 if(!r||!request||request->abi!=PLJ110_RENDER_ABI||request->handle!=r->handle||
    request->reserved||!request->bytes||request->offset>r->bytes||request->bytes>r->bytes-request->offset)
  return kIOReturnBadArgument;
 PLJ110RenderCacheSpan span={request->offset,request->offset+request->bytes,0};uint64_t completed=0;
 return plj110_render_memory_cache_spans(c,r,&span,1,request->operation,&completed);
}
/* H2 coherency probe: sample one atom of a GPU-written range after the job's
 * GPU flush. The plain loads go through the physical aperture (phystokv, the
 * rev252ck maintenance alias): cache lines are physically tagged past L1, so
 * they resolve to the same lines the client mapping uses, and the CIVAC
 * below reaches those lines for the same reason the rev252ck path relies on.
 * A mismatch is a true positive (the CPU held a line the GPU write-back did
 * not invalidate, i.e. the ACE-Lite snoop claim fails for this resource); a
 * match is evidence, not proof. The reference maintenance is CIVAC, never
 * IVAC, so a concurrently dirty CPU line is written back, not discarded; the
 * sampled atom ends up maintained exactly as the non-coherent path would
 * maintain it, so probing can only add maintenance, never remove it. */
bool plj110_render_memory_coherency_sample(PLJ110RenderResource *r,uint64_t offset,
 uint64_t *match,uint64_t *mismatch) {
 if(!r||!r->memory||!r->prepared||!match||!mismatch||(offset&(PLJ110_RENDER_CACHE_ATOM-1))||
    offset>r->bytes||PLJ110_RENDER_CACHE_ATOM>r->bytes-offset)return false;
 IOByteCount seg=0;uint64_t pa=r->memory->getPhysicalSegment(offset,&seg,kIOMemoryMapperNone);
 if(!pa||seg<PLJ110_RENDER_CACHE_ATOM)return false;
 uint64_t va=phystokv(pa);if(!va)return false;
 uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
 const uint64_t line=4ULL<<((ctr>>16)&15);
 if(line>PLJ110_RENDER_CACHE_ATOM||(va&(line-1)))return false;
 static const uint64_t at[4]={0,64,128,192};
 uint64_t before[4],after[4];
 __asm__ volatile("dmb ish":::"memory");
 for(unsigned i=0;i<4;i++)before[i]=*(volatile uint64_t *)(va+at[i]);
 disable_preemption();
 __asm__ volatile("dsb sy":::"memory");
 for(uint64_t a=va;a<va+PLJ110_RENDER_CACHE_ATOM;a+=line)
  __asm__ volatile("dc civac, %0"::"r"(a):"memory");
 __asm__ volatile("dsb sy":::"memory");
 enable_preemption();
 __asm__ volatile("dmb ish":::"memory");
 for(unsigned i=0;i<4;i++)after[i]=*(volatile uint64_t *)(va+at[i]);
 for(unsigned i=0;i<4;i++)if(before[i]==after[i])(*match)++;else (*mismatch)++;
 return true;
}
uint64_t plj110_render_memory_publish(PLJ110RenderContext *c) {
 if(!c||!c->page_table||c->exposed||c->disabled)return 0;
 uint64_t root=plj110_render_vm_publish(c->page_table);
 /* Mark before hardware publication. A failed AS install still requires
  * verified detach; ownership cannot be inferred from a return code. */
 if(root)c->exposed=true;return root;
}
void plj110_render_memory_detached(PLJ110RenderContext *c) {
 /* Only after engine-confirmed stop, full GPU flush and AS detach. */
 if(!c)return;plj110_render_vm_mark_detached(c->page_table);c->exposed=false;
}

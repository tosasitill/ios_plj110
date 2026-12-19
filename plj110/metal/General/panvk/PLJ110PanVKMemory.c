/* SPDX-License-Identifier: MIT */
#include "PLJ110PanVKMemory.h"
#include "kmod/pan_kmod_backend.h"
#include "../PLJ110RenderTransport.h"
#include "drm-uapi/panthor_drm.h"
#include <errno.h>
#include "util/log.h"
#include <string.h>
#include <stdlib.h>
void plj110_sync_drain(struct util_sync_provider *);   /* PLJ110PanVKSync.c */
#define PLJ110_BO_FLAGS (PAN_KMOD_BO_FLAG_EXECUTABLE|PAN_KMOD_BO_FLAG_NO_MMAP|PAN_KMOD_BO_FLAG_WB_MMAP)
/* Native mappings this device may hold. The caps still report the ABI's 1024
 * (PLJ110_RENDER_MAX_MAPPINGS) for older plugins; kernels from 2026-11-01 accept
 * PLJ110_RENDER_KERNEL_MAPPINGS (4096). With 1024, backboardd filled this table
 * after a minute of animations and the whole device was failed (DeviceLost).
 * Against an older kernel the kernel's own limit still refuses cleanly. */
#define PLJ110_PANVK_MAX_MAPPINGS 8192u /* matches PLJ110_RENDER_KERNEL_MAPPINGS since 2026-11-29 (boot 492) */
struct plj110_dev {
 struct pan_kmod_dev base;
 struct PLJ110RenderConnection *connection;
 struct PLJ110RenderCaps caps;
 struct drm_panthor_csif_info csif;
 simple_mtx_t lock;
 struct pan_kmod_vm *vm;
 struct PLJ110RenderMapping mappings[PLJ110_PANVK_MAX_MAPPINGS];
 uint32_t count,groups[32],group_count,last_group;
 uint64_t last_submission;
 uint64_t cache_ops,cache_range_bytes,cache_bo_bytes,cache_merged;
 bool failed;
 /* Kernel PLJ110RenderAsyncSubmit (boot-arg plj110_submit_async=1) and not disabled
  * by PLJ110_SUBMIT_SYNC=1: submits return after enqueue; completion is observed
  * with PLJ110RenderFenceWait (PLJ110PanVKSync.c completion thread). */
 bool async;
 uint64_t async_completed;   /* highest id seen complete, atomic */
 /* Kernel PLJ110RenderDeferredCache (boot-arg plj110dc=1) and not disabled by
  * PLJ110_DEFER_CACHE=1: pure CPU->GPU cleans (PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH)
  * are recorded in the kernel and maintained in the next submit's publish
  * phase instead of blocking on the worker's locks inline. Invalidate syncs
  * (GPU->CPU readback) always stay inline. */
 bool defer;
 uint64_t cache_deferred;   /* deferred clean calls (telemetry only) */
};
/* cpu/cpu_maps (rev252ch): IOKit's IOMemoryDescriptor::createMappingInTask reuses a compatible mapping of
 * the same memory in the same task (no kIOMapUnique), so a second IOConnectMapMemory64 of a BO returns the
 * same address while the user client's mapping set holds it once: the first unmap removes it and the second
 * fails kIOReturnBadArgument (0xe00002c2), which poisoned the device (67.txt, 93.txt at 96.4 s). Count the
 * CPU maps per BO and unmap in the kernel only at the last. Guarded by the device lock. */
struct plj110_bo {struct pan_kmod_bo base;uint32_t memory_type,native_flags;void *imported_host;void *cpu;uint32_t cpu_maps;};
static struct plj110_dev *device(struct pan_kmod_dev *dev){return container_of(dev,struct plj110_dev,base);}
/* Every device poisoning logs once with its source line (63.txt: the device
 * was marked failed between two logged calls with no trace). */
#define PLJ110_FAIL(dev) do{ if(!(dev)->failed) plj110_panvk_log("PLJ110 PANVK FAILED: line=%d errno=%d detail=%s",__LINE__,errno,plj110_render_last_error()); \
 __atomic_store_n(&(dev)->failed,true,__ATOMIC_RELEASE); }while(0)
static int error(int e){errno=e;return -1;}
static int call(struct plj110_dev *d,uint32_t op,const void *in,size_t ilen,void *out,size_t olen) {
 if(d->failed)return error(EIO);
 int ret=plj110_render_call(d->connection,op,in,ilen,out,olen);
 if(ret) {
  int saved_errno=errno;
  bool recoverable=(op==PLJ110RenderAllocate||op==PLJ110RenderImportHost)&&(saved_errno==ENOMEM||saved_errno==ENOSPC);
  plj110_panvk_log("PLJ110 PANVK CALL: op=%u ret=%d errno=%d recoverable=%d detail=%s",op,ret,saved_errno,recoverable,plj110_render_last_error());
  if(!recoverable)PLJ110_FAIL(d);
  errno=saved_errno;
 }
 return ret;
}
static void destroy(struct pan_kmod_dev *dev) {
 struct plj110_dev *d=device(dev);
 if(d->async)plj110_sync_drain(dev->sync_ops);   /* completion thread stops using the transport */
 /* Common cleanup may flush pending cache operations; keep transport alive. */
 pan_kmod_dev_cleanup(dev);plj110_render_close(d->connection);
 simple_mtx_destroy(&d->lock);pan_kmod_dev_free(dev,d);
}
static struct pan_kmod_va_range va_range(const struct pan_kmod_dev *dev) {
 const struct plj110_dev *d=container_of(dev,const struct plj110_dev,base);
 return (struct pan_kmod_va_range){d->caps.va_start,d->caps.va_end-d->caps.va_start};
}
static struct pan_kmod_bo *allocate(struct pan_kmod_dev *dev,struct pan_kmod_vm *vm,uint64_t size,uint32_t flags) {
 struct plj110_dev *d=device(dev);
 if(!size||size>d->caps.max_buffer_bytes||(flags&~PLJ110_BO_FLAGS)|| (vm&&vm!=d->vm)) {
  plj110_panvk_log("PLJ110 PANVK ALLOC: refuse size=%llu max=%llu flags=%x bits=%x vm=%d/%d",(unsigned long long)size,
    (unsigned long long)d->caps.max_buffer_bytes,flags,flags&~PLJ110_BO_FLAGS,vm!=NULL,(vm==d->vm));
  errno=EINVAL;return NULL;
 }
 uint64_t bytes=(size+16383)&~16383ULL;
 struct plj110_bo *b=pan_kmod_dev_alloc(dev,sizeof(*b));if(!b)return NULL;
 b->cpu=NULL;b->cpu_maps=0;
 uint32_t permissions=PLJ110RenderGPURead|((flags&PAN_KMOD_BO_FLAG_EXECUTABLE)?PLJ110RenderGPUExecute:PLJ110RenderGPUWrite);
 struct PLJ110RenderAllocation request={PLJ110_RENDER_ABI,permissions,bytes,0};struct PLJ110RenderBuffer reply={0};
 simple_mtx_lock(&d->lock);
 int ret=call(d,PLJ110RenderAllocate,&request,sizeof(request),&reply,sizeof(reply));
 if(!ret&&(reply.abi!=PLJ110_RENDER_ABI||!reply.handle||!reply.memory_type||reply.bytes!=bytes||reply.flags!=permissions)) {
  PLJ110_FAIL(d);ret=error(EPROTO);
 }
 simple_mtx_unlock(&d->lock);
 if(ret) {
  plj110_panvk_log("PLJ110 PANVK ALLOC: kernel refused size=%llu bytes=%llu ret=%d errno=%d used_failed=%d",(unsigned long long)size,
    (unsigned long long)bytes,ret,errno,(int)d->failed);
  pan_kmod_dev_free(dev,b);return NULL;
 }
 if(bytes>=(4u<<20))plj110_panvk_log("PLJ110 PANVK ALLOC: size=%llu ok",(unsigned long long)bytes);
 b->memory_type=reply.memory_type;b->native_flags=permissions;
 pan_kmod_bo_init(&b->base,dev,vm,bytes,flags,reply.handle);return &b->base;
}
static void free_bo(struct pan_kmod_bo *bo) {
 struct plj110_dev *d=device(bo->dev);struct plj110_bo *b=container_of(bo,struct plj110_bo,base);
 pan_kmod_bo_cleanup(bo);simple_mtx_lock(&d->lock);
 /* Retain kernel backing until connection teardown if the caller drops a BO
  * still mapped or the GPU's ownership cannot be established. */
 for(unsigned i=0;i<d->count;i++)if(d->mappings[i].handle==bo->handle)PLJ110_FAIL(d);
 struct PLJ110RenderHandle request={PLJ110_RENDER_ABI,bo->handle};
 if(!d->failed)call(d,PLJ110RenderRelease,&request,sizeof(request),NULL,0);
 simple_mtx_unlock(&d->lock);pan_kmod_dev_free(bo->dev,b);
}
static struct pan_kmod_bo *import_bo(struct pan_kmod_dev *dev,int fd){(void)dev;(void)fd;errno=ENOTSUP;return NULL;}
static int export_bo(struct pan_kmod_bo *bo){(void)bo;return error(ENOTSUP);}
static void *map_cpu(struct pan_kmod_bo *bo,int prot,int flags,void *hint) {
 struct plj110_dev *d=device(bo->dev);struct plj110_bo *b=container_of(bo,struct plj110_bo,base);
 if(hint||flags!=MAP_SHARED||prot!=(PROT_READ|PROT_WRITE)||(bo->flags&PAN_KMOD_BO_FLAG_NO_MMAP)){errno=ENOTSUP;return MAP_FAILED;}
 if(b->imported_host) {
  // Vulkan's map entrypoint requests Read+Write. Do not return a read-only
  // owner's pointer as a writable mapping; no-copy users retain their pointer.
  if((prot&PROT_WRITE)&&!(b->native_flags&PLJ110RenderGPUWrite)){errno=EACCES;return MAP_FAILED;}
  return b->imported_host;
 }
 simple_mtx_lock(&d->lock);uint64_t bytes=0;
 if(b->cpu&&!d->failed&&b->cpu_maps<UINT32_MAX){b->cpu_maps++;void *again=b->cpu;simple_mtx_unlock(&d->lock);return again;}
 void *ptr=d->failed?NULL:plj110_render_map_buffer(d->connection,b->memory_type,&bytes);
 if(ptr&&bytes!=bo->size){plj110_render_unmap_buffer(d->connection,b->memory_type,ptr);ptr=NULL;PLJ110_FAIL(d);errno=EPROTO;}
 if(ptr){b->cpu=ptr;b->cpu_maps=1;}
 simple_mtx_unlock(&d->lock);return ptr?ptr:MAP_FAILED;
}
/* Offset/size are BO-relative, not virtual addresses. Round outward only
 * inside the allocation's cache atoms; never wrap or widen to unrelated BOs.
 * This describes THIS cache operation, not all CPU writes or GPU resources. */
static int cache_request(struct pan_kmod_bo *bo,uint64_t offset,uint64_t bytes,
 enum pan_kmod_bo_sync_type type,struct PLJ110RenderCacheRequest *req) {
 if(!bo||!bytes||offset>=bo->size||bytes>bo->size-offset||
    (type!=PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH&&type!=PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE))return error(EINVAL);
 uint64_t start=offset&~(uint64_t)(PLJ110_RENDER_CACHE_ATOM-1);
 if(offset+bytes>UINT64_MAX-(PLJ110_RENDER_CACHE_ATOM-1))return error(EINVAL);
 uint64_t end=(offset+bytes+PLJ110_RENDER_CACHE_ATOM-1)&~(uint64_t)(PLJ110_RENDER_CACHE_ATOM-1);
 if(end>bo->size)return error(EINVAL);
 *req=(struct PLJ110RenderCacheRequest){PLJ110_RENDER_ABI,bo->handle,
  type==PAN_KMOD_BO_SYNC_CPU_CACHE_FLUSH?PLJ110RenderClean:(PLJ110RenderClean|PLJ110RenderInvalidate),0,start,end-start};
 return 0;
}
/* Caller holds d->lock. Byte counts describe completed cache calls, not GPU
 * work, a complete dirty set or bytes saved inside render_submit. With the
 * kernel's deferred-cache capability (plj110dc) a pure clean is recorded in the
 * kernel and maintained at the next submit's publish phase; the call returns
 * without taking the worker's locks. Invalidate-bearing syncs stay inline. */
static int cache_call(struct plj110_dev *d,struct pan_kmod_bo *bo,const struct PLJ110RenderCacheRequest *req) {
 struct PLJ110RenderCacheRequest send=*req;
 if(d->defer&&send.operation==PLJ110RenderClean) {
  send.operation=PLJ110RenderClean|PLJ110RenderDefer;
  d->cache_deferred++;
 }
 int ret=call(d,PLJ110RenderCache,&send,sizeof(send),NULL,0);
 if(!ret) {
  d->cache_ops++;d->cache_range_bytes+=send.bytes;d->cache_bo_bytes+=bo->size;
  if(d->cache_ops<=4||d->cache_ops%128==0)
   plj110_panvk_log("PLJ110 PANVK CACHE RANGE: calls=%llu range_bytes_avg=%llu bo_bytes_avg=%llu merged=%llu deferred=%llu;explicit ops,deferred maintained at next submit (plj110dc)",
    (unsigned long long)d->cache_ops,(unsigned long long)(d->cache_range_bytes/d->cache_ops),
    (unsigned long long)(d->cache_bo_bytes/d->cache_ops),(unsigned long long)d->cache_merged,
    (unsigned long long)d->cache_deferred);
 }
 return ret;
}
int plj110_pan_kmod_sync_cpu(struct pan_kmod_bo *bo,uint64_t offset,uint64_t bytes,enum pan_kmod_bo_sync_type type) {
 struct PLJ110RenderCacheRequest req;
 if(cache_request(bo,offset,bytes,type,&req))return -1;
 struct plj110_dev *d=device(bo->dev);
 simple_mtx_lock(&d->lock);int ret=cache_call(d,bo,&req);simple_mtx_unlock(&d->lock);
 return ret;
}
static int flush_maps(struct pan_kmod_dev *dev) {
 struct plj110_dev *d=device(dev);int result=0;simple_mtx_lock(&d->lock);
 struct pan_kmod_bo *pending_bo=NULL;struct PLJ110RenderCacheRequest pending={0};
 util_dynarray_foreach(&dev->pending_bo_syncs.array,struct pan_kmod_deferred_bo_sync,sync) {
  if(!sync->bo||sync->bo->dev!=dev||sync->start>sync->bo->size||sync->size>sync->bo->size-sync->start){result=error(EINVAL);PLJ110_FAIL(d);break;}
  if(!sync->size)continue;
  /* Deferred uploads (imports included) already carry exact ranges. Merge
   * consecutive overlapping/adjacent operations only for the SAME BO and
   * operation. Never reorder an invalidate past a clean or across another BO
   * which could be an alias. No merging across submits or immediate calls. */
  struct PLJ110RenderCacheRequest req;
  if(cache_request(sync->bo,sync->start,sync->size,sync->type,&req)){result=-1;PLJ110_FAIL(d);break;}
  if(pending_bo==sync->bo&&pending.operation==req.operation&&
     req.offset<=pending.offset+pending.bytes&&pending.offset<=req.offset+req.bytes) {
   uint64_t start=MIN2(pending.offset,req.offset),end=MAX2(pending.offset+pending.bytes,req.offset+req.bytes);
   pending.offset=start;pending.bytes=end-start;d->cache_merged++;
  }else {
   if(pending_bo){result=cache_call(d,pending_bo,&pending);if(result)break;}
   pending_bo=sync->bo;pending=req;
  }
 }
 if(!result&&pending_bo)result=cache_call(d,pending_bo,&pending);
 simple_mtx_unlock(&d->lock);return result;
}
static bool wait_bo(struct pan_kmod_bo *bo,int64_t timeout,bool read_only) {
 /* Conservatively wait for the last submission on the entire connection.
  * Until command-resource dependency tracking exists, every BO is included. */
 (void)read_only;
 struct plj110_dev *d=device(bo->dev);simple_mtx_lock(&d->lock);
 bool ready=false;
 if(d->failed)errno=EIO;
 else if(!d->last_submission||!d->last_group)ready=true;
 else {
  uint64_t ns=timeout<0?10000000000ULL:MIN2((uint64_t)timeout,10000000000ULL);
  struct PLJ110RenderWaitRequest req={PLJ110_RENDER_ABI,d->last_group,d->last_submission,ns};
  struct PLJ110RenderCompletion reply={0};
  if(!call(d,d->async?PLJ110RenderFenceWait:PLJ110RenderWait,&req,sizeof(req),&reply,sizeof(reply))) {
   ready=reply.abi==PLJ110_RENDER_ABI&&reply.group==req.group&&reply.submission_id==req.submission_id&&
    reply.completed_id==req.submission_id&&!reply.status&&!reply.fault_status&&!reply.exception_type&&!reply.fault_address&&!reply.reserved;
   if(!ready){PLJ110_FAIL(d);errno=EPROTO;}
  }
 }
 simple_mtx_unlock(&d->lock);return ready;
}
static struct pan_kmod_vm *create_vm(struct pan_kmod_dev *dev,uint32_t flags,uint64_t start,uint64_t size) {
 struct plj110_dev *d=device(dev);
 if(flags||!size||start<d->caps.va_start||start>=d->caps.va_end||size>d->caps.va_end-start){errno=ENOTSUP;return NULL;}
 simple_mtx_lock(&d->lock);
 if(d->vm||d->failed){simple_mtx_unlock(&d->lock);errno=EBUSY;return NULL;}
 struct pan_kmod_vm *vm=pan_kmod_dev_alloc(dev,sizeof(*vm));
 if(vm){pan_kmod_vm_init(vm,dev,0,flags);d->vm=vm;}
 simple_mtx_unlock(&d->lock);return vm;
}
static int unmap_slot(struct plj110_dev *d,unsigned i) {
 if(call(d,PLJ110RenderUnmap,&d->mappings[i],sizeof(d->mappings[i]),NULL,0))return -1;
 d->mappings[i]=d->mappings[--d->count];return 0;
}
static void destroy_vm(struct pan_kmod_vm *vm) {
 struct plj110_dev *d=device(vm->dev);simple_mtx_lock(&d->lock);
 if(d->group_count)PLJ110_FAIL(d); /* groups must be destroyed before their VM */
 while(d->count&&!d->failed)if(unmap_slot(d,d->count-1))break;
 d->vm=NULL;simple_mtx_unlock(&d->lock);
 pan_kmod_vm_cleanup(vm);pan_kmod_dev_free(vm->dev,vm);
}
static int bind_vm(struct pan_kmod_vm *vm,enum pan_kmod_vm_op_mode mode,struct pan_kmod_vm_op *ops,uint32_t count) {
 struct plj110_dev *d=device(vm->dev);
 if(mode!=PAN_KMOD_VM_OP_MODE_IMMEDIATE||count>PLJ110_RENDER_MAX_MAPPINGS||(count&&!ops))return error(ENOTSUP);
 simple_mtx_lock(&d->lock);int result=0;
 if(d->failed||d->vm!=vm){result=error(EIO);goto done;}
 for(unsigned op=0;op<count;op++) {
  struct pan_kmod_vm_op *r=&ops[op];
  if(r->flags||r->signal.count||r->wait.count||!r->va.size||((r->va.start|r->va.size)&4095)||
     r->va.start<d->caps.va_start||r->va.start>=d->caps.va_end||r->va.size>d->caps.va_end-r->va.start){result=error(EINVAL);break;}
  if(r->type==PAN_KMOD_VM_OP_TYPE_MAP) {
   if(!r->map.bo||r->map.bo->dev!=vm->dev||r->map.bo_offset<0||((uint64_t)r->map.bo_offset&4095)||
      (uint64_t)r->map.bo_offset>r->map.bo->size||r->va.size>r->map.bo->size-(uint64_t)r->map.bo_offset||d->count==PLJ110_PANVK_MAX_MAPPINGS) {
    result=error(EINVAL);break;
   }
   struct plj110_bo *b=container_of(r->map.bo,struct plj110_bo,base);
   struct PLJ110RenderMapping request={PLJ110_RENDER_ABI,b->base.handle,b->native_flags,0,(uint64_t)r->map.bo_offset,r->va.start,r->va.size};
   result=call(d,PLJ110RenderMap,&request,sizeof(request),NULL,0);if(result)break;
   d->mappings[d->count++]=request;
  }else if(r->type==PAN_KMOD_VM_OP_TYPE_UNMAP) {
   /* PanVK unmaps its adjacent double-mapped descriptor ring in one range.
    * Validate coverage first, then remove the exact native mappings. Partial
    * native mappings require a split implementation and remain refused. */
   uint64_t at=r->va.start,end=at+r->va.size;
   while(at<end) {
    unsigned i=0;while(i<d->count&&d->mappings[i].gpu_address!=at)i++;
    if(i==d->count||d->mappings[i].bytes>end-at){result=error(ENOTSUP);break;}
    at+=d->mappings[i].bytes;
   }
   if(result)break;
   at=r->va.start;
   while(at<end) {
    unsigned i=0;while(i<d->count&&d->mappings[i].gpu_address!=at)i++;
    uint64_t bytes=d->mappings[i].bytes;
    if((result=unmap_slot(d,i)))break;at+=bytes;
   }
   if(result)break;
  }else {result=error(ENOTSUP);break;}
 }
 /* A multi-op request can partially succeed. Fail the VM instead of retrying
  * or presenting the remaining operations as an atomic rollback. */
 if(result)PLJ110_FAIL(d);
done:simple_mtx_unlock(&d->lock);return result;
}
static enum pan_kmod_vm_state vm_state(struct pan_kmod_vm *vm) {
 struct plj110_dev *d=device(vm->dev);simple_mtx_lock(&d->lock);bool failed=d->failed;simple_mtx_unlock(&d->lock);
 return failed?PAN_KMOD_VM_FAULTY:PAN_KMOD_VM_USABLE;
}
static uint64_t timestamp(const struct pan_kmod_dev *dev) {
 struct plj110_dev *d=device((struct pan_kmod_dev *)dev);uint64_t value=0;simple_mtx_lock(&d->lock);
 call(d,PLJ110RenderTimestamp,NULL,0,&value,sizeof(value));simple_mtx_unlock(&d->lock);return value;
}
static const struct pan_kmod_ops ops={
 .dev_destroy=destroy,.dev_query_user_va_range=va_range,.bo_alloc=allocate,.bo_free=free_bo,
 .bo_import=import_bo,.bo_export=export_bo,.bo_mmap=map_cpu,.flush_bo_map_syncs=flush_maps,.bo_wait=wait_bo,
 .vm_create=create_vm,.vm_destroy=destroy_vm,.vm_bind=bind_vm,.vm_query_state=vm_state,.query_timestamp=timestamp,
};
struct pan_kmod_dev *plj110_pan_kmod_create(const struct pan_kmod_allocator *allocator,struct util_sync_provider *sync) {
 if(!allocator||!sync||!sync->finalize){errno=EINVAL;return NULL;}
 struct plj110_dev *d=pan_kmod_alloc(allocator,sizeof(*d));if(!d)return NULL;
 d->connection=plj110_render_open(&d->caps);if(!d->connection){pan_kmod_free(allocator,d);return NULL;}
 const struct PLJ110RenderCaps *c=&d->caps;
 if(c->cs_registers<4||c->cs_registers>256||(c->cs_registers&1)||c->cs_unpreserved_registers>c->cs_registers||!c->max_threads||!c->max_workgroup_threads||!(c->thread_features>>24)||!(c->thread_features&0x3fffff)||!c->timestamp_frequency) {
  plj110_render_close(d->connection);pan_kmod_free(allocator,d);errno=EPROTO;return NULL;
 }
 struct pan_kmod_driver driver={0};
 if(pan_kmod_dev_init(&d->base,-1,PAN_KMOD_DEV_FLAG_MMAP_SYNC_THROUGH_KERNEL,&driver,allocator,&ops,sync)) {
  plj110_render_close(d->connection);pan_kmod_free(allocator,d);return NULL;
 }
 simple_mtx_init(&d->lock,mtx_plain);
 d->async=(c->capabilities&PLJ110RenderAsyncSubmit)&&!getenv("PLJ110_SUBMIT_SYNC");
 d->defer=(c->capabilities&PLJ110RenderDeferredCache)&&!getenv("PLJ110_DEFER_CACHE");
 plj110_panvk_log("PLJ110 PANVK SUBMIT: mode=%s (kernel caps 0x%x) cache=%s",d->async?"async":"sync",c->capabilities,
  d->defer?"deferred clean (plj110dc)":"inline");
 d->base.props=(struct pan_kmod_dev_props){.gpu_id=c->gpu_id,.gpu_variant=c->core_features&255,.gpu_features=c->gpu_features,
  .shader_present=c->shader_present,.tiler_features=c->tiler_features,.mem_features=c->mem_features,.mmu_features=c->mmu_features,
  .l2_features=c->l2_features,.max_threads_per_core=c->max_threads,.max_threads_per_wg=c->max_workgroup_threads,
  .max_tasks_per_core=c->thread_features>>24,.num_registers_per_core=c->thread_features&0x3fffff,
  .max_tls_instance_per_core=c->max_threads,.afbc_features=c->afbc_features,.gpu_can_query_timestamp=true,
  .timestamp_frequency=c->timestamp_frequency,.timestamp_cycles_to_ns_factor=1e9/(double)c->timestamp_frequency,
  .allowed_group_priorities_mask=PAN_KMOD_GROUP_ALLOW_PRIORITY_LOW|PAN_KMOD_GROUP_ALLOW_PRIORITY_MEDIUM,
  .supported_bo_flags=PLJ110_BO_FLAGS,.pgsize_bitmap=PAN_PGSIZE_4K,.is_io_coherent=false};
 /* Frozen Mesa cs_builder.h defines CS_MAX_SB_COUNT16 for PAN_ARCH>=11.
  * plj110_render_open has already required the exact e8800010 v14 GPU. */
 d->csif=(struct drm_panthor_csif_info){.cs_slot_count=c->max_streams,.cs_reg_count=c->cs_registers,.scoreboard_slot_count=16,
  .unpreserved_cs_reg_count=c->cs_unpreserved_registers};
 memcpy(d->base.props.texture_features,c->texture_features,sizeof(c->texture_features));return &d->base;
}

int plj110_pan_kmod_group_create(struct pan_kmod_dev *dev,const struct PLJ110RenderGroup *request,struct PLJ110RenderGroup *reply) {
 if(!dev||dev->ops!=&ops||!request||!reply)return error(EINVAL);
 struct plj110_dev *d=device(dev);simple_mtx_lock(&d->lock);int ret=-1;
 if(!d->vm||d->group_count==ARRAY_SIZE(d->groups)){errno=ENOSPC;goto done;}
 struct PLJ110RenderGroup actual={0};
 ret=call(d,PLJ110RenderCreateGroup,request,sizeof(*request),&actual,sizeof(actual));
 if(!ret) {
  if(actual.abi!=PLJ110_RENDER_ABI||!actual.handle||actual.stream_count!=request->stream_count||actual.reserved||
     actual.compute_mask!=request->compute_mask||actual.fragment_mask!=request->fragment_mask||actual.tiler_mask!=request->tiler_mask||
     actual.priority!=request->priority||actual.max_compute!=request->max_compute||actual.max_fragment!=request->max_fragment||
     actual.max_tiler!=request->max_tiler||actual.tiler_heap_bytes!=request->tiler_heap_bytes)ret=error(EPROTO);
  for(unsigned i=0;!ret&&i<d->group_count;i++)if(d->groups[i]==actual.handle)ret=error(EPROTO);
  if(ret)PLJ110_FAIL(d);else {d->groups[d->group_count++]=actual.handle;*reply=actual;}
 }
done:simple_mtx_unlock(&d->lock);return ret;
}
int plj110_pan_kmod_group_destroy(struct pan_kmod_dev *dev,uint32_t group) {
 if(!dev||dev->ops!=&ops||!group)return error(EINVAL);
 struct plj110_dev *d=device(dev);simple_mtx_lock(&d->lock);
 unsigned i=0;while(i<d->group_count&&d->groups[i]!=group)i++;
 int ret=-1;
 if(i==d->group_count)errno=EINVAL;
 else {
  struct PLJ110RenderHandle req={PLJ110_RENDER_ABI,group};
  ret=call(d,PLJ110RenderDestroyGroup,&req,sizeof(req),NULL,0);
  if(!ret){d->groups[i]=d->groups[--d->group_count];if(d->last_group==group)d->last_group=0;}
 }
 simple_mtx_unlock(&d->lock);return ret;
}
int plj110_pan_kmod_submit(struct pan_kmod_dev *dev,uint32_t group,const struct PLJ110RenderStream *streams,uint32_t count,struct PLJ110RenderCompletion *reply) {
 if(!dev||dev->ops!=&ops||!streams||!reply||!count||count>PLJ110_RENDER_MAX_STREAMS)return error(EINVAL);
 struct plj110_dev *d=device(dev);
 /* Cache flush takes the native lock itself, so do it before entering it. */
 pan_kmod_flush_bo_map_syncs(dev);
 simple_mtx_lock(&d->lock);int ret=-1;
 if(d->failed){errno=EIO;goto done;}
 unsigned i=0;while(i<d->group_count&&d->groups[i]!=group)i++;
 if(i==d->group_count||d->last_submission==UINT64_MAX){errno=EINVAL;goto done;}
 struct PLJ110RenderSubmission request={.abi=PLJ110_RENDER_ABI,.group=group,.stream_count=count,.submission_id=d->last_submission+1};
 memcpy(request.streams,streams,count*sizeof(*streams));
 struct PLJ110RenderCompletion actual={0};
 ret=call(d,PLJ110RenderSubmit,&request,sizeof(request),&actual,sizeof(actual));
 if(!ret) {
  /* Native ABI currently requires synchronous completion plus cleanup. A
   * queued/pending acknowledgment is not accepted as rendering success. */
  if(actual.abi!=PLJ110_RENDER_ABI||actual.group!=group||actual.submission_id!=request.submission_id||
     actual.completed_id!=request.submission_id||actual.status||actual.reserved||actual.fault_status||actual.exception_type||actual.fault_address) {
   PLJ110_FAIL(d);ret=error(EPROTO);
  }else {d->last_submission=request.submission_id;d->last_group=group;*reply=actual;}
 }
done:simple_mtx_unlock(&d->lock);return ret;
}

bool plj110_pan_kmod_async(struct pan_kmod_dev *dev) {
 return dev&&dev->ops==&ops&&device(dev)->async;
}
uint64_t plj110_pan_kmod_async_completed(struct pan_kmod_dev *dev) {
 return dev&&dev->ops==&ops?__atomic_load_n(&device(dev)->async_completed,__ATOMIC_ACQUIRE):0;
}
uint64_t plj110_pan_kmod_last_submission(struct pan_kmod_dev *dev,uint32_t *group) {
 if(!dev||dev->ops!=&ops)return 0;
 struct plj110_dev *d=device(dev);simple_mtx_lock(&d->lock);
 uint64_t id=d->last_submission;if(group)*group=d->last_group;
 simple_mtx_unlock(&d->lock);return id;
}
/* Enqueue only. The id is returned for plj110_pan_kmod_fence_wait. */
int plj110_pan_kmod_submit_async(struct pan_kmod_dev *dev,uint32_t group,const struct PLJ110RenderStream *streams,uint32_t count,uint64_t *id) {
 if(!dev||dev->ops!=&ops||!streams||!id||!count||count>PLJ110_RENDER_MAX_STREAMS)return error(EINVAL);
 struct plj110_dev *d=device(dev);
 if(!d->async)return error(ENOTSUP);
 pan_kmod_flush_bo_map_syncs(dev);
 simple_mtx_lock(&d->lock);int ret=-1;
 if(d->failed){errno=EIO;goto done;}
 unsigned i=0;while(i<d->group_count&&d->groups[i]!=group)i++;
 if(i==d->group_count||d->last_submission==UINT64_MAX){errno=EINVAL;goto done;}
 struct PLJ110RenderSubmission request={.abi=PLJ110_RENDER_ABI,.group=group,.stream_count=count,.submission_id=d->last_submission+1};
 memcpy(request.streams,streams,count*sizeof(*streams));
 struct PLJ110RenderCompletion actual={0};
 ret=call(d,PLJ110RenderSubmitAsync,&request,sizeof(request),&actual,sizeof(actual));
 if(!ret) {
  if(actual.abi!=PLJ110_RENDER_ABI||actual.group!=group||actual.submission_id!=request.submission_id||
     actual.completed_id||actual.status||actual.reserved||actual.fault_status||actual.exception_type||actual.fault_address) {
   PLJ110_FAIL(d);ret=error(EPROTO);
  }else {d->last_submission=request.submission_id;d->last_group=group;*id=request.submission_id;}
 }
done:simple_mtx_unlock(&d->lock);return ret;
}
/* Blocking wait WITHOUT the device lock (the kernel also drops its context
 * lock), so the submitting thread keeps going. ETIMEDOUT does not poison. */
int plj110_pan_kmod_fence_wait(struct pan_kmod_dev *dev,uint32_t group,uint64_t id,uint64_t timeout_ns,struct PLJ110RenderCompletion *reply) {
 if(!dev||dev->ops!=&ops||!group||!id||!reply)return error(EINVAL);
 struct plj110_dev *d=device(dev);
 if(__atomic_load_n(&d->failed,__ATOMIC_ACQUIRE))return error(EIO);
 struct PLJ110RenderWaitRequest req={PLJ110_RENDER_ABI,group,id,timeout_ns>10000000000ULL?10000000000ULL:timeout_ns};
 memset(reply,0,sizeof(*reply));
 int ret=plj110_render_call(d->connection,PLJ110RenderFenceWait,&req,sizeof(req),reply,sizeof(*reply));
 if(ret){
  if(errno==ETIMEDOUT)return -1;
  int saved=errno;plj110_panvk_log("PLJ110 PANVK FENCE: group=%u id=%llu errno=%d detail=%s",group,(unsigned long long)id,saved,plj110_render_last_error());
  PLJ110_FAIL(d);errno=saved;return -1;
 }
 if(reply->abi!=PLJ110_RENDER_ABI||reply->group!=group||reply->submission_id!=id||reply->completed_id!=id||reply->status||
    reply->reserved||reply->fault_status||reply->exception_type||reply->fault_address) {
  PLJ110_FAIL(d);return error(EPROTO);
 }
 uint64_t old=__atomic_load_n(&d->async_completed,__ATOMIC_ACQUIRE);
 while(old<id&&!__atomic_compare_exchange_n(&d->async_completed,&old,id,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE));
 return 0;
}
int plj110_pan_kmod_unmap_cpu(struct pan_kmod_bo *bo,void *address) {
 if(!bo||bo->dev->ops!=&ops||!address)return error(EINVAL);
 struct plj110_dev *d=device(bo->dev);struct plj110_bo *b=container_of(bo,struct plj110_bo,base);
 simple_mtx_lock(&d->lock);
 int ret;
 if(b->imported_host)ret=address==b->imported_host?0:error(EINVAL);
 else if(address==b->cpu&&b->cpu_maps>1){b->cpu_maps--;ret=0;}
 else {
  ret=plj110_render_unmap_buffer(d->connection,b->memory_type,address);
  if(address==b->cpu){b->cpu=NULL;b->cpu_maps=0;}
 }
 if(ret)PLJ110_FAIL(d);
 simple_mtx_unlock(&d->lock);return ret;
}

int plj110_pan_kmod_caps(struct pan_kmod_dev *dev,struct PLJ110RenderCaps *caps) {
 if(!dev||dev->ops!=&ops||!caps)return error(ENODEV);
 struct plj110_dev *d=device(dev);simple_mtx_lock(&d->lock);
 int ret=d->failed?error(EIO):0;if(!ret)*caps=d->caps;
 simple_mtx_unlock(&d->lock);return ret;
}

const struct drm_panthor_csif_info *plj110_pan_kmod_csif(struct pan_kmod_dev *dev) {
 if(!dev||dev->ops!=&ops){errno=ENODEV;return NULL;}
 return &device(dev)->csif; /* immutable register limits from native caps */
}

int plj110_pan_kmod_group_check(struct pan_kmod_dev *dev,uint32_t group) {
 if(!dev||dev->ops!=&ops)return error(EINVAL);
 struct plj110_dev *d=device(dev);simple_mtx_lock(&d->lock);int ret=0;
 unsigned i=0;while(i<d->group_count&&d->groups[i]!=group)i++;
 if(d->failed)ret=error(EIO);
 else if(i==d->group_count)ret=error(EINVAL);
 else if(d->last_group==group&&d->last_submission) {
  struct PLJ110RenderWaitRequest req={PLJ110_RENDER_ABI,group,d->last_submission,d->async?10000000000ULL:0};
  struct PLJ110RenderCompletion reply={0};
  ret=call(d,d->async?PLJ110RenderFenceWait:PLJ110RenderWait,&req,sizeof(req),&reply,sizeof(reply));
  if(!ret&&(reply.abi!=PLJ110_RENDER_ABI||reply.group!=group||reply.submission_id!=d->last_submission||
     reply.completed_id!=d->last_submission||reply.status||reply.reserved||reply.fault_status||reply.exception_type||reply.fault_address)) {
   PLJ110_FAIL(d);ret=error(EPROTO);
  }
 }
 /* Older groups have no pending jobs: sync mode submits synchronously under
  * the device lock and validated every intervening completion; async mode
  * waits for the newest id above, and the kernel FIFO completes in order. */
 simple_mtx_unlock(&d->lock);return ret;
}

struct pan_kmod_bo *plj110_pan_kmod_import_host(struct pan_kmod_dev *dev,struct pan_kmod_vm *vm,void *host,uint64_t bytes) {
 if(!dev||dev->ops!=&ops||!vm||vm->dev!=dev||!host||((uintptr_t)host&16383)||!bytes||(bytes&16383)||
    bytes>PLJ110_RENDER_BUFFER_LIMIT||bytes>UINTPTR_MAX-(uintptr_t)host){errno=EINVAL;return NULL;}
 struct plj110_dev *d=device(dev);struct plj110_bo *bo=pan_kmod_dev_alloc(dev,sizeof(*bo));if(!bo)return NULL;
 bo->cpu=NULL;bo->cpu_maps=0;
 struct PLJ110RenderAllocation req={PLJ110_RENDER_ABI,PLJ110RenderGPURead|PLJ110RenderGPUWrite,bytes,(uint64_t)(uintptr_t)host};
 struct PLJ110RenderBuffer reply={0};simple_mtx_lock(&d->lock);
 int ret;
 if(vm!=d->vm||d->failed)ret=error(EIO);
 else {
  ret=plj110_render_call(d->connection,PLJ110RenderImportHost,&req,sizeof(req),&reply,sizeof(reply));
  if(ret&&errno==EACCES) {
   // The kernel guarantees this protection refusal published no handle. Retry
   // exactly once with an explicit read-only grant, not a copied allocation or
   // a VM-region guess. bind_vm carries native_flags to the GPU PTEs; stores
   // through this BO must fault rather than write pages the owner cannot write.
   req.flags=PLJ110RenderGPURead;
   memset(&reply,0,sizeof(reply));
   ret=plj110_render_call(d->connection,PLJ110RenderImportHost,&req,sizeof(req),&reply,sizeof(reply));
  }
  if(ret) {
   int saved_errno=errno;
   plj110_panvk_log("PLJ110 PANVK IMPORT: host=%llx bytes=%llu flags=%x errno=%d detail=%s",
    (unsigned long long)req.host_address,(unsigned long long)bytes,req.flags,saved_errno,plj110_render_last_error());
   /* The service explicitly guarantees that this refusal publishes no handle.
    * Protocol, mapping, cache and submission uncertainty still poison the VM. */
   if(saved_errno!=EACCES&&saved_errno!=ENOMEM&&saved_errno!=ENOSPC)PLJ110_FAIL(d);
   errno=saved_errno;
  }
 }
 if(!ret&&(reply.abi!=PLJ110_RENDER_ABI||!reply.handle||!reply.memory_type||reply.flags!=req.flags||reply.bytes!=bytes)) {
  PLJ110_FAIL(d);ret=error(EPROTO);
 }
 simple_mtx_unlock(&d->lock);
 if(ret){pan_kmod_dev_free(dev,bo);return NULL;}
 if(req.flags==PLJ110RenderGPURead)plj110_panvk_log("PLJ110 PANVK IMPORT: read-only grant host=%llx bytes=%llu handle=%u;GPU stores forbidden",
  (unsigned long long)req.host_address,(unsigned long long)bytes,reply.handle);
 bo->memory_type=reply.memory_type;bo->native_flags=req.flags;bo->imported_host=host;
 pan_kmod_bo_init(&bo->base,dev,vm,bytes,PAN_KMOD_BO_FLAG_IMPORTED|PAN_KMOD_BO_FLAG_WB_MMAP,reply.handle);
 /* Unlike bo_alloc's wrapper, this explicit import must install its BO lookup
  * entry itself. Each native import has its own kernel pin and unique handle. */
 simple_mtx_lock(&dev->handle_to_bo.lock);
 struct pan_kmod_bo **slot=util_sparse_array_get(&dev->handle_to_bo.array,reply.handle);
 if(!slot||*slot) {
  simple_mtx_unlock(&dev->handle_to_bo.lock);simple_mtx_lock(&d->lock);
  struct PLJ110RenderHandle release={PLJ110_RENDER_ABI,reply.handle};call(d,PLJ110RenderRelease,&release,sizeof(release),NULL,0);
  simple_mtx_unlock(&d->lock);pan_kmod_dev_free(dev,bo);errno=ENOMEM;return NULL;
 }
 *slot=&bo->base;simple_mtx_unlock(&dev->handle_to_bo.lock);return &bo->base;
}

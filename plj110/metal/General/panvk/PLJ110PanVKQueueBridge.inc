/* SPDX-License-Identifier: MIT */
/* Included after PanVK device/command-buffer headers, only for PLJ110_NATIVE_KMOD.
 * This is a real call-site adapter, not a replacement for device discovery,
 * Panthor-specific property getters, group allocation or the native engine. */
#include "PLJ110PanVKQueue.h"
#include "PLJ110PanVKTilerHeap.h"
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
struct plj110_panvk_call_allocation { struct panvk_priv_mem memory; };
static int
plj110_panvk_call_allocate(void *cookie,uint64_t bytes,struct PLJ110PanVKCallBuffer *buffer,void **token)
{
 struct panvk_device *dev=cookie;
 struct plj110_panvk_call_allocation *allocation=calloc(1,sizeof(*allocation));
 if(!allocation)return -1;
 /* A retained allocation reference must be sufficient to prevent pool reuse
  * after uncertain DMA; do not allocate from a pool that owns every BO. */
 if(dev->mempools.rw.props.owns_bos){free(allocation);errno=ENOTSUP;return -1;}
 allocation->memory=panvk_pool_alloc_mem(&dev->mempools.rw,
  (struct panvk_pool_alloc_info){.size=bytes,.alignment=64});
 if(!panvk_priv_mem_check_alloc(allocation->memory)){free(allocation);errno=ENOMEM;return -1;}
 *buffer=(struct PLJ110PanVKCallBuffer){panvk_priv_mem_host_addr(allocation->memory),
  panvk_priv_mem_dev_addr(allocation->memory),bytes};
 if(!buffer->cpu){panvk_pool_free_mem(&allocation->memory);free(allocation);errno=ENOTSUP;return -1;}
 *token=allocation;return 0;
}
static int
plj110_panvk_call_clean(void *cookie,void *token,uint64_t bytes)
{
 struct panvk_device *dev=cookie;struct plj110_panvk_call_allocation *allocation=token;
 panvk_priv_mem_flush(allocation->memory,0,bytes);
 pan_kmod_flush_bo_map_syncs(dev->kmod.dev);
 if(pan_kmod_vm_query_state(dev->kmod.vm)!=PAN_KMOD_VM_USABLE){errno=EIO;return -1;}
 return 0;
}
static void
plj110_panvk_call_release(void *cookie,void *token)
{
 (void)cookie;struct plj110_panvk_call_allocation *allocation=token;
 panvk_pool_free_mem(&allocation->memory);free(allocation);
}
static void
plj110_panvk_call_quarantine(void *cookie,void *token)
{
 (void)cookie;(void)token;
 /* Keep allocation and BO reference indefinitely: native completion and DMA
  * teardown are uncertain. The native device is poisoned by the submit path. */
 mesa_loge("PLJ110 native submit uncertain: CALL allocation retained; device lost");
}
static int
plj110_panvk_group_submit(const struct panvk_device *dev,const struct drm_panthor_group_submit *submit)
{
 struct PLJ110RenderCaps caps;
 if(plj110_pan_kmod_caps(dev->kmod.dev,&caps))return -1;
 struct PLJ110PanVKQueueBuffers buffers={.cookie=(void *)dev,
  .allocate=plj110_panvk_call_allocate,.clean=plj110_panvk_call_clean,
  .release=plj110_panvk_call_release,.quarantine=plj110_panvk_call_quarantine};
 return plj110_panvk_queue_execute(dev->kmod.dev,submit,caps.cs_registers,
  MAX2(caps.cs_unpreserved_registers,4),&buffers,INT64_MAX);
}

static int
plj110_panvk_group_create(struct pan_kmod_dev *dev,struct drm_panthor_group_create *request,uint64_t heap_bytes)
{
 if(!request||request->vm_id||request->queues.count!=3||request->queues.stride!=sizeof(struct drm_panthor_queue_create)||
    !request->queues.array||request->priority>PANTHOR_GROUP_PRIORITY_MEDIUM){errno=ENOTSUP;return -1;}
 const struct drm_panthor_queue_create *queues=(const void *)(uintptr_t)request->queues.array;
 for(unsigned i=0;i<3;i++)if(queues[i].priority!=1||queues[i].ringbuf_size!=64*1024){errno=ENOTSUP;return -1;}
 struct PLJ110RenderGroup input={.abi=PLJ110_RENDER_ABI,.stream_count=3,.priority=request->priority,
  .compute_mask=request->compute_core_mask,.fragment_mask=request->fragment_core_mask,.tiler_mask=request->tiler_core_mask,
  .max_compute=request->max_compute_cores,.max_fragment=request->max_fragment_cores,.max_tiler=request->max_tiler_cores,
  .tiler_heap_bytes=heap_bytes};
 struct PLJ110RenderGroup output={0};
 int ret=plj110_pan_kmod_group_create(dev,&input,&output);
 if(!ret)request->group_handle=output.handle;
 return ret;
}

/* Diagnostic A/B (exact boot-arg token plj110tb, or plj110vt = plj110vf capture + this):
 * link more tiler heap chunks than Mesa's fixed initial 5 (10 MiB): backboardd,
 * which composites Control Center, gets 64 (128 MiB = upstream Mesa's
 * max_chunks and the per-BO limit), every other process 16 (32 MiB).
 * rev239 with 32 MiB everywhere made replays deterministic and reduced the
 * visible flicker. rev252cg: DEFAULT ON (91/92.txt on metal2vulkan 963f0e64:
 * the 10 MiB heap ran out, CS tiler OOM, submit kIOReturnNoMemory, device
 * lost); the exact token plj110ts restores Mesa's 5 chunks. */
static uint32_t
plj110_panvk_tiler_chunks(uint32_t requested)
{
 static int big=-1;
 if(big<0) {
  int m=1;char args[4096]={0};size_t bytes=sizeof(args)-1;
  if(!sysctlbyname("kern.bootargs",args,&bytes,NULL,0)) {
   args[sizeof(args)-1]=0;
   for(const char *p=args;*p;) {
    while(*p&&(unsigned char)*p<=32)p++;
    const char *end=p;while(*end&&(unsigned char)*end>32)end++;
    if(end-p==4&&(!memcmp(p,"plj110tb",4)||!memcmp(p,"plj110vt",4)))m=1;
    if(end-p==4&&!memcmp(p,"plj110ts",4))m=0;
    p=end;
   }
  }
  big=m;
 }
 if(!big)return requested;
 const uint32_t want=!strcmp(getprogname(),"backboardd")?64:16;
 return requested<want?want:requested;
}
static int
plj110_panvk_tiler_create(struct panvk_device *dev,struct panvk_tiler_heap *heap,struct drm_panthor_tiler_heap_create *request)
{
 if(request->vm_id||!request->initial_chunk_count||request->initial_chunk_count>request->max_chunks){errno=EINVAL;return -1;}
 {
  const uint32_t chunks=plj110_panvk_tiler_chunks(request->max_chunks);
  plj110_panvk_log("PLJ110 TILER HEAP: proc=%s chunk=%u requested=%u linked=%u bytes=%llu;default (plj110ts: Mesa 5 chunks): backboardd 128MiB, others 32MiB",
   getprogname(),request->chunk_size,request->max_chunks,chunks,(unsigned long long)chunks*request->chunk_size);
  request->max_chunks=chunks;
 }
 uint64_t bytes=plj110_panvk_heap_bytes(request->chunk_size,request->max_chunks);
 if(!bytes){errno=ENOTSUP;return -1;}
 uint64_t address=panvk_as_alloc(dev,PANVK_NO_EXEC_VA_HEAP,bytes,16384);
 if(!address){errno=ENOMEM;return -1;}
 struct PLJ110PanVKTilerHeapInfo info={0};
 struct PLJ110PanVKTilerHeap *native=plj110_panvk_heap_create(dev->kmod.vm,address,request->chunk_size,request->max_chunks,&info);
 if(!native) {
  if(pan_kmod_vm_query_state(dev->kmod.vm)==PAN_KMOD_VM_USABLE)panvk_as_free(dev,address,bytes);
  return -1;
 }
 heap->plj110_heap=native;heap->plj110_address=address;heap->plj110_bytes=bytes;
 request->handle=info.handle;request->tiler_heap_ctx_gpu_va=info.context_address;
 request->first_heap_chunk_gpu_va=info.first_chunk_address;return 0;
}
static int
plj110_panvk_tiler_destroy(struct panvk_device *dev,struct panvk_tiler_heap *heap)
{
 if(!heap->plj110_heap){errno=EINVAL;return -1;}
 if(plj110_panvk_heap_destroy(heap->plj110_heap))return -1;
 panvk_as_free(dev,heap->plj110_address,heap->plj110_bytes);
 heap->plj110_heap=NULL;heap->plj110_address=heap->plj110_bytes=0;return 0;
}

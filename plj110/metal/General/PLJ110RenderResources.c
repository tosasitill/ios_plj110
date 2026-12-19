/* SPDX-License-Identifier: MIT */
#include "PLJ110RenderResources.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdbool.h>
struct Resource {
 struct PLJ110RenderResourceView view;
 uint32_t memory_type;
 bool host_import,gpu_mapped,cpu_mapped;
};
struct PLJ110RenderResources {
 pthread_mutex_t lock;
 struct PLJ110RenderConnection *connection;
 struct PLJ110RenderCaps caps;
 struct Resource slots[PLJ110_RENDER_MAX_MAPPINGS];
 uint64_t bytes;
 bool poisoned;
};
static int invalid(int error) {errno=error;return -1;}
static struct Resource *find(struct PLJ110RenderResources *r,uint32_t handle) {
 if(!handle)return NULL;
 for(unsigned i=0;i<PLJ110_RENDER_MAX_MAPPINGS;i++)if(r->slots[i].view.handle==handle)return &r->slots[i];
 return NULL;
}
static uint64_t find_va(struct PLJ110RenderResources *r,uint64_t bytes) {
 uint64_t at=r->caps.va_start;
 /* First fit over bounded live mappings; recycled VA is usable only after
  * successful native unmap, CPU unmap and resource release. */
 for(unsigned pass=0;pass<=PLJ110_RENDER_MAX_MAPPINGS;pass++) {
  if(at>=r->caps.va_end||bytes>r->caps.va_end-at)return 0;
  uint64_t next=at;
  for(unsigned i=0;i<PLJ110_RENDER_MAX_MAPPINGS;i++) {
   const struct PLJ110RenderResourceView *v=&r->slots[i].view;
   if(v->handle&&v->gpu_address&&at<v->gpu_address+v->bytes&&v->gpu_address<at+bytes)
    if(next<v->gpu_address+v->bytes)next=v->gpu_address+v->bytes;
  }
  if(next==at)return at;at=next;
 }
 return 0;
}
struct PLJ110RenderResources *plj110_resources_open(struct PLJ110RenderCaps *caps) {
 struct PLJ110RenderResources *r=calloc(1,sizeof(*r));if(!r)return NULL;
 int error=pthread_mutex_init(&r->lock,NULL);if(error){free(r);errno=error;return NULL;}
 r->connection=plj110_render_open(&r->caps);
 if(!r->connection){pthread_mutex_destroy(&r->lock);free(r);return NULL;}
 if(r->caps.max_mappings>PLJ110_RENDER_MAX_MAPPINGS||r->caps.max_buffer_bytes>PLJ110_RENDER_BUFFER_LIMIT||
    r->caps.max_client_bytes>PLJ110_RENDER_CLIENT_LIMIT) {
  plj110_render_close(r->connection);pthread_mutex_destroy(&r->lock);free(r);errno=EPROTO;return NULL;
 }
 if(caps)*caps=r->caps;return r;
}
/* On any uncertain teardown leave all state for connection close. In
 * particular never recycle a VA or buffer merely because CPU unmap worked. */
static int release_locked(struct PLJ110RenderResources *r,struct Resource *s) {
 if(s->gpu_mapped) {
  struct PLJ110RenderMapping request={PLJ110_RENDER_ABI,s->view.handle,s->view.flags,0,0,s->view.gpu_address,s->view.bytes};
  if(plj110_render_call(r->connection,PLJ110RenderUnmap,&request,sizeof(request),NULL,0))return -1;
  s->gpu_mapped=false;
 }
 if(s->cpu_mapped) {
  if(plj110_render_unmap_buffer(r->connection,s->memory_type,s->view.cpu_address))return -1;
  s->cpu_mapped=false;
 }
 struct PLJ110RenderHandle request={PLJ110_RENDER_ABI,s->view.handle};
 if(plj110_render_call(r->connection,PLJ110RenderRelease,&request,sizeof(request),NULL,0))return -1;
 r->bytes-=s->view.bytes;memset(s,0,sizeof(*s));return 0;
}
static int create_locked(struct PLJ110RenderResources *r,void *host,uint64_t bytes,uint32_t flags,struct PLJ110RenderResourceView *out) {
 if(r->poisoned)return invalid(EIO);
 if(!bytes||(bytes&16383)||bytes>r->caps.max_buffer_bytes||!flags||(flags&~7u)||
    ((flags&4u)&&(flags&2u))||(host&&((uintptr_t)host&16383)))return invalid(EINVAL);
 if(bytes>r->caps.max_client_bytes-r->bytes)return invalid(ENOMEM);
 unsigned index=0;while(index<r->caps.max_mappings&&r->slots[index].view.handle)index++;
 if(index==r->caps.max_mappings)return invalid(ENOSPC);
 uint64_t va=find_va(r,bytes);if(!va)return invalid(ENOSPC);
 struct PLJ110RenderAllocation request={PLJ110_RENDER_ABI,flags,bytes,(uint64_t)(uintptr_t)host};
 struct PLJ110RenderBuffer reply={0};
 if(plj110_render_call(r->connection,host?PLJ110RenderImportHost:PLJ110RenderAllocate,&request,sizeof(request),&reply,sizeof(reply)))return -1;
 if(reply.abi!=PLJ110_RENDER_ABI||!reply.handle||!reply.memory_type||reply.bytes!=bytes||reply.flags!=flags||find(r,reply.handle)) {
  r->poisoned=true;return invalid(EPROTO);
 }
 struct Resource *s=&r->slots[index];
 s->view=(struct PLJ110RenderResourceView){reply.handle,flags,bytes,va,host};
 s->memory_type=reply.memory_type;s->host_import=host!=NULL;r->bytes+=bytes;
 if(!host) {
  uint64_t mapped_bytes=0;
  s->view.cpu_address=plj110_render_map_buffer(r->connection,s->memory_type,&mapped_bytes);
  if(!s->view.cpu_address)goto rollback;
  s->cpu_mapped=true;
  if(mapped_bytes!=bytes){errno=EPROTO;goto rollback;}
 }
 struct PLJ110RenderMapping map={PLJ110_RENDER_ABI,reply.handle,flags,0,0,va,bytes};
 if(plj110_render_call(r->connection,PLJ110RenderMap,&map,sizeof(map),NULL,0)) {
  /* A failed map can leave uncertain hardware state. Do not attempt another
   * operation on that connection; close delegates quarantine to the KMD. */
  r->poisoned=true;return -1;
 }
 s->gpu_mapped=true;*out=s->view;return 0;
rollback: {
 int error=errno;
 if(release_locked(r,s))r->poisoned=true;
 errno=error;return -1;
 }
}
int plj110_resources_allocate(struct PLJ110RenderResources *r,uint64_t bytes,uint32_t flags,struct PLJ110RenderResourceView *out) {
 if(!r||!out)return invalid(EINVAL);memset(out,0,sizeof(*out));
 pthread_mutex_lock(&r->lock);int result=create_locked(r,NULL,bytes,flags,out);pthread_mutex_unlock(&r->lock);return result;
}
int plj110_resources_import(struct PLJ110RenderResources *r,void *host,uint64_t bytes,uint32_t flags,struct PLJ110RenderResourceView *out) {
 if(!r||!out||!host)return invalid(EINVAL);memset(out,0,sizeof(*out));
 pthread_mutex_lock(&r->lock);int result=create_locked(r,host,bytes,flags,out);pthread_mutex_unlock(&r->lock);return result;
}
int plj110_resources_cache(struct PLJ110RenderResources *r,uint32_t handle,uint64_t offset,uint64_t bytes,uint32_t operation) {
 if(!r)return invalid(EINVAL);
 pthread_mutex_lock(&r->lock);struct Resource *s=find(r,handle);int result=-1;
 if(r->poisoned)errno=EIO;
 else if(!s||!bytes||offset>s->view.bytes||bytes>s->view.bytes-offset||!operation||(operation&~3u))errno=EINVAL;
 else {
  struct PLJ110RenderCacheRequest request={PLJ110_RENDER_ABI,handle,operation,0,offset,bytes};
  result=plj110_render_call(r->connection,PLJ110RenderCache,&request,sizeof(request),NULL,0);
 }
 pthread_mutex_unlock(&r->lock);return result;
}
int plj110_resources_release(struct PLJ110RenderResources *r,uint32_t handle) {
 if(!r)return invalid(EINVAL);
 pthread_mutex_lock(&r->lock);struct Resource *s=find(r,handle);int result=-1;
 if(r->poisoned)errno=EIO;
 else if(!s)errno=EINVAL;
 else {result=release_locked(r,s);if(result)r->poisoned=true;}
 pthread_mutex_unlock(&r->lock);return result;
}
void plj110_resources_close(struct PLJ110RenderResources *r) {
 if(!r)return;
 pthread_mutex_lock(&r->lock);
 /* CPU mappings have their own task references; explicitly unmap even when
  * the native engine will retain GPU-visible backing pages on uncertainty. */
 for(unsigned i=0;i<PLJ110_RENDER_MAX_MAPPINGS;i++) {
  struct Resource *s=&r->slots[i];
  if(s->cpu_mapped)plj110_render_unmap_buffer(r->connection,s->memory_type,s->view.cpu_address);
 }
 plj110_render_close(r->connection);pthread_mutex_unlock(&r->lock);
 pthread_mutex_destroy(&r->lock);free(r);
}

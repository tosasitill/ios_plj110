/* SPDX-License-Identifier: MIT */
#pragma once
#include "kmod/pan_kmod.h"
#include "../PLJ110RenderABI.h"
#include <stdarg.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
/* Explicit console path: daemon stderr may not reach the persistent log. */
static inline __attribute__((format(printf, 1, 2))) void
plj110_panvk_log(const char *format, ...) {
 int saved=errno;
 char line[768];va_list ap;va_start(ap,format);
 int n=vsnprintf(line,sizeof(line)-2,format,ap);va_end(ap);
 if(n>=0) {
  size_t count=(size_t)n<sizeof(line)-2?(size_t)n:sizeof(line)-3;
  line[count++]='\n';
  int fd=open("/dev/console",O_WRONLY|O_NOCTTY);
  if(fd>=0){(void)write(fd,line,count);close(fd);}
 }
 errno=saved;
}
/* Explicit native constructor. Takes ownership of sync_ops only on success.
 * Not registered with DRM enumeration: the queue/timeline port must provide
 * its real sync provider before enabling this backend in device discovery. */
struct pan_kmod_dev *plj110_pan_kmod_create(const struct pan_kmod_allocator *,struct util_sync_provider *);
/* Synchronous native queue entry. Callers must resolve dependency waits before
 * entry and signal their timeline only after a validated completion. */
int plj110_pan_kmod_group_create(struct pan_kmod_dev *,const struct PLJ110RenderGroup *,struct PLJ110RenderGroup *);
int plj110_pan_kmod_group_destroy(struct pan_kmod_dev *,uint32_t);
int plj110_pan_kmod_submit(struct pan_kmod_dev *,uint32_t,const struct PLJ110RenderStream *,uint32_t,struct PLJ110RenderCompletion *);
/* Async submission (kernel PLJ110RenderAsyncSubmit). */
bool plj110_pan_kmod_async(struct pan_kmod_dev *);
uint64_t plj110_pan_kmod_async_completed(struct pan_kmod_dev *);
uint64_t plj110_pan_kmod_last_submission(struct pan_kmod_dev *,uint32_t *group);
int plj110_pan_kmod_submit_async(struct pan_kmod_dev *,uint32_t,const struct PLJ110RenderStream *,uint32_t,uint64_t *id);
int plj110_pan_kmod_fence_wait(struct pan_kmod_dev *,uint32_t,uint64_t,uint64_t,struct PLJ110RenderCompletion *);

int plj110_pan_kmod_unmap_cpu(struct pan_kmod_bo *,void *);

int plj110_pan_kmod_caps(struct pan_kmod_dev *,struct PLJ110RenderCaps *);

const struct drm_panthor_csif_info *plj110_pan_kmod_csif(struct pan_kmod_dev *);

int plj110_pan_kmod_group_check(struct pan_kmod_dev *,uint32_t);

int plj110_pan_kmod_sync_cpu(struct pan_kmod_bo *,uint64_t,uint64_t,enum pan_kmod_bo_sync_type);

struct pan_kmod_bo *plj110_pan_kmod_import_host(struct pan_kmod_dev *,struct pan_kmod_vm *,void *,uint64_t);

/* SPDX-License-Identifier: MIT */
#pragma once
#include "PLJ110CSFRenderQueue.h"
/* Held for the entire powered firmware session. The engine owns descriptor
 * references/prepares and verifies MMIO mappings against the PLJ110 FDT contract. */
struct PLJ110CSFSharedRange {
 IOBufferMemoryDescriptor *memory;
 uint32_t gpu_va,bytes;
};
struct PLJ110CSFQueueAccess {
 PLJ110CSFSharedRange ranges[64];
 uint32_t range_count;
 PLJ110CSFGroupInterface interface;
 vm_offset_t gpu,kernel_doorbell;
 uint64_t epoch;
 bool owned;
};
bool plj110_csf_queue_access_init(PLJ110CSFQueueAccess *,const PLJ110CSFSharedRange *,uint32_t,
 const PLJ110CSFGroupInterface *,vm_offset_t,vm_offset_t,uint64_t);
PLJ110CSFQueueIO plj110_csf_queue_access_io(PLJ110CSFQueueAccess *);
/* Called only after the hardware owner confirms MCU stop/AS0 detach. */
void plj110_csf_queue_access_invalidate(PLJ110CSFQueueAccess *);

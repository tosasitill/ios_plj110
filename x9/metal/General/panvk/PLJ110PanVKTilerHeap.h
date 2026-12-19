/* SPDX-License-Identifier: MIT */
#pragma once
#include "PLJ110PanVKMemory.h"
struct PLJ110PanVKTilerHeap;
struct PLJ110PanVKTilerHeapInfo {
 uint64_t context_address,first_chunk_address,allocation_bytes;
 uint32_t chunk_size,chunk_count,handle;
};
/* Bounded preallocated heap. Caller reserves allocation_bytes of GPU VA.
 * No runtime replenishment/shrinker is advertised by this implementation. */
uint64_t plj110_panvk_heap_bytes(uint32_t chunk_size,uint32_t chunks);
struct PLJ110PanVKTilerHeap *plj110_panvk_heap_create(struct pan_kmod_vm *,uint64_t,uint32_t,uint32_t,struct PLJ110PanVKTilerHeapInfo *);
int plj110_panvk_heap_destroy(struct PLJ110PanVKTilerHeap *);

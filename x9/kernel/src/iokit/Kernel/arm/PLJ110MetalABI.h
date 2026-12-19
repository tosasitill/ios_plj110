#pragma once
#include <stdint.h>
#define PLJ110_METAL_ABI 1u
#define PLJ110_METAL_MAX 256u
#define PLJ110_METAL_SERVICE "PLJ110Compute"
/* Fixed-size copied IOKit ABI, no user pointers or physical/MMIO addresses.
 * Selector0: capabilities, selector1: execute this sole built-in pipeline.
 * All arrays are copied once on entry. count must be divisible by local_x. */
struct PLJ110MetalCaps { uint32_t abi,max_count,max_local_x,gpu_id; };
struct PLJ110MetalRequest {
 uint32_t abi,count,local_x,reserved;
 uint32_t a[PLJ110_METAL_MAX],b[PLJ110_METAL_MAX];
};
struct PLJ110MetalResponse {
 uint32_t abi,count,sequence,status;
 uint32_t c[PLJ110_METAL_MAX];
};
#ifdef KERNEL
struct PLJ110MetalJob {
 struct PLJ110MetalRequest request;
 struct PLJ110MetalResponse response;
 bool computed,cleaned;
};
#endif

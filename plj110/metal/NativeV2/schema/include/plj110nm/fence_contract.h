/* SPDX-License-Identifier: MIT */
/* Generated from schema/fence_contract.schema by tools/gen_schema.py. Do not edit. */
#ifndef PLJ110NM_FENCE_CONTRACT_H
#define PLJ110NM_FENCE_CONTRACT_H
#include <stdint.h>
#include "resource_contract.h"
#ifdef __cplusplus
extern "C" {
#endif

#define PLJ110NM_FENCE_CONTRACT_ABI_MAJOR 0u
#define PLJ110NM_FENCE_CONTRACT_ABI_MINOR 1u
#define PLJ110NM_FENCE_WAIT_DEFAULT_MS 30000u
#define PLJ110NM_FENCE_WAIT_MIN_MS 1000u
#define PLJ110NM_FENCE_WAIT_MAX_MS 120000u

/* PLJ110NmFenceOpKind: u32 */
enum {
    PLJ110NM_FENCE_OP_KIND_INVALID = 0u,
    PLJ110NM_FENCE_OP_KIND_WAIT = 1u,
    PLJ110NM_FENCE_OP_KIND_SIGNAL = 2u,
    PLJ110NM_FENCE_OP_KIND_MEMORY_BARRIER = 3u,
    PLJ110NM_FENCE_OP_KIND_EVENT_SIGNAL = 4u,
    PLJ110NM_FENCE_OP_KIND_EVENT_WAIT = 5u,
    PLJ110NM_FENCE_OP_KIND_FENCE_UPDATE = 6u,
    PLJ110NM_FENCE_OP_KIND_FENCE_WAIT = 7u,
};

/* PLJ110NmStageMask: u32 */
enum {
    PLJ110NM_STAGE_MASK_VERTEX = 1u,
    PLJ110NM_STAGE_MASK_FRAGMENT = 2u,
    PLJ110NM_STAGE_MASK_TILE = 4u,
    PLJ110NM_STAGE_MASK_COMPUTE = 8u,
    PLJ110NM_STAGE_MASK_BLIT = 16u,
    PLJ110NM_STAGE_MASK_HOST = 32u,
    PLJ110NM_STAGE_MASK_ALL = 255u,
};

/* PLJ110NmFenceStatus: u32 */
enum {
    PLJ110NM_FENCE_STATUS_PENDING = 0u,
    PLJ110NM_FENCE_STATUS_COMPLETE = 1u,
    PLJ110NM_FENCE_STATUS_ERROR = 2u,
    PLJ110NM_FENCE_STATUS_LOST = 3u,
    PLJ110NM_FENCE_STATUS_TIMEOUT = 4u,
};

typedef struct PLJ110NmFenceToken {
    uint32_t backend_kind;
    uint32_t queue_id;
    uint64_t generation;
    uint64_t value;
} PLJ110NmFenceToken;

typedef struct PLJ110NmFenceDependency {
    PLJ110NmFenceToken token;
    uint32_t op_kind;
    uint32_t stage_mask;
} PLJ110NmFenceDependency;

typedef struct PLJ110NmRetireRecord {
    PLJ110NmFenceToken fence;
    PLJ110NmResourceToken resource;
} PLJ110NmRetireRecord;

typedef struct PLJ110NmTimelinePoint {
    uint64_t timeline_id;
    uint64_t value;
    uint64_t gpu_timestamp;
    uint32_t status;
    uint32_t reserved;
} PLJ110NmTimelinePoint;

#ifndef PLJ110NM_STATIC_ASSERT
#if defined(__cplusplus)
#define PLJ110NM_STATIC_ASSERT static_assert
#define PLJ110NM_ALIGNOF alignof
#else
#define PLJ110NM_STATIC_ASSERT _Static_assert
#define PLJ110NM_ALIGNOF _Alignof
#endif
#endif
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmFenceToken) == 24, "PLJ110NmFenceToken size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmFenceToken) == 8, "PLJ110NmFenceToken align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmFenceDependency) == 32, "PLJ110NmFenceDependency size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmFenceDependency) == 8, "PLJ110NmFenceDependency align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmRetireRecord) == 40, "PLJ110NmRetireRecord size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmRetireRecord) == 8, "PLJ110NmRetireRecord align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmTimelinePoint) == 32, "PLJ110NmTimelinePoint size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmTimelinePoint) == 8, "PLJ110NmTimelinePoint align");

#ifdef __cplusplus
}
#endif
#endif /* PLJ110NM_FENCE_CONTRACT_H */

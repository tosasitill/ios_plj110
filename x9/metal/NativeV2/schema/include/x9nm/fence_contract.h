/* SPDX-License-Identifier: MIT */
/* Generated from schema/fence_contract.schema by tools/gen_schema.py. Do not edit. */
#ifndef X9NM_FENCE_CONTRACT_H
#define X9NM_FENCE_CONTRACT_H
#include <stdint.h>
#include "resource_contract.h"
#ifdef __cplusplus
extern "C" {
#endif

#define X9NM_FENCE_CONTRACT_ABI_MAJOR 0u
#define X9NM_FENCE_CONTRACT_ABI_MINOR 1u
#define X9NM_FENCE_WAIT_DEFAULT_MS 30000u
#define X9NM_FENCE_WAIT_MIN_MS 1000u
#define X9NM_FENCE_WAIT_MAX_MS 120000u

/* X9nmFenceOpKind: u32 */
enum {
    X9NM_FENCE_OP_KIND_INVALID = 0u,
    X9NM_FENCE_OP_KIND_WAIT = 1u,
    X9NM_FENCE_OP_KIND_SIGNAL = 2u,
    X9NM_FENCE_OP_KIND_MEMORY_BARRIER = 3u,
    X9NM_FENCE_OP_KIND_EVENT_SIGNAL = 4u,
    X9NM_FENCE_OP_KIND_EVENT_WAIT = 5u,
    X9NM_FENCE_OP_KIND_FENCE_UPDATE = 6u,
    X9NM_FENCE_OP_KIND_FENCE_WAIT = 7u,
};

/* X9nmStageMask: u32 */
enum {
    X9NM_STAGE_MASK_VERTEX = 1u,
    X9NM_STAGE_MASK_FRAGMENT = 2u,
    X9NM_STAGE_MASK_TILE = 4u,
    X9NM_STAGE_MASK_COMPUTE = 8u,
    X9NM_STAGE_MASK_BLIT = 16u,
    X9NM_STAGE_MASK_HOST = 32u,
    X9NM_STAGE_MASK_ALL = 255u,
};

/* X9nmFenceStatus: u32 */
enum {
    X9NM_FENCE_STATUS_PENDING = 0u,
    X9NM_FENCE_STATUS_COMPLETE = 1u,
    X9NM_FENCE_STATUS_ERROR = 2u,
    X9NM_FENCE_STATUS_LOST = 3u,
    X9NM_FENCE_STATUS_TIMEOUT = 4u,
};

typedef struct X9nmFenceToken {
    uint32_t backend_kind;
    uint32_t queue_id;
    uint64_t generation;
    uint64_t value;
} X9nmFenceToken;

typedef struct X9nmFenceDependency {
    X9nmFenceToken token;
    uint32_t op_kind;
    uint32_t stage_mask;
} X9nmFenceDependency;

typedef struct X9nmRetireRecord {
    X9nmFenceToken fence;
    X9nmResourceToken resource;
} X9nmRetireRecord;

typedef struct X9nmTimelinePoint {
    uint64_t timeline_id;
    uint64_t value;
    uint64_t gpu_timestamp;
    uint32_t status;
    uint32_t reserved;
} X9nmTimelinePoint;

#ifndef X9NM_STATIC_ASSERT
#if defined(__cplusplus)
#define X9NM_STATIC_ASSERT static_assert
#define X9NM_ALIGNOF alignof
#else
#define X9NM_STATIC_ASSERT _Static_assert
#define X9NM_ALIGNOF _Alignof
#endif
#endif
X9NM_STATIC_ASSERT(sizeof(X9nmFenceToken) == 24, "X9nmFenceToken size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmFenceToken) == 8, "X9nmFenceToken align");
X9NM_STATIC_ASSERT(sizeof(X9nmFenceDependency) == 32, "X9nmFenceDependency size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmFenceDependency) == 8, "X9nmFenceDependency align");
X9NM_STATIC_ASSERT(sizeof(X9nmRetireRecord) == 40, "X9nmRetireRecord size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmRetireRecord) == 8, "X9nmRetireRecord align");
X9NM_STATIC_ASSERT(sizeof(X9nmTimelinePoint) == 32, "X9nmTimelinePoint size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmTimelinePoint) == 8, "X9nmTimelinePoint align");

#ifdef __cplusplus
}
#endif
#endif /* X9NM_FENCE_CONTRACT_H */

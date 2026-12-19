/* SPDX-License-Identifier: MIT */
/* Kernel copy of schema/include/plj110nm/rpc_protocol.h. Generated from schema/rpc_protocol.schema by tools/gen_schema.py. Do not edit. */
#ifndef PLJ110NM_RPC_PROTOCOL_H
#define PLJ110NM_RPC_PROTOCOL_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PLJ110_RENDER_RPC_PROTOCOL_ABI_MAJOR 2u
#define PLJ110_RENDER_RPC_PROTOCOL_ABI_MINOR 0u
#define PLJ110_RENDER_ABI_V1 1u
#define PLJ110_RENDER_ABI_V2 2u
#define PLJ110_RENDER_V2_MAX_STREAMS 3u
#define PLJ110_RENDER_V2_MAX_RANGES 65536u
#define PLJ110_RENDER_V2_MAX_DEPENDENCIES 4096u
#define PLJ110_RENDER_DISPLAY_TIMELINE 1u
#define PLJ110_RENDER_SCANOUT_FORMAT_BGRA8 80u
#define PLJ110_RENDER_SCANOUT_MAX 4u
#define PLJ110_RENDER_PRESENT_QUEUE 8u

/* PLJ110RenderOperationV2: u32 */
enum {
    PLJ110_RENDER_OPERATION_V2_GET_CAPS = 0u,
    PLJ110_RENDER_OPERATION_V2_ALLOCATE = 1u,
    PLJ110_RENDER_OPERATION_V2_IMPORT_HOST = 2u,
    PLJ110_RENDER_OPERATION_V2_RELEASE = 3u,
    PLJ110_RENDER_OPERATION_V2_MAP = 4u,
    PLJ110_RENDER_OPERATION_V2_UNMAP = 5u,
    PLJ110_RENDER_OPERATION_V2_CACHE = 6u,
    PLJ110_RENDER_OPERATION_V2_CREATE_GROUP = 7u,
    PLJ110_RENDER_OPERATION_V2_SUBMIT = 8u,
    PLJ110_RENDER_OPERATION_V2_WAIT = 9u,
    PLJ110_RENDER_OPERATION_V2_DESTROY_GROUP = 10u,
    PLJ110_RENDER_OPERATION_V2_TIMESTAMP = 11u,
    PLJ110_RENDER_OPERATION_V2_SUBMIT_ASYNC = 12u,
    PLJ110_RENDER_OPERATION_V2_FENCE_WAIT = 13u,
    PLJ110_RENDER_OPERATION_V2_SCOPE = 14u,
    PLJ110_RENDER_OPERATION_V2_SUBMIT_PLAN = 15u,
    PLJ110_RENDER_OPERATION_V2_ALLOC_SCANOUT = 16u,
    PLJ110_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT = 17u,
    PLJ110_RENDER_OPERATION_V2_FENCE_TIMELINE = 18u,
    PLJ110_RENDER_OPERATION_V2_RESIDENCY_COMMIT = 19u,
    PLJ110_RENDER_OPERATION_V2_QUERY_CAPS2 = 20u,
    PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT = 21u,
    PLJ110_RENDER_OPERATION_V2_RELEASE_SCANOUT = 22u,
};

/* PLJ110RenderTimelineOp: u32 */
enum {
    PLJ110_RENDER_TIMELINE_OP_CREATE = 1u,
    PLJ110_RENDER_TIMELINE_OP_QUERY = 2u,
    PLJ110_RENDER_TIMELINE_OP_WAIT = 3u,
    PLJ110_RENDER_TIMELINE_OP_DESTROY = 4u,
};

/* PLJ110RenderGroupMode: u32 */
enum {
    PLJ110_RENDER_GROUP_MODE_HELD = 0u,
    PLJ110_RENDER_GROUP_MODE_LEASED = 1u,
};

typedef struct PLJ110RenderStreamV2 {
    uint32_t index;
    uint32_t reserved;
    uint64_t gpu_address;
    uint64_t bytes;
} PLJ110RenderStreamV2;

typedef struct PLJ110RenderSubmitPlan {
    uint32_t abi;
    uint32_t group;
    uint32_t flags;
    uint32_t stream_count;
    uint64_t submission_id;
    PLJ110RenderStreamV2 streams[3];
    uint64_t range_table;
    uint32_t range_count;
    uint32_t dependency_count;
    uint64_t dependency_table;
    uint64_t timeline_id;
    uint64_t timeline_value;
} PLJ110RenderSubmitPlan;

typedef struct PLJ110RenderScanoutRequest {
    uint32_t abi;
    uint32_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint32_t layout;
    uint32_t flags;
} PLJ110RenderScanoutRequest;

typedef struct PLJ110RenderScanout {
    uint32_t abi;
    uint32_t handle;
    uint32_t stride_bytes;
    uint32_t layout;
    uint64_t bytes;
    uint32_t seed;
    uint32_t slot;
} PLJ110RenderScanout;

typedef struct PLJ110RenderIOSurfaceRootRequest {
    uint32_t abi;
    uint32_t surface_id;
    uint32_t plane;
    uint32_t flags;
} PLJ110RenderIOSurfaceRootRequest;

typedef struct PLJ110RenderIOSurfaceRoot {
    uint32_t abi;
    uint32_t handle;
    uint32_t seed;
    uint32_t scanout_eligible;
    uint64_t offset;
    uint64_t bytes;
    uint32_t stride_bytes;
    uint32_t shadow_required;
} PLJ110RenderIOSurfaceRoot;

typedef struct PLJ110RenderTimelineRequest {
    uint32_t abi;
    uint32_t op;
    uint64_t timeline_id;
    uint64_t value;
    uint64_t timeout_ns;
} PLJ110RenderTimelineRequest;

typedef struct PLJ110RenderTimelineReply {
    uint32_t abi;
    uint32_t status;
    uint64_t timeline_id;
    uint64_t completed_value;
    uint64_t gpu_timestamp;
} PLJ110RenderTimelineReply;

typedef struct PLJ110RenderResidencyCommit {
    uint32_t abi;
    uint32_t set_id;
    uint32_t add_count;
    uint32_t remove_count;
    uint64_t add_handles;
    uint64_t remove_handles;
    uint64_t generation;
} PLJ110RenderResidencyCommit;

typedef struct PLJ110RenderCaps2 {
    uint32_t abi;
    uint32_t bytes;
    uint32_t csg_slots;
    uint32_t streams_per_group;
    uint32_t tiler_features;
    uint32_t afbc_features;
    uint32_t afbc_scanout;
    uint32_t group_mode;
    uint64_t tiler_heap_global_limit;
    uint64_t tiler_chunk_bytes;
    uint32_t timeline_count;
    uint32_t residency_sets;
    uint32_t max_ranges;
    uint32_t max_dependencies;
} PLJ110RenderCaps2;

typedef struct PLJ110RenderPresentRequest {
    uint32_t abi;
    uint32_t scanout;
    uint64_t submission_id;
    uint64_t present_id;
    uint64_t target_time_ns;
    uint64_t min_duration_ns;
    uint32_t flags;
    uint32_t reserved;
} PLJ110RenderPresentRequest;

typedef struct PLJ110RenderPresentReply {
    uint32_t abi;
    uint32_t shown_scanout;
    uint64_t display_fence;
    uint64_t bound_submission;
    uint64_t queued;
    uint64_t flipped;
    uint64_t dropped;
    uint64_t superseded;
} PLJ110RenderPresentReply;

typedef struct PLJ110RenderScanoutRelease {
    uint32_t abi;
    uint32_t handle;
} PLJ110RenderScanoutRelease;

typedef struct PLJ110RenderCaps2Ext {
    PLJ110RenderCaps2 base;
    uint32_t scanout_count;
    uint32_t scanout_width;
    uint32_t scanout_height;
    uint32_t scanout_stride;
    uint64_t scanout_bytes;
    uint32_t scanout_format;
    uint32_t display_hz;
} PLJ110RenderCaps2Ext;

#ifndef PLJ110NM_STATIC_ASSERT
#if defined(__cplusplus)
#define PLJ110NM_STATIC_ASSERT static_assert
#define PLJ110NM_ALIGNOF alignof
#else
#define PLJ110NM_STATIC_ASSERT _Static_assert
#define PLJ110NM_ALIGNOF _Alignof
#endif
#endif
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderStreamV2) == 24, "PLJ110RenderStreamV2 size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderStreamV2) == 8, "PLJ110RenderStreamV2 align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderSubmitPlan) == 136, "PLJ110RenderSubmitPlan size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderSubmitPlan) == 8, "PLJ110RenderSubmitPlan align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderScanoutRequest) == 24, "PLJ110RenderScanoutRequest size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderScanoutRequest) == 4, "PLJ110RenderScanoutRequest align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderScanout) == 32, "PLJ110RenderScanout size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderScanout) == 8, "PLJ110RenderScanout align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderIOSurfaceRootRequest) == 16, "PLJ110RenderIOSurfaceRootRequest size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderIOSurfaceRootRequest) == 4, "PLJ110RenderIOSurfaceRootRequest align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderIOSurfaceRoot) == 40, "PLJ110RenderIOSurfaceRoot size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderIOSurfaceRoot) == 8, "PLJ110RenderIOSurfaceRoot align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderTimelineRequest) == 32, "PLJ110RenderTimelineRequest size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderTimelineRequest) == 8, "PLJ110RenderTimelineRequest align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderTimelineReply) == 32, "PLJ110RenderTimelineReply size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderTimelineReply) == 8, "PLJ110RenderTimelineReply align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderResidencyCommit) == 40, "PLJ110RenderResidencyCommit size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderResidencyCommit) == 8, "PLJ110RenderResidencyCommit align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderCaps2) == 64, "PLJ110RenderCaps2 size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderCaps2) == 8, "PLJ110RenderCaps2 align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderPresentRequest) == 48, "PLJ110RenderPresentRequest size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderPresentRequest) == 8, "PLJ110RenderPresentRequest align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderPresentReply) == 56, "PLJ110RenderPresentReply size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderPresentReply) == 8, "PLJ110RenderPresentReply align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderScanoutRelease) == 8, "PLJ110RenderScanoutRelease size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderScanoutRelease) == 4, "PLJ110RenderScanoutRelease align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110RenderCaps2Ext) == 96, "PLJ110RenderCaps2Ext size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110RenderCaps2Ext) == 8, "PLJ110RenderCaps2Ext align");

#ifdef __cplusplus
}
#endif
#endif /* PLJ110NM_RPC_PROTOCOL_H */

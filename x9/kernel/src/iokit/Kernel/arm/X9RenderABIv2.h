/* SPDX-License-Identifier: MIT */
/* Kernel copy of schema/include/x9nm/rpc_protocol.h. Generated from schema/rpc_protocol.schema by tools/gen_schema.py. Do not edit. */
#ifndef X9NM_RPC_PROTOCOL_H
#define X9NM_RPC_PROTOCOL_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define X9_RENDER_RPC_PROTOCOL_ABI_MAJOR 2u
#define X9_RENDER_RPC_PROTOCOL_ABI_MINOR 0u
#define X9_RENDER_ABI_V1 1u
#define X9_RENDER_ABI_V2 2u
#define X9_RENDER_V2_MAX_STREAMS 3u
#define X9_RENDER_V2_MAX_RANGES 65536u
#define X9_RENDER_V2_MAX_DEPENDENCIES 4096u
#define X9_RENDER_DISPLAY_TIMELINE 1u
#define X9_RENDER_SCANOUT_FORMAT_BGRA8 80u
#define X9_RENDER_SCANOUT_MAX 4u
#define X9_RENDER_PRESENT_QUEUE 8u

/* X9RenderOperationV2: u32 */
enum {
    X9_RENDER_OPERATION_V2_GET_CAPS = 0u,
    X9_RENDER_OPERATION_V2_ALLOCATE = 1u,
    X9_RENDER_OPERATION_V2_IMPORT_HOST = 2u,
    X9_RENDER_OPERATION_V2_RELEASE = 3u,
    X9_RENDER_OPERATION_V2_MAP = 4u,
    X9_RENDER_OPERATION_V2_UNMAP = 5u,
    X9_RENDER_OPERATION_V2_CACHE = 6u,
    X9_RENDER_OPERATION_V2_CREATE_GROUP = 7u,
    X9_RENDER_OPERATION_V2_SUBMIT = 8u,
    X9_RENDER_OPERATION_V2_WAIT = 9u,
    X9_RENDER_OPERATION_V2_DESTROY_GROUP = 10u,
    X9_RENDER_OPERATION_V2_TIMESTAMP = 11u,
    X9_RENDER_OPERATION_V2_SUBMIT_ASYNC = 12u,
    X9_RENDER_OPERATION_V2_FENCE_WAIT = 13u,
    X9_RENDER_OPERATION_V2_SCOPE = 14u,
    X9_RENDER_OPERATION_V2_SUBMIT_PLAN = 15u,
    X9_RENDER_OPERATION_V2_ALLOC_SCANOUT = 16u,
    X9_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT = 17u,
    X9_RENDER_OPERATION_V2_FENCE_TIMELINE = 18u,
    X9_RENDER_OPERATION_V2_RESIDENCY_COMMIT = 19u,
    X9_RENDER_OPERATION_V2_QUERY_CAPS2 = 20u,
    X9_RENDER_OPERATION_V2_PRESENT_SCANOUT = 21u,
    X9_RENDER_OPERATION_V2_RELEASE_SCANOUT = 22u,
};

/* X9RenderTimelineOp: u32 */
enum {
    X9_RENDER_TIMELINE_OP_CREATE = 1u,
    X9_RENDER_TIMELINE_OP_QUERY = 2u,
    X9_RENDER_TIMELINE_OP_WAIT = 3u,
    X9_RENDER_TIMELINE_OP_DESTROY = 4u,
};

/* X9RenderGroupMode: u32 */
enum {
    X9_RENDER_GROUP_MODE_HELD = 0u,
    X9_RENDER_GROUP_MODE_LEASED = 1u,
};

typedef struct X9RenderStreamV2 {
    uint32_t index;
    uint32_t reserved;
    uint64_t gpu_address;
    uint64_t bytes;
} X9RenderStreamV2;

typedef struct X9RenderSubmitPlan {
    uint32_t abi;
    uint32_t group;
    uint32_t flags;
    uint32_t stream_count;
    uint64_t submission_id;
    X9RenderStreamV2 streams[3];
    uint64_t range_table;
    uint32_t range_count;
    uint32_t dependency_count;
    uint64_t dependency_table;
    uint64_t timeline_id;
    uint64_t timeline_value;
} X9RenderSubmitPlan;

typedef struct X9RenderScanoutRequest {
    uint32_t abi;
    uint32_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint32_t layout;
    uint32_t flags;
} X9RenderScanoutRequest;

typedef struct X9RenderScanout {
    uint32_t abi;
    uint32_t handle;
    uint32_t stride_bytes;
    uint32_t layout;
    uint64_t bytes;
    uint32_t seed;
    uint32_t slot;
} X9RenderScanout;

typedef struct X9RenderIOSurfaceRootRequest {
    uint32_t abi;
    uint32_t surface_id;
    uint32_t plane;
    uint32_t flags;
} X9RenderIOSurfaceRootRequest;

typedef struct X9RenderIOSurfaceRoot {
    uint32_t abi;
    uint32_t handle;
    uint32_t seed;
    uint32_t scanout_eligible;
    uint64_t offset;
    uint64_t bytes;
    uint32_t stride_bytes;
    uint32_t shadow_required;
} X9RenderIOSurfaceRoot;

typedef struct X9RenderTimelineRequest {
    uint32_t abi;
    uint32_t op;
    uint64_t timeline_id;
    uint64_t value;
    uint64_t timeout_ns;
} X9RenderTimelineRequest;

typedef struct X9RenderTimelineReply {
    uint32_t abi;
    uint32_t status;
    uint64_t timeline_id;
    uint64_t completed_value;
    uint64_t gpu_timestamp;
} X9RenderTimelineReply;

typedef struct X9RenderResidencyCommit {
    uint32_t abi;
    uint32_t set_id;
    uint32_t add_count;
    uint32_t remove_count;
    uint64_t add_handles;
    uint64_t remove_handles;
    uint64_t generation;
} X9RenderResidencyCommit;

typedef struct X9RenderCaps2 {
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
} X9RenderCaps2;

typedef struct X9RenderPresentRequest {
    uint32_t abi;
    uint32_t scanout;
    uint64_t submission_id;
    uint64_t present_id;
    uint64_t target_time_ns;
    uint64_t min_duration_ns;
    uint32_t flags;
    uint32_t reserved;
} X9RenderPresentRequest;

typedef struct X9RenderPresentReply {
    uint32_t abi;
    uint32_t shown_scanout;
    uint64_t display_fence;
    uint64_t bound_submission;
    uint64_t queued;
    uint64_t flipped;
    uint64_t dropped;
    uint64_t superseded;
} X9RenderPresentReply;

typedef struct X9RenderScanoutRelease {
    uint32_t abi;
    uint32_t handle;
} X9RenderScanoutRelease;

typedef struct X9RenderCaps2Ext {
    X9RenderCaps2 base;
    uint32_t scanout_count;
    uint32_t scanout_width;
    uint32_t scanout_height;
    uint32_t scanout_stride;
    uint64_t scanout_bytes;
    uint32_t scanout_format;
    uint32_t display_hz;
} X9RenderCaps2Ext;

#ifndef X9NM_STATIC_ASSERT
#if defined(__cplusplus)
#define X9NM_STATIC_ASSERT static_assert
#define X9NM_ALIGNOF alignof
#else
#define X9NM_STATIC_ASSERT _Static_assert
#define X9NM_ALIGNOF _Alignof
#endif
#endif
X9NM_STATIC_ASSERT(sizeof(X9RenderStreamV2) == 24, "X9RenderStreamV2 size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderStreamV2) == 8, "X9RenderStreamV2 align");
X9NM_STATIC_ASSERT(sizeof(X9RenderSubmitPlan) == 136, "X9RenderSubmitPlan size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderSubmitPlan) == 8, "X9RenderSubmitPlan align");
X9NM_STATIC_ASSERT(sizeof(X9RenderScanoutRequest) == 24, "X9RenderScanoutRequest size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderScanoutRequest) == 4, "X9RenderScanoutRequest align");
X9NM_STATIC_ASSERT(sizeof(X9RenderScanout) == 32, "X9RenderScanout size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderScanout) == 8, "X9RenderScanout align");
X9NM_STATIC_ASSERT(sizeof(X9RenderIOSurfaceRootRequest) == 16, "X9RenderIOSurfaceRootRequest size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderIOSurfaceRootRequest) == 4, "X9RenderIOSurfaceRootRequest align");
X9NM_STATIC_ASSERT(sizeof(X9RenderIOSurfaceRoot) == 40, "X9RenderIOSurfaceRoot size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderIOSurfaceRoot) == 8, "X9RenderIOSurfaceRoot align");
X9NM_STATIC_ASSERT(sizeof(X9RenderTimelineRequest) == 32, "X9RenderTimelineRequest size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderTimelineRequest) == 8, "X9RenderTimelineRequest align");
X9NM_STATIC_ASSERT(sizeof(X9RenderTimelineReply) == 32, "X9RenderTimelineReply size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderTimelineReply) == 8, "X9RenderTimelineReply align");
X9NM_STATIC_ASSERT(sizeof(X9RenderResidencyCommit) == 40, "X9RenderResidencyCommit size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderResidencyCommit) == 8, "X9RenderResidencyCommit align");
X9NM_STATIC_ASSERT(sizeof(X9RenderCaps2) == 64, "X9RenderCaps2 size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderCaps2) == 8, "X9RenderCaps2 align");
X9NM_STATIC_ASSERT(sizeof(X9RenderPresentRequest) == 48, "X9RenderPresentRequest size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderPresentRequest) == 8, "X9RenderPresentRequest align");
X9NM_STATIC_ASSERT(sizeof(X9RenderPresentReply) == 56, "X9RenderPresentReply size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderPresentReply) == 8, "X9RenderPresentReply align");
X9NM_STATIC_ASSERT(sizeof(X9RenderScanoutRelease) == 8, "X9RenderScanoutRelease size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderScanoutRelease) == 4, "X9RenderScanoutRelease align");
X9NM_STATIC_ASSERT(sizeof(X9RenderCaps2Ext) == 96, "X9RenderCaps2Ext size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9RenderCaps2Ext) == 8, "X9RenderCaps2Ext align");

#ifdef __cplusplus
}
#endif
#endif /* X9NM_RPC_PROTOCOL_H */

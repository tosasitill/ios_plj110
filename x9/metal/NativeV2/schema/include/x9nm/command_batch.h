/* SPDX-License-Identifier: MIT */
/* Generated from schema/command_batch.schema by tools/gen_schema.py. Do not edit. */
#ifndef X9NM_COMMAND_BATCH_H
#define X9NM_COMMAND_BATCH_H
#include <stdint.h>
#include "resource_contract.h"
#include "fence_contract.h"
#ifdef __cplusplus
extern "C" {
#endif

#define X9NM_COMMAND_BATCH_ABI_MAJOR 0u
#define X9NM_COMMAND_BATCH_ABI_MINOR 2u
#define X9NM_BATCH_MAGIC 0x58394342u
#define X9NM_BATCH_MAX_BYTES 67108864u
#define X9NM_BATCH_MAX_COMMANDS 65536u
#define X9NM_BATCH_MAX_RESOURCES 16384u
#define X9NM_BATCH_MAX_RANGES 65536u
#define X9NM_BATCH_MAX_DEPENDENCIES 4096u

/* X9nmOpcode: u16 */
enum {
    X9NM_OPCODE_NOP = 0u,
    X9NM_OPCODE_BEGIN_RENDER_PASS = 1u,
    X9NM_OPCODE_END_RENDER_PASS = 2u,
    X9NM_OPCODE_BEGIN_COMPUTE_PASS = 3u,
    X9NM_OPCODE_END_COMPUTE_PASS = 4u,
    X9NM_OPCODE_BEGIN_BLIT_PASS = 5u,
    X9NM_OPCODE_END_BLIT_PASS = 6u,
    X9NM_OPCODE_BIND_COMPUTE_PIPELINE = 10u,
    X9NM_OPCODE_DISPATCH = 11u,
    X9NM_OPCODE_DISPATCH_INDIRECT = 12u,
    X9NM_OPCODE_BLIT_FILL_BUFFER = 20u,
    X9NM_OPCODE_BLIT_COPY_BUFFER = 21u,
    X9NM_OPCODE_BLIT_COPY_BUFFER_TO_TEXTURE = 22u,
    X9NM_OPCODE_BLIT_COPY_TEXTURE_TO_BUFFER = 23u,
    X9NM_OPCODE_BLIT_COPY_TEXTURE = 24u,
    X9NM_OPCODE_BLIT_GENERATE_MIPMAPS = 26u,
    X9NM_OPCODE_BARRIER = 30u,
    X9NM_OPCODE_WRITE_TIMESTAMP = 31u,
    X9NM_OPCODE_WAIT_FENCE = 32u,
    X9NM_OPCODE_SIGNAL_FENCE = 33u,
    X9NM_OPCODE_USE_RESOURCE = 34u,
    X9NM_OPCODE_DRAW = 40u,
    X9NM_OPCODE_DRAW_INDEXED = 41u,
    X9NM_OPCODE_BIND_RENDER_PIPELINE = 42u,
    X9NM_OPCODE_SET_VIEWPORT_SCISSOR = 43u,
    X9NM_OPCODE_SET_VERTEX_BUFFERS = 44u,
    X9NM_OPCODE_SET_DEPTH_STENCIL_STATE = 45u,
    X9NM_OPCODE_SET_BLEND_COLOR = 46u,
    X9NM_OPCODE_SET_BINDINGS = 47u,
    X9NM_OPCODE_SET_RASTER = 48u,
    X9NM_OPCODE_SET_THREADGROUP_MEMORY = 49u,
    X9NM_OPCODE_SET_STAGE_IN_REGION = 50u,
    X9NM_OPCODE_DRAW_INDIRECT = 52u,
    X9NM_OPCODE_DRAW_INDEXED_INDIRECT = 53u,
    X9NM_OPCODE_SET_DEPTH_BIAS = 54u,
    X9NM_OPCODE_SET_VISIBILITY_RESULT = 55u,
    X9NM_OPCODE_SET_SAMPLE_MASK = 56u,
    X9NM_OPCODE_PRESENT_DRAWABLE = 60u,
};

/* X9nmBatchFlags: u32 */
enum {
    X9NM_BATCH_FLAGS_HAS_PRESENT = 1u,
    X9NM_BATCH_FLAGS_NEEDS_TILER = 2u,
    X9NM_BATCH_FLAGS_NEEDS_FRAGMENT = 4u,
    X9NM_BATCH_FLAGS_NEEDS_COMPUTE = 8u,
};

/* X9nmBindKind: u32 */
enum {
    X9NM_BIND_KIND_BUFFER = 1u,
    X9NM_BIND_KIND_BYTES = 2u,
    X9NM_BIND_KIND_TEXTURE = 3u,
    X9NM_BIND_KIND_SAMPLER = 4u,
    X9NM_BIND_KIND_BUFFER_OFFSET = 5u,
};

/* X9nmViewportScissorFlags: u32 */
enum {
    X9NM_VIEWPORT_SCISSOR_FLAGS_VIEWPORT_VALID = 1u,
    X9NM_VIEWPORT_SCISSOR_FLAGS_SCISSOR_VALID = 2u,
};

/* X9nmRenderPassFlags: u32 */
enum {
    X9NM_RENDER_PASS_FLAGS_DEFAULT_RASTER_SIZE = 1u,
};

/* X9nmBindStage: u32 */
enum {
    X9NM_BIND_STAGE_VERTEX = 1u,
    X9NM_BIND_STAGE_FRAGMENT = 2u,
    X9NM_BIND_STAGE_COMPUTE = 4u,
};

typedef struct X9nmBatchHeader {
    uint32_t magic;
    uint16_t abi_major;
    uint16_t abi_minor;
    uint32_t total_bytes;
    uint32_t checksum;
    uint64_t batch_id;
    uint64_t address_space_generation;
    uint32_t command_offset;
    uint32_t command_count;
    uint32_t resource_offset;
    uint32_t resource_count;
    uint32_t range_offset;
    uint32_t range_count;
    uint32_t dependency_offset;
    uint32_t dependency_count;
    uint32_t payload_offset;
    uint32_t payload_bytes;
    uint32_t queue_id;
    uint32_t flags;
} X9nmBatchHeader;

typedef struct X9nmCommand {
    uint16_t opcode;
    uint16_t flags;
    uint32_t payload_offset;
    uint32_t payload_bytes;
    uint32_t pass_id;
} X9nmCommand;

typedef struct X9nmBarrierPayload {
    uint32_t before_stages;
    uint32_t after_stages;
} X9nmBarrierPayload;

typedef struct X9nmFencePayload {
    X9nmFenceDependency dependency;
} X9nmFencePayload;

typedef struct X9nmUseResourcePayload {
    X9nmResourceToken resource;
    uint32_t access;
    uint32_t stages;
} X9nmUseResourcePayload;

typedef struct X9nmFillBufferPayload {
    X9nmResourceToken dst;
    uint64_t offset;
    uint64_t bytes;
    uint32_t value;
    uint32_t reserved;
} X9nmFillBufferPayload;

typedef struct X9nmCopyBufferPayload {
    X9nmResourceToken src;
    X9nmResourceToken dst;
    uint64_t src_offset;
    uint64_t dst_offset;
    uint64_t bytes;
} X9nmCopyBufferPayload;

typedef struct X9nmTimestampPayload {
    X9nmResourceToken dst;
    uint64_t offset;
} X9nmTimestampPayload;

typedef struct X9nmBindPipelinePayload {
    uint64_t pipeline;
} X9nmBindPipelinePayload;

typedef struct X9nmDispatchPayload {
    uint32_t groups[3];
    uint32_t group_size[3];
    uint32_t grid[3];
    uint32_t reserved;
} X9nmDispatchPayload;

typedef struct X9nmDispatchIndirectPayload {
    X9nmResourceToken buffer;
    uint64_t offset;
    uint32_t group_size[3];
    uint32_t reserved;
} X9nmDispatchIndirectPayload;

typedef struct X9nmCopyBufferTexturePayload {
    X9nmResourceToken buffer;
    uint64_t buffer_offset;
    uint64_t bytes_per_row;
    uint64_t bytes_per_image;
    uint64_t texture;
    uint32_t level;
    uint32_t slice;
    uint32_t origin[3];
    uint32_t size[3];
    uint32_t options;
    uint32_t reserved;
} X9nmCopyBufferTexturePayload;

typedef struct X9nmCopyTexturePayload {
    uint64_t src;
    uint64_t dst;
    uint32_t src_level;
    uint32_t src_slice;
    uint32_t dst_level;
    uint32_t dst_slice;
    uint32_t src_origin[3];
    uint32_t dst_origin[3];
    uint32_t size[3];
    uint32_t slice_count;
    uint32_t level_count;
    uint32_t reserved;
} X9nmCopyTexturePayload;

typedef struct X9nmMipmapPayload {
    uint64_t texture;
} X9nmMipmapPayload;

typedef struct X9nmDrawPayload {
    uint32_t primitive;
    uint32_t vertex_start;
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t base_instance;
    uint32_t reserved;
} X9nmDrawPayload;

typedef struct X9nmDrawIndexedPayload {
    uint32_t primitive;
    uint32_t index_type;
    X9nmResourceToken index_buffer;
    uint64_t index_offset;
    uint32_t index_count;
    uint32_t instance_count;
    int32_t base_vertex;
    uint32_t base_instance;
} X9nmDrawIndexedPayload;

typedef struct X9nmDrawIndirectPayload {
    uint32_t primitive;
    uint32_t reserved;
    X9nmResourceToken indirect;
    uint64_t indirect_offset;
} X9nmDrawIndirectPayload;

typedef struct X9nmDrawIndexedIndirectPayload {
    uint32_t primitive;
    uint32_t index_type;
    X9nmResourceToken index_buffer;
    uint64_t index_offset;
    X9nmResourceToken indirect;
    uint64_t indirect_offset;
} X9nmDrawIndexedIndirectPayload;

typedef struct X9nmViewportScissorPayload {
    float viewport[6];
    uint32_t scissor[4];
    uint32_t flags;
    uint32_t reserved;
} X9nmViewportScissorPayload;

typedef struct X9nmDepthStencilPayload {
    uint64_t state;
    uint32_t front_ref;
    uint32_t back_ref;
} X9nmDepthStencilPayload;

typedef struct X9nmBlendColorPayload {
    float rgba[4];
} X9nmBlendColorPayload;

typedef struct X9nmSampleMaskPayload {
    uint32_t mask;
} X9nmSampleMaskPayload;

typedef struct X9nmBindPayload {
    uint32_t stage;
    uint32_t kind;
    uint32_t index;
    uint32_t tail_bytes;
    X9nmResourceToken resource;
    uint64_t handle;
    uint64_t offset;
    uint64_t length;
    float lod_min;
    float lod_max;
} X9nmBindPayload;

typedef struct X9nmRasterPayload {
    uint32_t cull_mode;
    uint32_t front_winding;
    uint32_t fill_mode;
    uint32_t depth_clip_mode;
} X9nmRasterPayload;

typedef struct X9nmDepthBiasPayload {
    float bias;
    float slope;
    float clamp;
    uint32_t reserved;
} X9nmDepthBiasPayload;

typedef struct X9nmVisibilityPayload {
    uint32_t mode;
    uint32_t reserved;
    uint64_t offset;
} X9nmVisibilityPayload;

typedef struct X9nmThreadgroupMemoryPayload {
    uint32_t index;
    uint32_t bytes;
} X9nmThreadgroupMemoryPayload;

typedef struct X9nmAttachment {
    uint64_t view;
    uint64_t resolve_view;
    uint32_t level;
    uint32_t slice;
    uint32_t depth_plane;
    uint32_t resolve_level;
    uint32_t resolve_slice;
    uint32_t resolve_depth_plane;
    uint32_t load_action;
    uint32_t store_action;
    double clear[4];
} X9nmAttachment;

typedef struct X9nmRenderPassPayload {
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint32_t sample_count;
    X9nmAttachment color[8];
    X9nmAttachment depth;
    X9nmAttachment stencil;
    X9nmResourceToken visibility_buffer;
    uint32_t color_count;
    uint32_t flags;
    uint32_t tile_width;
    uint32_t tile_height;
    uint32_t reserved[2];
} X9nmRenderPassPayload;

typedef struct X9nmPresentPayload {
    uint64_t scanout;
    X9nmResourceToken source;
    uint64_t source_view;
    uint64_t present_id;
    uint64_t target_time_ns;
    uint64_t min_duration_ns;
    uint32_t flags;
    uint32_t reserved;
} X9nmPresentPayload;

#ifndef X9NM_STATIC_ASSERT
#if defined(__cplusplus)
#define X9NM_STATIC_ASSERT static_assert
#define X9NM_ALIGNOF alignof
#else
#define X9NM_STATIC_ASSERT _Static_assert
#define X9NM_ALIGNOF _Alignof
#endif
#endif
X9NM_STATIC_ASSERT(sizeof(X9nmBatchHeader) == 80, "X9nmBatchHeader size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmBatchHeader) == 8, "X9nmBatchHeader align");
X9NM_STATIC_ASSERT(sizeof(X9nmCommand) == 16, "X9nmCommand size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmCommand) == 4, "X9nmCommand align");
X9NM_STATIC_ASSERT(sizeof(X9nmBarrierPayload) == 8, "X9nmBarrierPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmBarrierPayload) == 4, "X9nmBarrierPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmFencePayload) == 32, "X9nmFencePayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmFencePayload) == 8, "X9nmFencePayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmUseResourcePayload) == 24, "X9nmUseResourcePayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmUseResourcePayload) == 8, "X9nmUseResourcePayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmFillBufferPayload) == 40, "X9nmFillBufferPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmFillBufferPayload) == 8, "X9nmFillBufferPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmCopyBufferPayload) == 56, "X9nmCopyBufferPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmCopyBufferPayload) == 8, "X9nmCopyBufferPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmTimestampPayload) == 24, "X9nmTimestampPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmTimestampPayload) == 8, "X9nmTimestampPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmBindPipelinePayload) == 8, "X9nmBindPipelinePayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmBindPipelinePayload) == 8, "X9nmBindPipelinePayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmDispatchPayload) == 40, "X9nmDispatchPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmDispatchPayload) == 4, "X9nmDispatchPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmDispatchIndirectPayload) == 40, "X9nmDispatchIndirectPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmDispatchIndirectPayload) == 8, "X9nmDispatchIndirectPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmCopyBufferTexturePayload) == 88, "X9nmCopyBufferTexturePayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmCopyBufferTexturePayload) == 8, "X9nmCopyBufferTexturePayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmCopyTexturePayload) == 80, "X9nmCopyTexturePayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmCopyTexturePayload) == 8, "X9nmCopyTexturePayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmMipmapPayload) == 8, "X9nmMipmapPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmMipmapPayload) == 8, "X9nmMipmapPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmDrawPayload) == 24, "X9nmDrawPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmDrawPayload) == 4, "X9nmDrawPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmDrawIndexedPayload) == 48, "X9nmDrawIndexedPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmDrawIndexedPayload) == 8, "X9nmDrawIndexedPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmDrawIndirectPayload) == 32, "X9nmDrawIndirectPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmDrawIndirectPayload) == 8, "X9nmDrawIndirectPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmDrawIndexedIndirectPayload) == 56, "X9nmDrawIndexedIndirectPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmDrawIndexedIndirectPayload) == 8, "X9nmDrawIndexedIndirectPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmViewportScissorPayload) == 48, "X9nmViewportScissorPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmViewportScissorPayload) == 4, "X9nmViewportScissorPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmDepthStencilPayload) == 16, "X9nmDepthStencilPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmDepthStencilPayload) == 8, "X9nmDepthStencilPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmBlendColorPayload) == 16, "X9nmBlendColorPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmBlendColorPayload) == 4, "X9nmBlendColorPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmSampleMaskPayload) == 4, "X9nmSampleMaskPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmSampleMaskPayload) == 4, "X9nmSampleMaskPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmBindPayload) == 64, "X9nmBindPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmBindPayload) == 8, "X9nmBindPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmRasterPayload) == 16, "X9nmRasterPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmRasterPayload) == 4, "X9nmRasterPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmDepthBiasPayload) == 16, "X9nmDepthBiasPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmDepthBiasPayload) == 4, "X9nmDepthBiasPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmVisibilityPayload) == 16, "X9nmVisibilityPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmVisibilityPayload) == 8, "X9nmVisibilityPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmThreadgroupMemoryPayload) == 8, "X9nmThreadgroupMemoryPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmThreadgroupMemoryPayload) == 4, "X9nmThreadgroupMemoryPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmAttachment) == 80, "X9nmAttachment size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmAttachment) == 8, "X9nmAttachment align");
X9NM_STATIC_ASSERT(sizeof(X9nmRenderPassPayload) == 856, "X9nmRenderPassPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmRenderPassPayload) == 8, "X9nmRenderPassPayload align");
X9NM_STATIC_ASSERT(sizeof(X9nmPresentPayload) == 64, "X9nmPresentPayload size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmPresentPayload) == 8, "X9nmPresentPayload align");

#ifdef __cplusplus
}
#endif
#endif /* X9NM_COMMAND_BATCH_H */

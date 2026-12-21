/* SPDX-License-Identifier: MIT */
/* Generated from schema/command_batch.schema by tools/gen_schema.py. Do not edit. */
#ifndef PLJ110NM_COMMAND_BATCH_H
#define PLJ110NM_COMMAND_BATCH_H
#include <stdint.h>
#include "resource_contract.h"
#include "fence_contract.h"
#ifdef __cplusplus
extern "C" {
#endif

#define PLJ110NM_COMMAND_BATCH_ABI_MAJOR 0u
#define PLJ110NM_COMMAND_BATCH_ABI_MINOR 2u
#define PLJ110NM_BATCH_MAGIC 0x58394342u
#define PLJ110NM_BATCH_MAX_BYTES 67108864u
#define PLJ110NM_BATCH_MAX_COMMANDS 65536u
#define PLJ110NM_BATCH_MAX_RESOURCES 16384u
#define PLJ110NM_BATCH_MAX_RANGES 65536u
#define PLJ110NM_BATCH_MAX_DEPENDENCIES 4096u

/* PLJ110NmOpcode: u16 */
enum {
    PLJ110NM_OPCODE_NOP = 0u,
    PLJ110NM_OPCODE_BEGIN_RENDER_PASS = 1u,
    PLJ110NM_OPCODE_END_RENDER_PASS = 2u,
    PLJ110NM_OPCODE_BEGIN_COMPUTE_PASS = 3u,
    PLJ110NM_OPCODE_END_COMPUTE_PASS = 4u,
    PLJ110NM_OPCODE_BEGIN_BLIT_PASS = 5u,
    PLJ110NM_OPCODE_END_BLIT_PASS = 6u,
    PLJ110NM_OPCODE_BIND_COMPUTE_PIPELINE = 10u,
    PLJ110NM_OPCODE_DISPATCH = 11u,
    PLJ110NM_OPCODE_DISPATCH_INDIRECT = 12u,
    PLJ110NM_OPCODE_BLIT_FILL_BUFFER = 20u,
    PLJ110NM_OPCODE_BLIT_COPY_BUFFER = 21u,
    PLJ110NM_OPCODE_BLIT_COPY_BUFFER_TO_TEXTURE = 22u,
    PLJ110NM_OPCODE_BLIT_COPY_TEXTURE_TO_BUFFER = 23u,
    PLJ110NM_OPCODE_BLIT_COPY_TEXTURE = 24u,
    PLJ110NM_OPCODE_BLIT_GENERATE_MIPMAPS = 26u,
    PLJ110NM_OPCODE_BARRIER = 30u,
    PLJ110NM_OPCODE_WRITE_TIMESTAMP = 31u,
    PLJ110NM_OPCODE_WAIT_FENCE = 32u,
    PLJ110NM_OPCODE_SIGNAL_FENCE = 33u,
    PLJ110NM_OPCODE_USE_RESOURCE = 34u,
    PLJ110NM_OPCODE_DRAW = 40u,
    PLJ110NM_OPCODE_DRAW_INDEXED = 41u,
    PLJ110NM_OPCODE_BIND_RENDER_PIPELINE = 42u,
    PLJ110NM_OPCODE_SET_VIEWPORT_SCISSOR = 43u,
    PLJ110NM_OPCODE_SET_VERTEX_BUFFERS = 44u,
    PLJ110NM_OPCODE_SET_DEPTH_STENCIL_STATE = 45u,
    PLJ110NM_OPCODE_SET_BLEND_COLOR = 46u,
    PLJ110NM_OPCODE_SET_BINDINGS = 47u,
    PLJ110NM_OPCODE_SET_RASTER = 48u,
    PLJ110NM_OPCODE_SET_THREADGROUP_MEMORY = 49u,
    PLJ110NM_OPCODE_SET_STAGE_IN_REGION = 50u,
    PLJ110NM_OPCODE_DRAW_INDIRECT = 52u,
    PLJ110NM_OPCODE_DRAW_INDEXED_INDIRECT = 53u,
    PLJ110NM_OPCODE_SET_DEPTH_BIAS = 54u,
    PLJ110NM_OPCODE_SET_VISIBILITY_RESULT = 55u,
    PLJ110NM_OPCODE_SET_SAMPLE_MASK = 56u,
    PLJ110NM_OPCODE_PRESENT_DRAWABLE = 60u,
    PLJ110NM_OPCODE_DISPATCH_TILE = 13u,
};

/* PLJ110NmBatchFlags: u32 */
enum {
    PLJ110NM_BATCH_FLAGS_HAS_PRESENT = 1u,
    PLJ110NM_BATCH_FLAGS_NEEDS_TILER = 2u,
    PLJ110NM_BATCH_FLAGS_NEEDS_FRAGMENT = 4u,
    PLJ110NM_BATCH_FLAGS_NEEDS_COMPUTE = 8u,
};

/* PLJ110NmBindKind: u32 */
enum {
    PLJ110NM_BIND_KIND_BUFFER = 1u,
    PLJ110NM_BIND_KIND_BYTES = 2u,
    PLJ110NM_BIND_KIND_TEXTURE = 3u,
    PLJ110NM_BIND_KIND_SAMPLER = 4u,
    PLJ110NM_BIND_KIND_BUFFER_OFFSET = 5u,
};

/* PLJ110NmViewportScissorFlags: u32 */
enum {
    PLJ110NM_VIEWPORT_SCISSOR_FLAGS_VIEWPORT_VALID = 1u,
    PLJ110NM_VIEWPORT_SCISSOR_FLAGS_SCISSOR_VALID = 2u,
};

/* PLJ110NmRenderPassFlags: u32 */
enum {
    PLJ110NM_RENDER_PASS_FLAGS_DEFAULT_RASTER_SIZE = 1u,
};

/* PLJ110NmBindStage: u32 */
enum {
    PLJ110NM_BIND_STAGE_VERTEX = 1u,
    PLJ110NM_BIND_STAGE_FRAGMENT = 2u,
    PLJ110NM_BIND_STAGE_COMPUTE = 4u,
};

typedef struct PLJ110NmBatchHeader {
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
} PLJ110NmBatchHeader;

typedef struct PLJ110NmCommand {
    uint16_t opcode;
    uint16_t flags;
    uint32_t payload_offset;
    uint32_t payload_bytes;
    uint32_t pass_id;
} PLJ110NmCommand;

typedef struct PLJ110NmBarrierPayload {
    uint32_t before_stages;
    uint32_t after_stages;
} PLJ110NmBarrierPayload;

typedef struct PLJ110NmFencePayload {
    PLJ110NmFenceDependency dependency;
} PLJ110NmFencePayload;

typedef struct PLJ110NmUseResourcePayload {
    PLJ110NmResourceToken resource;
    uint32_t access;
    uint32_t stages;
} PLJ110NmUseResourcePayload;

typedef struct PLJ110NmFillBufferPayload {
    PLJ110NmResourceToken dst;
    uint64_t offset;
    uint64_t bytes;
    uint32_t value;
    uint32_t reserved;
} PLJ110NmFillBufferPayload;

typedef struct PLJ110NmCopyBufferPayload {
    PLJ110NmResourceToken src;
    PLJ110NmResourceToken dst;
    uint64_t src_offset;
    uint64_t dst_offset;
    uint64_t bytes;
} PLJ110NmCopyBufferPayload;

typedef struct PLJ110NmTimestampPayload {
    PLJ110NmResourceToken dst;
    uint64_t offset;
} PLJ110NmTimestampPayload;

typedef struct PLJ110NmBindPipelinePayload {
    uint64_t pipeline;
} PLJ110NmBindPipelinePayload;

typedef struct PLJ110NmDispatchPayload {
    uint32_t groups[3];
    uint32_t group_size[3];
    uint32_t grid[3];
    uint32_t reserved;
} PLJ110NmDispatchPayload;

typedef struct PLJ110NmDispatchTilePayload {
    uint64_t pipeline;
    uint32_t groups[3];
    uint32_t group_size[3];
    uint32_t reserved;
    uint32_t reserved2;
} PLJ110NmDispatchTilePayload;

typedef struct PLJ110NmDispatchIndirectPayload {
    PLJ110NmResourceToken buffer;
    uint64_t offset;
    uint32_t group_size[3];
    uint32_t reserved;
} PLJ110NmDispatchIndirectPayload;

typedef struct PLJ110NmCopyBufferTexturePayload {
    PLJ110NmResourceToken buffer;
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
} PLJ110NmCopyBufferTexturePayload;

typedef struct PLJ110NmCopyTexturePayload {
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
} PLJ110NmCopyTexturePayload;

typedef struct PLJ110NmMipmapPayload {
    uint64_t texture;
} PLJ110NmMipmapPayload;

typedef struct PLJ110NmDrawPayload {
    uint32_t primitive;
    uint32_t vertex_start;
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t base_instance;
    uint32_t reserved;
} PLJ110NmDrawPayload;

typedef struct PLJ110NmDrawIndexedPayload {
    uint32_t primitive;
    uint32_t index_type;
    PLJ110NmResourceToken index_buffer;
    uint64_t index_offset;
    uint32_t index_count;
    uint32_t instance_count;
    int32_t base_vertex;
    uint32_t base_instance;
} PLJ110NmDrawIndexedPayload;

typedef struct PLJ110NmDrawIndirectPayload {
    uint32_t primitive;
    uint32_t reserved;
    PLJ110NmResourceToken indirect;
    uint64_t indirect_offset;
} PLJ110NmDrawIndirectPayload;

typedef struct PLJ110NmDrawIndexedIndirectPayload {
    uint32_t primitive;
    uint32_t index_type;
    PLJ110NmResourceToken index_buffer;
    uint64_t index_offset;
    PLJ110NmResourceToken indirect;
    uint64_t indirect_offset;
} PLJ110NmDrawIndexedIndirectPayload;

typedef struct PLJ110NmViewportScissorPayload {
    float viewport[6];
    uint32_t scissor[4];
    uint32_t flags;
    uint32_t reserved;
} PLJ110NmViewportScissorPayload;

typedef struct PLJ110NmDepthStencilPayload {
    uint64_t state;
    uint32_t front_ref;
    uint32_t back_ref;
} PLJ110NmDepthStencilPayload;

typedef struct PLJ110NmBlendColorPayload {
    float rgba[4];
} PLJ110NmBlendColorPayload;

typedef struct PLJ110NmSampleMaskPayload {
    uint32_t mask;
} PLJ110NmSampleMaskPayload;

typedef struct PLJ110NmBindPayload {
    uint32_t stage;
    uint32_t kind;
    uint32_t index;
    uint32_t tail_bytes;
    PLJ110NmResourceToken resource;
    uint64_t handle;
    uint64_t offset;
    uint64_t length;
    float lod_min;
    float lod_max;
} PLJ110NmBindPayload;

typedef struct PLJ110NmRasterPayload {
    uint32_t cull_mode;
    uint32_t front_winding;
    uint32_t fill_mode;
    uint32_t depth_clip_mode;
} PLJ110NmRasterPayload;

typedef struct PLJ110NmDepthBiasPayload {
    float bias;
    float slope;
    float clamp;
    uint32_t reserved;
} PLJ110NmDepthBiasPayload;

typedef struct PLJ110NmVisibilityPayload {
    uint32_t mode;
    uint32_t reserved;
    uint64_t offset;
} PLJ110NmVisibilityPayload;

typedef struct PLJ110NmThreadgroupMemoryPayload {
    uint32_t index;
    uint32_t bytes;
} PLJ110NmThreadgroupMemoryPayload;

typedef struct PLJ110NmAttachment {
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
} PLJ110NmAttachment;

typedef struct PLJ110NmRenderPassPayload {
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint32_t sample_count;
    PLJ110NmAttachment color[8];
    PLJ110NmAttachment depth;
    PLJ110NmAttachment stencil;
    PLJ110NmResourceToken visibility_buffer;
    uint32_t color_count;
    uint32_t flags;
    uint32_t tile_width;
    uint32_t tile_height;
    uint32_t reserved[2];
} PLJ110NmRenderPassPayload;

typedef struct PLJ110NmPresentPayload {
    uint64_t scanout;
    PLJ110NmResourceToken source;
    uint64_t source_view;
    uint64_t present_id;
    uint64_t target_time_ns;
    uint64_t min_duration_ns;
    uint32_t flags;
    uint32_t reserved;
} PLJ110NmPresentPayload;

#ifndef PLJ110NM_STATIC_ASSERT
#if defined(__cplusplus)
#define PLJ110NM_STATIC_ASSERT static_assert
#define PLJ110NM_ALIGNOF alignof
#else
#define PLJ110NM_STATIC_ASSERT _Static_assert
#define PLJ110NM_ALIGNOF _Alignof
#endif
#endif
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmBatchHeader) == 80, "PLJ110NmBatchHeader size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmBatchHeader) == 8, "PLJ110NmBatchHeader align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmCommand) == 16, "PLJ110NmCommand size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmCommand) == 4, "PLJ110NmCommand align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmBarrierPayload) == 8, "PLJ110NmBarrierPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmBarrierPayload) == 4, "PLJ110NmBarrierPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmFencePayload) == 32, "PLJ110NmFencePayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmFencePayload) == 8, "PLJ110NmFencePayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmUseResourcePayload) == 24, "PLJ110NmUseResourcePayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmUseResourcePayload) == 8, "PLJ110NmUseResourcePayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmFillBufferPayload) == 40, "PLJ110NmFillBufferPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmFillBufferPayload) == 8, "PLJ110NmFillBufferPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmCopyBufferPayload) == 56, "PLJ110NmCopyBufferPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmCopyBufferPayload) == 8, "PLJ110NmCopyBufferPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmTimestampPayload) == 24, "PLJ110NmTimestampPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmTimestampPayload) == 8, "PLJ110NmTimestampPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmBindPipelinePayload) == 8, "PLJ110NmBindPipelinePayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmBindPipelinePayload) == 8, "PLJ110NmBindPipelinePayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmDispatchPayload) == 40, "PLJ110NmDispatchPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmDispatchPayload) == 4, "PLJ110NmDispatchPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmDispatchTilePayload) == 40, "PLJ110NmDispatchTilePayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmDispatchTilePayload) == 8, "PLJ110NmDispatchTilePayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmDispatchIndirectPayload) == 40, "PLJ110NmDispatchIndirectPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmDispatchIndirectPayload) == 8, "PLJ110NmDispatchIndirectPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmCopyBufferTexturePayload) == 88, "PLJ110NmCopyBufferTexturePayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmCopyBufferTexturePayload) == 8, "PLJ110NmCopyBufferTexturePayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmCopyTexturePayload) == 80, "PLJ110NmCopyTexturePayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmCopyTexturePayload) == 8, "PLJ110NmCopyTexturePayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmMipmapPayload) == 8, "PLJ110NmMipmapPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmMipmapPayload) == 8, "PLJ110NmMipmapPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmDrawPayload) == 24, "PLJ110NmDrawPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmDrawPayload) == 4, "PLJ110NmDrawPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmDrawIndexedPayload) == 48, "PLJ110NmDrawIndexedPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmDrawIndexedPayload) == 8, "PLJ110NmDrawIndexedPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmDrawIndirectPayload) == 32, "PLJ110NmDrawIndirectPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmDrawIndirectPayload) == 8, "PLJ110NmDrawIndirectPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmDrawIndexedIndirectPayload) == 56, "PLJ110NmDrawIndexedIndirectPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmDrawIndexedIndirectPayload) == 8, "PLJ110NmDrawIndexedIndirectPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmViewportScissorPayload) == 48, "PLJ110NmViewportScissorPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmViewportScissorPayload) == 4, "PLJ110NmViewportScissorPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmDepthStencilPayload) == 16, "PLJ110NmDepthStencilPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmDepthStencilPayload) == 8, "PLJ110NmDepthStencilPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmBlendColorPayload) == 16, "PLJ110NmBlendColorPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmBlendColorPayload) == 4, "PLJ110NmBlendColorPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmSampleMaskPayload) == 4, "PLJ110NmSampleMaskPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmSampleMaskPayload) == 4, "PLJ110NmSampleMaskPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmBindPayload) == 64, "PLJ110NmBindPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmBindPayload) == 8, "PLJ110NmBindPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmRasterPayload) == 16, "PLJ110NmRasterPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmRasterPayload) == 4, "PLJ110NmRasterPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmDepthBiasPayload) == 16, "PLJ110NmDepthBiasPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmDepthBiasPayload) == 4, "PLJ110NmDepthBiasPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmVisibilityPayload) == 16, "PLJ110NmVisibilityPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmVisibilityPayload) == 8, "PLJ110NmVisibilityPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmThreadgroupMemoryPayload) == 8, "PLJ110NmThreadgroupMemoryPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmThreadgroupMemoryPayload) == 4, "PLJ110NmThreadgroupMemoryPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmAttachment) == 80, "PLJ110NmAttachment size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmAttachment) == 8, "PLJ110NmAttachment align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmRenderPassPayload) == 856, "PLJ110NmRenderPassPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmRenderPassPayload) == 8, "PLJ110NmRenderPassPayload align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmPresentPayload) == 64, "PLJ110NmPresentPayload size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmPresentPayload) == 8, "PLJ110NmPresentPayload align");

#ifdef __cplusplus
}
#endif
#endif /* PLJ110NM_COMMAND_BATCH_H */

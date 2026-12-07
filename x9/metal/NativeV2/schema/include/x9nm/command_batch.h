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
#define X9NM_COMMAND_BATCH_ABI_MINOR 1u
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
    X9NM_OPCODE_DRAW_INDIRECT = 52u,
    X9NM_OPCODE_DRAW_INDEXED_INDIRECT = 53u,
    X9NM_OPCODE_SET_DEPTH_BIAS = 54u,
    X9NM_OPCODE_SET_VISIBILITY_RESULT = 55u,
    X9NM_OPCODE_PRESENT_DRAWABLE = 60u,
};

/* X9nmBatchFlags: u32 */
enum {
    X9NM_BATCH_FLAGS_HAS_PRESENT = 1u,
    X9NM_BATCH_FLAGS_NEEDS_TILER = 2u,
    X9NM_BATCH_FLAGS_NEEDS_FRAGMENT = 4u,
    X9NM_BATCH_FLAGS_NEEDS_COMPUTE = 8u,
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

#ifdef __cplusplus
}
#endif
#endif /* X9NM_COMMAND_BATCH_H */

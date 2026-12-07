/* SPDX-License-Identifier: MIT */
/* Generated from schema/resource_contract.schema by tools/gen_schema.py. Do not edit. */
#ifndef X9NM_RESOURCE_CONTRACT_H
#define X9NM_RESOURCE_CONTRACT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define X9NM_RESOURCE_CONTRACT_ABI_MAJOR 0u
#define X9NM_RESOURCE_CONTRACT_ABI_MINOR 1u
#define X9NM_HW_MT6993_GPU_ID 0xe8800010u
#define X9NM_HW_HOST_PAGE_BYTES 16384u
#define X9NM_HW_GPU_PAGE_BYTES 4096u
#define X9NM_HW_CACHE_ATOM_BYTES 256u
#define X9NM_HW_RENDER_MIN_VA 0x0000000040000000ULL
#define X9NM_HW_RENDER_MAX_VA 0x0000000400000000ULL
#define X9NM_HW_LK_FB_BASE 0x00000000fc910000ULL
#define X9NM_HW_LK_FB_WIDTH 1256u
#define X9NM_HW_LK_FB_HEIGHT 2760u
#define X9NM_HW_LK_FB_STRIDE_BYTES 5120u

/* X9nmBackendKind: u32 */
enum {
    X9NM_BACKEND_KIND_INVALID = 0u,
    X9NM_BACKEND_KIND_KERNEL_V1 = 1u,
    X9NM_BACKEND_KIND_KERNEL_V2 = 2u,
    X9NM_BACKEND_KIND_HOST_MOCK = 255u,
};

/* X9nmResourceKind: u16 */
enum {
    X9NM_RESOURCE_KIND_INVALID = 0u,
    X9NM_RESOURCE_KIND_BUFFER = 1u,
    X9NM_RESOURCE_KIND_TEXTURE = 2u,
    X9NM_RESOURCE_KIND_TEXTURE_VIEW = 3u,
    X9NM_RESOURCE_KIND_HEAP = 4u,
    X9NM_RESOURCE_KIND_IOSURFACE_ROOT = 5u,
    X9NM_RESOURCE_KIND_IOSURFACE_SHADOW = 6u,
    X9NM_RESOURCE_KIND_SCANOUT = 7u,
    X9NM_RESOURCE_KIND_CS_STREAM = 8u,
    X9NM_RESOURCE_KIND_SHADER_BINARY = 9u,
    X9NM_RESOURCE_KIND_DESCRIPTOR_HEAP = 10u,
    X9NM_RESOURCE_KIND_TILER_HEAP = 11u,
    X9NM_RESOURCE_KIND_TRANSIENT_SLAB = 12u,
};

/* X9nmImageLayout: u16 */
enum {
    X9NM_IMAGE_LAYOUT_LINEAR = 0u,
    X9NM_IMAGE_LAYOUT_U_INTERLEAVED_16X16 = 1u,
    X9NM_IMAGE_LAYOUT_AFBC = 2u,
    X9NM_IMAGE_LAYOUT_AFBC_SCANOUT = 3u,
};

/* X9nmCoherencyMode: u32 */
enum {
    X9NM_COHERENCY_MODE_INVALID = 0u,
    X9NM_COHERENCY_MODE_NON_COHERENT = 1u,
    X9NM_COHERENCY_MODE_HOST_IMPORT_EXPLICIT_MAINT = 2u,
    X9NM_COHERENCY_MODE_WRITE_COMBINED = 3u,
};

/* X9nmAccess: u32 */
enum {
    X9NM_ACCESS_READ = 1u,
    X9NM_ACCESS_WRITE = 2u,
    X9NM_ACCESS_EXECUTE = 4u,
};

/* X9nmVisibilityFlags: u32 */
enum {
    X9NM_VISIBILITY_FLAGS_CLEAN_BEFORE_GPU = 1u,
    X9NM_VISIBILITY_FLAGS_INVALIDATE_AFTER_GPU = 2u,
    X9NM_VISIBILITY_FLAGS_SCANOUT_COMPATIBLE = 4u,
    X9NM_VISIBILITY_FLAGS_EXTERNAL_SHARED = 8u,
    X9NM_VISIBILITY_FLAGS_ALIASED_IN_HEAP = 16u,
    X9NM_VISIBILITY_FLAGS_PURGEABLE = 32u,
    X9NM_VISIBILITY_FLAGS_SEED_TRACKED = 64u,
};

/* X9nmRangeOp: u32 */
enum {
    X9NM_RANGE_OP_NONE = 0u,
    X9NM_RANGE_OP_CLEAN = 1u,
    X9NM_RANGE_OP_INVALIDATE = 2u,
    X9NM_RANGE_OP_CLEAN_INVALIDATE = 3u,
};

typedef struct X9nmResourceToken {
    uint64_t id;
    uint32_t generation;
    uint16_t kind;
    uint16_t flags;
} X9nmResourceToken;

typedef struct X9nmGpuAddress {
    uint64_t va;
    uint64_t address_space_generation;
    uint64_t size_bytes;
    uint32_t align_bytes;
    uint32_t flags;
} X9nmGpuAddress;

typedef struct X9nmVisibility {
    uint32_t coherency_mode;
    uint32_t cpu_access;
    uint32_t gpu_access;
    uint32_t flags;
} X9nmVisibility;

typedef struct X9nmResourceDescriptor {
    X9nmResourceToken token;
    X9nmGpuAddress gpu_addr;
    X9nmVisibility visibility;
    uint16_t layout;
    uint16_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
    uint32_t iosurface_seed;
    uint32_t plane;
} X9nmResourceDescriptor;

typedef struct X9nmPhysRange {
    uint32_t bo_handle;
    uint32_t op;
    uint64_t offset;
    uint64_t bytes;
} X9nmPhysRange;

#ifndef X9NM_STATIC_ASSERT
#if defined(__cplusplus)
#define X9NM_STATIC_ASSERT static_assert
#define X9NM_ALIGNOF alignof
#else
#define X9NM_STATIC_ASSERT _Static_assert
#define X9NM_ALIGNOF _Alignof
#endif
#endif
X9NM_STATIC_ASSERT(sizeof(X9nmResourceToken) == 16, "X9nmResourceToken size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmResourceToken) == 8, "X9nmResourceToken align");
X9NM_STATIC_ASSERT(sizeof(X9nmGpuAddress) == 32, "X9nmGpuAddress size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmGpuAddress) == 8, "X9nmGpuAddress align");
X9NM_STATIC_ASSERT(sizeof(X9nmVisibility) == 16, "X9nmVisibility size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmVisibility) == 4, "X9nmVisibility align");
X9NM_STATIC_ASSERT(sizeof(X9nmResourceDescriptor) == 88, "X9nmResourceDescriptor size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmResourceDescriptor) == 8, "X9nmResourceDescriptor align");
X9NM_STATIC_ASSERT(sizeof(X9nmPhysRange) == 24, "X9nmPhysRange size");
X9NM_STATIC_ASSERT(X9NM_ALIGNOF(X9nmPhysRange) == 8, "X9nmPhysRange align");

#ifdef __cplusplus
}
#endif
#endif /* X9NM_RESOURCE_CONTRACT_H */

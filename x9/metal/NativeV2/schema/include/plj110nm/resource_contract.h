/* SPDX-License-Identifier: MIT */
/* Generated from schema/resource_contract.schema by tools/gen_schema.py. Do not edit. */
#ifndef PLJ110NM_RESOURCE_CONTRACT_H
#define PLJ110NM_RESOURCE_CONTRACT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PLJ110NM_RESOURCE_CONTRACT_ABI_MAJOR 0u
#define PLJ110NM_RESOURCE_CONTRACT_ABI_MINOR 1u
#define PLJ110NM_HW_MT6993_GPU_ID 0xe8800010u
#define PLJ110NM_HW_HOST_PAGE_BYTES 16384u
#define PLJ110NM_HW_GPU_PAGE_BYTES 4096u
#define PLJ110NM_HW_CACHE_ATOM_BYTES 256u
#define PLJ110NM_HW_RENDER_MIN_VA 0x0000000040000000ULL
#define PLJ110NM_HW_RENDER_MAX_VA 0x0000000400000000ULL
#define PLJ110NM_HW_LK_FB_BASE 0x00000000fc910000ULL
#define PLJ110NM_HW_LK_FB_WIDTH 1256u
#define PLJ110NM_HW_LK_FB_HEIGHT 2760u
#define PLJ110NM_HW_LK_FB_STRIDE_BYTES 5120u

/* PLJ110NmBackendKind: u32 */
enum {
    PLJ110NM_BACKEND_KIND_INVALID = 0u,
    PLJ110NM_BACKEND_KIND_KERNEL_V1 = 1u,
    PLJ110NM_BACKEND_KIND_KERNEL_V2 = 2u,
    PLJ110NM_BACKEND_KIND_HOST_MOCK = 255u,
};

/* PLJ110NmResourceKind: u16 */
enum {
    PLJ110NM_RESOURCE_KIND_INVALID = 0u,
    PLJ110NM_RESOURCE_KIND_BUFFER = 1u,
    PLJ110NM_RESOURCE_KIND_TEXTURE = 2u,
    PLJ110NM_RESOURCE_KIND_TEXTURE_VIEW = 3u,
    PLJ110NM_RESOURCE_KIND_HEAP = 4u,
    PLJ110NM_RESOURCE_KIND_IOSURFACE_ROOT = 5u,
    PLJ110NM_RESOURCE_KIND_IOSURFACE_SHADOW = 6u,
    PLJ110NM_RESOURCE_KIND_SCANOUT = 7u,
    PLJ110NM_RESOURCE_KIND_CS_STREAM = 8u,
    PLJ110NM_RESOURCE_KIND_SHADER_BINARY = 9u,
    PLJ110NM_RESOURCE_KIND_DESCRIPTOR_HEAP = 10u,
    PLJ110NM_RESOURCE_KIND_TILER_HEAP = 11u,
    PLJ110NM_RESOURCE_KIND_TRANSIENT_SLAB = 12u,
};

/* PLJ110NmImageLayout: u16 */
enum {
    PLJ110NM_IMAGE_LAYOUT_LINEAR = 0u,
    PLJ110NM_IMAGE_LAYOUT_U_INTERLEAVED_16X16 = 1u,
    PLJ110NM_IMAGE_LAYOUT_AFBC = 2u,
    PLJ110NM_IMAGE_LAYOUT_AFBC_SCANOUT = 3u,
};

/* PLJ110NmCoherencyMode: u32 */
enum {
    PLJ110NM_COHERENCY_MODE_INVALID = 0u,
    PLJ110NM_COHERENCY_MODE_NON_COHERENT = 1u,
    PLJ110NM_COHERENCY_MODE_HOST_IMPORT_EXPLICIT_MAINT = 2u,
    PLJ110NM_COHERENCY_MODE_WRITE_COMBINED = 3u,
};

/* PLJ110NmAccess: u32 */
enum {
    PLJ110NM_ACCESS_READ = 1u,
    PLJ110NM_ACCESS_WRITE = 2u,
    PLJ110NM_ACCESS_EXECUTE = 4u,
};

/* PLJ110NmVisibilityFlags: u32 */
enum {
    PLJ110NM_VISIBILITY_FLAGS_CLEAN_BEFORE_GPU = 1u,
    PLJ110NM_VISIBILITY_FLAGS_INVALIDATE_AFTER_GPU = 2u,
    PLJ110NM_VISIBILITY_FLAGS_SCANOUT_COMPATIBLE = 4u,
    PLJ110NM_VISIBILITY_FLAGS_EXTERNAL_SHARED = 8u,
    PLJ110NM_VISIBILITY_FLAGS_ALIASED_IN_HEAP = 16u,
    PLJ110NM_VISIBILITY_FLAGS_PURGEABLE = 32u,
    PLJ110NM_VISIBILITY_FLAGS_SEED_TRACKED = 64u,
};

/* PLJ110NmRangeOp: u32 */
enum {
    PLJ110NM_RANGE_OP_NONE = 0u,
    PLJ110NM_RANGE_OP_CLEAN = 1u,
    PLJ110NM_RANGE_OP_INVALIDATE = 2u,
    PLJ110NM_RANGE_OP_CLEAN_INVALIDATE = 3u,
};

typedef struct PLJ110NmResourceToken {
    uint64_t id;
    uint32_t generation;
    uint16_t kind;
    uint16_t flags;
} PLJ110NmResourceToken;

typedef struct PLJ110NmGpuAddress {
    uint64_t va;
    uint64_t address_space_generation;
    uint64_t size_bytes;
    uint32_t align_bytes;
    uint32_t flags;
} PLJ110NmGpuAddress;

typedef struct PLJ110NmVisibility {
    uint32_t coherency_mode;
    uint32_t cpu_access;
    uint32_t gpu_access;
    uint32_t flags;
} PLJ110NmVisibility;

typedef struct PLJ110NmResourceDescriptor {
    PLJ110NmResourceToken token;
    PLJ110NmGpuAddress gpu_addr;
    PLJ110NmVisibility visibility;
    uint16_t layout;
    uint16_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
    uint32_t iosurface_seed;
    uint32_t plane;
} PLJ110NmResourceDescriptor;

typedef struct PLJ110NmPhysRange {
    uint32_t bo_handle;
    uint32_t op;
    uint64_t offset;
    uint64_t bytes;
} PLJ110NmPhysRange;

#ifndef PLJ110NM_STATIC_ASSERT
#if defined(__cplusplus)
#define PLJ110NM_STATIC_ASSERT static_assert
#define PLJ110NM_ALIGNOF alignof
#else
#define PLJ110NM_STATIC_ASSERT _Static_assert
#define PLJ110NM_ALIGNOF _Alignof
#endif
#endif
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmResourceToken) == 16, "PLJ110NmResourceToken size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmResourceToken) == 8, "PLJ110NmResourceToken align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmGpuAddress) == 32, "PLJ110NmGpuAddress size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmGpuAddress) == 8, "PLJ110NmGpuAddress align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmVisibility) == 16, "PLJ110NmVisibility size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmVisibility) == 4, "PLJ110NmVisibility align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmResourceDescriptor) == 88, "PLJ110NmResourceDescriptor size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmResourceDescriptor) == 8, "PLJ110NmResourceDescriptor align");
PLJ110NM_STATIC_ASSERT(sizeof(PLJ110NmPhysRange) == 24, "PLJ110NmPhysRange size");
PLJ110NM_STATIC_ASSERT(PLJ110NM_ALIGNOF(PLJ110NmPhysRange) == 8, "PLJ110NmPhysRange align");

#ifdef __cplusplus
}
#endif
#endif /* PLJ110NM_RESOURCE_CONTRACT_H */

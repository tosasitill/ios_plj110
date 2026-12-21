// SPDX-License-Identifier: MIT
// Backend-target abstraction for the AIR -> NIR frontend.
//
// NativeMetal's frontend was written against Adreno IR3 (ir3_get_compiler_options,
// bindless_resource_ir3 descriptors, A740 limits).  This port routes every
// backend-specific decision the frontend makes through BackendTarget so the
// frontend itself only builds generic NIR.  The only implemented target is
// Mali v14 (MT6993, gpu_id 0xe8800010, Panfrost arch 14 / Valhall family, CSF).
#pragma once

#include <cstdint>

#ifdef NM_AIR_HAS_MESA
struct nir_shader_compiler_options;
struct nir_builder;
struct nir_def;
#endif

namespace nm::air {

enum class TargetKind : uint32_t {
    MaliV14 = 1,
};

// Mali v14 resource/FAU layout (see docs/binding-model.md).  Kept as constants so the
// frontend, pan_pipeline and the C ABI reflection all agree.
namespace mali {
inline constexpr uint64_t kGpuIdMT6993 = 0xe8800010ull;
inline constexpr uint32_t kArch = 14u;
// Resource tables (Valhall "shader resource tables").  Table 0 is left unused/reserved for the
// driver; 61/62 are used internally by Panfrost (varyings / table-of-tables).
inline constexpr uint32_t kTextureTable = 1u;
inline constexpr uint32_t kSamplerTable = 2u;
// Tier-2 argument buffers: a texture/sampler loaded from argument-buffer memory carries its
// MTLResourceID (descriptor-heap slot) as the table index, so it must address the device-global
// descriptor heaps, not the per-draw tables above (128/33 entries, direct bindings only). The
// emitter binds the heaps at these table numbers in every SRT (emit.rs ARGBUF_*_HEAP_TABLE).
inline constexpr uint32_t kArgbufTextureHeapTable = 3u;
inline constexpr uint32_t kArgbufSamplerHeapTable = 4u;
// FAU (push uniform) byte layout.
inline constexpr uint32_t kFauBufferAddrBase = 0u;     // u64 GPU address of [[buffer(b)]] at 8*b
inline constexpr uint32_t kFauBufferLenBase = 256u;    // u32 byte length of [[buffer(b)]] at 256+4*b
inline constexpr uint32_t kFauSysvalBase = 512u;       // driver-supplied sysvals at 512+
inline constexpr uint32_t kMaxBufferSlots = 31u;       // [[buffer(0..30)]]
// Sampler table layout.
inline constexpr uint32_t kInlineSamplerBase = 16u;    // inline constexpr sampler k -> SAMPLER 16+k
inline constexpr uint32_t kArgbufTextureBase = 128u;   // argbuf texture: TEXTURE 128 + 32*b + f
inline constexpr uint32_t kArgbufSamplerBase = 64u;    // argbuf sampler: SAMPLER 64 + 32*b + f (port choice)
inline constexpr uint32_t kMaxSharedBytes = 32768u;    // threadgroup memory limit we expose
} // namespace mali

// Frontend-internal descriptor slot numbering (inherited from NativeMetal, kept stable so the
// frontend logic is untouched); BackendTarget maps it onto the real Mali locations.
namespace slots {
inline constexpr uint32_t kTextureBase = 32u;        // 32..159  [[texture(0..127)]]
inline constexpr uint32_t kSamplerBase = 160u;       // 160..175 [[sampler(0..15)]]
inline constexpr uint32_t kInlineSamplerBase = 176u; // 176..191 inline constexpr samplers
inline constexpr uint32_t kFbFetchBase = 192u;       // 192..199 [[color(i)]] fetch
inline constexpr uint32_t kArgbufBase = 256u;        // 256 + B*32 + F
} // namespace slots

struct BackendTarget {
    TargetKind kind = TargetKind::MaliV14;
    uint32_t arch = mali::kArch;
    uint64_t gpu_id = mali::kGpuIdMT6993;
    uint32_t max_shared_bytes = mali::kMaxSharedBytes;
    uint32_t subgroup_size = 16u;
    // Buffers are accessed through raw 64-bit GPU addresses (FAU) rather than descriptors.
    bool buffers_via_descriptors = false;
    const char *name() const { return "mali-v14"; }
};

const BackendTarget &mali_v14_target();

#ifdef NM_AIR_HAS_MESA
enum class ResClass : uint32_t { Texture, Sampler };

// NIR compiler options for the target and stage.
const nir_shader_compiler_options *target_nir_options(const BackendTarget &t, unsigned mesa_stage);

// Maps a frontend descriptor slot onto a backend resource handle (Panfrost: pan_res_handle).
// Returns UINT32_MAX when the slot cannot be represented (caller reports a structured error).
uint32_t target_resource_handle(const BackendTarget &t, ResClass cls, uint32_t desc_slot);
nir_def *target_build_resource_handle(const BackendTarget &t, nir_builder *b, ResClass cls, uint32_t desc_slot);
// Dynamic handle: the low 32 bits of a Tier-2 argument-buffer resource ID are the table index.
nir_def *target_build_dynamic_resource_handle(const BackendTarget &t, nir_builder *b, ResClass cls, nir_def *index32);
// Raw 64-bit GPU address of [[buffer(b)]] (Mali: FAU push uniform at 8*b).
nir_def *target_build_buffer_address(const BackendTarget &t, nir_builder *b, uint32_t metal_index);
#endif

} // namespace nm::air

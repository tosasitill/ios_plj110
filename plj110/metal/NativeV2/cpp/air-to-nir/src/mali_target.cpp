// SPDX-License-Identifier: MIT
// Mali v14 (Panfrost arch 14, Valhall family) backend target hooks for the AIR frontend.
#include "air_to_nir_internal.hpp"

namespace nm::air {

const BackendTarget &mali_v14_target() {
    static const BackendTarget t{};
    return t;
}

const nir_shader_compiler_options *target_nir_options(const BackendTarget &t, unsigned mesa_stage) {
    return pan_get_nir_shader_compiler_options(t.arch, static_cast<mesa_shader_stage>(mesa_stage), false);
}

uint32_t target_resource_handle(const BackendTarget &t, ResClass cls, uint32_t s) {
    (void)t;
    if (cls == ResClass::Texture) {
        if (s >= slots::kTextureBase && s < slots::kTextureBase + 128u)
            return pan_res_handle(mali::kTextureTable, s - slots::kTextureBase);
        if (s >= slots::kArgbufBase) {
            const uint32_t rel = s - slots::kArgbufBase; // B*32 + F
            return pan_res_handle(mali::kTextureTable, mali::kArgbufTextureBase + rel);
        }
        return UINT32_MAX;
    }
    if (s >= slots::kSamplerBase && s < slots::kSamplerBase + 16u)
        return pan_res_handle(mali::kSamplerTable, s - slots::kSamplerBase);
    if (s >= slots::kInlineSamplerBase && s < slots::kInlineSamplerBase + 16u)
        return pan_res_handle(mali::kSamplerTable, mali::kInlineSamplerBase + (s - slots::kInlineSamplerBase));
    if (s >= slots::kArgbufBase) {
        const uint32_t rel = s - slots::kArgbufBase;
        return pan_res_handle(mali::kSamplerTable, mali::kArgbufSamplerBase + rel);
    }
    return UINT32_MAX;
}

nir_def *target_build_resource_handle(const BackendTarget &t, nir_builder *b, ResClass cls, uint32_t desc_slot) {
    const uint32_t h = target_resource_handle(t, cls, desc_slot);
    return nir_imm_int(b, static_cast<int>(h == UINT32_MAX ? 0u : h));
}

nir_def *target_build_dynamic_resource_handle(const BackendTarget &t, nir_builder *b, ResClass cls, nir_def *index32) {
    (void)t;
    // The index is a descriptor-heap slot (MTLResourceID low bits, up to the heap capacity), so
    // the handle names the heap table the emitter binds, never the per-draw direct table.
    const uint32_t table = (cls == ResClass::Texture) ? mali::kArgbufTextureHeapTable : mali::kArgbufSamplerHeapTable;
    nir_def *idx = nir_iand_imm(b, index32, 0x00ffffff);
    return nir_ior_imm(b, idx, pan_res_handle(table, 0));
}

nir_def *target_build_buffer_address(const BackendTarget &t, nir_builder *b, uint32_t metal_index) {
    (void)t;
    return nm_mali_load_fau(b, 1, 64, mali::kFauBufferAddrBase + 8u * metal_index);
}

} // namespace nm::air

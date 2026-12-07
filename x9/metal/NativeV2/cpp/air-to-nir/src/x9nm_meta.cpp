// SPDX-License-Identifier: MIT
// x9nm_compile_meta: NIR-built blit / fill / copy / mipmap compute shaders (contract section 4).
#include "x9nm_compiler.h"
#include "x9nm_internal.hpp"
#include "air_to_nir_internal.hpp"

extern "C" {
#include "mali_meta.h"
}

#include <chrono>
#include <cstring>
#include <string>

static_assert(NM_META_FAU_BASE == X9NMC_META_FAU_BASE, "meta FAU base");
static_assert(NM_META_TEXTURE_TABLE == nm::air::mali::kTextureTable, "meta texture table");
static_assert(NM_META_SAMPLER_TABLE == nm::air::mali::kSamplerTable, "meta sampler table");
static_assert(NM_META_FAU_BASE >= nm::air::mali::kFauSysvalBase + 64u, "meta params overlap sysvals");

namespace {

NmAirBinding meta_binding(uint32_t kind, uint32_t metal_index, uint32_t slot, uint32_t access, uint32_t dim,
                          uint32_t type_size, const char *name) {
    NmAirBinding b{};
    b.kind = kind;
    b.metal_index = metal_index;
    b.desc_slot = slot;
    b.access = access;
    b.tex_dim = dim == 4 ? 2u : dim;
    b.tex_array = dim == 4 ? 1u : 0u;
    b.type_size = type_size;
    std::snprintf(b.name, sizeof(b.name), "%s", name);
    return b;
}

} // namespace

extern "C" X9nmcStatus x9nm_compile_meta(X9nmCompiler *c, const X9nmcMetaKey *key, X9nmCompileResult *result) {
    if (!result) return X9NMC_ERR_INVALID_ARGUMENT;
    std::memset(result, 0, sizeof(*result));
    x9nmc::stats_note_meta();
    auto finish = [&](X9nmcStatus st, const std::string &msg) {
        if (st != X9NMC_OK) x9nmc::set_error(result, st, msg);
        x9nmc::stats_note_request(st);
        return st;
    };
    if (!c || !key) return finish(X9NMC_ERR_INVALID_ARGUMENT, "NULL compiler or meta key");

    const nm::air::BackendTarget &target = nm::air::mali_v14_target();
    nm_meta_request rq{key->kind, key->pixel_format, key->dim, key->flags};
    nm_meta_layout lay{};
    char err[256] = {0};
    const bool preload = key->kind == NM_META_PRELOAD_COLOR || key->kind == NM_META_PRELOAD_ZS;
    nir_shader *nir = nm_meta_build(&rq, nm::air::target_nir_options(target, preload ? MESA_SHADER_FRAGMENT : MESA_SHADER_COMPUTE), &lay, err, sizeof(err));
    if (!nir) {
        const bool bad_arg = std::strstr(err, "unknown") != nullptr || std::strstr(err, "dim ") != nullptr;
        return finish(bad_arg ? X9NMC_ERR_INVALID_ARGUMENT : X9NMC_ERR_UNSUPPORTED_FEATURE, err);
    }

    nm::air::LoweredReflectionMeta meta;
    for (int i = 0; i < 3; ++i) meta.local_size[i] = lay.local_size[i];
    // Preload shaders read 2D textures (their dim key is ignored); compute kinds use the key's dim.
    const uint32_t dim = preload ? 2u : key->dim;
    char nm_buf[64];
    if (lay.src_texture) {
        std::snprintf(nm_buf, sizeof(nm_buf), "meta_src%s", lay.raw_view_format ? "_raw" : "");
        meta.bindings.push_back(meta_binding(NM_AIR_BIND_TEXTURE, 0, nm::air::slots::kTextureBase + 0, NM_AIR_ACCESS_READ,
                                             dim, lay.bytes_per_texel, nm_buf));
    }
    if (lay.src_sampler)
        meta.bindings.push_back(meta_binding(NM_AIR_BIND_SAMPLER, 0, nm::air::slots::kSamplerBase + 0, NM_AIR_ACCESS_READ,
                                             0, 0, "meta_linear_sampler"));
    if (lay.src_stencil) {
        meta.bindings.push_back(meta_binding(NM_AIR_BIND_TEXTURE, 1, nm::air::slots::kTextureBase + 1, NM_AIR_ACCESS_READ,
                                             dim, 1, "meta_stencil_src"));
    }
    if (lay.fragment && lay.src_texture && key->kind == NM_META_PRELOAD_COLOR)
        meta.output_compmask_by_slot[FRAG_RESULT_DATA0] = 0xf;
    if (lay.fragment && (key->flags & NM_META_PRELOAD_DEPTH))
        meta.output_compmask_by_slot[FRAG_RESULT_DEPTH] = 0x1;
    if (lay.fragment && (key->flags & NM_META_PRELOAD_STENCIL))
        meta.output_compmask_by_slot[FRAG_RESULT_STENCIL] = 0x1;
    if (lay.dst_image) {
        std::snprintf(nm_buf, sizeof(nm_buf), "meta_dst%s", lay.raw_view_format ? "_raw" : "");
        meta.bindings.push_back(meta_binding(NM_AIR_BIND_TEXTURE, 1, nm::air::slots::kTextureBase + 1, NM_AIR_ACCESS_WRITE,
                                             dim, lay.bytes_per_texel, nm_buf));
    }

    nm::air::LoweringOptions opts;
    nm::air::MaliCompileParams params;
    params.sample_count = 1;
    const auto t0 = std::chrono::steady_clock::now();
    nm::air::LoweringResult res = nm::air::compile_nir_mali(
        nir, preload ? nm::air::AirStage::Fragment : nm::air::AirStage::Compute, std::move(meta), opts, params);
    x9nmc::stats_note_backend(res.status == NM_AIR_OK,
                              static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                        std::chrono::steady_clock::now() - t0).count()));
    if (res.status != NM_AIR_OK)
        return finish(static_cast<X9nmcStatus>(res.status), "meta shader: " + res.error_detail);
    // The meta parameter window must not collide with a sysval the driver writes.
    for (const X9nmSysval &s : res.sysvals) {
        if (s.fau_offset + s.size > X9NMC_META_FAU_BASE && s.fau_offset < X9NMC_META_FAU_BASE + NM_META_PARAM_BYTES)
            return finish(X9NMC_ERR_RESOURCE_LIMIT, std::string("meta shader sysval '") + s.name +
                                                       "' overlaps the meta parameter window");
    }
    if (!nm::air::export_result(res, result)) {
        x9nm_result_free(result);
        return finish(X9NMC_ERR_OUT_OF_MEMORY, "out of memory exporting meta shader");
    }
    // Planner hint: raw copy views (MTLPixelFormat of the uint alias) in the warning slot is not used;
    // the binding name carries "_raw" and type_size = bytes per texel / block.
    result->status = X9NMC_OK;
    return finish(X9NMC_OK, {});
}

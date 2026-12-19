// SPDX-License-Identifier: MIT
// plj110nm_compile_meta: NIR-built blit / fill / copy / mipmap compute shaders (contract section 4).
#include "plj110nm_compiler.h"
#include "plj110nm_internal.hpp"
#include "air_to_nir_internal.hpp"

extern "C" {
#include "mali_meta.h"
}

#include <chrono>
#include <cstring>
#include <string>

static_assert(NM_META_FAU_BASE == PLJ110NMC_META_FAU_BASE, "meta FAU base");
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

// Shared body of the meta compiles: rq is the NIR request, dim_key the key's dimension (image kinds).
static PLJ110NmcStatus compile_meta_request(PLJ110NmCompiler *c, const nm_meta_request &rq, uint32_t dim_key,
                                        PLJ110NmCompileResult *result) {
    plj110nmc::stats_note_meta();
    auto finish = [&](PLJ110NmcStatus st, const std::string &msg) {
        if (st != PLJ110NMC_OK) plj110nmc::set_error(result, st, msg);
        plj110nmc::stats_note_request(st);
        return st;
    };

    const nm::air::BackendTarget &target = nm::air::mali_v14_target();
    nm_meta_layout lay{};
    char err[256] = {0};
    const bool preload = rq.kind == NM_META_PRELOAD_COLOR || rq.kind == NM_META_PRELOAD_ZS || rq.kind == NM_META_PRELOAD_COLOR_MRT ||
                         rq.kind == NM_META_RESOLVE_COLOR;
    const bool mrt = rq.kind == NM_META_PRELOAD_COLOR_MRT;
    nir_shader *nir = nm_meta_build(&rq, nm::air::target_nir_options(target, preload ? MESA_SHADER_FRAGMENT : MESA_SHADER_COMPUTE), &lay, err, sizeof(err));
    if (!nir) {
        const bool bad_arg = std::strstr(err, "unknown") != nullptr || std::strstr(err, "dim ") != nullptr;
        return finish(bad_arg ? PLJ110NMC_ERR_INVALID_ARGUMENT : PLJ110NMC_ERR_UNSUPPORTED_FEATURE, err);
    }

    nm::air::LoweredReflectionMeta meta;
    for (int i = 0; i < 3; ++i) meta.local_size[i] = lay.local_size[i];
    // Preload shaders read 2D textures (their dim key is ignored); compute kinds use the key's dim.
    const uint32_t dim = preload ? 2u : dim_key;
    char nm_buf[64];
    if (mrt) {
        // One TEXTURE per loaded output (ascending); output i is written with all four channels (PanVK fb preload).
        uint32_t tex = 0;
        for (uint32_t i = 0; i < NM_META_MAX_RT; ++i) {
            if (!(lay.rt_mask & (1u << i))) continue;
            std::snprintf(nm_buf, sizeof(nm_buf), "meta_src_rt%u", i);
            meta.bindings.push_back(meta_binding(NM_AIR_BIND_TEXTURE, tex, nm::air::slots::kTextureBase + tex, NM_AIR_ACCESS_READ,
                                                 dim, lay.rt_bytes[i], nm_buf));
            meta.output_compmask_by_slot[FRAG_RESULT_DATA0 + i] = 0xf;
            ++tex;
        }
    } else if (lay.src_texture) {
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
    if (lay.fragment && lay.src_texture && (rq.kind == NM_META_PRELOAD_COLOR || rq.kind == NM_META_RESOLVE_COLOR))
        meta.output_compmask_by_slot[FRAG_RESULT_DATA0] = 0xf;
    if (lay.fragment && (rq.flags & NM_META_PRELOAD_DEPTH))
        meta.output_compmask_by_slot[FRAG_RESULT_DEPTH] = 0x1;
    if (lay.fragment && (rq.flags & NM_META_PRELOAD_STENCIL))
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
    plj110nmc::stats_note_backend(res.status == NM_AIR_OK,
                              static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                        std::chrono::steady_clock::now() - t0).count()));
    if (res.status != NM_AIR_OK)
        return finish(static_cast<PLJ110NmcStatus>(res.status), "meta shader: " + res.error_detail);
    // The meta parameter window must not collide with a sysval the driver writes.
    for (const PLJ110NmSysval &s : res.sysvals) {
        if (s.fau_offset + s.size > PLJ110NMC_META_FAU_BASE && s.fau_offset < PLJ110NMC_META_FAU_BASE + NM_META_PARAM_BYTES)
            return finish(PLJ110NMC_ERR_RESOURCE_LIMIT, std::string("meta shader sysval '") + s.name +
                                                       "' overlaps the meta parameter window");
    }
    if (!nm::air::export_result(res, result)) {
        plj110nm_result_free(result);
        return finish(PLJ110NMC_ERR_OUT_OF_MEMORY, "out of memory exporting meta shader");
    }
    result->status = PLJ110NMC_OK;
    return finish(PLJ110NMC_OK, {});
}

// Blend shader of one colour target (PanVK get_blend_shader): nm_blend_build, then the Valhall backend with is_blend.
extern "C" PLJ110NmcStatus plj110nm_compile_blend(PLJ110NmCompiler *c, const PLJ110NmcBlendKey *key, PLJ110NmCompileResult *result) {
    if (!result) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    std::memset(result, 0, sizeof(*result));
    plj110nmc::stats_note_meta();
    if (!c || !key) {
        plj110nmc::set_error(result, PLJ110NMC_ERR_INVALID_ARGUMENT, "NULL compiler or blend key");
        plj110nmc::stats_note_request(PLJ110NMC_ERR_INVALID_ARGUMENT);
        return PLJ110NMC_ERR_INVALID_ARGUMENT;
    }
    auto finish = [&](PLJ110NmcStatus st, const std::string &msg) {
        if (st != PLJ110NMC_OK) plj110nmc::set_error(result, st, msg);
        plj110nmc::stats_note_request(st);
        return st;
    };
    if (key->sample_count > 1u) return finish(PLJ110NMC_ERR_UNSUPPORTED_FEATURE, "blend shader: multisampled targets are not lowered");
    if (key->flags & ~static_cast<uint32_t>(PLJ110NMC_FLAG_CAPTURE_DISASM))
        return finish(PLJ110NMC_ERR_INVALID_ARGUMENT, "blend key: unknown flags");

    const nm::air::BackendTarget &target = nm::air::mali_v14_target();
    nm_blend_request rq{};
    rq.rt = key->rt;
    rq.pixel_format = key->pixel_format;
    rq.src0_type = key->src0_type;
    rq.src1_type = key->src1_type;
    rq.blend_enable = key->blend_enable ? 1u : 0u;
    rq.rgb_op = key->rgb_op;
    rq.rgb_src = key->rgb_src;
    rq.rgb_dst = key->rgb_dst;
    rq.alpha_op = key->alpha_op;
    rq.alpha_src = key->alpha_src;
    rq.alpha_dst = key->alpha_dst;
    rq.color_mask = key->color_mask;
    rq.internal_desc = key->internal_desc;

    nm_meta_layout lay{};
    char err[256] = {0};
    nir_shader *nir = nm_blend_build(&rq, nm::air::target_nir_options(target, MESA_SHADER_FRAGMENT), &lay, err, sizeof(err));
    if (!nir) {
        const bool bad_arg = std::strstr(err, "out of range") != nullptr || std::strstr(err, "unknown") != nullptr ||
                             std::strstr(err, "mask") != nullptr;
        return finish(bad_arg ? PLJ110NMC_ERR_INVALID_ARGUMENT : PLJ110NMC_ERR_UNSUPPORTED_FEATURE, std::string("blend shader: ") + err);
    }

    nm::air::LoweredReflectionMeta meta;
    nm::air::LoweringOptions opts;
    opts.capture_disasm = (key->flags & PLJ110NMC_FLAG_CAPTURE_DISASM) != 0;
    nm::air::MaliCompileParams params;
    params.sample_count = 1;
    params.is_blend = true;
    const auto t0 = std::chrono::steady_clock::now();
    nm::air::LoweringResult res = nm::air::compile_nir_mali(nir, nm::air::AirStage::Fragment, std::move(meta), opts, params);
    plj110nmc::stats_note_backend(res.status == NM_AIR_OK,
                              static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                        std::chrono::steady_clock::now() - t0).count()));
    if (res.status != NM_AIR_OK)
        return finish(static_cast<PLJ110NmcStatus>(res.status), "blend shader: " + res.error_detail);
    if (!nm::air::export_result(res, result)) {
        plj110nm_result_free(result);
        return finish(PLJ110NMC_ERR_OUT_OF_MEMORY, "out of memory exporting blend shader");
    }
    result->status = PLJ110NMC_OK;
    return finish(PLJ110NMC_OK, {});
}

extern "C" PLJ110NmcStatus plj110nm_compile_meta(PLJ110NmCompiler *c, const PLJ110NmcMetaKey *key, PLJ110NmCompileResult *result) {
    if (!result) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    std::memset(result, 0, sizeof(*result));
    if (!c || !key) {
        plj110nmc::stats_note_meta();
        plj110nmc::set_error(result, PLJ110NMC_ERR_INVALID_ARGUMENT, "NULL compiler or meta key");
        plj110nmc::stats_note_request(PLJ110NMC_ERR_INVALID_ARGUMENT);
        return PLJ110NMC_ERR_INVALID_ARGUMENT;
    }
    if (key->kind == PLJ110NMC_META_PRELOAD_COLOR_MRT) {
        plj110nmc::stats_note_meta();
        plj110nmc::set_error(result, PLJ110NMC_ERR_INVALID_ARGUMENT, "PRELOAD_COLOR_MRT needs plj110nm_compile_meta_mrt");
        plj110nmc::stats_note_request(PLJ110NMC_ERR_INVALID_ARGUMENT);
        return PLJ110NMC_ERR_INVALID_ARGUMENT;
    }
    const nm_meta_request rq{key->kind, key->pixel_format, key->dim, key->flags, 0, {0}};
    return compile_meta_request(c, rq, key->dim, result);
}

extern "C" PLJ110NmcStatus plj110nm_compile_meta_mrt(PLJ110NmCompiler *c, const PLJ110NmcMetaKeyMrt *key, PLJ110NmCompileResult *result) {
    if (!result) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    std::memset(result, 0, sizeof(*result));
    if (!c || !key) {
        plj110nmc::stats_note_meta();
        plj110nmc::set_error(result, PLJ110NMC_ERR_INVALID_ARGUMENT, "NULL compiler or meta key");
        plj110nmc::stats_note_request(PLJ110NMC_ERR_INVALID_ARGUMENT);
        return PLJ110NMC_ERR_INVALID_ARGUMENT;
    }
    if (key->kind != PLJ110NMC_META_PRELOAD_COLOR_MRT) {
        plj110nmc::stats_note_meta();
        plj110nmc::set_error(result, PLJ110NMC_ERR_INVALID_ARGUMENT, "plj110nm_compile_meta_mrt takes PRELOAD_COLOR_MRT only");
        plj110nmc::stats_note_request(PLJ110NMC_ERR_INVALID_ARGUMENT);
        return PLJ110NMC_ERR_INVALID_ARGUMENT;
    }
    nm_meta_request rq{NM_META_PRELOAD_COLOR_MRT, 0, 2, key->flags, key->loaded_mask, {0}};
    for (uint32_t i = 0; i < NM_META_MAX_RT; ++i) rq.rt_formats[i] = key->pixel_format[i];
    return compile_meta_request(c, rq, 2, result);
}

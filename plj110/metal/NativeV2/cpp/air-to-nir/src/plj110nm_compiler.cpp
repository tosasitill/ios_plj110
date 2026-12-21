// SPDX-License-Identifier: MIT
// Public C ABI (include/plj110nm_compiler.h) for the NativeMetal V2 Mali v14 shader compiler.
#include "plj110nm_compiler.h"

#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir_internal.hpp"

#include "plj110nm_internal.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

namespace {

struct StatsCounters {
    std::atomic<uint64_t> requests{0}, compiled_ok{0}, failed{0};
    std::atomic<uint64_t> by_status[32];
    std::atomic<uint64_t> cache_hits[5];
    std::atomic<uint64_t> cache_misses{0}, cache_store_failures{0}, meta_compiles{0}, compile_ns{0};
    StatsCounters() {
        for (auto &a : by_status) a.store(0);
        for (auto &a : cache_hits) a.store(0);
    }
};
StatsCounters g_stats;

uint64_t now_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}


char *dup_cstr(const char *s) {
    const size_t n = std::strlen(s);
    char *p = static_cast<char *>(std::malloc(n + 1));
    if (p) std::memcpy(p, s, n + 1);
    return p;
}

} // namespace

namespace plj110nmc {

void stats_note_request(PLJ110NmcStatus final_status) {
    g_stats.requests.fetch_add(1, std::memory_order_relaxed);
    const int idx = -static_cast<int>(final_status);
    if (idx >= 0 && idx < 32) g_stats.by_status[idx].fetch_add(1, std::memory_order_relaxed);
    if (final_status != PLJ110NMC_OK) g_stats.failed.fetch_add(1, std::memory_order_relaxed);
}
void stats_note_backend(bool ok, uint64_t ns) {
    if (ok) g_stats.compiled_ok.fetch_add(1, std::memory_order_relaxed);
    g_stats.compile_ns.fetch_add(ns, std::memory_order_relaxed);
}
void stats_note_cache_hit(PLJ110NmcCacheSource src) {
    if (static_cast<unsigned>(src) < 5u) g_stats.cache_hits[src].fetch_add(1, std::memory_order_relaxed);
}
void stats_note_cache_miss() { g_stats.cache_misses.fetch_add(1, std::memory_order_relaxed); }
void stats_note_store_failure() { g_stats.cache_store_failures.fetch_add(1, std::memory_order_relaxed); }
void stats_note_meta() { g_stats.meta_compiles.fetch_add(1, std::memory_order_relaxed); }

char *dup_cstr(const char *s) { return ::dup_cstr(s); }

void set_error(PLJ110NmCompileResult *r, PLJ110NmcStatus st, const std::string &msg) {
    r->status = st;
    std::free(r->error_detail);
    r->error_detail = ::dup_cstr(msg.c_str());
}

} // namespace plj110nmc

extern "C" {

const char *plj110nm_compiler_revision(void) {
    return PLJ110NMC_COMPILER_REVISION;
}

PLJ110NmcStatus plj110nm_compiler_create(uint64_t gpu_id, PLJ110NmCompiler **out) {
    if (!out) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    *out = nullptr;
    if (gpu_id != PLJ110NMC_GPU_ID_MT6993) return PLJ110NMC_ERR_UNSUPPORTED_GPU;
    auto *c = new (std::nothrow) PLJ110NmCompiler();
    if (!c) return PLJ110NMC_ERR_OUT_OF_MEMORY;
    const NmAirStatus st = nm_air_compiler_create(gpu_id, &c->nm);
    if (st != NM_AIR_OK) {
        delete c;
        return static_cast<PLJ110NmcStatus>(st);
    }
    c->gpu_id = gpu_id;
    *out = c;
    return PLJ110NMC_OK;
}

void plj110nm_compiler_destroy(PLJ110NmCompiler *c) {
    if (!c) return;
    nm_air_compiler_destroy(c->nm);
    delete c;
}

} // extern "C"

PLJ110NmcStatus plj110nmc::compile_uncounted(PLJ110NmCompiler *c, const PLJ110NmCompileRequest *req, PLJ110NmCompileResult *result) {
    if (!result) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    std::memset(result, 0, sizeof(*result));
    if (!c || !req) {
        result->status = PLJ110NMC_ERR_INVALID_ARGUMENT;
        result->error_detail = dup_cstr("NULL compiler or request");
        return result->status;
    }
    if ((req->function_constant_count && !req->function_constants) ||
        (req->linked_function_count && !req->linked_functions) ||
        (req->vs_varying_layout_size && !req->vs_varying_layout)) {
        result->status = PLJ110NMC_ERR_INVALID_ARGUMENT;
        result->error_detail = dup_cstr("non-zero count with NULL array pointer in PLJ110NmCompileRequest");
        return result->status;
    }
    const uint32_t sc = req->sample_count ? req->sample_count : 1u;
    if (sc != 1u && sc != 2u && sc != 4u && sc != 8u && sc != 16u) {
        result->status = PLJ110NMC_ERR_INVALID_ARGUMENT;
        result->error_detail = dup_cstr("sample_count must be 1, 2, 4, 8 or 16");
        return result->status;
    }

    NmAirCompileRequest nreq{};
    nreq.metallib_bytes = req->metallib_bytes;
    nreq.metallib_size = req->metallib_size;
    nreq.bitcode_bytes = req->bitcode_bytes;
    nreq.bitcode_size = req->bitcode_size;
    nreq.function_name = req->function_name;
    nreq.flags = NM_AIR_FLAG_BINDLESS;
    if (!(req->flags & PLJ110NMC_FLAG_NO_FP16)) nreq.flags |= NM_AIR_FLAG_ALLOW_FP16;
    if (req->flags & PLJ110NMC_FLAG_CAPTURE_NIR) nreq.flags |= NM_AIR_FLAG_CAPTURE_NIR;
    if (req->flags & PLJ110NMC_FLAG_CAPTURE_DISASM) nreq.flags |= NM_AIR_FLAG_CAPTURE_DISASM;
    if (req->flags & PLJ110NMC_FLAG_VERIFY_MTLB_SHA) nreq.flags |= NM_AIR_FLAG_VERIFY_MTLB_SHA;
    if (req->flags & PLJ110NMC_FLAG_TIER2_ARGBUF) nreq.flags |= NM_AIR_FLAG_TIER2_ARGBUF;
    // Raster sample count is passed exactly through MaliCompileParams::sample_count.
    // (NM_AIR_FLAG_SINGLE_SAMPLE is NativeMetal's "lower MS textures to 2D" hack: never set here.)
    for (int i = 0; i < 3; ++i) nreq.local_size_override[i] = req->local_size_override[i];
    nreq.imageblock_seed_mask = req->imageblock_seed_mask;
    nreq.imageblock_writeback_mask = req->imageblock_writeback_mask;
    nreq.imageblock_extent[0] = req->imageblock_extent[0];
    nreq.imageblock_extent[1] = req->imageblock_extent[1];
    nreq.imageblock_layers = req->imageblock_layers;
    nreq.imageblock_width = req->imageblock_width;
    nreq.imageblock_height = req->imageblock_height;

    static_assert(sizeof(PLJ110NmFunctionConstant) == sizeof(NmAirFuncConstValue), "FC layout");
    nreq.func_constants = reinterpret_cast<const NmAirFuncConstValue *>(req->function_constants);
    nreq.func_constant_count = req->function_constant_count;

    std::vector<NmAirLinkedFunction> linked(req->linked_function_count);
    for (uint32_t i = 0; i < req->linked_function_count; ++i) {
        const PLJ110NmLinkedFunction &s = req->linked_functions[i];
        NmAirLinkedFunction &d = linked[i];
        d.symbol_name = s.symbol_name;
        d.metallib_bytes = s.metallib_bytes;
        d.metallib_size = s.metallib_size;
        d.bitcode_bytes = s.bitcode_bytes;
        d.bitcode_size = s.bitcode_size;
        d.entry_name = s.entry_name;
        d.func_constants = reinterpret_cast<const NmAirFuncConstValue *>(s.function_constants);
        d.func_constant_count = s.function_constant_count;
    }
    nreq.linked_functions = linked.empty() ? nullptr : linked.data();
    nreq.linked_function_count = req->linked_function_count;

    nm::air::MaliCompileParams params;
    if (req->vertex_descriptor) {
        params.has_vertex_descriptor = true;
        params.vertex_descriptor = *req->vertex_descriptor;
    }
    std::memcpy(params.color_formats, req->color_formats, sizeof(params.color_formats));
    params.depth_format = req->depth_format;
    params.stencil_format = req->stencil_format;
    params.sample_count = sc;
    params.no_idvs = (req->flags & PLJ110NMC_FLAG_NO_IDVS) != 0;
    params.blend_descriptors = (req->flags & PLJ110NMC_FLAG_BLEND_DESCRIPTORS) != 0;
    if (req->vs_varying_layout && req->vs_varying_layout_size)
        params.vs_varying_layout.assign(req->vs_varying_layout, req->vs_varying_layout + req->vs_varying_layout_size);

    const uint64_t t0 = now_ns();
    const NmAirStatus st = nm::air::compile_request(c->nm, &nreq, params, result);
    plj110nmc::stats_note_backend(st == NM_AIR_OK, now_ns() - t0);
    result->status = static_cast<PLJ110NmcStatus>(st);
    if (st != NM_AIR_OK && !result->error_detail)
        result->error_detail = dup_cstr(plj110nm_status_string(result->status));
    return result->status;
}

extern "C" {

PLJ110NmcStatus plj110nm_compile(PLJ110NmCompiler *c, const PLJ110NmCompileRequest *req, PLJ110NmCompileResult *result) {
    const PLJ110NmcStatus st = plj110nmc::compile_uncounted(c, req, result);
    plj110nmc::stats_note_request(st);
    return st;
}

void plj110nm_result_free(PLJ110NmCompileResult *r) {
    if (!r) return;
    std::free(r->error_detail);
    std::free(r->binary);
    std::free(r->varying_layout);
    std::free(r->nir_text);
    std::free(r->disasm_text);
    std::free(r->reflection.bindings);
    std::free(r->reflection.sysvals);
    std::free(r->reflection.varyings);
    std::free(r->reflection.inline_samplers);
    std::free(r->reflection.func_constants);
    std::free(r->reflection.fau_consts);
    std::memset(r, 0, sizeof(*r));
}

const char *plj110nm_status_string(PLJ110NmcStatus st) {
    switch (st) {
        case PLJ110NMC_OK: return "ok";
        case PLJ110NMC_ERR_INVALID_ARGUMENT: return "invalid argument";
        case PLJ110NMC_ERR_UNSUPPORTED_GPU: return "unsupported GPU";
        case PLJ110NMC_ERR_INVALID_METALLIB: return "invalid metallib";
        case PLJ110NMC_ERR_FUNCTION_NOT_FOUND: return "function not found";
        case PLJ110NMC_ERR_INVALID_BITCODE: return "invalid AIR bitcode";
        case PLJ110NMC_ERR_UNSUPPORTED_STAGE: return "unsupported shader stage";
        case PLJ110NMC_ERR_UNSUPPORTED_OPCODE: return "unsupported LLVM opcode";
        case PLJ110NMC_ERR_UNSUPPORTED_INTRINSIC: return "unsupported AIR intrinsic";
        case PLJ110NMC_ERR_MISSING_LINKED_FUNCTION: return "missing linked function";
        case PLJ110NMC_ERR_MISSING_REQUIRED_FC: return "missing required function constant";
        case PLJ110NMC_ERR_NIR_LOWERING_FAILED: return "NIR lowering failed";
        case PLJ110NMC_ERR_NIR_VALIDATION_FAILED: return "NIR validation failed";
        case PLJ110NMC_ERR_BACKEND_COMPILE_FAILED: return "Panfrost backend compile failed";
        case PLJ110NMC_ERR_BACKEND_UNAVAILABLE: return "backend unavailable";
        case PLJ110NMC_ERR_OUT_OF_MEMORY: return "out of memory";
        case PLJ110NMC_ERR_UNSUPPORTED_FEATURE: return "feature unsupported on Mali v14 line";
        case PLJ110NMC_ERR_VERTEX_DESCRIPTOR: return "vertex descriptor mismatch";
        case PLJ110NMC_ERR_ATTACHMENT_FORMAT: return "color attachment format mismatch";
        case PLJ110NMC_ERR_RESOURCE_LIMIT: return "resource limit exceeded";
        case PLJ110NMC_ERR_CACHE_MISS: return "cache miss";
        case PLJ110NMC_ERR_IO: return "I/O error";
        case PLJ110NMC_ERR_CACHE_CORRUPT: return "cache entry or seed pack corrupt";
    }
    return "unknown status";
}

const char *plj110nm_status_name(PLJ110NmcStatus st) {
    switch (st) {
        case PLJ110NMC_OK: return "ok";
        case PLJ110NMC_ERR_INVALID_ARGUMENT: return "invalid_argument";
        case PLJ110NMC_ERR_UNSUPPORTED_GPU: return "unsupported_gpu";
        case PLJ110NMC_ERR_INVALID_METALLIB: return "invalid_metallib";
        case PLJ110NMC_ERR_FUNCTION_NOT_FOUND: return "function_not_found";
        case PLJ110NMC_ERR_INVALID_BITCODE: return "invalid_bitcode";
        case PLJ110NMC_ERR_UNSUPPORTED_STAGE: return "unsupported_stage";
        case PLJ110NMC_ERR_UNSUPPORTED_OPCODE: return "unsupported_opcode";
        case PLJ110NMC_ERR_UNSUPPORTED_INTRINSIC: return "unsupported_intrinsic";
        case PLJ110NMC_ERR_MISSING_LINKED_FUNCTION: return "missing_linked_function";
        case PLJ110NMC_ERR_MISSING_REQUIRED_FC: return "missing_required_fc";
        case PLJ110NMC_ERR_NIR_LOWERING_FAILED: return "nir_lowering_failed";
        case PLJ110NMC_ERR_NIR_VALIDATION_FAILED: return "nir_validation_failed";
        case PLJ110NMC_ERR_BACKEND_COMPILE_FAILED: return "backend_compile_failed";
        case PLJ110NMC_ERR_BACKEND_UNAVAILABLE: return "backend_unavailable";
        case PLJ110NMC_ERR_OUT_OF_MEMORY: return "out_of_memory";
        case PLJ110NMC_ERR_UNSUPPORTED_FEATURE: return "unsupported_feature";
        case PLJ110NMC_ERR_VERTEX_DESCRIPTOR: return "vertex_descriptor";
        case PLJ110NMC_ERR_ATTACHMENT_FORMAT: return "attachment_format";
        case PLJ110NMC_ERR_RESOURCE_LIMIT: return "resource_limit";
        case PLJ110NMC_ERR_CACHE_MISS: return "cache_miss";
        case PLJ110NMC_ERR_IO: return "io";
        case PLJ110NMC_ERR_CACHE_CORRUPT: return "cache_corrupt";
    }
    return "unknown";
}

void plj110nm_compile_stats(PLJ110NmcCompileStats *out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));
    out->requests = g_stats.requests.load(std::memory_order_relaxed);
    out->compiled_ok = g_stats.compiled_ok.load(std::memory_order_relaxed);
    out->failed = g_stats.failed.load(std::memory_order_relaxed);
    for (int i = 0; i < 32; ++i) out->by_status[i] = g_stats.by_status[i].load(std::memory_order_relaxed);
    for (int i = 0; i < 5; ++i) out->cache_hits[i] = g_stats.cache_hits[i].load(std::memory_order_relaxed);
    out->cache_misses = g_stats.cache_misses.load(std::memory_order_relaxed);
    out->cache_store_failures = g_stats.cache_store_failures.load(std::memory_order_relaxed);
    out->meta_compiles = g_stats.meta_compiles.load(std::memory_order_relaxed);
    out->compile_ns = g_stats.compile_ns.load(std::memory_order_relaxed);
}

void plj110nm_compile_stats_reset(void) {
    g_stats.requests = 0;
    g_stats.compiled_ok = 0;
    g_stats.failed = 0;
    for (auto &a : g_stats.by_status) a = 0;
    for (auto &a : g_stats.cache_hits) a = 0;
    g_stats.cache_misses = 0;
    g_stats.cache_store_failures = 0;
    g_stats.meta_compiles = 0;
    g_stats.compile_ns = 0;
}

void plj110nm_free(void *p) { std::free(p); }

PLJ110NmcStatus plj110nm_metallib_list_functions(const uint8_t *bytes, size_t size, PLJ110NmcFunctionInfo **out,
                                         uint32_t *out_count) {
    if (!out || !out_count) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    *out = nullptr;
    *out_count = 0;
    if (!bytes || !size) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    NmAirFunctionDesc *descs = nullptr;
    uint32_t n = 0;
    const NmAirStatus st = nm_air_metallib_list_functions(bytes, size, 0, &descs, &n);
    if (st != NM_AIR_OK) return static_cast<PLJ110NmcStatus>(st);
    if (n) {
        size_t str_bytes = 0;
        for (uint32_t i = 0; i < n; ++i) str_bytes += std::strlen(descs[i].name ? descs[i].name : "") + 1u;
        auto *raw = static_cast<uint8_t *>(std::calloc(1u, (size_t)n * sizeof(PLJ110NmcFunctionInfo) + str_bytes));
        if (!raw) {
            nm_air_metallib_free_functions(descs);
            return PLJ110NMC_ERR_OUT_OF_MEMORY;
        }
        auto *arr = reinterpret_cast<PLJ110NmcFunctionInfo *>(raw);
        char *str_dst = reinterpret_cast<char *>(raw + (size_t)n * sizeof(PLJ110NmcFunctionInfo));
        for (uint32_t i = 0; i < n; ++i) {
            const char *nm = descs[i].name ? descs[i].name : "";
            const size_t nl = std::strlen(nm);
            std::memcpy(str_dst, nm, nl + 1u);
            arr[i].name = str_dst;
            str_dst += nl + 1u;
            arr[i].stage = descs[i].stage <= NM_AIR_STAGE_COMPUTE ? descs[i].stage : PLJ110NMC_STAGE_OTHER;
            arr[i].air_major = descs[i].air_major;
            arr[i].air_minor = descs[i].air_minor;
            arr[i].lang_major = descs[i].lang_major;
            arr[i].lang_minor = descs[i].lang_minor;
            arr[i].bitcode_size = descs[i].bitcode_size;
            std::memcpy(arr[i].sha256, descs[i].sha256, 32);
        }
        *out = arr;
    }
    *out_count = n;
    nm_air_metallib_free_functions(descs);
    return PLJ110NMC_OK;
}

PLJ110NmcStatus plj110nm_metallib_list_function_constants(const uint8_t *bytes, size_t size, const char *function_name,
                                                  PLJ110NmFuncConstInfo **out, uint32_t *out_count) {
    if (!out || !out_count) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    *out = nullptr;
    *out_count = 0;
    if (!bytes || !size) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    NmAirFuncConstInfo *fcs = nullptr;
    uint32_t n = 0;
    const NmAirStatus st = nm_air_metallib_list_function_constants(bytes, size, function_name, &fcs, &n);
    if (st != NM_AIR_OK) return static_cast<PLJ110NmcStatus>(st);
    static_assert(sizeof(PLJ110NmFuncConstInfo) == sizeof(NmAirFuncConstInfo), "FC info layout");
    if (n) {
        auto *arr = static_cast<PLJ110NmFuncConstInfo *>(std::calloc(n, sizeof(PLJ110NmFuncConstInfo)));
        if (!arr) {
            nm_air_metallib_free_function_constants(fcs);
            return PLJ110NMC_ERR_OUT_OF_MEMORY;
        }
        std::memcpy(arr, fcs, n * sizeof(PLJ110NmFuncConstInfo));
        *out = arr;
    }
    *out_count = n;
    nm_air_metallib_free_function_constants(fcs);
    return PLJ110NMC_OK;
}

char *plj110nm_disassemble(const uint8_t *binary, size_t size, int verbose) {
    if (!binary || !size) return nullptr;
    char *buf = nullptr;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (!f) return nullptr;
    pan_disassemble(f, binary, size, PLJ110NMC_GPU_ID_MT6993, verbose != 0);
    std::fclose(f);
    return buf;
}

} // extern "C"

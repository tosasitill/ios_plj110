// SPDX-License-Identifier: MIT
// Public C ABI (include/x9nm_compiler.h) for the NativeMetal V2 Mali v14 shader compiler.
#include "x9nm_compiler.h"

#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir_internal.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

struct X9nmCompiler {
    NmAirCompiler *nm = nullptr;
    uint64_t gpu_id = 0;
};

namespace {

char *dup_cstr(const char *s) {
    const size_t n = std::strlen(s);
    char *p = static_cast<char *>(std::malloc(n + 1));
    if (p) std::memcpy(p, s, n + 1);
    return p;
}

} // namespace

extern "C" {

const char *x9nm_compiler_revision(void) {
    return X9NM_COMPILER_REVISION;
}

X9nmStatus x9nm_compiler_create(uint64_t gpu_id, X9nmCompiler **out) {
    if (!out) return X9NM_ERR_INVALID_ARGUMENT;
    *out = nullptr;
    if (gpu_id != X9NM_GPU_ID_MT6993) return X9NM_ERR_UNSUPPORTED_GPU;
    auto *c = new (std::nothrow) X9nmCompiler();
    if (!c) return X9NM_ERR_OUT_OF_MEMORY;
    const NmAirStatus st = nm_air_compiler_create(gpu_id, &c->nm);
    if (st != NM_AIR_OK) {
        delete c;
        return static_cast<X9nmStatus>(st);
    }
    c->gpu_id = gpu_id;
    *out = c;
    return X9NM_OK;
}

void x9nm_compiler_destroy(X9nmCompiler *c) {
    if (!c) return;
    nm_air_compiler_destroy(c->nm);
    delete c;
}

X9nmStatus x9nm_compile(X9nmCompiler *c, const X9nmCompileRequest *req, X9nmCompileResult *result) {
    if (!result) return X9NM_ERR_INVALID_ARGUMENT;
    std::memset(result, 0, sizeof(*result));
    if (!c || !req) {
        result->status = X9NM_ERR_INVALID_ARGUMENT;
        result->error_detail = dup_cstr("NULL compiler or request");
        return result->status;
    }
    if ((req->function_constant_count && !req->function_constants) ||
        (req->linked_function_count && !req->linked_functions) ||
        (req->vs_varying_layout_size && !req->vs_varying_layout)) {
        result->status = X9NM_ERR_INVALID_ARGUMENT;
        result->error_detail = dup_cstr("non-zero count with NULL array pointer in X9nmCompileRequest");
        return result->status;
    }
    const uint32_t sc = req->sample_count ? req->sample_count : 1u;
    if (sc != 1u && sc != 2u && sc != 4u && sc != 8u && sc != 16u) {
        result->status = X9NM_ERR_INVALID_ARGUMENT;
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
    if (!(req->flags & X9NM_FLAG_NO_FP16)) nreq.flags |= NM_AIR_FLAG_ALLOW_FP16;
    if (req->flags & X9NM_FLAG_CAPTURE_NIR) nreq.flags |= NM_AIR_FLAG_CAPTURE_NIR;
    if (req->flags & X9NM_FLAG_CAPTURE_DISASM) nreq.flags |= NM_AIR_FLAG_CAPTURE_DISASM;
    if (req->flags & X9NM_FLAG_VERIFY_MTLB_SHA) nreq.flags |= NM_AIR_FLAG_VERIFY_MTLB_SHA;
    if (req->flags & X9NM_FLAG_TIER2_ARGBUF) nreq.flags |= NM_AIR_FLAG_TIER2_ARGBUF;
    // Raster sample count is passed exactly through MaliCompileParams::sample_count.
    // (NM_AIR_FLAG_SINGLE_SAMPLE is NativeMetal's "lower MS textures to 2D" hack: never set here.)
    for (int i = 0; i < 3; ++i) nreq.local_size_override[i] = req->local_size_override[i];

    static_assert(sizeof(X9nmFunctionConstant) == sizeof(NmAirFuncConstValue), "FC layout");
    nreq.func_constants = reinterpret_cast<const NmAirFuncConstValue *>(req->function_constants);
    nreq.func_constant_count = req->function_constant_count;

    std::vector<NmAirLinkedFunction> linked(req->linked_function_count);
    for (uint32_t i = 0; i < req->linked_function_count; ++i) {
        const X9nmLinkedFunction &s = req->linked_functions[i];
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
    params.no_idvs = (req->flags & X9NM_FLAG_NO_IDVS) != 0;
    if (req->vs_varying_layout && req->vs_varying_layout_size)
        params.vs_varying_layout.assign(req->vs_varying_layout, req->vs_varying_layout + req->vs_varying_layout_size);

    const NmAirStatus st = nm::air::compile_request(c->nm, &nreq, params, result);
    result->status = static_cast<X9nmStatus>(st);
    if (st != NM_AIR_OK && !result->error_detail)
        result->error_detail = dup_cstr(x9nm_status_string(result->status));
    return result->status;
}

void x9nm_result_free(X9nmCompileResult *r) {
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

const char *x9nm_status_string(X9nmStatus st) {
    switch (st) {
        case X9NM_OK: return "ok";
        case X9NM_ERR_INVALID_ARGUMENT: return "invalid argument";
        case X9NM_ERR_UNSUPPORTED_GPU: return "unsupported GPU";
        case X9NM_ERR_INVALID_METALLIB: return "invalid metallib";
        case X9NM_ERR_FUNCTION_NOT_FOUND: return "function not found";
        case X9NM_ERR_INVALID_BITCODE: return "invalid AIR bitcode";
        case X9NM_ERR_UNSUPPORTED_STAGE: return "unsupported shader stage";
        case X9NM_ERR_UNSUPPORTED_OPCODE: return "unsupported LLVM opcode";
        case X9NM_ERR_UNSUPPORTED_INTRINSIC: return "unsupported AIR intrinsic";
        case X9NM_ERR_MISSING_LINKED_FUNCTION: return "missing linked function";
        case X9NM_ERR_MISSING_REQUIRED_FC: return "missing required function constant";
        case X9NM_ERR_NIR_LOWERING_FAILED: return "NIR lowering failed";
        case X9NM_ERR_NIR_VALIDATION_FAILED: return "NIR validation failed";
        case X9NM_ERR_BACKEND_COMPILE_FAILED: return "Panfrost backend compile failed";
        case X9NM_ERR_BACKEND_UNAVAILABLE: return "backend unavailable";
        case X9NM_ERR_OUT_OF_MEMORY: return "out of memory";
        case X9NM_ERR_UNSUPPORTED_FEATURE: return "feature unsupported on Mali v14 line";
        case X9NM_ERR_VERTEX_DESCRIPTOR: return "vertex descriptor mismatch";
        case X9NM_ERR_ATTACHMENT_FORMAT: return "color attachment format mismatch";
        case X9NM_ERR_RESOURCE_LIMIT: return "resource limit exceeded";
        case X9NM_ERR_CACHE_MISS: return "cache miss";
        case X9NM_ERR_IO: return "I/O error";
    }
    return "unknown status";
}

char *x9nm_disassemble(const uint8_t *binary, size_t size, int verbose) {
    if (!binary || !size) return nullptr;
    char *buf = nullptr;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (!f) return nullptr;
    pan_disassemble(f, binary, size, X9NM_GPU_ID_MT6993, verbose != 0);
    std::fclose(f);
    return buf;
}

} // extern "C"

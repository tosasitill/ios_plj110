// SPDX-License-Identifier: MIT
// C ABI checks for include/plj110nm_compiler.h: create / compile / compile_meta for all eight meta
// kinds, result release, and the error paths (NULL arguments, wrong GPU, bad containers, bad keys).
#include "plj110nm_compiler.h"
#include "air_to_nir_internal.hpp"
#include "cleanroom_sibling_mtlb_fixture.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace nm_test_fixture;

namespace {

int g_failures = 0;

bool expect(bool cond, const char *what) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", what);
        ++g_failures;
    }
    return cond;
}

std::vector<uint8_t> trio() {
    return build_synthetic_mtlb({
        {"fragment_main", 1, kBcCallerVisRef, sizeof(kBcCallerVisRef), true},
        {"ColorConvert_f32", 4, kBcSiblingV1, sizeof(kBcSiblingV1), true},
        {"ScaleAlpha", 4, kBcTransitiveHelper, sizeof(kBcTransitiveHelper), true},
    });
}

bool test_create_destroy() {
    bool ok = true;
    ok = expect(plj110nm_compiler_revision() != nullptr && plj110nm_compiler_revision()[0] != '\0',
                "capi: revision string") && ok;
    PLJ110NmCompiler *c = nullptr;
    ok = expect(plj110nm_compiler_create(PLJ110NMC_GPU_ID_MT6993, nullptr) == PLJ110NMC_ERR_INVALID_ARGUMENT,
                "capi: create with NULL out refused") && ok;
    ok = expect(plj110nm_compiler_create(0x1234u, &c) == PLJ110NMC_ERR_UNSUPPORTED_GPU && c == nullptr,
                "capi: create for a non-Mali-v14 gpu id refused") && ok;
    ok = expect(plj110nm_compiler_create(PLJ110NMC_GPU_ID_MT6993, &c) == PLJ110NMC_OK && c != nullptr,
                "capi: create for MT6993") && ok;
    plj110nm_compiler_destroy(c);
    plj110nm_compiler_destroy(nullptr); // must be a no-op
    ok = expect(std::strcmp(plj110nm_status_name(PLJ110NMC_OK), "ok") == 0, "capi: status name of OK") && ok;
    for (int st = PLJ110NMC_STATUS_MIN; st <= 0; ++st) {
        ok = expect(plj110nm_status_string(static_cast<PLJ110NmcStatus>(st)) != nullptr &&
                    plj110nm_status_name(static_cast<PLJ110NmcStatus>(st)) != nullptr,
                    "capi: every status has a string and a name") && ok;
    }
    if (ok) std::printf("[PASS] capi create/destroy, gpu refusal, status strings\n");
    return ok;
}

bool test_compile_paths() {
    bool ok = true;
    PLJ110NmCompiler *c = nullptr;
    ok = expect(plj110nm_compiler_create(PLJ110NMC_GPU_ID_MT6993, &c) == PLJ110NMC_OK && c, "capi: compiler for compile paths") && ok;
    const std::vector<uint8_t> m = trio();

    // Success: binary, reflection and the optional captures.
    PLJ110NmCompileRequest req{};
    req.metallib_bytes = m.data();
    req.metallib_size = m.size();
    req.function_name = "fragment_main";
    req.flags = PLJ110NMC_FLAG_CAPTURE_NIR | PLJ110NMC_FLAG_CAPTURE_DISASM;
    PLJ110NmCompileResult res{};
    PLJ110NmcStatus st = plj110nm_compile(c, &req, &res);
    ok = expect(st == PLJ110NMC_OK && res.status == PLJ110NMC_OK, "capi: compile fragment_main") && ok;
    ok = expect(res.binary && res.binary_size > 0 && res.binary_size == res.reflection.binary_size,
                "capi: binary and reflection agree on size") && ok;
    ok = expect(res.reflection.stage == PLJ110NMC_STAGE_FRAGMENT, "capi: reflection stage is fragment") && ok;
    ok = expect(res.nir_text && std::strlen(res.nir_text) > 0, "capi: NIR capture") && ok;
    ok = expect(res.disasm_text && std::strlen(res.disasm_text) > 0, "capi: disassembly capture") && ok;
    plj110nm_result_free(&res);
    std::memset(&res, 0, sizeof(res));

    // Refusals: each must return a non-OK status and fill error_detail.
    struct Bad { const char *name; PLJ110NmCompileRequest r; PLJ110NmcStatus want; };
    PLJ110NmCompileRequest unknown_fn = req;
    unknown_fn.function_name = "no_such_function";
    unknown_fn.flags = 0;
    PLJ110NmCompileRequest garbage = req;
    static const uint8_t junk[64] = {0x55, 0x55, 0x55, 0x55};
    garbage.metallib_bytes = junk;
    garbage.metallib_size = sizeof(junk);
    garbage.flags = 0;
    PLJ110NmCompileRequest bad_samples = req;
    bad_samples.flags = 0;
    bad_samples.sample_count = 3;
    PLJ110NmCompileRequest fc_null = req;
    fc_null.flags = 0;
    fc_null.function_constant_count = 1;
    PLJ110NmCompileRequest layout_small = req;
    layout_small.flags = 0;
    static const uint8_t small_layout[7] = {0};
    layout_small.vs_varying_layout = small_layout;
    layout_small.vs_varying_layout_size = sizeof(small_layout);
    const Bad bad[] = {
        {"function not in the container", unknown_fn, PLJ110NMC_ERR_FUNCTION_NOT_FOUND},
        {"not a metallib", garbage, PLJ110NMC_ERR_INVALID_METALLIB},
        {"sample count 3", bad_samples, PLJ110NMC_ERR_INVALID_ARGUMENT},
        {"function constants without array", fc_null, PLJ110NMC_ERR_INVALID_ARGUMENT},
        {"varying layout blob of the wrong size", layout_small, PLJ110NMC_ERR_INVALID_ARGUMENT},
    };
    for (const Bad &b : bad) {
        PLJ110NmCompileResult r{};
        const PLJ110NmcStatus s = plj110nm_compile(c, &b.r, &r);
        ok = expect(s == b.want && r.status == b.want && r.error_detail && r.error_detail[0] != '\0',
                    b.name) && ok;
        plj110nm_result_free(&r);
    }
    // NULL arguments.
    PLJ110NmCompileResult nr{};
    ok = expect(plj110nm_compile(nullptr, &req, &nr) == PLJ110NMC_ERR_INVALID_ARGUMENT,
                "capi: compile with NULL compiler refused") && ok;
    plj110nm_result_free(&nr);
    ok = expect(plj110nm_compile(c, nullptr, &nr) == PLJ110NMC_ERR_INVALID_ARGUMENT,
                "capi: compile with NULL request refused") && ok;
    plj110nm_result_free(&nr);
    ok = expect(plj110nm_compile(c, &req, nullptr) == PLJ110NMC_ERR_INVALID_ARGUMENT,
                "capi: compile with NULL result refused") && ok;

    // Metallib listing: names, stages, and function constants of the entry.
    PLJ110NmcFunctionInfo *infos = nullptr;
    uint32_t n = 0;
    ok = expect(plj110nm_metallib_list_functions(m.data(), m.size(), &infos, &n) == PLJ110NMC_OK && n == 3,
                "capi: list three functions") && ok;
    bool saw_fragment = false;
    for (uint32_t i = 0; infos && i < n; ++i) {
        if (std::strcmp(infos[i].name, "fragment_main") == 0) saw_fragment = infos[i].stage == PLJ110NMC_STAGE_FRAGMENT;
    }
    ok = expect(saw_fragment, "capi: fragment_main listed as a fragment entry") && ok;
    plj110nm_free(infos);
    // >255-byte MTLB names (CoreImage fused HDR kernels, upstream 80ef94b) list whole.
    {
        const std::string long_name = "ci_" + std::string(360, (char)97) + "_hdr";
        const std::vector<uint8_t> lm = build_synthetic_mtlb({
            {long_name.c_str(), 1, kBcCallerVisRef, sizeof(kBcCallerVisRef), true},
        });
        PLJ110NmcFunctionInfo *li = nullptr;
        uint32_t ln = 0;
        ok = expect(plj110nm_metallib_list_functions(lm.data(), lm.size(), &li, &ln) == PLJ110NMC_OK && ln == 1 &&
                    li && std::strcmp(li[0].name, long_name.c_str()) == 0,
                    "capi: >255-byte function name listed whole") && ok;
        plj110nm_free(li);
    }
    PLJ110NmFuncConstInfo *fcs = nullptr;
    uint32_t nfc = 99;
    ok = expect(plj110nm_metallib_list_function_constants(m.data(), m.size(), "fragment_main", &fcs, &nfc) == PLJ110NMC_OK &&
                nfc == 0 && fcs == nullptr, "capi: no function constants on fragment_main") && ok;
    ok = expect(plj110nm_metallib_list_functions(nullptr, 0, &infos, &n) == PLJ110NMC_ERR_INVALID_ARGUMENT,
                "capi: list with NULL bytes refused") && ok;
    ok = expect(plj110nm_metallib_list_functions(junk, sizeof(junk), &infos, &n) != PLJ110NMC_OK,
                "capi: list of a non-metallib refused") && ok;

    ok = expect(plj110nm_disassemble(nullptr, 0, 0) == nullptr, "capi: disassemble NULL is NULL") && ok;
    plj110nm_compiler_destroy(c);
    if (ok) std::printf("[PASS] capi compile: success captures, refusals with detail, NULL arguments, listing\n");
    return ok;
}

// The eight meta kinds (contract section 4).  Buffer kinds take dim 1; image kinds take a
// 2D pixel format (RGBA8Unorm = 70) and dim 2 (or 4 for an array).
bool test_meta_kinds() {
    bool ok = true;
    PLJ110NmCompiler *c = nullptr;
    ok = expect(plj110nm_compiler_create(PLJ110NMC_GPU_ID_MT6993, &c) == PLJ110NMC_OK && c, "capi meta: compiler") && ok;
    struct Case { const char *name; PLJ110NmcMetaKey key; uint32_t stage; };
    const Case cases[] = {
        {"FILL_BUFFER", {PLJ110NMC_META_FILL_BUFFER, 0, 1, 0}, PLJ110NMC_STAGE_COMPUTE},
        {"COPY_BUFFER", {PLJ110NMC_META_COPY_BUFFER, 0, 1, 0}, PLJ110NMC_STAGE_COMPUTE},
        {"COPY_BUFFER_TO_IMAGE", {PLJ110NMC_META_COPY_BUFFER_TO_IMAGE, 70, 2, 0}, PLJ110NMC_STAGE_COMPUTE},
        {"COPY_IMAGE_TO_BUFFER", {PLJ110NMC_META_COPY_IMAGE_TO_BUFFER, 70, 2, 0}, PLJ110NMC_STAGE_COMPUTE},
        {"COPY_IMAGE", {PLJ110NMC_META_COPY_IMAGE, 70, 2, 0}, PLJ110NMC_STAGE_COMPUTE},
        {"DOWNSAMPLE_IMAGE", {PLJ110NMC_META_DOWNSAMPLE_IMAGE, 70, 2, 0}, PLJ110NMC_STAGE_COMPUTE},
        {"PRELOAD_COLOR", {PLJ110NMC_META_PRELOAD_COLOR, 70, 2, 0}, PLJ110NMC_STAGE_FRAGMENT},
        {"PRELOAD_ZS", {PLJ110NMC_META_PRELOAD_ZS, 0, 2, PLJ110NMC_META_FLAG_PRELOAD_DEPTH | PLJ110NMC_META_FLAG_PRELOAD_STENCIL},
         PLJ110NMC_STAGE_FRAGMENT},
    };
    for (const Case &k : cases) {
        PLJ110NmCompileResult r{};
        const PLJ110NmcStatus st = plj110nm_compile_meta(c, &k.key, &r);
        const bool good = st == PLJ110NMC_OK && r.status == PLJ110NMC_OK && r.binary && r.binary_size > 0 &&
                          r.reflection.stage == k.stage;
        if (!expect(good, k.name)) {
            std::fprintf(stderr, "       st=%d stage=%u err=%s\n", st, r.reflection.stage,
                         r.error_detail ? r.error_detail : "");
        }
        ok = good && ok;
        plj110nm_result_free(&r);
    }
    // Array image variants take the third grid axis.
    const PLJ110NmcMetaKey array_copy{PLJ110NMC_META_COPY_IMAGE, 70, 4, 0};
    PLJ110NmCompileResult ar{};
    ok = expect(plj110nm_compile_meta(c, &array_copy, &ar) == PLJ110NMC_OK && ar.binary_size > 0,
                "capi meta: COPY_IMAGE 2D-array variant") && ok;
    plj110nm_result_free(&ar);

    // Refusals.
    const PLJ110NmcMetaKey refused[] = {
        {0, 0, 1, 0},                                    // no such kind
        {99, 0, 1, 0},                                   // unknown kind
        {PLJ110NMC_META_PRELOAD_COLOR, 130, 2, 0},           // block-compressed colour format
        {PLJ110NMC_META_PRELOAD_ZS, 0, 2, 0},                // no aspect requested
        {PLJ110NMC_META_PRELOAD_ZS, 0, 2, 4},                // unknown flag bit
        {PLJ110NMC_META_PRELOAD_COLOR_MRT, 70, 2, 0},        // MRT kind needs plj110nm_compile_meta_mrt
        {PLJ110NMC_META_COPY_IMAGE, 70, 5, 0},               // dim 5 does not exist
    };
    for (const PLJ110NmcMetaKey &k : refused) {
        PLJ110NmCompileResult r{};
        const PLJ110NmcStatus st = plj110nm_compile_meta(c, &k, &r);
        ok = expect(st != PLJ110NMC_OK && r.status == st && r.binary == nullptr,
                    "capi meta: refused key does not compile") && ok;
        plj110nm_result_free(&r);
    }
    // Multi-output preload: loaded outputs 1 and 2 of a three-target pass.
    const PLJ110NmcMetaKeyMrt mrt_key{PLJ110NMC_META_PRELOAD_COLOR_MRT, 0x6, {0, 70, 53, 0, 0, 0, 0, 0}, 0};
    PLJ110NmCompileResult mr{};
    ok = expect(plj110nm_compile_meta_mrt(c, &mrt_key, &mr) == PLJ110NMC_OK && mr.binary_size > 0 &&
                    mr.reflection.stage == PLJ110NMC_STAGE_FRAGMENT,
                "capi meta: PRELOAD_COLOR_MRT compiles for the fragment stage") && ok;
    plj110nm_result_free(&mr);
    PLJ110NmCompileResult nr{};
    ok = expect(plj110nm_compile_meta(c, nullptr, &nr) == PLJ110NMC_ERR_INVALID_ARGUMENT, "capi meta: NULL key") && ok;
    plj110nm_result_free(&nr);
    const PLJ110NmcMetaKey good_key{PLJ110NMC_META_FILL_BUFFER, 0, 1, 0};
    ok = expect(plj110nm_compile_meta(nullptr, &good_key, &nr) == PLJ110NMC_ERR_INVALID_ARGUMENT, "capi meta: NULL compiler") && ok;
    plj110nm_result_free(&nr);
    ok = expect(plj110nm_compile_meta(c, &good_key, nullptr) == PLJ110NMC_ERR_INVALID_ARGUMENT, "capi meta: NULL result") && ok;

    // Fallback accounting sees the meta compiles.
    PLJ110NmcCompileStats before{}, after{};
    plj110nm_compile_stats(&before);
    PLJ110NmCompileResult fr{};
    plj110nm_compile_meta(c, &good_key, &fr);
    plj110nm_result_free(&fr);
    plj110nm_compile_stats(&after);
    ok = expect(after.requests == before.requests + 1 && after.meta_compiles == before.meta_compiles + 1,
                "capi stats: meta compile counted once") && ok;
    plj110nm_compiler_destroy(c);
    if (ok) std::printf("[PASS] capi meta: all 8 kinds compile for their stage, refusals, NULL arguments, stats\n");
    return ok;
}

} // namespace

// PLJ110NMC_FLAG_BLEND_DESCRIPTORS compiles the fragment shader with blend_pan outputs and reports the reflection bit
// the planner reads (cpp/air-to-nir/src/pan_pipeline.cpp, PanVK panvk_vX_shader.c:1554-1557). Off, the bit stays clear.
bool test_blend_descriptor_fragment() {
    bool ok = true;
    PLJ110NmCompiler *c = nullptr;
    ok = expect(plj110nm_compiler_create(PLJ110NMC_GPU_ID_MT6993, &c) == PLJ110NMC_OK && c, "blend fs: compiler") && ok;
    const std::vector<uint8_t> m = trio();
    for (int pass = 0; pass < 2; ++pass) {
        PLJ110NmCompileRequest req{};
        req.metallib_bytes = m.data();
        req.metallib_size = m.size();
        req.function_name = "fragment_main";
        req.flags = pass ? PLJ110NMC_FLAG_BLEND_DESCRIPTORS : 0;
        PLJ110NmCompileResult res{};
        const PLJ110NmcStatus st = plj110nm_compile(c, &req, &res);
        const bool has = (res.reflection.flags & PLJ110NMC_REFL_BLEND_DESCRIPTORS) != 0;
        ok = expect(st == PLJ110NMC_OK && res.status == PLJ110NMC_OK && has == (pass == 1),
                    pass ? "blend fs: descriptor flag reported with PLJ110NMC_FLAG_BLEND_DESCRIPTORS"
                         : "blend fs: descriptor flag clear without the request") && ok;
        plj110nm_result_free(&res);
    }
    plj110nm_compiler_destroy(c);
    if (ok) std::printf("[PASS] blend-descriptor fragment compile flag\n");
    return ok;
}

int main() {
    glsl_type_singleton_init_or_ref();
    int failures = 0;
    if (!test_create_destroy()) ++failures;
    if (!test_compile_paths()) ++failures;
    if (!test_blend_descriptor_fragment()) ++failures;
    if (!test_meta_kinds()) ++failures;
    glsl_type_singleton_decref();
    std::printf("test_plj110nm_capi: failures=%d\n", failures + g_failures);
    return (failures == 0 && g_failures == 0) ? 0 : 1;
}

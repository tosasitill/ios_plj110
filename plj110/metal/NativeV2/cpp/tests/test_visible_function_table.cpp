// SPDX-License-Identifier: MIT
// Runtime visible-function-table dispatch: a shader calling through a
// visible_function_table must compile from MTLLinkedFunctions alone (no
// compile-time-bound table), load the function id out of the table buffer, and
// match it against the linked universe. Also: no linked functions is an honest
// refusal, and the legacy compile-time-bound table path still compiles.
#include "plj110nm_compiler.h"
#include "plj110nm_function_id.h"
#include "air_to_nir/air_to_nir_cabi.h"
#include "vft_fixture.hpp"

#include <cstdio>
#include <cstring>
#include <string>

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

uint64_t fn_id(const char *name) {
    return plj110nm_function_id(name, name, kVftMetallib, sizeof kVftMetallib, nullptr, 0);
}

bool nir_has_id(const char *nir, uint64_t id) {
    if (!nir) return false;
    char buf[32];
    std::snprintf(buf, sizeof buf, "0x%llx", (unsigned long long)id);
    return std::strstr(nir, buf) != nullptr;
}

PLJ110NmLinkedFunction linked(const char *name) {
    PLJ110NmLinkedFunction lf{};
    lf.symbol_name = name;
    lf.metallib_bytes = kVftMetallib;
    lf.metallib_size = sizeof kVftMetallib;
    lf.entry_name = name;
    return lf;
}
} // namespace

int main() {
    // Id contract: deterministic, distinct per function, bit 63 set, never 0, and a
    // function-constant specialization is a different function.
    const uint64_t add_id = fn_id("blend_add"), mul_id = fn_id("blend_mul");
    expect(add_id == fn_id("blend_add") && add_id != mul_id, "vft: ids deterministic and distinct");
    expect((add_id >> 63) && (mul_id >> 63) && add_id != (1ull << 63), "vft: ids have bit 63, nonzero");
    Plj110NmFuncIdConst fc{};
    fc.index = 0; fc.type = 1; fc.size = 4; fc.data[0] = 1;
    expect(plj110nm_function_id("blend_add", "blend_add", kVftMetallib, sizeof kVftMetallib, &fc, 1) != add_id,
           "vft: specialized id differs");

    PLJ110NmCompiler *c = nullptr;
    expect(plj110nm_compiler_create(PLJ110NMC_GPU_ID_MT6993, &c) == PLJ110NMC_OK && c, "vft: compiler create");

    // Runtime dispatch in compute (direct table), compute (argument-buffer table)
    // and fragment stages, linked functions only.
    const char *entries[] = {"vft_cs", "vft_argbuf_cs", "vft_fs"};
    for (const char *entry : entries) {
        PLJ110NmLinkedFunction lf[2] = {linked("blend_add"), linked("blend_mul")};
        PLJ110NmCompileRequest req{};
        req.metallib_bytes = kVftMetallib;
        req.metallib_size = sizeof kVftMetallib;
        req.function_name = entry;
        req.flags = PLJ110NMC_FLAG_CAPTURE_NIR;
        req.linked_functions = lf;
        req.linked_function_count = 2;
        PLJ110NmCompileResult r{};
        PLJ110NmcStatus st = plj110nm_compile(c, &req, &r);
        char what[128];
        std::snprintf(what, sizeof what, "vft: %s compiles with linked functions only (%s)", entry,
                      r.error_detail ? r.error_detail : "");
        expect(st == PLJ110NMC_OK && r.binary && r.binary_size > 0, what);
        std::snprintf(what, sizeof what, "vft: %s NIR loads the table entry and matches both ids", entry);
        expect(r.nir_text && std::strstr(r.nir_text, "load_global") && nir_has_id(r.nir_text, add_id) &&
                   nir_has_id(r.nir_text, mul_id),
               what);
        plj110nm_result_free(&r);
    }

    // No linked universe: honest refusal, not a silently wrong dispatch.
    {
        PLJ110NmCompileRequest req{};
        req.metallib_bytes = kVftMetallib;
        req.metallib_size = sizeof kVftMetallib;
        req.function_name = "vft_cs";
        PLJ110NmCompileResult r{};
        PLJ110NmcStatus st = plj110nm_compile(c, &req, &r);
        expect(st != PLJ110NMC_OK && r.error_detail && std::strstr(r.error_detail, "unbound visible_function_table"),
               "vft: no linked functions refused");
        plj110nm_result_free(&r);
    }
    plj110nm_compiler_destroy(c);

    // Legacy compile-time-bound table (NmAirVisibleFunctionTable) still compiles and
    // dispatches on the slot index.
    {
        NmAirCompiler *ac = nullptr;
        expect(nm_air_compiler_create(PLJ110NMC_GPU_ID_MT6993, &ac) == NM_AIR_OK && ac, "vft: air compiler create");
        NmAirLinkedFunction entries2[2]{};
        entries2[0].symbol_name = "blend_add";
        entries2[0].metallib_bytes = kVftMetallib;
        entries2[0].metallib_size = sizeof kVftMetallib;
        entries2[0].entry_name = "blend_add";
        entries2[1].symbol_name = "blend_mul";
        entries2[1].metallib_bytes = kVftMetallib;
        entries2[1].metallib_size = sizeof kVftMetallib;
        entries2[1].entry_name = "blend_mul";
        NmAirVisibleFunctionTable vft{};
        vft.location_index = 1;
        vft.entries = entries2;
        vft.entry_count = 2;
        NmAirCompileRequest req{};
        req.metallib_bytes = kVftMetallib;
        req.metallib_size = sizeof kVftMetallib;
        req.function_name = "vft_cs";
        req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS | NM_AIR_FLAG_CAPTURE_NIR;
        req.visible_function_tables = &vft;
        req.visible_function_table_count = 1;
        PLJ110NmCompileResult r{};
        NmAirStatus st = nm_air_compile(ac, &req, &r);
        expect(st == NM_AIR_OK && r.binary && r.binary_size > 0, "vft: compile-time-bound table still compiles");
        plj110nm_result_free(&r);
        nm_air_compiler_destroy(ac);
    }

    std::printf("test_visible_function_table: failures=%d\n", g_failures);
    return g_failures ? 1 : 0;
}

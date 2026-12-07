// SPDX-License-Identifier: MIT
// Internal glue shared by x9nm_compiler.cpp, x9nm_cache.cpp and x9nm_meta.cpp.
#pragma once

#include "x9nm_compiler.h"

#include <cstdint>
#include <string>

struct NmAirCompiler;

struct X9nmCompiler {
    NmAirCompiler *nm = nullptr;
    uint64_t gpu_id = 0;
};

namespace x9nmc {

// x9nm_compile without touching the request counters (x9nm_compile_cached counts once itself).
X9nmcStatus compile_uncounted(X9nmCompiler *c, const X9nmCompileRequest *req, X9nmCompileResult *result);

void stats_note_request(X9nmcStatus final_status);
void stats_note_backend(bool ok, uint64_t ns);
void stats_note_cache_hit(X9nmcCacheSource src);
void stats_note_cache_miss();
void stats_note_store_failure();
void stats_note_meta();

char *dup_cstr(const char *s);
void set_error(X9nmCompileResult *r, X9nmcStatus st, const std::string &msg);

} // namespace x9nmc

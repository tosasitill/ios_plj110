// SPDX-License-Identifier: MIT
// Internal glue shared by plj110nm_compiler.cpp, plj110nm_cache.cpp and plj110nm_meta.cpp.
#pragma once

#include "plj110nm_compiler.h"

#include <cstdint>
#include <string>

struct NmAirCompiler;

struct PLJ110NmCompiler {
    NmAirCompiler *nm = nullptr;
    uint64_t gpu_id = 0;
};

namespace plj110nmc {

// plj110nm_compile without touching the request counters (plj110nm_compile_cached counts once itself).
PLJ110NmcStatus compile_uncounted(PLJ110NmCompiler *c, const PLJ110NmCompileRequest *req, PLJ110NmCompileResult *result);

void stats_note_request(PLJ110NmcStatus final_status);
void stats_note_backend(bool ok, uint64_t ns);
void stats_note_cache_hit(PLJ110NmcCacheSource src);
void stats_note_cache_miss();
void stats_note_store_failure();
void stats_note_meta();

char *dup_cstr(const char *s);
void set_error(PLJ110NmCompileResult *r, PLJ110NmcStatus st, const std::string &msg);

} // namespace plj110nmc

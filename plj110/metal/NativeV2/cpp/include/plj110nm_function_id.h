// SPDX-License-Identifier: MIT
// Deterministic 64-bit identity of a [[visible]] function, shared by the AIR compiler
// (air_to_nir_cabi.cpp, which stamps every linked-function target) and the ObjC runtime
// (PLJ110NMV2FunctionTables.mm, which stamps MTLFunctionHandle.gpuResourceID).
//
// A visible function table entry is this id. The shader loads the id out of the table
// buffer at dispatch time and the compiled dispatch chain compares it against the ids
// of the functions declared in MTLLinkedFunctions, so a table may be reordered or
// rewritten between dispatches exactly as Metal allows. Id 0 is the empty slot and
// never matches. Bit 63 is always set: an id is not a GPU address and must not be
// mistaken for one (the same convention the function-handle holder used before).
//
// The id covers the exported symbol name, the metallib entry name, the exact
// metallib (or bitcode) bytes the function was linked from, and its function-constant
// specialization in the order supplied. Two specializations of one function therefore
// get different ids, and so do same-named functions from different libraries. The
// hash is FNV-1a with a splitmix64 finalizer; a collision needs two distinct visible
// functions in one pipeline to share a 63-bit hash, and would dispatch to the wrong
// body, so treat any future id change as an ABI break for cached shaders.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Layout-identical to NmAirFuncConstValue / PLJ110NmFunctionConstant (asserted by users). */
typedef struct Plj110NmFuncIdConst {
    uint32_t index;
    uint32_t type;
    uint32_t size;
    uint8_t data[32];
} Plj110NmFuncIdConst;

typedef struct Plj110NmFuncIdHash {
    uint64_t h;
} Plj110NmFuncIdHash;

static inline void plj110nm_func_id_begin(Plj110NmFuncIdHash *s) {
    s->h = 1469598103934665603ull; /* FNV-1a 64 offset basis */
}

static inline void plj110nm_func_id_update(Plj110NmFuncIdHash *s, const void *data, size_t size) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = s->h;
    for (size_t i = 0; i < size; ++i) {
        h ^= p[i];
        h *= 1099511628211ull; /* FNV prime */
    }
    s->h = h;
}

static inline void plj110nm_func_id_update_str(Plj110NmFuncIdHash *s, const char *str) {
    if (!str) str = "";
    plj110nm_func_id_update(s, str, strlen(str) + 1); /* NUL separates fields */
}

static inline void plj110nm_func_id_update_u64(Plj110NmFuncIdHash *s, uint64_t v) {
    uint8_t b[8];
    for (int i = 0; i < 8; ++i) b[i] = (uint8_t)(v >> (8 * i));
    plj110nm_func_id_update(s, b, sizeof b);
}

static inline uint64_t plj110nm_func_id_finish(Plj110NmFuncIdHash *s) {
    uint64_t z = s->h + 0x9e3779b97f4a7c15ull; /* splitmix64 finalizer */
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    z = z ^ (z >> 31);
    z |= 1ull << 63;
    if (z == (1ull << 63)) z |= 1ull;
    return z;
}

/* symbol_name: exported name the caller references (MTLFunction.name, specializedName
 * when set). entry_name: metallib entry the body is looked up by. bytes: the metallib
 * (or raw bitcode) the function came from. consts may be NULL when const_count is 0. */
static inline uint64_t plj110nm_function_id(const char *symbol_name, const char *entry_name,
                                            const uint8_t *bytes, size_t byte_size,
                                            const Plj110NmFuncIdConst *consts, uint32_t const_count) {
    Plj110NmFuncIdHash s;
    plj110nm_func_id_begin(&s);
    plj110nm_func_id_update_str(&s, "plj110nm-func-id-v1");
    plj110nm_func_id_update_str(&s, symbol_name);
    plj110nm_func_id_update_str(&s, entry_name && entry_name[0] ? entry_name : symbol_name);
    plj110nm_func_id_update_u64(&s, (uint64_t)byte_size);
    if (bytes && byte_size) plj110nm_func_id_update(&s, bytes, byte_size);
    plj110nm_func_id_update_u64(&s, (uint64_t)const_count);
    for (uint32_t i = 0; consts && i < const_count; ++i) {
        plj110nm_func_id_update_u64(&s, consts[i].index);
        plj110nm_func_id_update_u64(&s, consts[i].type);
        plj110nm_func_id_update_u64(&s, consts[i].size);
        uint32_t n = consts[i].size <= sizeof consts[i].data ? consts[i].size : (uint32_t)sizeof consts[i].data;
        if (n) plj110nm_func_id_update(&s, consts[i].data, n);
    }
    return plj110nm_func_id_finish(&s);
}

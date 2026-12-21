// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2: MTLDynamicLibrary resolution core. Plain C++ (no Objective-C, no Metal
// headers) so the host can test it: tools/tests/test_dynamic_core_host.cpp. Used by
// PLJ110NMV2FunctionTables.mm (dynamic library objects, registry, file cache) and
// PLJ110NMV2Compiler.mm (pipeline link expansion).
//
// Model: our dynamic library is the producer's AIR metallib plus recorded metadata (install name,
// dependency install names). There is no separate GPU binary to load: at pipeline creation the
// exported functions of every library in the resolution pool are handed to the AIR compiler as
// linked functions, which inlines/lowers them into the consumer stage. The shader cache key
// already hashes every linked function's bitcode (plj110nm_cache_key), so a changed dynamic
// library body can never hit a stale cached shader; this core only decides which library wins
// each symbol and when a file-backed library must be reloaded.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <algorithm>
#include <string>
#include <vector>

namespace plj110nmv2_dyn {

// MTLB header file_type byte (offset 10 of the MTLB slice): 0 executable, 2 dynamic library.
// A serialized MTLDynamicLibrary is a FAT32 container whose AIR slice carries file_type 2 and
// TYPE 3 function records; a source-compiled dynamic library is a plain MTLB (file_type 0) whose
// visible functions carry TYPE 4. Both are accepted; see plj110nmv2_library_type.
static inline bool mtlb_is_dynamic(const uint8_t *data, size_t size) {
    if (!data || size < 88) return false;
    auto le32 = [](const uint8_t *p) {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    };
    auto be32 = [](const uint8_t *p) {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    };
    size_t base = 0;
    if (be32(data) == 0xcafebabeu || be32(data) == 0xcbfebabeu) {  // FAT32 / serialized dynamic library: find the AIR MTLB slice
        if (size < 8) return false;
        const uint32_t n = be32(data + 4);
        if (n == 0 || n > 64 || size < 8 + size_t(n) * 20) return false;
        bool found = false;
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t off = be32(data + 8 + size_t(i) * 20 + 8);
            const uint32_t sz = be32(data + 8 + size_t(i) * 20 + 12);
            if (sz >= 88 && off <= size && sz <= size - off && le32(data + off) == 0x424c544du) {
                base = off;
                found = true;
                break;
            }
        }
        if (!found) return false;
    } else if (le32(data) != 0x424c544du) {
        return false;
    }
    return data[base + 10] == 2;
}

// True when the metallib references visible functions it does not define (the reference name is
// embedded in the AIR bitcode) or carries a dyld dependency table. Used to decide whether a
// file-loaded consumer needs sibling dynamic libraries scanned in.
static inline bool metallib_has_visible_refs(const uint8_t *data, size_t size) {
    static const char *const kMarkers[] = {".MTL_VISIBLE_FN_REF", "air.dyld_lib_table"};
    if (!data || !size) return false;
    for (const char *m : kMarkers) {
        const size_t n = strlen(m);
        if (size < n) continue;
        for (size_t i = 0; i + n <= size; ++i)
            if (data[i] == (uint8_t)m[0] && !memcmp(data + i, m, n)) return true;
    }
    return false;
}

// Candidate filesystem paths for an install name, most specific first. loader_dir is the
// directory the consumer library was loaded from ("" if none), executable_dir the main bundle
// directory ("" if none). An absolute install name is its own only candidate.
static inline std::vector<std::string> install_name_candidates(const std::string &install,
                                                               const std::string &loader_dir,
                                                               const std::string &executable_dir) {
    std::vector<std::string> out;
    auto join = [](const std::string &dir, const std::string &rest) {
        if (dir.empty()) return rest;
        return dir.back() == '/' ? dir + rest : dir + "/" + rest;
    };
    auto push = [&](std::string p) {
        if (!p.empty() && std::find(out.begin(), out.end(), p) == out.end()) out.push_back(std::move(p));
    };
    if (install.empty()) return out;
    if (install[0] == '/') {
        push(install);
    } else if (!install.compare(0, 17, "@executable_path/")) {
        if (!executable_dir.empty()) push(join(executable_dir, install.substr(17)));
    } else if (!install.compare(0, 13, "@loader_path/")) {
        if (!loader_dir.empty()) push(join(loader_dir, install.substr(13)));
        if (!executable_dir.empty()) push(join(executable_dir, install.substr(13)));
    } else if (!install.compare(0, 7, "@rpath/")) {
        const std::string rest = install.substr(7);
        if (!loader_dir.empty()) push(join(loader_dir, rest));
        if (!executable_dir.empty()) {
            push(join(executable_dir, rest));
            push(join(executable_dir, "../Frameworks/" + rest));
        }
    } else {
        if (!loader_dir.empty()) push(join(loader_dir, install));
        if (!executable_dir.empty()) push(join(executable_dir, install));
        push(install);
    }
    return out;
}

// One exported symbol of one pool library. The pool is in precedence order (preloaded libraries
// first, then recorded dependencies, then registry/file loads): the first library exporting a
// symbol wins it, matching MTLComputePipelineDescriptor.preloadedLibraries overriding the
// install-name load. Symbols the caller already linked explicitly are never taken over.
struct Export {
    std::string symbol;
    size_t library_index;
};
static inline std::vector<Export> resolve_exports(const std::vector<std::vector<std::string>> &pool_exports,
                                                  const std::vector<std::string> &already_linked) {
    std::vector<Export> out;
    std::vector<std::string> taken = already_linked;
    for (size_t i = 0; i < pool_exports.size(); ++i) {
        for (const std::string &sym : pool_exports[i]) {
            if (sym.empty() || std::find(taken.begin(), taken.end(), sym) != taken.end()) continue;
            taken.push_back(sym);
            out.push_back(Export{sym, i});
        }
    }
    return out;
}

// File-backed dynamic library cache stamp: a reload is required when size or mtime moves, so a
// rebuilt .metallib at the same install-name path is picked up by the next pipeline creation
// (and the shader cache key then hashes the new body, so no stale shader survives either).
struct FileStamp {
    int64_t mtime_ns = 0;
    uint64_t size = 0;
    bool valid = false;
};
static inline bool stamp_fresh(const FileStamp &cached, const FileStamp &current) {
    return cached.valid && current.valid && cached.mtime_ns == current.mtime_ns && cached.size == current.size;
}

// Serialize trailer: our serialized dynamic library is the producer metallib (file_type patched
// to 2 by the caller when it is a plain MTLB) followed by this record, so a reload recovers the
// exact install name and dependency install names instead of guessing from the file path. The
// MTLB parser tolerates trailing bytes (declared size <= slice size); a foreign serialized
// library without the trailer still loads, with the file path as its install name.
static const char kTrailerMagic[12] = {'P', 'L', 'J', '1', '1', '0', 'D', 'Y', 'N', '1', '\0', '\0'};
struct Trailer {
    std::string install_name;
    std::vector<std::string> dependencies;
};
static inline std::vector<uint8_t> trailer_encode(const Trailer &t) {
    std::vector<uint8_t> out;
    auto put32 = [&](uint32_t v) {
        for (int i = 0; i < 4; ++i) out.push_back(uint8_t(v >> (8 * i)));
    };
    auto putstr = [&](const std::string &s) {
        put32(uint32_t(s.size()));
        out.insert(out.end(), s.begin(), s.end());
    };
    out.insert(out.end(), kTrailerMagic, kTrailerMagic + 12);
    putstr(t.install_name);
    put32(uint32_t(t.dependencies.size()));
    for (const std::string &d : t.dependencies) putstr(d);
    put32(uint32_t(out.size() + 4));  // total trailer size, last word, so decode scans from the end
    return out;
}
// On success returns true and sets *metallib_size to the metallib length without the trailer.
static inline bool trailer_decode(const uint8_t *data, size_t size, Trailer *out, size_t *metallib_size) {
    if (!data || size < 12 + 4 + 4 + 4) return false;
    auto le32 = [](const uint8_t *p) {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    };
    const uint32_t total = le32(data + size - 4);
    if (total < 12 + 4 + 4 + 4 || total > size) return false;
    const uint8_t *p = data + size - total;
    const uint8_t *end = data + size - 4;
    if (memcmp(p, kTrailerMagic, 12)) return false;
    p += 12;
    auto getstr = [&](std::string *s) {
        if (end - p < 4) return false;
        const uint32_t n = le32(p);
        p += 4;
        if (uint32_t(end - p) < n) return false;
        s->assign(reinterpret_cast<const char *>(p), n);
        p += n;
        return true;
    };
    Trailer t;
    if (!getstr(&t.install_name) || t.install_name.empty()) return false;
    if (end - p < 4) return false;
    const uint32_t deps = le32(p);
    p += 4;
    if (deps > 1024) return false;
    for (uint32_t i = 0; i < deps; ++i) {
        std::string d;
        if (!getstr(&d)) return false;
        t.dependencies.push_back(std::move(d));
    }
    if (p != end) return false;
    if (out) *out = std::move(t);
    if (metallib_size) *metallib_size = size - total;
    return true;
}

}  // namespace plj110nmv2_dyn

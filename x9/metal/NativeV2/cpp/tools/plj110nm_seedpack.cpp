// SPDX-License-Identifier: MIT
// plj110nm_seedpack: build an NMAIRPK1 seed pack (read-only shader cache shipped with the frontend) from
// a primelist of metallib / function entries.
//
//   plj110nm_seedpack --primelist FILE --cache-dir DIR --out PACK [--allow-partial] [flags]
//   plj110nm_seedpack --from-dir DIR --out PACK                   pack an existing format-v3 cache dir
//
// Primelist format: one entry per line, "METALLIB<TAB>FUNCTION".  Blank lines and lines starting
// with '#' are ignored.  A relative METALLIB path is taken relative to the primelist's directory.
// Each entry is compiled through the format-v3 cache in DIR (hits are reused), then every entry
// file under DIR is packed.  Entries that fail to compile are reported; by default no pack is
// written when any entry fails (exit 2), --allow-partial writes the pack from what compiled.
//
// Flags (--no-fp16 --verify-sha --tier2-argbuf --no-idvs) apply to every primelist entry and
// must match the runtime's request flags, otherwise the keys will not match at run time.
#include "plj110nm_compiler.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

[[noreturn]] void usage(const char *why) {
    if (why) std::fprintf(stderr, "plj110nm_seedpack: %s\n", why);
    std::fprintf(stderr,
                 "usage: plj110nm_seedpack --primelist FILE --cache-dir DIR --out PACK [--allow-partial]\n"
                 "                     [--no-fp16] [--verify-sha] [--tier2-argbuf] [--no-idvs]\n"
                 "       plj110nm_seedpack --from-dir DIR --out PACK\n");
    std::exit(1);
}

bool read_file(const std::string &path, std::vector<uint8_t> &out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

std::string dir_of(const std::string &path) {
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

struct Entry {
    std::string metallib;
    std::string function;
    int line = 0;
};

bool read_primelist(const std::string &file, std::vector<Entry> &out) {
    std::ifstream f(file);
    if (!f) return false;
    const std::string base = dir_of(file);
    std::string line;
    int n = 0;
    while (std::getline(f, line)) {
        ++n;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const size_t tab = line.find('\t');
        if (tab == std::string::npos || tab == 0 || tab + 1 >= line.size()) {
            std::fprintf(stderr, "plj110nm_seedpack: %s:%d: expected METALLIB<TAB>FUNCTION\n", file.c_str(), n);
            return false;
        }
        Entry e;
        e.metallib = line.substr(0, tab);
        e.function = line.substr(tab + 1);
        e.line = n;
        if (e.metallib[0] != '/') e.metallib = base + "/" + e.metallib;
        out.push_back(e);
    }
    return true;
}

} // namespace

int main(int argc, char **argv) {
    std::string primelist, cache_dir, from_dir, out_pack;
    bool allow_partial = false;
    uint32_t flags = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) usage(("missing value for " + a).c_str());
            return argv[++i];
        };
        if (a == "--primelist") primelist = next();
        else if (a == "--cache-dir") cache_dir = next();
        else if (a == "--from-dir") from_dir = next();
        else if (a == "--out") out_pack = next();
        else if (a == "--allow-partial") allow_partial = true;
        else if (a == "--no-fp16") flags |= PLJ110NMC_FLAG_NO_FP16;
        else if (a == "--verify-sha") flags |= PLJ110NMC_FLAG_VERIFY_MTLB_SHA;
        else if (a == "--tier2-argbuf") flags |= PLJ110NMC_FLAG_TIER2_ARGBUF;
        else if (a == "--no-idvs") flags |= PLJ110NMC_FLAG_NO_IDVS;
        else if (a == "-h" || a == "--help") usage(nullptr);
        else usage(("unknown argument " + a).c_str());
    }
    if (out_pack.empty()) usage("--out is required");
    if (!from_dir.empty()) {
        uint32_t entries = 0, skipped = 0;
        const PLJ110NmcStatus st = plj110nm_seed_pack_build_from_dir_ex(from_dir.c_str(), out_pack.c_str(), &entries, &skipped);
        if (st != PLJ110NMC_OK) {
            std::fprintf(stderr, "plj110nm_seedpack: pack from %s failed: %s\n", from_dir.c_str(), plj110nm_status_string(st));
            return 2;
        }
        std::printf("plj110nm_seedpack: entries=%u skipped=%u out=%s\n", entries, skipped, out_pack.c_str());
        return 0;
    }
    if (primelist.empty() || cache_dir.empty()) usage("--primelist and --cache-dir are required");

    std::vector<Entry> entries;
    if (!read_primelist(primelist, entries)) return 1;

    PLJ110NmCompiler *c = nullptr;
    if (plj110nm_compiler_create(PLJ110NMC_GPU_ID_MT6993, &c) != PLJ110NMC_OK || !c) {
        std::fprintf(stderr, "plj110nm_seedpack: compiler create failed\n");
        return 1;
    }
    PLJ110NmCacheConfig cfg{};
    cfg.user_dir = cache_dir.c_str();
    PLJ110NmCache *cache = nullptr;
    if (plj110nm_cache_open(&cfg, &cache) != PLJ110NMC_OK || !cache) {
        std::fprintf(stderr, "plj110nm_seedpack: cannot open cache %s\n", cache_dir.c_str());
        plj110nm_compiler_destroy(c);
        return 1;
    }

    unsigned compiled = 0, hit = 0, failed = 0;
    for (const Entry &e : entries) {
        std::vector<uint8_t> bytes;
        if (!read_file(e.metallib, bytes)) {
            std::fprintf(stderr, "plj110nm_seedpack: %s:%d: cannot read %s\n", primelist.c_str(), e.line, e.metallib.c_str());
            ++failed;
            continue;
        }
        PLJ110NmCompileRequest req{};
        req.metallib_bytes = bytes.data();
        req.metallib_size = bytes.size();
        req.function_name = e.function.c_str();
        req.flags = flags;
        PLJ110NmCompileResult res{};
        PLJ110NmcCacheSource src = PLJ110NMC_CACHE_NONE;
        const PLJ110NmcStatus st = plj110nm_compile_cached(c, cache, &req, &res, &src);
        if (st != PLJ110NMC_OK || res.status != PLJ110NMC_OK) {
            std::fprintf(stderr, "plj110nm_seedpack: %s:%d: %s %s: %s (%s)\n", primelist.c_str(), e.line,
                         e.metallib.c_str(), e.function.c_str(), plj110nm_status_string(st), plj110nm_status_name(st));
            ++failed;
        } else if (src == PLJ110NMC_CACHE_COMPILED) {
            ++compiled;
        } else {
            ++hit;
        }
        plj110nm_result_free(&res);
    }
    plj110nm_cache_close(cache);
    plj110nm_compiler_destroy(c);

    std::printf("plj110nm_seedpack: entries=%zu compiled=%u cache_hits=%u failed=%u\n", entries.size(), compiled, hit, failed);
    if (failed && !allow_partial) {
        std::fprintf(stderr, "plj110nm_seedpack: %u entries failed; no pack written (use --allow-partial to pack the rest)\n", failed);
        return 2;
    }
    uint32_t packed = 0, skipped = 0;
    const PLJ110NmcStatus pst = plj110nm_seed_pack_build_from_dir_ex(cache_dir.c_str(), out_pack.c_str(), &packed, &skipped);
    if (pst != PLJ110NMC_OK) {
        std::fprintf(stderr, "plj110nm_seedpack: pack write failed: %s\n", plj110nm_status_string(pst));
        return 2;
    }
    std::printf("plj110nm_seedpack: pack=%s entries=%u skipped=%u\n", out_pack.c_str(), packed, skipped);
    return failed ? 2 : 0;
}

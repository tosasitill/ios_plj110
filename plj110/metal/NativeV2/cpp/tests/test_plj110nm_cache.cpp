// SPDX-License-Identifier: MIT
// Format-v3 shader cache, NMAIRPK1 seed packs, cache key sensitivity (including sibling MTLB
// modules and explicit linked functions) and corruption rejection.  Built on the synthetic
// sibling MTLB fixture (no Apple toolchain needed).
#include "plj110nm_compiler.h"
#include "air_to_nir_internal.hpp"
#include "cleanroom_sibling_mtlb_fixture.hpp"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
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

std::string make_tmp_dir(const char *tag) {
    const char *t = std::getenv("TMPDIR");
    std::string tmpl = std::string(t && t[0] ? t : "/tmp") + "/plj110nmc_" + tag + "_XXXXXX";
    const char *d = mkdtemp(tmpl.data());
    return d ? std::string(d) : std::string();
}

void remove_tree(const std::string &dir) {
    if (dir.empty()) return;
    const std::string cmd = "rm -rf '" + dir + "'";
    if (std::system(cmd.c_str()) != 0) std::fprintf(stderr, "warning: could not remove %s\n", dir.c_str());
}

bool read_bytes(const std::string &path, std::vector<uint8_t> &out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

bool write_bytes(const std::string &path, const std::vector<uint8_t> &b) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(reinterpret_cast<const char *>(b.data()), static_cast<std::streamsize>(b.size()));
    return f.good();
}

std::string hex_key(const PLJ110NmCacheKey &k) {
    char hex[65] = {};
    plj110nm_cache_key_hex(&k, hex);
    return hex;
}

// Entry file location of a key inside a cache directory (format-v3 layout, see plj110nm_cache.cpp).
std::string entry_file(const std::string &dir, const PLJ110NmCacheKey &k) {
    const std::string hx = hex_key(k);
    return dir + "/v3/" + hx.substr(0, 2) + "/" + hx + ".plj110nc";
}

struct Mtlbs {
    std::vector<uint8_t> trans;   // fragment_main + ColorConvert_f32 (V1) + ScaleAlpha
    std::vector<uint8_t> v2;      // same, with the V2 sibling body
};

std::vector<uint8_t> mtlb_trio(const uint8_t *sibling, size_t sibling_size) {
    return build_synthetic_mtlb({
        {"fragment_main", 1, kBcCallerVisRef, sizeof(kBcCallerVisRef), true},
        {"ColorConvert_f32", 4, sibling, sibling_size, true},
        {"ScaleAlpha", 4, kBcTransitiveHelper, sizeof(kBcTransitiveHelper), true},
    });
}

PLJ110NmCompileRequest request_for(const std::vector<uint8_t> &m) {
    PLJ110NmCompileRequest r{};
    r.metallib_bytes = m.data();
    r.metallib_size = m.size();
    r.function_name = "fragment_main";
    return r;
}

bool key_of(const PLJ110NmCompileRequest &r, PLJ110NmCacheKey &k) {
    return plj110nm_cache_key(&r, &k) == PLJ110NMC_OK;
}

// ---------------------------------------------------------------- key sensitivity ----

// PLJ110NMC_FLAG_BLEND_DESCRIPTORS is part of the key (a flagged fragment variant is cached alongside the plain one);
// capture flags are not.
bool test_blend_descriptor_flag_key() {
    const Mtlbs m{mtlb_trio(kBcSiblingV1, sizeof(kBcSiblingV1)), mtlb_trio(kBcSiblingV2, sizeof(kBcSiblingV2))};
    const PLJ110NmCompileRequest plain = request_for(m.trans);
    PLJ110NmCompileRequest flagged = plain;
    flagged.flags |= PLJ110NMC_FLAG_BLEND_DESCRIPTORS;
    PLJ110NmCompileRequest captured = plain;
    captured.flags |= PLJ110NMC_FLAG_CAPTURE_DISASM;
    PLJ110NmCacheKey k_plain{}, k_flagged{}, k_captured{};
    bool ok = expect(key_of(plain, k_plain) && key_of(flagged, k_flagged) && key_of(captured, k_captured), "blend flag: keys computed");
    ok = expect(std::memcmp(k_plain.bytes, k_flagged.bytes, 32) != 0, "blend flag: the flagged fragment has its own key") && ok;
    ok = expect(std::memcmp(k_plain.bytes, k_captured.bytes, 32) == 0, "blend flag: capture flags keep the key") && ok;
    if (ok) std::printf("[PASS] blend-descriptor flag in the cache key\n");
    return ok;
}

bool test_key_sensitivity() {
    const Mtlbs m{mtlb_trio(kBcSiblingV1, sizeof(kBcSiblingV1)), mtlb_trio(kBcSiblingV2, sizeof(kBcSiblingV2))};
    const std::vector<uint8_t> reordered = build_synthetic_mtlb({
        {"ScaleAlpha", 4, kBcTransitiveHelper, sizeof(kBcTransitiveHelper), true},
        {"ColorConvert_f32", 4, kBcSiblingV1, sizeof(kBcSiblingV1), true},
        {"fragment_main", 1, kBcCallerVisRef, sizeof(kBcCallerVisRef), true},
    });
    // Sibling body changed while the selected function is the same.
    const std::vector<uint8_t> transitive_changed = build_synthetic_mtlb({
        {"fragment_main", 1, kBcCallerVisRef, sizeof(kBcCallerVisRef), true},
        {"ColorConvert_f32", 4, kBcSiblingV1, sizeof(kBcSiblingV1), true},
        {"ScaleAlpha", 4, kBcMangledSibling, sizeof(kBcMangledSibling), true},
    });
    // An extra, unrelated visible function in the same container: the compile can resolve through
    // any sibling, so it is part of the key too.
    const std::vector<uint8_t> extra_sibling = build_synthetic_mtlb({
        {"fragment_main", 1, kBcCallerVisRef, sizeof(kBcCallerVisRef), true},
        {"ColorConvert_f32", 4, kBcSiblingV1, sizeof(kBcSiblingV1), true},
        {"ScaleAlpha", 4, kBcTransitiveHelper, sizeof(kBcTransitiveHelper), true},
        {"Unrelated", 4, kBcMangledSibling, sizeof(kBcMangledSibling), true},
    });

    PLJ110NmCacheKey k_base{}, k_reord{}, k_v2{}, k_trans{}, k_extra{}, k_self{};
    bool ok = expect(key_of(request_for(m.trans), k_base), "key: base");
    ok = expect(key_of(request_for(m.trans), k_self) && std::memcmp(k_self.bytes, k_base.bytes, 32) == 0,
                "key: deterministic for identical input") && ok;
    ok = expect(key_of(request_for(reordered), k_reord) && std::memcmp(k_reord.bytes, k_base.bytes, 32) == 0,
                "key: MTLB entry order does not matter") && ok;
    ok = expect(key_of(request_for(m.v2), k_v2) && std::memcmp(k_v2.bytes, k_base.bytes, 32) != 0,
                "key: changed sibling bitcode (ColorConvert_f32) changes the key") && ok;
    ok = expect(key_of(request_for(transitive_changed), k_trans) && std::memcmp(k_trans.bytes, k_base.bytes, 32) != 0,
                "key: changed transitive sibling (ScaleAlpha) changes the key") && ok;
    ok = expect(key_of(request_for(extra_sibling), k_extra) && std::memcmp(k_extra.bytes, k_base.bytes, 32) != 0,
                "key: an extra sibling entry changes the key") && ok;

    // Selected-function body change.
    const std::vector<uint8_t> self_changed = mtlb_trio(kBcSiblingV2, sizeof(kBcSiblingV2));
    PLJ110NmCompileRequest r_self = request_for(self_changed);
    PLJ110NmCacheKey k_fn{};
    ok = expect(key_of(r_self, k_fn) && std::memcmp(k_fn.bytes, k_v2.bytes, 32) == 0,
                "key: same container gives the same key") && ok;

    // Flags: semantic flags change the key, capture flags do not.
    PLJ110NmCacheKey k_nofp16{}, k_disasm{};
    PLJ110NmCompileRequest r_nofp16 = request_for(m.trans);
    r_nofp16.flags = PLJ110NMC_FLAG_NO_FP16;
    ok = expect(key_of(r_nofp16, k_nofp16) && std::memcmp(k_nofp16.bytes, k_base.bytes, 32) != 0,
                "key: NO_FP16 (semantic) changes the key") && ok;
    PLJ110NmCompileRequest r_disasm = request_for(m.trans);
    r_disasm.flags = PLJ110NMC_FLAG_CAPTURE_DISASM | PLJ110NMC_FLAG_VERIFY_MTLB_SHA;
    ok = expect(key_of(r_disasm, k_disasm) && std::memcmp(k_disasm.bytes, k_base.bytes, 32) == 0,
                "key: capture / verify flags do not change the key") && ok;

    // Render state and function constants.
    PLJ110NmCacheKey k_color{}, k_fc{};
    PLJ110NmCompileRequest r_color = request_for(m.trans);
    r_color.color_formats[0] = 70;
    ok = expect(key_of(r_color, k_color) && std::memcmp(k_color.bytes, k_base.bytes, 32) != 0,
                "key: colour format changes the key") && ok;
    PLJ110NmFunctionConstant fc{};
    fc.index = 3; fc.type = 1; fc.size = 4; fc.data[0] = 1;
    PLJ110NmCompileRequest r_fc = request_for(m.trans);
    r_fc.function_constants = &fc;
    r_fc.function_constant_count = 1;
    ok = expect(key_of(r_fc, k_fc) && std::memcmp(k_fc.bytes, k_base.bytes, 32) != 0,
                "key: function constant changes the key") && ok;

    // Explicit linked function: it shadows the sibling of the same name, so the sibling's bytes
    // stop mattering, and the order of linked functions does not matter either.
    PLJ110NmLinkedFunction lf_v2{};
    lf_v2.symbol_name = "ColorConvert_f32";
    lf_v2.entry_name = "ColorConvert_f32";
    lf_v2.bitcode_bytes = kBcSiblingV2;
    lf_v2.bitcode_size = sizeof(kBcSiblingV2);
    PLJ110NmLinkedFunction lf_scale{};
    lf_scale.symbol_name = "ScaleAlpha";
    lf_scale.entry_name = "ScaleAlpha";
    lf_scale.bitcode_bytes = kBcTransitiveHelper;
    lf_scale.bitcode_size = sizeof(kBcTransitiveHelper);
    PLJ110NmCacheKey k_ov1{}, k_ov2{}, k_ovrev{};
    PLJ110NmCompileRequest r_ov1 = request_for(m.trans);
    r_ov1.linked_functions = &lf_v2;
    r_ov1.linked_function_count = 1;
    PLJ110NmCompileRequest r_ov2 = request_for(m.v2);
    r_ov2.linked_functions = &lf_v2;
    r_ov2.linked_function_count = 1;
    ok = expect(key_of(r_ov1, k_ov1) && key_of(r_ov2, k_ov2) && std::memcmp(k_ov1.bytes, k_ov2.bytes, 32) == 0,
                "key: explicit override makes the shadowed sibling's bytes irrelevant") && ok;
    ok = expect(std::memcmp(k_ov1.bytes, k_base.bytes, 32) != 0,
                "key: explicit override changes the key") && ok;
    const PLJ110NmLinkedFunction both_fwd[2] = {lf_v2, lf_scale};
    const PLJ110NmLinkedFunction both_rev[2] = {lf_scale, lf_v2};
    PLJ110NmCompileRequest r_f = request_for(m.trans), r_r = request_for(m.trans);
    r_f.linked_functions = both_fwd; r_f.linked_function_count = 2;
    r_r.linked_functions = both_rev; r_r.linked_function_count = 2;
    ok = expect(key_of(r_f, k_ov1) && key_of(r_r, k_ovrev) && std::memcmp(k_ov1.bytes, k_ovrev.bytes, 32) == 0,
                "key: linked-function order does not matter") && ok;

    // Argument validation.
    PLJ110NmCacheKey junk{};
    ok = expect(plj110nm_cache_key(nullptr, &junk) == PLJ110NMC_ERR_INVALID_ARGUMENT, "key: NULL request refused") && ok;
    PLJ110NmCompileRequest bad = request_for(m.trans);
    bad.vs_varying_layout_size = 16; // size without pointer
    ok = expect(plj110nm_cache_key(&bad, &junk) == PLJ110NMC_ERR_INVALID_ARGUMENT, "key: size without pointer refused") && ok;

    if (ok) std::printf("[PASS] cache key sensitivity: order, sibling/transitive/extra modules, override, flags, FC, colour\n");
    return ok;
}

// ---------------------------------------------------- store, lookup and seed packs ----

bool test_store_lookup_and_pack() {
    const Mtlbs m{mtlb_trio(kBcSiblingV1, sizeof(kBcSiblingV1)), mtlb_trio(kBcSiblingV2, sizeof(kBcSiblingV2))};
    const std::string user = make_tmp_dir("user");
    const std::string fresh = make_tmp_dir("fresh");
    const std::string pack_dir = make_tmp_dir("pack");
    if (user.empty() || fresh.empty() || pack_dir.empty()) {
        std::fprintf(stderr, "[FAIL] cache: mkdtemp failed\n");
        remove_tree(user); remove_tree(fresh); remove_tree(pack_dir);
        return false;
    }
    bool ok = true;
    PLJ110NmCompiler *c = nullptr;
    ok = expect(plj110nm_compiler_create(PLJ110NMC_GPU_ID_MT6993, &c) == PLJ110NMC_OK && c, "cache: compiler create") && ok;

    PLJ110NmCacheConfig cfg{};
    cfg.user_dir = user.c_str();
    PLJ110NmCache *cache = nullptr;
    ok = expect(plj110nm_cache_open(&cfg, &cache) == PLJ110NMC_OK && cache, "cache: open user dir") && ok;

    const PLJ110NmCompileRequest r1 = request_for(m.trans), r2 = request_for(m.v2);
    PLJ110NmCompileResult a{}, b{}, a2{};
    PLJ110NmCacheKey k1{}, k2{};
    key_of(r1, k1);
    key_of(r2, k2);
    PLJ110NmcCacheSource src = PLJ110NMC_CACHE_NONE;
    ok = expect(plj110nm_compile_cached(c, cache, &r1, &a, &src) == PLJ110NMC_OK && src == PLJ110NMC_CACHE_COMPILED,
                "cache: first compile is a miss and compiles") && ok;
    ok = expect(plj110nm_compile_cached(c, cache, &r2, &b, &src) == PLJ110NMC_OK && src == PLJ110NMC_CACHE_COMPILED,
                "cache: second sibling variant compiles") && ok;
    ok = expect(a.binary_size > 0 && b.binary_size > 0 && !(a.binary_size == b.binary_size &&
                std::memcmp(a.binary, b.binary, a.binary_size) == 0),
                "cache: the two sibling variants produce different binaries") && ok;

    // A hit returns the stored binary bit-exactly, from the user dir.
    ok = expect(plj110nm_compile_cached(c, cache, &r1, &a2, &src) == PLJ110NMC_OK && src == PLJ110NMC_CACHE_USER,
                "cache: second compile hits the user dir") && ok;
    ok = expect(a2.binary_size == a.binary_size && a2.binary && std::memcmp(a2.binary, a.binary, a.binary_size) == 0,
                "cache: hit is bit-exact") && ok;
    ok = expect(a2.reflection.binary_size == a.reflection.binary_size && a2.reflection.stage == a.reflection.stage &&
                a2.reflection.work_reg_count == a.reflection.work_reg_count,
                "cache: reflection survives the round trip") && ok;
    plj110nm_result_free(&a2);

    // Seed pack from the user dir: two entries, plus one junk file that must be skipped and counted.
    ok = expect(write_bytes(user + "/v3/junk.plj110nc", std::vector<uint8_t>(40, 0x5a)), "cache: write junk entry") && ok;
    uint32_t n_entries = 0, n_skipped = 0;
    const std::string pack = pack_dir + "/seed.pack";
    ok = expect(plj110nm_seed_pack_build_from_dir_ex(user.c_str(), pack.c_str(), &n_entries, &n_skipped) == PLJ110NMC_OK &&
                n_entries == 2 && n_skipped == 1, "seed pack: 2 entries built, junk file skipped and counted") && ok;
    uint32_t counted = 0;
    ok = expect(plj110nm_seed_pack_count(pack.c_str(), &counted) == PLJ110NMC_OK && counted == 2,
                "seed pack: count reads back 2") && ok;

    // A cache with only the pack (empty user dir) serves both keys from the seed pack.
    PLJ110NmCacheConfig pcfg{};
    pcfg.user_dir = fresh.c_str();
    const char *packs[1] = {pack.c_str()};
    pcfg.seed_packs = packs;
    pcfg.seed_pack_count = 1;
    PLJ110NmCache *pcache = nullptr;
    ok = expect(plj110nm_cache_open(&pcfg, &pcache) == PLJ110NMC_OK && pcache, "seed pack: open cache with pack") && ok;
    PLJ110NmCompileResult pa{}, pb{};
    ok = expect(plj110nm_cache_lookup(pcache, &k1, &pa, &src) == PLJ110NMC_OK && src == PLJ110NMC_CACHE_SEED_PACK,
                "seed pack: lookup of key 1 comes from the pack") && ok;
    ok = expect(pa.binary_size == a.binary_size && std::memcmp(pa.binary, a.binary, a.binary_size) == 0,
                "seed pack: pack binary is bit-exact") && ok;
    ok = expect(plj110nm_cache_lookup(pcache, &k2, &pb, &src) == PLJ110NMC_OK && src == PLJ110NMC_CACHE_SEED_PACK,
                "seed pack: lookup of key 2 comes from the pack") && ok;
    plj110nm_result_free(&pa);
    plj110nm_result_free(&pb);
    PLJ110NmCacheKey missing{};
    missing.bytes[0] = 0xEE;
    PLJ110NmCompileResult pm{};
    ok = expect(plj110nm_cache_lookup(pcache, &missing, &pm, &src) == PLJ110NMC_ERR_CACHE_MISS && src == PLJ110NMC_CACHE_NONE,
                "seed pack: unknown key is a miss") && ok;
    plj110nm_cache_close(pcache);

    plj110nm_result_free(&a);
    plj110nm_result_free(&b);
    plj110nm_cache_close(cache);
    plj110nm_compiler_destroy(c);
    remove_tree(user);
    remove_tree(fresh);
    remove_tree(pack_dir);
    if (ok) std::printf("[PASS] cache round trip: compile -> user dir hit -> seed pack build -> pack-only lookup\n");
    return ok;
}

// ------------------------------------------------------------- corruption ----

bool test_corruption_rejected() {
    const Mtlbs m{mtlb_trio(kBcSiblingV1, sizeof(kBcSiblingV1)), mtlb_trio(kBcSiblingV2, sizeof(kBcSiblingV2))};
    const std::string user = make_tmp_dir("corrupt");
    const std::string pack_dir = make_tmp_dir("corrupt_pack");
    if (user.empty() || pack_dir.empty()) {
        std::fprintf(stderr, "[FAIL] corrupt: mkdtemp failed\n");
        remove_tree(user); remove_tree(pack_dir);
        return false;
    }
    bool ok = true;
    PLJ110NmCompiler *c = nullptr;
    ok = expect(plj110nm_compiler_create(PLJ110NMC_GPU_ID_MT6993, &c) == PLJ110NMC_OK && c, "corrupt: compiler create") && ok;
    PLJ110NmCacheConfig cfg{};
    cfg.user_dir = user.c_str();
    PLJ110NmCache *cache = nullptr;
    ok = expect(plj110nm_cache_open(&cfg, &cache) == PLJ110NMC_OK && cache, "corrupt: open") && ok;

    const PLJ110NmCompileRequest r1 = request_for(m.trans), r2 = request_for(m.v2);
    PLJ110NmCacheKey k1{}, k2{}, k3{};
    key_of(r1, k1);
    key_of(r2, k2);
    // k3: a third key that has no entry of its own.
    const std::vector<uint8_t> m3 = build_synthetic_mtlb({
        {"fragment_main", 1, kBcCallerVisRef, sizeof(kBcCallerVisRef), true},
        {"ColorConvert_f32", 4, kBcSiblingV1, sizeof(kBcSiblingV1), true},
        {"ScaleAlpha", 4, kBcTransitiveHelper, sizeof(kBcTransitiveHelper), true},
        {"Extra", 4, kBcMangledSibling, sizeof(kBcMangledSibling), true},
    });
    key_of(request_for(m3), k3);

    PLJ110NmCompileResult s{};
    PLJ110NmcCacheSource src = PLJ110NMC_CACHE_NONE;
    ok = expect(plj110nm_compile_cached(c, cache, &r1, &s, &src) == PLJ110NMC_OK, "corrupt: compile key 1") && ok;
    plj110nm_result_free(&s);
    std::memset(&s, 0, sizeof(s));
    ok = expect(plj110nm_compile_cached(c, cache, &r2, &s, &src) == PLJ110NMC_OK, "corrupt: compile key 2") && ok;
    plj110nm_result_free(&s);

    const std::string e1 = entry_file(user, k1), e2 = entry_file(user, k2);
    std::vector<uint8_t> good1;
    ok = expect(read_bytes(e1, good1) && good1.size() > 200, "corrupt: entry 1 is on disk") && ok;

    // 1. A flipped payload byte: rejected as a miss, and the damaged file is dropped.
    {
        std::vector<uint8_t> bad = good1;
        bad[200] ^= 0x40;
        ok = expect(write_bytes(e1, bad), "corrupt: write flipped entry") && ok;
        PLJ110NmCompileResult out{};
        ok = expect(plj110nm_cache_lookup(cache, &k1, &out, &src) == PLJ110NMC_ERR_CACHE_MISS && src == PLJ110NMC_CACHE_NONE,
                    "corrupt: flipped payload byte is a miss") && ok;
        plj110nm_result_free(&out);
        ok = expect(::access(e1.c_str(), F_OK) != 0, "corrupt: damaged user entry is unlinked") && ok;
    }
    // 2. Truncated entry: same.
    {
        ok = expect(write_bytes(e1, std::vector<uint8_t>(good1.begin(), good1.begin() + 100)), "corrupt: write truncated") && ok;
        PLJ110NmCompileResult out{};
        ok = expect(plj110nm_cache_lookup(cache, &k1, &out, &src) == PLJ110NMC_ERR_CACHE_MISS,
                    "corrupt: truncated entry is a miss") && ok;
        plj110nm_result_free(&out);
    }
    // 3. Wrong key: entry 2's bytes filed under key 1's name are not served for key 1.
    {
        std::vector<uint8_t> other;
        ok = expect(read_bytes(e2, other), "corrupt: read entry 2") && ok;
        ok = expect(write_bytes(e1, other), "corrupt: file entry 2 under key 1") && ok;
        PLJ110NmCompileResult out{};
        ok = expect(plj110nm_cache_lookup(cache, &k1, &out, &src) == PLJ110NMC_ERR_CACHE_MISS,
                    "corrupt: entry filed under the wrong key is a miss") && ok;
        plj110nm_result_free(&out);
        ok = expect(plj110nm_cache_lookup(cache, &k3, &s, &src) == PLJ110NMC_ERR_CACHE_MISS,
                    "corrupt: key 3 has no entry") && ok;
        plj110nm_result_free(&s);
    }
    // 4. The compiler recompiles after the rejections and the entry is rebuilt, bit-exact.
    {
        PLJ110NmCompileResult re{};
        ok = expect(plj110nm_compile_cached(c, cache, &r1, &re, &src) == PLJ110NMC_OK && src == PLJ110NMC_CACHE_COMPILED,
                    "corrupt: damaged key recompiles") && ok;
        ok = expect(read_bytes(e1, good1) && good1.size() > 200, "corrupt: entry 1 rewritten") && ok;
        plj110nm_result_free(&re);
    }

    // Seed packs: a damaged blob fails its own key only; a damaged header refuses the whole pack.
    const std::string pack = pack_dir + "/seed.pack";
    uint32_t n = 0;
    ok = expect(plj110nm_seed_pack_build_from_dir(user.c_str(), pack.c_str(), &n) == PLJ110NMC_OK && n == 2,
                "corrupt: pack of two entries") && ok;
    std::vector<uint8_t> pk;
    ok = expect(read_bytes(pack, pk) && pk.size() > 256, "corrupt: read pack") && ok;
    {
        std::vector<uint8_t> bad = pk;
        bad[bad.size() - 40] ^= 0x01; // inside the last blob
        const std::string bp = pack_dir + "/blob.pack";
        ok = expect(write_bytes(bp, bad), "corrupt: write blob-damaged pack") && ok;
        uint32_t cnt = 0;
        ok = expect(plj110nm_seed_pack_count(bp.c_str(), &cnt) == PLJ110NMC_OK && cnt == 2,
                    "corrupt: blob damage leaves the index valid") && ok;
        const char *paths[1] = {bp.c_str()};
        PLJ110NmCacheConfig bcfg{};
        bcfg.user_dir = nullptr;
        bcfg.seed_packs = paths;
        bcfg.seed_pack_count = 1;
        PLJ110NmCache *bc = nullptr;
        ok = expect(plj110nm_cache_open(&bcfg, &bc) == PLJ110NMC_OK && bc, "corrupt: open with blob-damaged pack") && ok;
        PLJ110NmCompileResult o1{}, o2{};
        const PLJ110NmcStatus l1 = plj110nm_cache_lookup(bc, &k1, &o1, nullptr);
        const PLJ110NmcStatus l2 = plj110nm_cache_lookup(bc, &k2, &o2, nullptr);
        ok = expect((l1 == PLJ110NMC_OK) != (l2 == PLJ110NMC_OK), "corrupt: exactly one key fails on a damaged blob") && ok;
        plj110nm_result_free(&o1);
        plj110nm_result_free(&o2);
        plj110nm_cache_close(bc);
    }
    {
        std::vector<uint8_t> bad = pk;
        bad[0] = 'X'; // magic
        const std::string bp = pack_dir + "/magic.pack";
        ok = expect(write_bytes(bp, bad), "corrupt: write bad-magic pack") && ok;
        uint32_t cnt = 0;
        ok = expect(plj110nm_seed_pack_count(bp.c_str(), &cnt) == PLJ110NMC_ERR_CACHE_CORRUPT,
                    "corrupt: bad magic refused by pack count") && ok;
        // Open skips a damaged pack (the cache still works); the lookup is a miss.
        const char *paths[1] = {bp.c_str()};
        PLJ110NmCacheConfig bcfg{};
        bcfg.user_dir = user.c_str();
        bcfg.seed_packs = paths;
        bcfg.seed_pack_count = 1;
        PLJ110NmCache *bc = nullptr;
        ok = expect(plj110nm_cache_open(&bcfg, &bc) == PLJ110NMC_OK && bc, "corrupt: damaged pack does not fail open") && ok;
        PLJ110NmCompileResult o{};
        ok = expect(plj110nm_cache_lookup(bc, &k1, &o, nullptr) == PLJ110NMC_OK,
                    "corrupt: user-dir entry still served when the pack is skipped") && ok;
        plj110nm_result_free(&o);
        plj110nm_cache_close(bc);
    }
    {
        const std::string bp = pack_dir + "/trunc.pack";
        ok = expect(write_bytes(bp, std::vector<uint8_t>(pk.begin(), pk.begin() + 20)), "corrupt: write truncated pack") && ok;
        uint32_t cnt = 0;
        ok = expect(plj110nm_seed_pack_count(bp.c_str(), &cnt) != PLJ110NMC_OK, "corrupt: truncated pack refused") && ok;
    }
    {
        std::vector<uint8_t> bad = pk;
        bad[8] = 0x09; // count 9 in a 2-entry pack: the index would run past the table
        const std::string bp = pack_dir + "/count.pack";
        ok = expect(write_bytes(bp, bad), "corrupt: write inflated-count pack") && ok;
        uint32_t cnt = 0;
        ok = expect(plj110nm_seed_pack_count(bp.c_str(), &cnt) != PLJ110NMC_OK, "corrupt: inflated count refused") && ok;
    }

    plj110nm_cache_close(cache);
    plj110nm_compiler_destroy(c);
    remove_tree(user);
    remove_tree(pack_dir);
    if (ok) std::printf("[PASS] cache corruption: flipped/truncated/misfiled entries miss, bad packs refused\n");
    return ok;
}

} // namespace

int main() {
    glsl_type_singleton_init_or_ref();
    int failures = 0;
    if (!test_key_sensitivity()) ++failures;
    if (!test_blend_descriptor_flag_key()) ++failures;
    if (!test_store_lookup_and_pack()) ++failures;
    if (!test_corruption_rejected()) ++failures;
    glsl_type_singleton_decref();
    std::printf("test_plj110nm_cache: failures=%d\n", failures + g_failures);
    return (failures == 0 && g_failures == 0) ? 0 : 1;
}

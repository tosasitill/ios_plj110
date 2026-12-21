// SPDX-License-Identifier: MIT
// Host test for PLJ110NMV2StitchedCore.h: wrapped-bitcode extraction from plain
// and FAT32 metallibs (incl. the no-MDSZ span rule) and the type-14 stitch
// request layout. Synthetic containers only; no Metal, no iOS SDK.
//   c++ -std=c++17 -Wall -Wextra -Werror -I objc tools/tests/test_stitched_core_host.cpp
#include "PLJ110NMV2StitchedCore.h"
#include <cstdio>
#include <cstdlib>

using namespace plj110nmv2_stitch;

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::fprintf(stderr, "FAIL: %s\n", msg); ++failures; } } while (0)

static void put16(std::vector<uint8_t> &b, size_t at, uint16_t v) { b[at] = v; b[at + 1] = v >> 8; }
static void put32(std::vector<uint8_t> &b, size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i) b[at + i] = (v >> (8 * i)) & 0xff;
}
static void put64(std::vector<uint8_t> &b, size_t at, uint64_t v) {
    put32(b, at, (uint32_t)v);
    put32(b, at + 4, (uint32_t)(v >> 32));
}
static void putbe32(std::vector<uint8_t> &b, size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i) b[at + i] = (v >> (24 - 8 * i)) & 0xff;
}

// One function record: NAME, TYPE, OFFT (module offset in val+16), optional MDSZ, ENDT.
static std::vector<uint8_t> record(const char *name, uint8_t type, uint64_t mod_off,
                                   bool has_mdsz, uint64_t mod_bytes) {
    std::vector<uint8_t> r(4, 0);  // record size, filled at the end
    auto tag = [&](const char *t, const std::vector<uint8_t> &val) {
        r.insert(r.end(), t, t + 4);
        r.push_back((uint8_t)val.size());
        r.push_back((uint8_t)(val.size() >> 8));
        r.insert(r.end(), val.begin(), val.end());
    };
    std::vector<uint8_t> nm(name, name + std::strlen(name) + 1);
    tag("NAME", nm);
    tag("TYPE", {type});
    std::vector<uint8_t> offt(24, 0);
    put64(offt, 16, mod_off);
    tag("OFFT", offt);
    if (has_mdsz) {
        std::vector<uint8_t> mdsz(8, 0);
        put64(mdsz, 0, mod_bytes);
        tag("MDSZ", mdsz);
    }
    r.insert(r.end(), "ENDT", &"ENDT"[4]);
    put32(r, 0, (uint32_t)r.size());
    return r;
}

// MTLB slice: 88-byte header, function list section, bitcode section.
static std::vector<uint8_t> metallib(const std::vector<std::vector<uint8_t>> &records,
                                     const std::vector<uint8_t> &bitcode_section,
                                     uint16_t vmaj = 2, uint16_t vmin = 7) {
    size_t list_len = 0;
    for (auto &r : records) list_len += r.size();
    const size_t fn_off = 88, bc_off = fn_off + 4 + list_len;
    std::vector<uint8_t> b(bc_off + bitcode_section.size(), 0);
    std::memcpy(b.data(), "MTLB", 4);
    put16(b, 6, vmaj);
    put16(b, 8, vmin);
    put16(b, 12, 27);
    put64(b, 16, b.size());
    put64(b, 24, fn_off);            // section 0: function list
    put64(b, 32, list_len);
    put64(b, 24 + 3 * 16, bc_off);   // section 3: bitcode
    put64(b, 32 + 3 * 16, bitcode_section.size());
    put32(b, fn_off, (uint32_t)records.size());
    size_t at = fn_off + 4;
    for (auto &r : records) {
        std::memcpy(b.data() + at, r.data(), r.size());
        at += r.size();
    }
    std::memcpy(b.data() + bc_off, bitcode_section.data(), bitcode_section.size());
    return b;
}

int main() {
    const std::vector<uint8_t> bc = {'W', 'R', 'A', 'P', 'a', 'a', 'a', 'a',   // module 0 @0, 8 B
                                     'W', 'R', 'A', 'P', 'b', 'b', 'b', 'b', 'b', 'b'};  // module 1 @8, 10 B

    // Plain MTLB, MDSZ present.
    {
        auto lib = metallib({record("alpha", 2, 0, true, 8), record("beta", 2, 8, true, 10)}, bc);
        Slice s;
        const char *why = nullptr;
        CHECK(extract_wrapped_bitcode(lib.data(), lib.size(), "beta", &s, &why), "plain beta extracts");
        CHECK(s.size == 10 && std::memcmp(lib.data() + s.offset, "WRAPbbbbbb", 10) == 0, "plain beta bytes");
        CHECK(extract_wrapped_bitcode(lib.data(), lib.size(), "alpha", &s, &why) && s.size == 8, "plain alpha");
        CHECK(!extract_wrapped_bitcode(lib.data(), lib.size(), "gamma", &s, &why) && why, "missing name refused");
    }
    // No MDSZ: module runs to the next module offset / section end.
    {
        auto lib = metallib({record("alpha", 2, 0, false, 0), record("beta", 2, 8, false, 0)}, bc);
        Slice s;
        const char *why = nullptr;
        CHECK(extract_wrapped_bitcode(lib.data(), lib.size(), "alpha", &s, &why) && s.size == 8, "no-MDSZ alpha span");
        CHECK(extract_wrapped_bitcode(lib.data(), lib.size(), "beta", &s, &why) && s.size == 10, "no-MDSZ beta span");
    }
    // FAT32: an older AIR slice first, the newer one second; newest wins.
    {
        auto old_lib = metallib({record("beta", 2, 0, true, 4)}, {'O', 'L', 'D', '!'}, 2, 6);
        auto new_lib = metallib({record("beta", 2, 8, true, 10)}, bc, 2, 7);
        std::vector<uint8_t> fat(8 + 2 * 20, 0);
        putbe32(fat, 0, 0xcafebabeu);
        putbe32(fat, 4, 2);
        const size_t off0 = fat.size(), off1 = off0 + old_lib.size();
        putbe32(fat, 8 + 8, (uint32_t)off0);
        putbe32(fat, 8 + 12, (uint32_t)old_lib.size());
        putbe32(fat, 8 + 20 + 8, (uint32_t)off1);
        putbe32(fat, 8 + 20 + 12, (uint32_t)new_lib.size());
        fat.insert(fat.end(), old_lib.begin(), old_lib.end());
        fat.insert(fat.end(), new_lib.begin(), new_lib.end());
        Slice s;
        const char *why = nullptr;
        CHECK(extract_wrapped_bitcode(fat.data(), fat.size(), "beta", &s, &why), "FAT beta extracts");
        CHECK(s.size == 10 && std::memcmp(fat.data() + s.offset, "WRAPbbbbbb", 10) == 0, "FAT newest slice wins");
    }
    // Malformed inputs refuse with a reason, never read out of bounds.
    {
        Slice s;
        const char *why = nullptr;
        std::vector<uint8_t> junk(128, 0);
        CHECK(!extract_wrapped_bitcode(junk.data(), junk.size(), "beta", &s, &why) && why, "junk refused");
        auto lib = metallib({record("beta", 2, 8, true, 9999)}, bc);  // MDSZ past section end
        CHECK(!extract_wrapped_bitcode(lib.data(), lib.size(), "beta", &s, &why) && why, "oversized MDSZ refused");
        CHECK(!extract_wrapped_bitcode(nullptr, 0, "beta", &s, &why) && why, "null refused");
    }
    // Type-14 request layout, byte for byte against the legacy-proved format.
    {
        const uint8_t b0[3] = {1, 2, 3}, b1[2] = {4, 5};
        std::vector<uint8_t> req;
        const char *why = nullptr;
        CHECK(build_stitch_request("dag-text", {{b0, 3}, {b1, 2}}, &req, &why), "request builds");
        std::vector<uint8_t> want;
        auto word = [&](uint32_t v) { for (int i = 0; i < 4; ++i) want.push_back((v >> (8 * i)) & 0xff); };
        word(0x64616720u);
        want.insert(want.end(), "dag-text", &"dag-text"[9]);  // with NUL
        word(0x6e756d66u); word(2);
        word(0x62697463u); word(3); want.insert(want.end(), b0, b0 + 3);
        word(0x62697463u); word(2); want.insert(want.end(), b1, b1 + 2);
        word(0x6e756d73u); word(0);
        word(0x7074666du); word(0);
        word(0x61726964u); word(0);
        CHECK(req == want, "request bytes match legacy layout");
        CHECK(!build_stitch_request("", {{b0, 3}}, &req, &why) && why, "empty DAG refused");
        CHECK(!build_stitch_request("dag", {}, &req, &why) && why, "no functions refused");
        CHECK(!build_stitch_request("dag", {{nullptr, 3}}, &req, &why) && why, "null bitcode refused");
    }

    if (failures) {
        std::fprintf(stderr, "stitched core: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("[PASS] stitched core: plain/FAT/no-MDSZ extraction, malformed refusals, type-14 request layout\n");
    return 0;
}

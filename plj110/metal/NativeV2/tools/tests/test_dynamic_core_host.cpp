// SPDX-License-Identifier: MIT
// Host test for PLJ110NMV2DynamicCore.h: install-name path candidates, symbol precedence,
// file-stamp invalidation, serialize trailer round-trip, MTLB dynamic detection.
//   c++ -std=c++17 -Wall -Wextra -Werror -I objc tools/tests/test_dynamic_core_host.cpp
#include "PLJ110NMV2DynamicCore.h"
#include <cstdio>
#include <cstring>

using namespace plj110nmv2_dyn;

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::fprintf(stderr, "FAIL: %s\n", msg); ++failures; } } while (0)

int main() {
    // Install-name candidates.
    CHECK(install_name_candidates("/abs/lib.metallib", "/loader", "/exe") ==
              std::vector<std::string>{"/abs/lib.metallib"}, "absolute install name");
    CHECK(install_name_candidates("@loader_path/lib.metallib", "/loader", "/exe") ==
              std::vector<std::string>({"/loader/lib.metallib", "/exe/lib.metallib"}), "@loader_path");
    CHECK(install_name_candidates("@executable_path/lib.metallib", "/loader", "/exe") ==
              std::vector<std::string>{"/exe/lib.metallib"}, "@executable_path");
    CHECK(install_name_candidates("@rpath/lib.metallib", "/loader", "/exe") ==
              std::vector<std::string>({"/loader/lib.metallib", "/exe/lib.metallib", "/exe/../Frameworks/lib.metallib"}),
          "@rpath");
    CHECK(install_name_candidates("lib.metallib", "", "") == std::vector<std::string>{"lib.metallib"}, "bare name");
    CHECK(install_name_candidates("", "/loader", "/exe").empty(), "empty install name");
    CHECK(install_name_candidates("@loader_path/lib.metallib", "", "").empty(), "@loader_path without loader");

    // Symbol precedence: preloaded (pool[0]) beats recorded dependency (pool[1]); explicit
    // MTLLinkedFunctions symbols are never taken over; duplicates inside one library collapse.
    {
        auto out = resolve_exports({{"add_one", "add_two", "add_one"}, {"add_one", "helper"}, {"helper", "extra"}},
                                   {"extra"});
        CHECK(out.size() == 3, "resolve count");
        CHECK(out[0].symbol == "add_one" && out[0].library_index == 0, "preloaded wins add_one");
        CHECK(out[1].symbol == "add_two" && out[1].library_index == 0, "add_two from preloaded");
        CHECK(out[2].symbol == "helper" && out[2].library_index == 1, "helper from dependency, extra already linked");
    }
    CHECK(resolve_exports({}, {}).empty(), "empty pool");
    CHECK(resolve_exports({{"", "x"}}, {}).size() == 1, "empty symbol skipped");

    // File stamp invalidation (dynamic cache reload).
    FileStamp a{100, 42, true}, b{100, 42, true}, c{101, 42, true}, d{100, 43, true}, e{};
    CHECK(stamp_fresh(a, b), "same stamp fresh");
    CHECK(!stamp_fresh(a, c), "mtime move reloads");
    CHECK(!stamp_fresh(a, d), "size move reloads");
    CHECK(!stamp_fresh(e, b) && !stamp_fresh(a, e), "invalid stamp reloads");

    // Trailer round-trip, including dependency install names and a metallib prefix.
    {
        Trailer t{"/tmp/libadd.metallib", {"@loader_path/libbase.metallib", "/abs/libx.metallib"}};
        std::vector<uint8_t> file = {'M', 'T', 'L', 'B', 1, 2, 3};
        auto enc = trailer_encode(t);
        file.insert(file.end(), enc.begin(), enc.end());
        Trailer back;
        size_t msize = 0;
        CHECK(trailer_decode(file.data(), file.size(), &back, &msize), "trailer decodes");
        CHECK(msize == 7, "trailer metallib size");
        CHECK(back.install_name == t.install_name && back.dependencies == t.dependencies, "trailer fields");
        file.back() ^= 0xff;  // corrupt total size
        CHECK(!trailer_decode(file.data(), file.size(), &back, &msize), "corrupt trailer rejected");
        const uint8_t plain[] = "MTLB plain metallib bytes, no trailer here....";
        CHECK(!trailer_decode(plain, sizeof plain - 1, &back, &msize), "plain metallib has no trailer");
    }

    // MTLB dynamic detection: plain MTLB file_type, FAT32 slice file_type, junk.
    {
        std::vector<uint8_t> m(88, 0);
        std::memcpy(m.data(), "MTLB", 4);
        CHECK(!mtlb_is_dynamic(m.data(), m.size()), "executable MTLB");
        m[10] = 2;
        CHECK(mtlb_is_dynamic(m.data(), m.size()), "dynamic MTLB");
        std::vector<uint8_t> fat(8 + 20 + 88, 0);
        fat[0] = 0xca; fat[1] = 0xfe; fat[2] = 0xba; fat[3] = 0xbe; fat[7] = 1;
        auto be32 = [&](size_t at, uint32_t v) {
            fat[at] = uint8_t(v >> 24); fat[at + 1] = uint8_t(v >> 16); fat[at + 2] = uint8_t(v >> 8); fat[at + 3] = uint8_t(v);
        };
        be32(8 + 8, 28); be32(8 + 12, 88);
        std::memcpy(fat.data() + 28, "MTLB", 4);
        CHECK(!mtlb_is_dynamic(fat.data(), fat.size()), "FAT executable slice");
        fat[28 + 10] = 2;
        CHECK(mtlb_is_dynamic(fat.data(), fat.size()), "FAT dynamic slice");
        fat[0] = 0xcb;  // serialized MTLDynamicLibrary container magic
        CHECK(mtlb_is_dynamic(fat.data(), fat.size()), "serialized dynamic library container");
        CHECK(!mtlb_is_dynamic(nullptr, 0) && !mtlb_is_dynamic(m.data(), 10), "junk rejected");
    }

    // Visible-reference marker scan.
    {
        const char *cons = "....k add_one.MTL_VISIBLE_FN_REF ....";
        CHECK(metallib_has_visible_refs(reinterpret_cast<const uint8_t *>(cons), strlen(cons)), "visible ref marker");
        const char *plain = "kernel only, no refs";
        CHECK(!metallib_has_visible_refs(reinterpret_cast<const uint8_t *>(plain), strlen(plain)), "no marker");
    }

    if (failures) { std::fprintf(stderr, "%d failures\n", failures); return 1; }
    std::printf("PASS: dynamic library core (install names, precedence, stamp, trailer, MTLB type)\n");
    return 0;
}

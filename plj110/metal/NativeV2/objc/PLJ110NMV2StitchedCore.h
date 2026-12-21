// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2: stitched-library core (pure C++17, host-tested by
// tools/tests/test_stitched_core_host.cpp).
//
// A stitched library is made the way a source library is: the stock
// MTLCompiler.framework stitches the function graphs into a real metallib
// (codegen request type 14, as the legacy line's NativeMetalLibraryMethods.inc
// does for Core Image kernels), and that metallib then goes through the ordinary
// library / pipeline / AIR->NIR->Mali path. Nothing about the result is faked:
// reflection, function constants and pipeline compilation all see the stitched
// entry points as normal metallib functions. Stitching is compile-time inlining,
// so no GPU feature is claimed and no compute emulation is involved.
//
// This header is the byte-level half: extracting one function's wrapped bitcode
// from its library's metallib, and building the type-14 request. The ObjC half
// (descriptor validation, DAG text via _MTLDevice's newDagStringWithGraphs:) is
// in PLJ110NMV2Library.mm; the codegen call is plj110nmv2_stitch_metallib in
// PLJ110NMV2Compiler.mm.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace plj110nmv2_stitch {

struct Slice {
    size_t offset = 0;
    size_t size = 0;
};

inline uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
inline uint64_t le64(const uint8_t *p) { return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32); }
inline bool inside(size_t off, size_t len, size_t total) { return off <= total && len <= total - off; }

// One function's wrapped bitcode (the MDSZ span in the bitcode section, which is
// what the stitcher consumes) out of a metallib, plain MTLB or FAT32 container.
// Slice selection and the no-MDSZ span rule mirror parse_mtlb in
// cpp/air-to-nir/src/mtlb_parser.cpp, so the bytes extracted here are the bytes
// the pipeline compiler would read for the same function. False + *why (a static
// string) when the container is malformed or the function has no bitcode here
// (e.g. a TYPE 5 external declaration).
inline bool extract_wrapped_bitcode(const uint8_t *data, size_t size, const char *name,
                                    Slice *out, const char **why) {
    auto fail = [&](const char *w) { if (why) *why = w; return false; };
    if (!data || !name || !name[0] || !out) return fail("invalid argument");
    if (size < 88 || size > (512u << 20)) return fail("metallib size out of bounds");

    size_t slice_off = 0, slice_size = size;
    if (be32(data) == 0xcafebabeu) {  // Mach-O FAT32 (QuartzCore ships one)
        const uint32_t nfat = be32(data + 4);
        if (nfat == 0 || nfat > 64 || !inside(8, (size_t)nfat * 20u, size))
            return fail("invalid FAT32 metallib header");
        bool found = false;
        uint32_t best_ver = 0;
        for (uint32_t i = 0; i < nfat; ++i) {
            const uint8_t *arch = data + 8 + (size_t)i * 20u;
            const uint32_t off = be32(arch + 8), sz = be32(arch + 12);
            if (sz < 88 || !inside(off, sz, size)) continue;
            if (le32(data + off) != 0x424c544du) continue;  // "MTLB"
            // (vmaj, vmin, omaj, omin) packed: newest AIR slice wins, as parse_mtlb.
            const uint32_t ver = ((uint32_t)le16(data + off + 6) << 24) |
                                 ((uint32_t)le16(data + off + 8) << 16) |
                                 ((uint32_t)le16(data + off + 12) << 8) | le16(data + off + 14);
            if (!found || ver > best_ver) {
                found = true;
                best_ver = ver;
                slice_off = off;
                slice_size = sz;
            }
        }
        if (!found) return fail("FAT32 metallib has no AIR MTLB slice");
    }
    if (slice_size < 88 || le32(data + slice_off) != 0x424c544du) return fail("missing MTLB magic");
    const uint8_t *s = data + slice_off;
    const uint64_t declared = le64(s + 16);
    if (declared < 88 || declared > slice_size) return fail("MTLB declared size out of bounds");

    uint64_t sec_off[4], sec_len[4];
    for (int i = 0; i < 4; ++i) {
        sec_off[i] = le64(s + 24 + i * 16);
        sec_len[i] = le64(s + 32 + i * 16);
        if (sec_off[i] > slice_size || sec_len[i] > slice_size - sec_off[i])
            return fail("MTLB section bounds overflow");
    }
    const size_t fn_off = (size_t)sec_off[0], fn_len = (size_t)sec_len[0];
    const size_t bc_off = (size_t)sec_off[3], bc_len = (size_t)sec_len[3];
    if (!inside(fn_off, 4, slice_size) || !inside(fn_off + 4, fn_len, slice_size))
        return fail("MTLB function list out of bounds");
    const uint32_t fn_count = le32(s + fn_off);
    if (fn_count > 65536) return fail("MTLB function count exceeds safety limit");
    const size_t list_end = fn_off + 4 + fn_len;

    // Every module offset, for the no-MDSZ span rule (older containers: a module
    // runs to the next distinct module offset, the last to the section end).
    std::vector<uint64_t> module_offsets;
    struct Hit { bool found = false, has_offt = false, has_mdsz = false; uint64_t off = 0, bytes = 0; };
    Hit hit;
    size_t cur = fn_off + 4;
    for (uint32_t i = 0; i < fn_count; ++i) {
        if (!inside(cur, 4, list_end)) return fail("truncated MTLB function record");
        const uint32_t rec_size = le32(s + cur);
        if (rec_size < 8 || !inside(cur, rec_size, list_end)) return fail("invalid MTLB function record size");
        const size_t rec_end = cur + rec_size;
        std::string entry;
        bool has_offt = false, has_mdsz = false, terminated = false;
        uint64_t mod_off = 0, mod_bytes = 0;
        size_t p = cur + 4;
        while (p < rec_end) {
            if (!inside(p, 4, rec_end)) return fail("truncated MTLB tag");
            const uint32_t tag = le32(s + p);
            p += 4;
            if (tag == 0x54444e45u) { terminated = true; break; }  // "ENDT"
            if (!inside(p, 2, rec_end)) return fail("truncated MTLB tag length");
            const uint16_t tlen = le16(s + p);
            p += 2;
            if (!inside(p, tlen, rec_end)) return fail("MTLB tag payload out of bounds");
            const uint8_t *val = s + p;
            p += tlen;
            if (tag == 0x454d414eu) {  // "NAME"
                size_t slen = tlen;
                while (slen > 0 && val[slen - 1] == 0) --slen;
                entry.assign((const char *)val, slen);
            } else if (tag == 0x5446464fu) {  // "OFFT"
                if (tlen != 24) return fail("invalid OFFT tag length");
                mod_off = le64(val + 16);
                has_offt = true;
            } else if (tag == 0x5a53444du) {  // "MDSZ"
                if (tlen != 8) return fail("invalid MDSZ tag length");
                mod_bytes = le64(val);
                has_mdsz = true;
            }
        }
        if (!terminated) return fail("MTLB function record missing ENDT");
        if (has_offt) module_offsets.push_back(mod_off);
        if (entry == name && !hit.found) {
            hit.found = true;
            hit.has_offt = has_offt;
            hit.has_mdsz = has_mdsz;
            hit.off = mod_off;
            hit.bytes = mod_bytes;
        }
        cur = rec_end;
    }
    if (!hit.found) return fail("function not in its library's metallib");
    if (!hit.has_offt) return fail("function has no bitcode in its library (external declaration?)");
    uint64_t bytes = hit.bytes;
    if (!hit.has_mdsz || bytes == 0) {
        uint64_t stop = bc_len;
        for (uint64_t o : module_offsets)
            if (o > hit.off && o < stop) stop = o;
        if (stop <= hit.off) return fail("MTLB function module offset out of bounds");
        bytes = stop - hit.off;
    }
    if (hit.off > bc_len || bytes > bc_len - hit.off || bytes == 0)
        return fail("MTLB function bitcode offset/size out of bounds");
    out->offset = slice_off + bc_off + (size_t)hit.off;
    out->size = (size_t)bytes;
    if (why) *why = nullptr;
    return true;
}

// Type-14 stitch request, as Metal's own MTLLibraryBuilder writes it and the
// legacy line proved on device: 'dag ' + DAG text NUL-terminated, 'numf' + u32
// count, per function 'bitc' + u32 size + wrapped bitcode, then the three
// trailing slots newer compilers consume whether they match or not.
// Tag words are the fourcc read big-endian and written little-endian (the exact
// constants the legacy line proved on device), so they look reversed in the bytes
// ('nums'/'ptfm'/'arid', all zero: no scripts, no platform, no archive id).
inline bool build_stitch_request(const char *dag,
                                 const std::vector<std::pair<const uint8_t *, size_t>> &bitcodes,
                                 std::vector<uint8_t> *out, const char **why) {
    auto fail = [&](const char *w) { if (why) *why = w; return false; };
    if (!dag || !dag[0] || !out) return fail("empty stitching DAG");
    if (bitcodes.empty() || bitcodes.size() > 65536) return fail("stitched function count out of bounds");
    const size_t dag_len = std::strlen(dag);
    if (dag_len > (16u << 20)) return fail("stitching DAG exceeds budget");
    size_t total = 4 + dag_len + 1 + 8 + 24;
    for (auto &b : bitcodes) {
        if (!b.first || b.second == 0 || b.second > (256u << 20)) return fail("stitched bitcode size out of bounds");
        total += 8 + b.second;
        if (total > (256u << 20)) return fail("stitching request exceeds 256 MiB budget");
    }
    out->clear();
    out->reserve(total);
    auto word = [&](uint32_t v) {
        const uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
        out->insert(out->end(), b, b + 4);
    };
    word(0x64616720u);  // 'dag '
    out->insert(out->end(), dag, dag + dag_len + 1);
    word(0x6e756d66u);  // 'numf'
    word((uint32_t)bitcodes.size());
    for (auto &b : bitcodes) {
        word(0x62697463u);  // 'bitc'
        word((uint32_t)b.second);
        out->insert(out->end(), b.first, b.first + b.second);
    }
    word(0x6e756d73u); word(0);  // 'nums'
    word(0x7074666du); word(0);  // 'ptfm'
    word(0x61726964u); word(0);  // 'arid'
    if (why) *why = nullptr;
    return true;
}

}  // namespace plj110nmv2_stitch

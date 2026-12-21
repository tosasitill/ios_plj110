// SPDX-License-Identifier: MIT
// Format-v3 on-disk shader cache + NMAIRPK1 seed packs for the NativeMetal V2 Mali compiler.
//
// Lookup order: per-user dir (writable), read-only system dir, seed packs.  Writes go to the
// per-user dir only: unique temp file in the target directory + fsync + rename + directory fsync,
// so a reader never sees a torn entry.  Every entry carries its key, the compiler revision and a
// SHA-256 of its payload; anything that fails validation is a miss (and is unlinked when it sits
// in the per-user dir).
//
// Entry file  <dir>/v3/<hex[0:2]>/<hex>.plj110nc :
//   0   char[8] "PLJ110NMCv3\0"
//   8   u32 format_version (3)        12  u32 PLJ110NMC_ABI_VERSION
//   16  u64 gpu_id                    24  u32 payload_bytes          28 u32 reserved (0)
//   32  u8[32] cache key              64  u8[32] SHA-256(payload)
//   96  u8[32] reserved (0)
//   128 payload: lstr revision, reflection scalars, tables, binary, varying layout blob
// Seed pack (NativeMetal NMAIRPK1 layout, entry blobs are the v3 entry files above):
//   0   char[8] "NMAIRPK1"   8 u32 count   12 u32 reserved (0)
//   16  count x { u8 key[32]; u64 offset; u64 size }   sorted by key (memcmp), unique
//   ... blobs (16-byte aligned)
#include "plj110nm_compiler.h"
#include "plj110nm_internal.hpp"
#include "plj110nm_cache_dirs.hpp"
#include "air_to_nir_internal.hpp"
#include "air_to_nir/mtlb_parser.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace {

constexpr char kEntryMagic[8] = {'X', '9', 'N', 'M', 'C', 'v', '3', 0};
constexpr uint32_t kFormatVersion = 3u;
constexpr size_t kHeaderBytes = 128u;
constexpr size_t kMaxEntryBytes = 64u * 1024u * 1024u;
constexpr size_t kPackHeaderBytes = 16u;
constexpr size_t kPackEntryBytes = 48u;
constexpr uint32_t kPackMaxEntries = 1u << 20;
constexpr uint64_t kPackMaxFileBytes = 512ull * 1024u * 1024u;
constexpr const char *kEntrySuffix = ".plj110nc";
// Bump when the key derivation changes (independent of the compiler revision).
constexpr uint32_t kKeySchema = 4u;

std::atomic<uint64_t> g_tmp_seq{1};

// ------------------------------------------------------------------ byte writer/reader ----
struct W {
    std::vector<uint8_t> b;
    void u8(uint8_t v) { b.push_back(v); }
    void u32(uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i))); }
    void i32(int32_t v) { uint32_t u; std::memcpy(&u, &v, 4); u32(u); }
    void u64(uint64_t v) { u32(static_cast<uint32_t>(v)); u32(static_cast<uint32_t>(v >> 32)); }
    void f32(float v) { uint32_t u; std::memcpy(&u, &v, 4); u32(u); }
    void bytes(const void *p, size_t n) { if (n) { auto *s = static_cast<const uint8_t *>(p); b.insert(b.end(), s, s + n); } }
    void lstr(const std::string &s) { u32(static_cast<uint32_t>(s.size())); bytes(s.data(), s.size()); }
    void cstr(const char *s) { lstr(s ? std::string(s) : std::string()); }
    void fixed(const char *s, size_t cap) {
        std::vector<uint8_t> tmp(cap, 0);
        const size_t n = strnlen(s, cap ? cap - 1 : 0);
        std::memcpy(tmp.data(), s, n);
        bytes(tmp.data(), cap);
    }
};

struct R {
    const uint8_t *p;
    size_t n, pos = 0;
    bool ok = true;
    bool need(size_t k) { if (!ok || n - pos < k || pos > n) { ok = false; return false; } return true; }
    uint32_t u32() { if (!need(4)) return 0; uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= uint32_t(p[pos + i]) << (8 * i); pos += 4; return v; }
    int32_t i32() { uint32_t u = u32(); int32_t v; std::memcpy(&v, &u, 4); return v; }
    uint64_t u64() { uint64_t lo = u32(); uint64_t hi = u32(); return lo | (hi << 32); }
    float f32() { uint32_t u = u32(); float f; std::memcpy(&f, &u, 4); return f; }
    void bytes(void *dst, size_t k) { if (!need(k)) return; std::memcpy(dst, p + pos, k); pos += k; }
    std::string lstr() { uint32_t k = u32(); if (k > (1u << 24) || !need(k)) { ok = false; return {}; } std::string s(reinterpret_cast<const char *>(p + pos), k); pos += k; return s; }
    void fixed(char *dst, size_t cap) { bytes(dst, cap); if (cap) dst[cap - 1] = 0; }
};

uint32_t rd_le32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t rd_le64(const uint8_t *p) { return uint64_t(rd_le32(p)) | uint64_t(rd_le32(p + 4)) << 32; }

void sha256(const void *p, size_t n, uint8_t out[32]) {
    nm::air::sha256_bytes(static_cast<const uint8_t *>(p), n, out);
}

std::string hex_of(const uint8_t *k, size_t n) {
    static const char *d = "0123456789abcdef";
    std::string s(n * 2, '0');
    for (size_t i = 0; i < n; ++i) { s[2 * i] = d[k[i] >> 4]; s[2 * i + 1] = d[k[i] & 15]; }
    return s;
}

// ------------------------------------------------------------------------ filesystem ----
bool mkdir_p(const std::string &path) {
    return plj110nmc::ensure_cache_dir(path,
        [](const char *p, struct stat *st) { return ::stat(p, st); },
        [](const char *p, mode_t mode) { return ::mkdir(p, mode); });
}

bool write_all(int fd, const uint8_t *p, size_t n) {
    while (n) {
        const ssize_t w = ::write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return false; }
        p += w; n -= static_cast<size_t>(w);
    }
    return true;
}

bool fsync_dir(const std::string &dir) {
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = ::fsync(fd) == 0 || errno == EINVAL;
    ::close(fd);
    return ok;
}

// temp file in the same directory + fsync + rename + directory fsync
bool atomic_write(const std::string &path, const std::vector<uint8_t> &data) {
    const size_t slash = path.rfind('/');
    const std::string dir = slash == std::string::npos ? std::string(".") : path.substr(0, slash);
    const std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    char tmpname[512];
    std::snprintf(tmpname, sizeof(tmpname), "%s/.%s.tmp.%ld.%llu", dir.c_str(), base.c_str(),
                  static_cast<long>(::getpid()), static_cast<unsigned long long>(g_tmp_seq.fetch_add(1)));
    const int fd = ::open(tmpname, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = write_all(fd, data.data(), data.size()) && ::fsync(fd) == 0;
    ok = (::close(fd) == 0) && ok;
    if (!ok || ::rename(tmpname, path.c_str()) != 0) {
        ::unlink(tmpname);
        return false;
    }
    fsync_dir(dir);
    return true;
}

bool read_file(const std::string &path, std::vector<uint8_t> &out, size_t max_bytes) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<uint64_t>(st.st_size) > max_bytes) {
        ::close(fd);
        return false;
    }
    out.resize(static_cast<size_t>(st.st_size));
    size_t got = 0;
    while (got < out.size()) {
        const ssize_t r = ::read(fd, out.data() + got, out.size() - got);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) break;
        got += static_cast<size_t>(r);
    }
    ::close(fd);
    if (got != out.size()) return false;
    return true;
}

bool pread_all(int fd, uint8_t *dst, size_t n, uint64_t off) {
    while (n) {
        const ssize_t r = ::pread(fd, dst, n, static_cast<off_t>(off));
        if (r < 0) { if (errno == EINTR) continue; return false; }
        if (r == 0) return false;
        dst += r; n -= static_cast<size_t>(r); off += static_cast<uint64_t>(r);
    }
    return true;
}

std::string entry_path(const std::string &dir, const PLJ110NmCacheKey &k) {
    const std::string hx = hex_of(k.bytes, 32);
    return dir + "/v3/" + hx.substr(0, 2) + "/" + hx + kEntrySuffix;
}

// ----------------------------------------------------------------- (de)serialization ----
template <typename T>
bool dup_array(const std::vector<T> &v, T **out) {
    *out = nullptr;
    if (v.empty()) return true;
    *out = static_cast<T *>(std::calloc(v.size(), sizeof(T)));
    if (!*out) return false;
    std::memcpy(*out, v.data(), v.size() * sizeof(T));
    return true;
}

void put_reflection(W &w, const PLJ110NmReflection &r) {
    w.u64(r.gpu_id); w.u32(r.arch); w.u32(r.stage); w.u32(r.flags); w.u32(r.binary_size);
    w.bytes(r.binary_sha256, 32);
    w.u32(r.work_reg_count); w.u32(r.tls_size); w.u32(r.wls_size);
    for (int i = 0; i < 3; ++i) w.u32(r.local_size[i]);
    w.u32(r.subgroup_size); w.u64(r.preload);
    w.u32(r.secondary_offset); w.u32(r.secondary_work_reg_count); w.u64(r.secondary_preload);
    w.u32(r.no_psiz_offset); w.u32(r.vertex_attribs_used); w.u32(r.vertex_buffers_used); w.u32(r.varying_generic_size);
    w.u32(r.fb_fetch_mask); w.u32(r.outputs_read); w.u32(r.depth_format); w.u32(r.stencil_format); w.u32(r.sample_count);
    for (const PLJ110NmColorOutput &c : r.color) { w.u32(c.written); w.u32(c.alu_type); w.u32(c.ncomps); w.u32(c.format); }
    w.u32(r.fau_words); w.u32(r.buffer_addr_mask); w.u32(r.buffer_len_mask); w.u32(r.fau_const_offset);
    w.u32(r.fau_const_count);
    for (uint32_t i = 0; i < r.fau_const_count; ++i) w.u32(r.fau_consts[i]);
    w.u32(r.texture_table); w.u32(r.sampler_table); w.u32(r.texture_count); w.u32(r.sampler_count);
    w.u32(r.binding_count);
    for (uint32_t i = 0; i < r.binding_count; ++i) {
        const PLJ110NmBinding &b = r.bindings[i];
        w.u32(b.kind); w.u32(b.metal_index); w.u32(b.parent_buffer); w.u32(b.access); w.u32(b.address_space);
        w.u32(b.tex_dim); w.u32(b.tex_array); w.u32(b.type_size); w.u32(b.buffer_size); w.u32(b.location);
        w.u32(b.table); w.u32(b.table_index); w.u32(b.fau_offset); w.u32(b.fau_len_offset);
        w.fixed(b.name, sizeof(b.name));
    }
    w.u32(r.sysval_count);
    for (uint32_t i = 0; i < r.sysval_count; ++i) {
        const PLJ110NmSysval &s = r.sysvals[i];
        w.u32(s.id); w.u32(s.fau_offset); w.u32(s.size); w.fixed(s.name, sizeof(s.name));
    }
    w.u32(r.varying_count);
    for (uint32_t i = 0; i < r.varying_count; ++i) {
        const PLJ110NmVarying &v = r.varyings[i];
        w.u32(v.slot); w.u32(v.metal_location); w.u32(v.format); w.u32(v.alu_type); w.u32(v.ncomps);
        w.u32(v.section); w.i32(v.offset); w.u32(v.interp); w.fixed(v.name, sizeof(v.name));
    }
    w.u32(r.inline_sampler_count);
    for (uint32_t i = 0; i < r.inline_sampler_count; ++i) {
        const PLJ110NmInlineSampler &s = r.inline_samplers[i];
        w.u32(s.sampler_table_index); w.u32(s.address_s); w.u32(s.address_t); w.u32(s.address_r);
        w.u32(s.mag_filter); w.u32(s.min_filter); w.u32(s.mip_filter); w.u32(s.unnormalized_coords);
        w.u32(s.compare_func); w.u32(s.max_anisotropy); w.u32(s.border_color); w.f32(s.lod_min); w.f32(s.lod_max);
        w.u64(s.raw_state[0]); w.u64(s.raw_state[1]);
    }
    w.u32(r.func_constant_count);
    for (uint32_t i = 0; i < r.func_constant_count; ++i) {
        const PLJ110NmFuncConstInfo &f = r.func_constants[i];
        w.u32(f.index); w.u32(f.type); w.u32(f.required); w.u32(f.specialized); w.fixed(f.name, sizeof(f.name));
    }
    w.u32(r.imageblock_width); w.u32(r.imageblock_height); w.u32(r.imageblock_stride);
    w.u32(r.imageblock_sample_count); w.u32(r.imageblock_shared_offset);
    w.u32(r.imageblock_color_mask); w.u32(r.imageblock_explicit_layout);
}

bool get_reflection(R &rd, PLJ110NmReflection &r) {
    r.gpu_id = rd.u64(); r.arch = rd.u32(); r.stage = rd.u32(); r.flags = rd.u32(); r.binary_size = rd.u32();
    rd.bytes(r.binary_sha256, 32);
    r.work_reg_count = rd.u32(); r.tls_size = rd.u32(); r.wls_size = rd.u32();
    for (int i = 0; i < 3; ++i) r.local_size[i] = rd.u32();
    r.subgroup_size = rd.u32(); r.preload = rd.u64();
    r.secondary_offset = rd.u32(); r.secondary_work_reg_count = rd.u32(); r.secondary_preload = rd.u64();
    r.no_psiz_offset = rd.u32(); r.vertex_attribs_used = rd.u32(); r.vertex_buffers_used = rd.u32();
    r.varying_generic_size = rd.u32();
    r.fb_fetch_mask = rd.u32(); r.outputs_read = rd.u32(); r.depth_format = rd.u32(); r.stencil_format = rd.u32();
    r.sample_count = rd.u32();
    for (PLJ110NmColorOutput &c : r.color) { c.written = rd.u32(); c.alu_type = rd.u32(); c.ncomps = rd.u32(); c.format = rd.u32(); }
    r.fau_words = rd.u32(); r.buffer_addr_mask = rd.u32(); r.buffer_len_mask = rd.u32(); r.fau_const_offset = rd.u32();
    const uint32_t nconst = rd.u32();
    if (!rd.ok || nconst > 4096u) return false;
    std::vector<uint32_t> consts(nconst);
    for (auto &c : consts) c = rd.u32();
    r.texture_table = rd.u32(); r.sampler_table = rd.u32(); r.texture_count = rd.u32(); r.sampler_count = rd.u32();

    const uint32_t nb = rd.u32();
    if (!rd.ok || nb > 4096u) return false;
    std::vector<PLJ110NmBinding> binds(nb);
    for (PLJ110NmBinding &b : binds) {
        b.kind = rd.u32(); b.metal_index = rd.u32(); b.parent_buffer = rd.u32(); b.access = rd.u32();
        b.address_space = rd.u32(); b.tex_dim = rd.u32(); b.tex_array = rd.u32(); b.type_size = rd.u32();
        b.buffer_size = rd.u32(); b.location = rd.u32(); b.table = rd.u32(); b.table_index = rd.u32();
        b.fau_offset = rd.u32(); b.fau_len_offset = rd.u32(); rd.fixed(b.name, sizeof(b.name));
    }
    const uint32_t ns = rd.u32();
    if (!rd.ok || ns > 256u) return false;
    std::vector<PLJ110NmSysval> svs(ns);
    for (PLJ110NmSysval &s : svs) { s.id = rd.u32(); s.fau_offset = rd.u32(); s.size = rd.u32(); rd.fixed(s.name, sizeof(s.name)); }
    const uint32_t nv = rd.u32();
    if (!rd.ok || nv > 1024u) return false;
    std::vector<PLJ110NmVarying> vars(nv);
    for (PLJ110NmVarying &v : vars) {
        v.slot = rd.u32(); v.metal_location = rd.u32(); v.format = rd.u32(); v.alu_type = rd.u32(); v.ncomps = rd.u32();
        v.section = rd.u32(); v.offset = rd.i32(); v.interp = rd.u32(); rd.fixed(v.name, sizeof(v.name));
    }
    const uint32_t ni = rd.u32();
    if (!rd.ok || ni > 256u) return false;
    std::vector<PLJ110NmInlineSampler> ism(ni);
    for (PLJ110NmInlineSampler &s : ism) {
        s.sampler_table_index = rd.u32(); s.address_s = rd.u32(); s.address_t = rd.u32(); s.address_r = rd.u32();
        s.mag_filter = rd.u32(); s.min_filter = rd.u32(); s.mip_filter = rd.u32(); s.unnormalized_coords = rd.u32();
        s.compare_func = rd.u32(); s.max_anisotropy = rd.u32(); s.border_color = rd.u32(); s.lod_min = rd.f32();
        s.lod_max = rd.f32(); s.raw_state[0] = rd.u64(); s.raw_state[1] = rd.u64();
    }
    const uint32_t nf = rd.u32();
    if (!rd.ok || nf > 4096u) return false;
    std::vector<PLJ110NmFuncConstInfo> fcs(nf);
    for (PLJ110NmFuncConstInfo &f : fcs) {
        f.index = rd.u32(); f.type = rd.u32(); f.required = rd.u32(); f.specialized = rd.u32(); rd.fixed(f.name, sizeof(f.name));
    }
    r.imageblock_width = rd.u32(); r.imageblock_height = rd.u32(); r.imageblock_stride = rd.u32();
    r.imageblock_sample_count = rd.u32(); r.imageblock_shared_offset = rd.u32();
    r.imageblock_color_mask = rd.u32(); r.imageblock_explicit_layout = rd.u32();
    if (!rd.ok) return false;
    if (!dup_array(consts, &r.fau_consts) || !dup_array(binds, &r.bindings) || !dup_array(svs, &r.sysvals) ||
        !dup_array(vars, &r.varyings) || !dup_array(ism, &r.inline_samplers) || !dup_array(fcs, &r.func_constants))
        return false;
    r.fau_const_count = nconst; r.binding_count = nb; r.sysval_count = ns; r.varying_count = nv;
    r.inline_sampler_count = ni; r.func_constant_count = nf;
    return true;
}

std::vector<uint8_t> encode_entry(const PLJ110NmCacheKey &key, const PLJ110NmCompileResult &res) {
    W pl;
    pl.cstr(plj110nm_compiler_revision());
    put_reflection(pl, res.reflection);
    pl.u32(static_cast<uint32_t>(res.binary_size));
    pl.bytes(res.binary, res.binary_size);
    pl.u32(static_cast<uint32_t>(res.varying_layout_size));
    pl.bytes(res.varying_layout, res.varying_layout_size);
    pl.cstr(res.error_detail); // warnings on success (usually empty)

    W out;
    out.bytes(kEntryMagic, 8);
    out.u32(kFormatVersion);
    out.u32(PLJ110NMC_ABI_VERSION);
    out.u64(PLJ110NMC_GPU_ID_MT6993);
    out.u32(static_cast<uint32_t>(pl.b.size()));
    out.u32(0);
    out.bytes(key.bytes, 32);
    uint8_t digest[32];
    sha256(pl.b.data(), pl.b.size(), digest);
    out.bytes(digest, 32);
    for (int i = 0; i < 32; ++i) out.u8(0);
    out.bytes(pl.b.data(), pl.b.size());
    return std::move(out.b);
}

// Validates header + digest.  Returns OK, CACHE_MISS (other version / key / gpu) or CACHE_CORRUPT.
PLJ110NmcStatus validate_entry(const uint8_t *p, size_t n, const PLJ110NmCacheKey *want_key, PLJ110NmCacheKey *out_key) {
    if (n < kHeaderBytes || n > kMaxEntryBytes) return PLJ110NMC_ERR_CACHE_CORRUPT;
    if (std::memcmp(p, kEntryMagic, 8) != 0) return PLJ110NMC_ERR_CACHE_CORRUPT;
    if (rd_le32(p + 8) != kFormatVersion || rd_le32(p + 12) != PLJ110NMC_ABI_VERSION) return PLJ110NMC_ERR_CACHE_MISS;
    if (rd_le64(p + 16) != PLJ110NMC_GPU_ID_MT6993) return PLJ110NMC_ERR_CACHE_MISS;
    const uint32_t plen = rd_le32(p + 24);
    if (rd_le32(p + 28) != 0u || plen != n - kHeaderBytes) return PLJ110NMC_ERR_CACHE_CORRUPT;
    for (size_t i = 96; i < 128; ++i)
        if (p[i]) return PLJ110NMC_ERR_CACHE_CORRUPT;
    if (want_key && std::memcmp(p + 32, want_key->bytes, 32) != 0) return PLJ110NMC_ERR_CACHE_MISS;
    uint8_t digest[32];
    sha256(p + kHeaderBytes, plen, digest);
    if (std::memcmp(digest, p + 64, 32) != 0) return PLJ110NMC_ERR_CACHE_CORRUPT;
    if (out_key) std::memcpy(out_key->bytes, p + 32, 32);
    return PLJ110NMC_OK;
}

PLJ110NmcStatus decode_entry(const uint8_t *p, size_t n, const PLJ110NmCacheKey &key, PLJ110NmCompileResult *out) {
    const PLJ110NmcStatus vs = validate_entry(p, n, &key, nullptr);
    if (vs != PLJ110NMC_OK) return vs;
    R rd{p + kHeaderBytes, n - kHeaderBytes};
    const std::string rev = rd.lstr();
    if (!rd.ok) return PLJ110NMC_ERR_CACHE_CORRUPT;
    if (rev != plj110nm_compiler_revision()) return PLJ110NMC_ERR_CACHE_MISS;
    PLJ110NmCompileResult tmp{};
    if (!get_reflection(rd, tmp.reflection)) { plj110nm_result_free(&tmp); return PLJ110NMC_ERR_CACHE_CORRUPT; }
    const uint32_t bin_len = rd.u32();
    if (!rd.ok || bin_len == 0 || bin_len != tmp.reflection.binary_size || !rd.need(bin_len)) {
        plj110nm_result_free(&tmp);
        return PLJ110NMC_ERR_CACHE_CORRUPT;
    }
    tmp.binary = static_cast<uint8_t *>(std::malloc(bin_len));
    if (!tmp.binary) { plj110nm_result_free(&tmp); return PLJ110NMC_ERR_OUT_OF_MEMORY; }
    rd.bytes(tmp.binary, bin_len);
    tmp.binary_size = bin_len;
    uint8_t bsha[32];
    sha256(tmp.binary, bin_len, bsha);
    if (std::memcmp(bsha, tmp.reflection.binary_sha256, 32) != 0) { plj110nm_result_free(&tmp); return PLJ110NMC_ERR_CACHE_CORRUPT; }
    const uint32_t vl_len = rd.u32();
    if (!rd.ok || vl_len > (1u << 20) || !rd.need(vl_len)) { plj110nm_result_free(&tmp); return PLJ110NMC_ERR_CACHE_CORRUPT; }
    if (vl_len) {
        tmp.varying_layout = static_cast<uint8_t *>(std::malloc(vl_len));
        if (!tmp.varying_layout) { plj110nm_result_free(&tmp); return PLJ110NMC_ERR_OUT_OF_MEMORY; }
        rd.bytes(tmp.varying_layout, vl_len);
        tmp.varying_layout_size = vl_len;
    }
    const std::string warn = rd.lstr();
    if (!rd.ok || rd.pos != rd.n) { plj110nm_result_free(&tmp); return PLJ110NMC_ERR_CACHE_CORRUPT; }
    if (!warn.empty()) tmp.error_detail = plj110nmc::dup_cstr(warn.c_str());
    tmp.status = PLJ110NMC_OK;
    *out = tmp;
    return PLJ110NMC_OK;
}

// --------------------------------------------------------------------------- packs ----
struct Pack {
    std::string path;
    int fd = -1;
    uint64_t file_size = 0;
    uint32_t count = 0;
    std::vector<uint8_t> index; // count * 48
    ~Pack() { if (fd >= 0) ::close(fd); }
};

PLJ110NmcStatus open_pack(const std::string &path, std::unique_ptr<Pack> &out) {
    auto pk = std::make_unique<Pack>();
    pk->path = path;
    pk->fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (pk->fd < 0) return PLJ110NMC_ERR_IO;
    struct stat st{};
    if (::fstat(pk->fd, &st) != 0 || !S_ISREG(st.st_mode)) return PLJ110NMC_ERR_IO;
    pk->file_size = static_cast<uint64_t>(st.st_size);
    if (pk->file_size < kPackHeaderBytes || pk->file_size > kPackMaxFileBytes) return PLJ110NMC_ERR_CACHE_CORRUPT;
    uint8_t hdr[kPackHeaderBytes];
    if (!pread_all(pk->fd, hdr, sizeof(hdr), 0)) return PLJ110NMC_ERR_IO;
    if (std::memcmp(hdr, "NMAIRPK1", 8) != 0) return PLJ110NMC_ERR_CACHE_CORRUPT;
    pk->count = rd_le32(hdr + 8);
    if (rd_le32(hdr + 12) != 0u || pk->count > kPackMaxEntries ||
        uint64_t(pk->count) * kPackEntryBytes > pk->file_size - kPackHeaderBytes)
        return PLJ110NMC_ERR_CACHE_CORRUPT;
    pk->index.resize(size_t(pk->count) * kPackEntryBytes);
    if (pk->count && !pread_all(pk->fd, pk->index.data(), pk->index.size(), kPackHeaderBytes)) return PLJ110NMC_ERR_IO;
    const uint64_t table_end = kPackHeaderBytes + uint64_t(pk->count) * kPackEntryBytes;
    for (uint32_t i = 0; i < pk->count; ++i) {
        const uint8_t *e = pk->index.data() + size_t(i) * kPackEntryBytes;
        const uint64_t off = rd_le64(e + 32), sz = rd_le64(e + 40);
        if (off < table_end || sz < kHeaderBytes || sz > kMaxEntryBytes || off > pk->file_size || sz > pk->file_size - off)
            return PLJ110NMC_ERR_CACHE_CORRUPT;
        if (i && std::memcmp(e - kPackEntryBytes, e, 32) >= 0) return PLJ110NMC_ERR_CACHE_CORRUPT; // sorted + unique
    }
    out = std::move(pk);
    return PLJ110NMC_OK;
}

PLJ110NmcStatus pack_lookup(const Pack &pk, const PLJ110NmCacheKey &key, PLJ110NmCompileResult *out) {
    uint32_t lo = 0, hi = pk.count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        const uint8_t *e = pk.index.data() + size_t(mid) * kPackEntryBytes;
        const int c = std::memcmp(e, key.bytes, 32);
        if (c < 0) lo = mid + 1;
        else if (c > 0) hi = mid;
        else {
            std::vector<uint8_t> blob(static_cast<size_t>(rd_le64(e + 40)));
            if (!pread_all(pk.fd, blob.data(), blob.size(), rd_le64(e + 32))) return PLJ110NMC_ERR_IO;
            return decode_entry(blob.data(), blob.size(), key, out);
        }
    }
    return PLJ110NMC_ERR_CACHE_MISS;
}

void collect_entry_files(const std::string &dir, int depth, std::vector<std::string> &out) {
    if (depth > 8) return;
    DIR *d = ::opendir(dir.c_str());
    if (!d) return;
    while (struct dirent *de = ::readdir(d)) {
        const std::string nm = de->d_name;
        if (nm == "." || nm == ".." || (!nm.empty() && nm[0] == '.')) continue; // skips temp files too
        const std::string full = dir + "/" + nm;
        struct stat st{};
        if (::lstat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) collect_entry_files(full, depth + 1, out);
        else if (S_ISREG(st.st_mode) && nm.size() > 5 && nm.compare(nm.size() - 5, 5, kEntrySuffix) == 0)
            out.push_back(full);
    }
    ::closedir(d);
}

// ---------------------------------------------------------------------------- keys ----
void put_fc_canon(W &w, const PLJ110NmFunctionConstant *fcs, uint32_t n) {
    std::vector<const PLJ110NmFunctionConstant *> v;
    for (uint32_t i = 0; i < n; ++i) v.push_back(&fcs[i]);
    std::stable_sort(v.begin(), v.end(), [](auto *a, auto *b) { return a->index < b->index; });
    // Last value for a duplicated index wins (matches the compiler's map insertion order).
    std::vector<const PLJ110NmFunctionConstant *> u;
    for (auto *f : v) {
        if (!u.empty() && u.back()->index == f->index) u.back() = f;
        else u.push_back(f);
    }
    w.u32(static_cast<uint32_t>(u.size()));
    for (auto *f : u) {
        const uint32_t sz = std::min<uint32_t>(f->size, 32u);
        w.u32(f->index); w.u32(f->type); w.u32(sz); w.bytes(f->data, sz);
    }
}

// Hash of the code a (metallib, function) or raw bitcode pair compiles from.
// Digest of one MTLB entry the compile can resolve through: name, type and its bitcode.
void mtlb_entry_digest(const nm::air::MtlbFunctionEntry &e, uint8_t out[32]) {
    W ew;
    ew.cstr(e.name.c_str());
    ew.u32(e.type);
    ew.u32(e.has_bitcode ? 1u : 0u);
    if (e.has_bitcode && e.bitcode_ptr && e.bitcode_size) {
        uint8_t d[32];
        sha256(e.bitcode_ptr, e.bitcode_size, d);
        ew.bytes(d, 32);
    } else {
        ew.bytes(e.sha256, 32);
    }
    sha256(ew.b.data(), ew.b.size(), out);
}

struct MtlbFingerprint {
    size_t size = 0;
    uint64_t h1 = 0;
    uint64_t h2 = 0;
    bool operator==(const MtlbFingerprint &o) const { return size == o.size && h1 == o.h1 && h2 == o.h2; }
};

uint64_t mix64(uint64_t v) {
    v ^= v >> 30;
    v *= 0xbf58476d1ce4e5b9ull;
    v ^= v >> 27;
    v *= 0x94d049bb133111ebull;
    return v ^ (v >> 31);
}

MtlbFingerprint fingerprint_mtlb(const uint8_t *p, size_t n) {
    static constexpr uint64_t kP1 = 0x9e3779b185ebca87ull;
    static constexpr uint64_t kP2 = 0xc2b2ae3d27d4eb4full;
    static constexpr uint64_t kP3 = 0x165667b19e3779f9ull;
    static constexpr uint64_t kP4 = 0x85ebca77c2b2ae63ull;
    const uint64_t len = static_cast<uint64_t>(n);
    uint64_t v0 = kP1 ^ len;
    uint64_t v1 = kP2 ^ (len * kP1);
    uint64_t v2 = kP3 ^ (len * kP2);
    uint64_t v3 = kP4 ^ (len * kP3);
    uint64_t v4 = (kP1 + kP3) ^ (len * kP4);
    uint64_t v5 = (kP2 + kP4) ^ len;
    uint64_t v6 = (kP1 ^ kP4) + len;
    uint64_t v7 = (kP2 ^ kP3) + (len * kP1);
    size_t i = 0;
    while (i + 64 <= n) {
        uint64_t w[8];
        std::memcpy(w, p + i, 64);
        v0 = (v0 ^ w[0]) * kP2; v0 = (v0 << 31) | (v0 >> 33);
        v1 = (v1 ^ w[1]) * kP2; v1 = (v1 << 31) | (v1 >> 33);
        v2 = (v2 ^ w[2]) * kP2; v2 = (v2 << 31) | (v2 >> 33);
        v3 = (v3 ^ w[3]) * kP2; v3 = (v3 << 31) | (v3 >> 33);
        v4 = (v4 ^ w[4]) * kP2; v4 = (v4 << 31) | (v4 >> 33);
        v5 = (v5 ^ w[5]) * kP2; v5 = (v5 << 31) | (v5 >> 33);
        v6 = (v6 ^ w[6]) * kP2; v6 = (v6 << 31) | (v6 >> 33);
        v7 = (v7 ^ w[7]) * kP2; v7 = (v7 << 31) | (v7 >> 33);
        i += 64;
    }
    while (i + 8 <= n) {
        uint64_t w0;
        std::memcpy(&w0, p + i, 8);
        v0 = (v0 ^ w0) * kP2;
        v0 = (v0 << 31) | (v0 >> 33);
        i += 8;
    }
    uint64_t tail = 0;
    for (size_t j = 0; i + j < n; ++j) tail |= uint64_t(p[i + j]) << (8 * j);
    v1 = (v1 ^ tail) * kP2;
    uint64_t h1 = mix64(v0 ^ (v2 * kP1)) ^ mix64(v4 ^ (v6 * kP3));
    uint64_t h2 = mix64(v1 ^ (v3 * kP2)) ^ mix64(v5 ^ (v7 * kP4));
    return {n, mix64(h1 ^ h2), mix64(h2 ^ (h1 * 0x9e3779b97f4a7c15ull))};
}

struct CachedMtlb {
    struct FuncInfo {
        bool has_bitcode = false;
        std::array<uint8_t, 32> bitcode_sha256{};
        size_t sorted_idx = 0;
    };
    struct SortedEntry {
        std::array<uint8_t, 32> digest{};
        std::string name;
    };
    MtlbFingerprint fp{};
    bool parsed_ok = false;
    bool has_whole_sha256 = false;
    std::array<uint8_t, 32> whole_sha256{};
    std::string single_name;
    std::unordered_map<std::string, FuncInfo> by_name;
    std::vector<SortedEntry> sorted_entries;
};

std::shared_ptr<const CachedMtlb> get_cached_mtlb(const uint8_t *mtlb, size_t mtlb_size) {
    static constexpr size_t kMaxCachedMtlbs = 64;
    static std::mutex mu;
    static std::list<std::shared_ptr<CachedMtlb>> lru;
    const MtlbFingerprint fp = fingerprint_mtlb(mtlb, mtlb_size);
    {
        std::lock_guard<std::mutex> g(mu);
        for (auto it = lru.begin(); it != lru.end(); ++it) {
            if ((*it)->fp == fp) {
                if (it != lru.begin()) lru.splice(lru.begin(), lru, it);
                return *it;
            }
        }
    }
    auto built = std::make_shared<CachedMtlb>();
    built->fp = fp;
    nm::air::MtlbArchive arc;
    std::string err;
    if (nm::air::parse_mtlb(mtlb, mtlb_size, false, arc, err)) {
        built->parsed_ok = true;
        const size_t n = arc.functions.size();
        if (n == 1) built->single_name = arc.functions[0].name;
        struct RawEntry {
            std::array<uint8_t, 32> digest{};
            size_t orig_idx = 0;
        };
        std::vector<RawEntry> raw;
        raw.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            RawEntry re;
            mtlb_entry_digest(arc.functions[i], re.digest.data());
            re.orig_idx = i;
            raw.push_back(re);
        }
        std::sort(raw.begin(), raw.end(), [](const RawEntry &a, const RawEntry &b) {
            return a.digest < b.digest;
        });
        built->sorted_entries.reserve(n);
        std::vector<size_t> orig_to_sorted(n, 0);
        for (size_t s = 0; s < n; ++s) {
            orig_to_sorted[raw[s].orig_idx] = s;
            built->sorted_entries.push_back({raw[s].digest, arc.functions[raw[s].orig_idx].name});
        }
        built->by_name.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            const auto &e = arc.functions[i];
            if (built->by_name.find(e.name) != built->by_name.end()) continue;
            CachedMtlb::FuncInfo fi;
            fi.has_bitcode = e.has_bitcode && e.bitcode_ptr && e.bitcode_size;
            if (fi.has_bitcode) sha256(e.bitcode_ptr, e.bitcode_size, fi.bitcode_sha256.data());
            fi.sorted_idx = orig_to_sorted[i];
            built->by_name.emplace(e.name, fi);
        }
    } else {
        sha256(mtlb, mtlb_size, built->whole_sha256.data());
        built->has_whole_sha256 = true;
    }
    {
        std::lock_guard<std::mutex> g(mu);
        for (auto it = lru.begin(); it != lru.end(); ++it) {
            if ((*it)->fp == fp) {
                if (it != lru.begin()) lru.splice(lru.begin(), lru, it);
                return *it;
            }
        }
        lru.push_front(built);
        if (lru.size() > kMaxCachedMtlbs) lru.pop_back();
    }
    return built;
}

void put_code_hash(W &w, const uint8_t *mtlb, size_t mtlb_size, const uint8_t *bc, size_t bc_size,
                   const char *fn, const std::vector<std::string> &shadowed) {
    uint8_t d[32] = {};
    if (mtlb && mtlb_size) {
        const auto cm = get_cached_mtlb(mtlb, mtlb_size);
        const CachedMtlb::FuncInfo *fi = nullptr;
        if (cm->parsed_ok) {
            if (fn && fn[0]) {
                auto it = cm->by_name.find(fn);
                if (it != cm->by_name.end()) fi = &it->second;
            } else if (!cm->single_name.empty()) {
                auto it = cm->by_name.find(cm->single_name);
                if (it != cm->by_name.end()) fi = &it->second;
            }
        }
        if (fi && fi->has_bitcode) {
            w.u32(1);
            w.bytes(fi->bitcode_sha256.data(), 32);
            const size_t total = cm->sorted_entries.size();
            if (shadowed.empty()) {
                w.u32(static_cast<uint32_t>(total ? total - 1 : 0));
                w.b.reserve(w.b.size() + (total ? (total - 1) * 32 : 0));
                for (size_t i = 0; i < total; ++i) {
                    if (i == fi->sorted_idx) continue;
                    w.bytes(cm->sorted_entries[i].digest.data(), 32);
                }
            } else {
                uint32_t count = 0;
                for (size_t i = 0; i < total; ++i) {
                    if (i == fi->sorted_idx) continue;
                    if (std::find(shadowed.begin(), shadowed.end(), cm->sorted_entries[i].name) != shadowed.end()) continue;
                    ++count;
                }
                w.u32(count);
                w.b.reserve(w.b.size() + size_t(count) * 32);
                for (size_t i = 0; i < total; ++i) {
                    if (i == fi->sorted_idx) continue;
                    if (std::find(shadowed.begin(), shadowed.end(), cm->sorted_entries[i].name) != shadowed.end()) continue;
                    w.bytes(cm->sorted_entries[i].digest.data(), 32);
                }
            }
            return;
        } else {
            w.u32(2); // whole container (the compiler will resolve or reject the name)
            if (cm->has_whole_sha256) {
                w.bytes(cm->whole_sha256.data(), 32);
                return;
            }
            sha256(mtlb, mtlb_size, d);
        }
    } else if (bc && bc_size) {
        w.u32(3);
        sha256(bc, bc_size, d);
    } else {
        w.u32(0);
    }
    w.bytes(d, 32);
}

} // namespace

struct PLJ110NmCache {
    std::string user_dir, system_dir;
    std::vector<std::unique_ptr<Pack>> packs;
    std::mutex mu; // guards nothing hot; serializes directory creation
};

extern "C" {

void plj110nm_cache_key_hex(const PLJ110NmCacheKey *key, char out_hex[65]) {
    if (!out_hex) return;
    if (!key) { out_hex[0] = 0; return; }
    const std::string h = hex_of(key->bytes, 32);
    std::memcpy(out_hex, h.c_str(), 65);
}

PLJ110NmcStatus plj110nm_cache_key(const PLJ110NmCompileRequest *req, PLJ110NmCacheKey *out_key) {
    if (!req || !out_key) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    if ((req->function_constant_count && !req->function_constants) ||
        (req->linked_function_count && !req->linked_functions) ||
        (req->vs_varying_layout_size && !req->vs_varying_layout))
        return PLJ110NMC_ERR_INVALID_ARGUMENT;
    W w;
    w.bytes("PLJ110NMC-KEY", 9);
    w.u32(kKeySchema);
    w.cstr(plj110nm_compiler_revision());
    w.u32(PLJ110NMC_ABI_VERSION);
    w.u64(PLJ110NMC_GPU_ID_MT6993);
    // Only flags that change the emitted code (capture / verify flags do not).
    const uint32_t semantic = req->flags & (PLJ110NMC_FLAG_NO_FP16 | PLJ110NMC_FLAG_TIER2_ARGBUF | PLJ110NMC_FLAG_NO_IDVS | PLJ110NMC_FLAG_BLEND_DESCRIPTORS);
    w.u32(semantic);
    for (int i = 0; i < 3; ++i) w.u32(req->local_size_override[i]);
    w.u32(req->imageblock_seed_mask); w.u32(req->imageblock_writeback_mask);
    w.u32(req->imageblock_extent[0]); w.u32(req->imageblock_extent[1]); w.u32(req->imageblock_layers);
    w.u32(req->imageblock_width); w.u32(req->imageblock_height);
    w.cstr(req->function_name);
    std::vector<std::string> shadowed; // names an explicit linked function takes over
    for (uint32_t i = 0; i < req->linked_function_count; ++i) {
        const PLJ110NmLinkedFunction &lf = req->linked_functions[i];
        if (lf.symbol_name && lf.symbol_name[0]) shadowed.emplace_back(lf.symbol_name);
        if (lf.entry_name && lf.entry_name[0]) shadowed.emplace_back(lf.entry_name);
    }
    put_code_hash(w, req->metallib_bytes, req->metallib_size, req->bitcode_bytes, req->bitcode_size,
                  req->function_name, shadowed);
    put_fc_canon(w, req->function_constants, req->function_constant_count);
    // Render state.
    for (uint32_t i = 0; i < PLJ110NMC_MAX_COLOR_TARGETS; ++i) w.u32(req->color_formats[i]);
    w.u32(req->depth_format);
    w.u32(req->stencil_format);
    w.u32(req->sample_count ? req->sample_count : 1u);
    // Vertex descriptor: only the described attributes / layouts count.
    if (const PLJ110NmVertexDescriptor *vd = req->vertex_descriptor) {
        W vw;
        vw.u32(vd->attribute_mask);
        vw.u32(vd->layout_mask);
        for (uint32_t a = 0; a < PLJ110NMC_MAX_VERTEX_ATTRIBS; ++a) {
            if (!(vd->attribute_mask & (1u << a))) continue;
            vw.u32(a); vw.u32(vd->attributes[a].format); vw.u32(vd->attributes[a].offset); vw.u32(vd->attributes[a].buffer_index);
        }
        for (uint32_t l = 0; l < PLJ110NMC_MAX_VERTEX_BUFFERS; ++l) {
            if (!(vd->layout_mask & (1u << l))) continue;
            vw.u32(l); vw.u32(vd->layouts[l].stride); vw.u32(vd->layouts[l].step_function); vw.u32(vd->layouts[l].step_rate);
        }
        uint8_t d[32];
        sha256(vw.b.data(), vw.b.size(), d);
        w.u32(1);
        w.bytes(d, 32);
    } else {
        w.u32(0);
    }
    // Linked functions, sorted by symbol name.
    {
        std::vector<std::vector<uint8_t>> parts;
        for (uint32_t i = 0; i < req->linked_function_count; ++i) {
            const PLJ110NmLinkedFunction &lf = req->linked_functions[i];
            if (lf.function_constant_count && !lf.function_constants) return PLJ110NMC_ERR_INVALID_ARGUMENT;
            W lw;
            lw.cstr(lf.symbol_name);
            lw.cstr(lf.entry_name);
            const char *fn = (lf.entry_name && lf.entry_name[0]) ? lf.entry_name : lf.symbol_name;
            put_code_hash(lw, lf.metallib_bytes, lf.metallib_size, lf.bitcode_bytes, lf.bitcode_size, fn, {});
            put_fc_canon(lw, lf.function_constants, lf.function_constant_count);
            parts.push_back(std::move(lw.b));
        }
        std::sort(parts.begin(), parts.end());
        W lw;
        lw.u32(static_cast<uint32_t>(parts.size()));
        for (auto &p : parts) { lw.u32(static_cast<uint32_t>(p.size())); lw.bytes(p.data(), p.size()); }
        uint8_t d[32];
        sha256(lw.b.data(), lw.b.size(), d);
        w.bytes(d, 32);
    }
    // VS varying layout the fragment shader is linked against.
    {
        uint8_t d[32] = {};
        if (req->vs_varying_layout_size) sha256(req->vs_varying_layout, req->vs_varying_layout_size, d);
        w.u32(req->vs_varying_layout_size ? 1u : 0u);
        w.bytes(d, 32);
    }
    sha256(w.b.data(), w.b.size(), out_key->bytes);
    return PLJ110NMC_OK;
}

PLJ110NmcStatus plj110nm_cache_open(const PLJ110NmCacheConfig *cfg, PLJ110NmCache **out) {
    if (!cfg || !out) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    *out = nullptr;
    if (cfg->seed_pack_count && !cfg->seed_packs) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    auto *c = new (std::nothrow) PLJ110NmCache();
    if (!c) return PLJ110NMC_ERR_OUT_OF_MEMORY;
    if (cfg->user_dir && cfg->user_dir[0]) {
        c->user_dir = cfg->user_dir;
        if (!mkdir_p(c->user_dir + "/v3")) {
            const int dir_errno = errno;
            delete c;
            errno = dir_errno;
            return PLJ110NMC_ERR_IO;
        }
    }
    if (cfg->system_dir && cfg->system_dir[0]) c->system_dir = cfg->system_dir;
    for (uint32_t i = 0; i < cfg->seed_pack_count; ++i) {
        if (!cfg->seed_packs[i] || !cfg->seed_packs[i][0]) continue;
        std::unique_ptr<Pack> pk;
        // A missing or damaged pack is not fatal: it is skipped (the cache still works).
        if (open_pack(cfg->seed_packs[i], pk) == PLJ110NMC_OK) c->packs.push_back(std::move(pk));
    }
    *out = c;
    return PLJ110NMC_OK;
}

void plj110nm_cache_close(PLJ110NmCache *cache) { delete cache; }

PLJ110NmcStatus plj110nm_cache_lookup(PLJ110NmCache *cache, const PLJ110NmCacheKey *key, PLJ110NmCompileResult *result,
                              PLJ110NmcCacheSource *out_source) {
    if (out_source) *out_source = PLJ110NMC_CACHE_NONE;
    if (!cache || !key || !result) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    std::memset(result, 0, sizeof(*result));
    std::vector<uint8_t> data;
    struct Dir { const std::string *dir; PLJ110NmcCacheSource src; bool writable; } dirs[2] = {
        {&cache->user_dir, PLJ110NMC_CACHE_USER, true}, {&cache->system_dir, PLJ110NMC_CACHE_SYSTEM, false}};
    for (const Dir &d : dirs) {
        if (d.dir->empty()) continue;
        const std::string path = entry_path(*d.dir, *key);
        if (!read_file(path, data, kMaxEntryBytes)) continue;
        const PLJ110NmcStatus st = decode_entry(data.data(), data.size(), *key, result);
        if (st == PLJ110NMC_OK) {
            if (out_source) *out_source = d.src;
            return PLJ110NMC_OK;
        }
        if (st == PLJ110NMC_ERR_OUT_OF_MEMORY) return st;
        if (d.writable) ::unlink(path.c_str()); // stale or corrupt: drop it, it will be rewritten
    }
    for (const auto &pk : cache->packs) {
        const PLJ110NmcStatus st = pack_lookup(*pk, *key, result);
        if (st == PLJ110NMC_OK) {
            if (out_source) *out_source = PLJ110NMC_CACHE_SEED_PACK;
            return PLJ110NMC_OK;
        }
        if (st == PLJ110NMC_ERR_OUT_OF_MEMORY) return st;
    }
    result->status = PLJ110NMC_ERR_CACHE_MISS;
    return PLJ110NMC_ERR_CACHE_MISS;
}

PLJ110NmcStatus plj110nm_cache_store(PLJ110NmCache *cache, const PLJ110NmCacheKey *key, const PLJ110NmCompileResult *result) {
    if (!cache || !key || !result) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    if (result->status != PLJ110NMC_OK || !result->binary || !result->binary_size ||
        result->binary_size != result->reflection.binary_size)
        return PLJ110NMC_ERR_INVALID_ARGUMENT; // only successful compiles are cached
    if (cache->user_dir.empty()) return PLJ110NMC_ERR_IO;
    const std::vector<uint8_t> blob = encode_entry(*key, *result);
    if (blob.size() > kMaxEntryBytes) return PLJ110NMC_ERR_RESOURCE_LIMIT;
    const std::string path = entry_path(cache->user_dir, *key);
    {
        std::lock_guard<std::mutex> g(cache->mu);
        if (!mkdir_p(path.substr(0, path.rfind('/')))) return PLJ110NMC_ERR_IO;
    }
    return atomic_write(path, blob) ? PLJ110NMC_OK : PLJ110NMC_ERR_IO;
}

PLJ110NmcStatus plj110nm_compile_cached(PLJ110NmCompiler *c, PLJ110NmCache *cache, const PLJ110NmCompileRequest *req,
                                PLJ110NmCompileResult *result, PLJ110NmcCacheSource *out_source) {
    if (out_source) *out_source = PLJ110NMC_CACHE_NONE;
    if (!result) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    std::memset(result, 0, sizeof(*result));
    if (!c || !req) {
        plj110nmc::set_error(result, PLJ110NMC_ERR_INVALID_ARGUMENT, "NULL compiler or request");
        plj110nmc::stats_note_request(result->status);
        return result->status;
    }
    // NIR capture needs the real compile; disassembly can be regenerated from a cached binary.
    const bool bypass = !cache || (req->flags & PLJ110NMC_FLAG_CAPTURE_NIR);
    PLJ110NmCacheKey key{};
    bool have_key = false;
    if (!bypass) have_key = plj110nm_cache_key(req, &key) == PLJ110NMC_OK;
    if (have_key) {
        PLJ110NmcCacheSource src = PLJ110NMC_CACHE_NONE;
        const PLJ110NmcStatus st = plj110nm_cache_lookup(cache, &key, result, &src);
        if (st == PLJ110NMC_OK) {
            if (req->flags & PLJ110NMC_FLAG_CAPTURE_DISASM)
                result->disasm_text = plj110nm_disassemble(result->binary, result->binary_size, 0);
            plj110nmc::stats_note_cache_hit(src);
            plj110nmc::stats_note_request(PLJ110NMC_OK);
            if (out_source) *out_source = src;
            return PLJ110NMC_OK;
        }
        plj110nm_result_free(result);
        plj110nmc::stats_note_cache_miss();
    }
    const PLJ110NmcStatus st = plj110nmc::compile_uncounted(c, req, result);
    if (st == PLJ110NMC_OK) {
        if (out_source) *out_source = PLJ110NMC_CACHE_COMPILED;
        if (have_key && !cache->user_dir.empty() && plj110nm_cache_store(cache, &key, result) != PLJ110NMC_OK)
            plj110nmc::stats_note_store_failure();
    }
    plj110nmc::stats_note_request(st);
    return st;
}

PLJ110NmcStatus plj110nm_seed_pack_build_from_dir_ex(const char *src_dir, const char *pack_path, uint32_t *out_entries,
                                             uint32_t *out_skipped) {
    if (out_entries) *out_entries = 0;
    if (out_skipped) *out_skipped = 0;
    if (!src_dir || !src_dir[0] || !pack_path || !pack_path[0]) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    struct stat st{};
    if (::stat(src_dir, &st) != 0 || !S_ISDIR(st.st_mode)) return PLJ110NMC_ERR_IO;
    std::vector<std::string> files;
    collect_entry_files(src_dir, 0, files);
    std::sort(files.begin(), files.end());
    struct Ent { PLJ110NmCacheKey key; std::vector<uint8_t> blob; };
    std::vector<Ent> ents;
    uint32_t skipped = 0;
    for (const std::string &f : files) {
        Ent e{};
        if (!read_file(f, e.blob, kMaxEntryBytes) || validate_entry(e.blob.data(), e.blob.size(), nullptr, &e.key) != PLJ110NMC_OK) {
            ++skipped;
            continue;
        }
        ents.push_back(std::move(e));
    }
    std::sort(ents.begin(), ents.end(), [](const Ent &a, const Ent &b) { return std::memcmp(a.key.bytes, b.key.bytes, 32) < 0; });
    // Unique keys (identical key = identical inputs; keep the first).
    std::vector<Ent> uniq;
    for (auto &e : ents) {
        if (!uniq.empty() && std::memcmp(uniq.back().key.bytes, e.key.bytes, 32) == 0) { ++skipped; continue; }
        uniq.push_back(std::move(e));
    }
    if (uniq.size() > kPackMaxEntries) return PLJ110NMC_ERR_RESOURCE_LIMIT;
    W w;
    w.bytes("NMAIRPK1", 8);
    w.u32(static_cast<uint32_t>(uniq.size()));
    w.u32(0);
    uint64_t off = kPackHeaderBytes + uint64_t(uniq.size()) * kPackEntryBytes;
    off = (off + 15u) & ~uint64_t(15);
    for (const Ent &e : uniq) {
        w.bytes(e.key.bytes, 32);
        w.u64(off);
        w.u64(e.blob.size());
        off += e.blob.size();
        off = (off + 15u) & ~uint64_t(15);
    }
    if (off > kPackMaxFileBytes) return PLJ110NMC_ERR_RESOURCE_LIMIT;
    for (const Ent &e : uniq) {
        while (w.b.size() & 15u) w.u8(0);
        w.bytes(e.blob.data(), e.blob.size());
    }
    while (w.b.size() & 15u) w.u8(0);
    const std::string pp = pack_path;
    const size_t slash = pp.rfind('/');
    if (slash != std::string::npos && slash > 0 && !mkdir_p(pp.substr(0, slash))) return PLJ110NMC_ERR_IO;
    if (!atomic_write(pp, w.b)) return PLJ110NMC_ERR_IO;
    if (out_entries) *out_entries = static_cast<uint32_t>(uniq.size());
    if (out_skipped) *out_skipped = skipped;
    return PLJ110NMC_OK;
}

PLJ110NmcStatus plj110nm_seed_pack_build_from_dir(const char *src_dir, const char *pack_path, uint32_t *out_entries) {
    return plj110nm_seed_pack_build_from_dir_ex(src_dir, pack_path, out_entries, nullptr);
}

PLJ110NmcStatus plj110nm_seed_pack_count(const char *pack_path, uint32_t *out_entries) {
    if (!pack_path || !out_entries) return PLJ110NMC_ERR_INVALID_ARGUMENT;
    *out_entries = 0;
    std::unique_ptr<Pack> pk;
    const PLJ110NmcStatus st = open_pack(pack_path, pk);
    if (st != PLJ110NMC_OK) return st;
    *out_entries = pk->count;
    return PLJ110NMC_OK;
}

} // extern "C"

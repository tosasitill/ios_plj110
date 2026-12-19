// SPDX-License-Identifier: MIT
// plj110nm_compile: compile one function of a .metallib (or raw AIR bitcode) for Mali v14 through the
// NativeMetal V2 compiler C ABI.  Writes the Valhall binary and a text reflection dump.
//
//   plj110nm_compile [options] <file> <function>
//   plj110nm_compile --check-cache DIR           initialize DIR/v3 without a shader or GPU
//   plj110nm_compile --list <file>                  one entry per line: name TAB stage TAB stage_name
//
// Options:
//   -o FILE            write the Valhall binary (raw bytes)
//   -r FILE            write the reflection dump (default: stdout)
//   --disasm           also print the Valhall disassembly to stdout
//   --nir FILE         write NIR (frontend + final) to FILE
//   --bitcode          <file> is raw / wrapped AIR bitcode, not a metallib
//   --link SYM=FILE    explicit linked function SYM from metallib FILE (repeatable)
//   --color N=FORMAT   MTLPixelFormat for colour target N (repeatable)
//   --depth FORMAT     depth / stencil MTLPixelFormat
//   --samples N        raster sample count (1, 2, 4, 8, 16)
//   --local-size X,Y,Z compute: fixed threadsPerThreadgroup
//   --vs-layout FILE   VS varying layout blob to link the fragment shader against
//   --cache DIR        compile through the format-v3 cache in DIR
//   --no-fp16 --verify-sha --tier2-argbuf --no-idvs   compile flags (PLJ110NMC_FLAG_*)
//
// Exit status: 0 success, 1 usage or I/O error, 2 compile refused (status and detail on stderr).
#include "plj110nm_compiler.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

[[noreturn]] void usage(const char *why) {
    if (why) std::fprintf(stderr, "plj110nm_compile: %s\n", why);
    std::fprintf(stderr,
                 "usage: plj110nm_compile [-o BIN] [-r REFL] [--disasm] [--nir FILE] [--bitcode]\n"
                 "                    [--link SYM=FILE] [--color N=FMT] [--depth FMT] [--samples N]\n"
                 "                    [--local-size X,Y,Z] [--vs-layout FILE] [--cache DIR]\n"
                 "                    [--no-fp16] [--verify-sha] [--tier2-argbuf] [--no-idvs] <file> <function>\n"
                 "       plj110nm_compile --list <file>\n"
                 "       plj110nm_compile --check-cache DIR\n");
    std::exit(1);
}

bool read_file(const std::string &path, std::vector<uint8_t> &out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

bool write_file(const std::string &path, const void *data, size_t n) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(static_cast<const char *>(data), static_cast<std::streamsize>(n));
    return f.good();
}

uint32_t parse_u32(const std::string &s, const char *what) {
    char *end = nullptr;
    errno = 0;
    const unsigned long v = std::strtoul(s.c_str(), &end, 0);
    if (s.empty() || *end != '\0' || errno != 0 || v > 0xFFFFFFFFul) {
        std::fprintf(stderr, "plj110nm_compile: bad %s '%s'\n", what, s.c_str());
        std::exit(1);
    }
    return static_cast<uint32_t>(v);
}

const char *stage_name(uint32_t st) {
    switch (st) {
    case PLJ110NMC_STAGE_VERTEX: return "vertex";
    case PLJ110NMC_STAGE_FRAGMENT: return "fragment";
    case PLJ110NMC_STAGE_COMPUTE: return "compute";
    default: return "other";
    }
}

std::string hex_bytes(const uint8_t *p, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}

// Text dump of everything the emitter needs from the reflection (one field per line).
std::string reflection_text(const PLJ110NmReflection &r) {
    std::string o;
    char buf[512];
    auto put = [&](const char *fmt, auto... a) {
        std::snprintf(buf, sizeof(buf), fmt, a...);
        o += buf;
        o += '\n';
    };
    put("gpu_id 0x%llx", static_cast<unsigned long long>(r.gpu_id));
    put("arch %u", r.arch);
    put("stage %s", stage_name(r.stage));
    put("flags 0x%x", r.flags);
    put("binary_size %u", r.binary_size);
    put("binary_sha256 %s", hex_bytes(r.binary_sha256, 32).c_str());
    put("work_reg_count %u", r.work_reg_count);
    put("tls_size %u", r.tls_size);
    put("wls_size %u", r.wls_size);
    put("local_size %u %u %u", r.local_size[0], r.local_size[1], r.local_size[2]);
    put("subgroup_size %u", r.subgroup_size);
    put("preload 0x%llx", static_cast<unsigned long long>(r.preload));
    put("secondary_offset %u secondary_work_reg_count %u secondary_preload 0x%llx", r.secondary_offset,
        r.secondary_work_reg_count, static_cast<unsigned long long>(r.secondary_preload));
    put("no_psiz_offset %u vertex_attribs_used 0x%x vertex_buffers_used 0x%x varying_generic_size %u",
        r.no_psiz_offset, r.vertex_attribs_used, r.vertex_buffers_used, r.varying_generic_size);
    put("fb_fetch_mask 0x%x outputs_read 0x%x depth_format %u stencil_format %u sample_count %u",
        r.fb_fetch_mask, r.outputs_read, r.depth_format, r.stencil_format, r.sample_count);
    put("fau_words %u buffer_addr_mask 0x%x buffer_len_mask 0x%x fau_const_offset %u fau_const_count %u",
        r.fau_words, r.buffer_addr_mask, r.buffer_len_mask, r.fau_const_offset, r.fau_const_count);
    put("texture_table %u sampler_table %u texture_count %u sampler_count %u", r.texture_table,
        r.sampler_table, r.texture_count, r.sampler_count);
    for (uint32_t i = 0; i < PLJ110NMC_MAX_COLOR_TARGETS; ++i) {
        if (!r.color[i].written) continue;
        put("color %u written alu_type %u ncomps %u format %u", i, r.color[i].alu_type, r.color[i].ncomps,
            r.color[i].format);
    }
    put("bindings %u", r.binding_count);
    for (uint32_t i = 0; i < r.binding_count; ++i) {
        const PLJ110NmBinding &b = r.bindings[i];
        put("  binding kind=%u name=%s metal_index=%u parent_buffer=%u access=%u address_space=%u "
            "tex_dim=%u tex_array=%u type_size=%u buffer_size=%u location=%u table=%u table_index=%u "
            "fau_offset=%u fau_len_offset=%u",
            b.kind, b.name, b.metal_index, b.parent_buffer, b.access, b.address_space, b.tex_dim, b.tex_array,
            b.type_size, b.buffer_size, b.location, b.table, b.table_index, b.fau_offset, b.fau_len_offset);
    }
    put("sysvals %u", r.sysval_count);
    for (uint32_t i = 0; i < r.sysval_count; ++i) {
        const PLJ110NmSysval &s = r.sysvals[i];
        put("  sysval id=%u name=%s fau_offset=%u size=%u", s.id, s.name, s.fau_offset, s.size);
    }
    put("varyings %u", r.varying_count);
    for (uint32_t i = 0; i < r.varying_count; ++i) {
        const PLJ110NmVarying &v = r.varyings[i];
        put("  varying slot=%u name=%s metal_location=%u format=%u alu_type=%u ncomps=%u section=%u offset=%d interp=%u",
            v.slot, v.name, v.metal_location, v.format, v.alu_type, v.ncomps, v.section, v.offset, v.interp);
    }
    put("inline_samplers %u", r.inline_sampler_count);
    put("func_constants %u", r.func_constant_count);
    for (uint32_t i = 0; i < r.func_constant_count; ++i) {
        const PLJ110NmFuncConstInfo &f = r.func_constants[i];
        put("  func_constant index=%u name=%s type=%u required=%u specialized=%u", f.index, f.name, f.type,
            f.required, f.specialized);
    }
    return o;
}

// Report the compiler status and filesystem error separately. PLJ110NMC_ERR_IO
// is not an errno, and downstream cleanup may itself change errno.
bool open_user_cache(const char *dir, PLJ110NmCache **cache) {
    if (!dir || !*dir) usage("expected a non-empty cache directory");
    PLJ110NmCacheConfig cfg{};
    cfg.user_dir = dir;
    errno = 0;
    const PLJ110NmcStatus status = plj110nm_cache_open(&cfg, cache);
    const int cause = errno;
    if (status == PLJ110NMC_OK) return true;
    std::fprintf(stderr, "plj110nm_compile: cannot open cache status=%d", static_cast<int>(status));
    if (status == PLJ110NMC_ERR_IO) {
        std::fprintf(stderr, " stage=user-v3 errno=%d (%s)", cause,
                     cause ? std::strerror(cause) : "not recorded");
    }
    std::fputc('\n', stderr);
    return false;
}

int list_mode(const std::string &file) {
    std::vector<uint8_t> bytes;
    if (!read_file(file, bytes)) {
        std::fprintf(stderr, "plj110nm_compile: cannot read %s\n", file.c_str());
        return 1;
    }
    PLJ110NmcFunctionInfo *infos = nullptr;
    uint32_t n = 0;
    const PLJ110NmcStatus st = plj110nm_metallib_list_functions(bytes.data(), bytes.size(), &infos, &n);
    if (st != PLJ110NMC_OK) {
        std::fprintf(stderr, "plj110nm_compile: list failed: %s (%s)\n", plj110nm_status_string(st), plj110nm_status_name(st));
        return 2;
    }
    for (uint32_t i = 0; i < n; ++i) {
        std::printf("%s\t%u\t%s\n", infos[i].name, infos[i].stage, stage_name(infos[i].stage));
    }
    plj110nm_free(infos);
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    if (argc == 3 && std::strcmp(argv[1], "--list") == 0) return list_mode(argv[2]);
    if (argc == 3 && std::strcmp(argv[1], "--check-cache") == 0) {
        PLJ110NmCache *cache = nullptr;
        if (!open_user_cache(argv[2], &cache)) return 1;
        plj110nm_cache_close(cache);
        std::puts("plj110nm_compile: cache initialized stage=user-v3 (shader reads/writes not tested)");
        return 0;
    }

    std::string out_bin, out_refl, out_nir, cache_dir, vs_layout_path;
    bool want_disasm = false, bitcode = false;
    uint32_t flags = 0;
    uint32_t color[PLJ110NMC_MAX_COLOR_TARGETS] = {};
    uint32_t depth = 0, samples = 1;
    uint32_t local[3] = {0, 0, 0};
    std::deque<std::string> link_syms, link_paths;
    std::vector<std::vector<uint8_t>> link_blobs;
    std::vector<std::string> positional;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) usage(("missing value for " + a).c_str());
            return argv[++i];
        };
        if (a == "-o") out_bin = next();
        else if (a == "-r") out_refl = next();
        else if (a == "--nir") out_nir = next();
        else if (a == "--disasm") want_disasm = true;
        else if (a == "--bitcode") bitcode = true;
        else if (a == "--cache") {
            cache_dir = next();
            if (cache_dir.empty()) usage("expected a non-empty cache directory");
        }
        else if (a == "--vs-layout") vs_layout_path = next();
        else if (a == "--no-fp16") flags |= PLJ110NMC_FLAG_NO_FP16;
        else if (a == "--verify-sha") flags |= PLJ110NMC_FLAG_VERIFY_MTLB_SHA;
        else if (a == "--tier2-argbuf") flags |= PLJ110NMC_FLAG_TIER2_ARGBUF;
        else if (a == "--no-idvs") flags |= PLJ110NMC_FLAG_NO_IDVS;
        else if (a == "--depth") depth = parse_u32(next(), "depth format");
        else if (a == "--samples") samples = parse_u32(next(), "sample count");
        else if (a == "--color") {
            const std::string v = next();
            const size_t eq = v.find('=');
            if (eq == std::string::npos) usage("--color expects N=FORMAT");
            const uint32_t idx = parse_u32(v.substr(0, eq), "colour index");
            if (idx >= PLJ110NMC_MAX_COLOR_TARGETS) usage("colour index out of range");
            color[idx] = parse_u32(v.substr(eq + 1), "colour format");
        } else if (a == "--local-size") {
            const std::string v = next();
            if (std::sscanf(v.c_str(), "%u,%u,%u", &local[0], &local[1], &local[2]) != 3) usage("--local-size expects X,Y,Z");
        } else if (a == "--link") {
            const std::string v = next();
            const size_t eq = v.find('=');
            if (eq == std::string::npos) usage("--link expects SYM=FILE");
            link_syms.push_back(v.substr(0, eq));
            link_paths.push_back(v.substr(eq + 1));
        } else if (a == "-h" || a == "--help") usage(nullptr);
        else if (!a.empty() && a[0] == '-') usage(("unknown option " + a).c_str());
        else positional.push_back(a);
    }
    if (positional.size() != 2) usage("expected <file> <function>");

    std::vector<uint8_t> input;
    if (!read_file(positional[0], input)) {
        std::fprintf(stderr, "plj110nm_compile: cannot read %s\n", positional[0].c_str());
        return 1;
    }
    std::vector<uint8_t> vs_layout;
    if (!vs_layout_path.empty() && !read_file(vs_layout_path, vs_layout)) {
        std::fprintf(stderr, "plj110nm_compile: cannot read %s\n", vs_layout_path.c_str());
        return 1;
    }
    std::vector<PLJ110NmLinkedFunction> linked(link_syms.size());
    for (size_t i = 0; i < link_syms.size(); ++i) {
        link_blobs.emplace_back();
        if (!read_file(link_paths[i], link_blobs.back())) {
            std::fprintf(stderr, "plj110nm_compile: cannot read %s\n", link_paths[i].c_str());
            return 1;
        }
        linked[i].symbol_name = link_syms[i].c_str();
        linked[i].entry_name = link_syms[i].c_str();
        linked[i].metallib_bytes = link_blobs.back().data();
        linked[i].metallib_size = link_blobs.back().size();
    }

    PLJ110NmCompileRequest req{};
    if (bitcode) {
        req.bitcode_bytes = input.data();
        req.bitcode_size = input.size();
    } else {
        req.metallib_bytes = input.data();
        req.metallib_size = input.size();
    }
    req.function_name = positional[1].c_str();
    for (uint32_t i = 0; i < PLJ110NMC_MAX_COLOR_TARGETS; ++i) req.color_formats[i] = color[i];
    req.depth_format = depth;
    req.sample_count = samples;
    req.flags = flags | (out_nir.empty() ? 0u : static_cast<uint32_t>(PLJ110NMC_FLAG_CAPTURE_NIR)) |
                (want_disasm ? static_cast<uint32_t>(PLJ110NMC_FLAG_CAPTURE_DISASM) : 0u);
    req.local_size_override[0] = local[0];
    req.local_size_override[1] = local[1];
    req.local_size_override[2] = local[2];
    req.linked_functions = linked.empty() ? nullptr : linked.data();
    req.linked_function_count = static_cast<uint32_t>(linked.size());
    req.vs_varying_layout = vs_layout.empty() ? nullptr : vs_layout.data();
    req.vs_varying_layout_size = vs_layout.size();

    PLJ110NmCompiler *c = nullptr;
    if (plj110nm_compiler_create(PLJ110NMC_GPU_ID_MT6993, &c) != PLJ110NMC_OK || !c) {
        std::fprintf(stderr, "plj110nm_compile: compiler create failed\n");
        return 1;
    }
    PLJ110NmCache *cache = nullptr;
    if (!cache_dir.empty() && !open_user_cache(cache_dir.c_str(), &cache)) {
        plj110nm_compiler_destroy(c);
        return 1;
    }

    PLJ110NmCompileResult res{};
    PLJ110NmcCacheSource src = PLJ110NMC_CACHE_NONE;
    const PLJ110NmcStatus st = cache ? plj110nm_compile_cached(c, cache, &req, &res, &src) : plj110nm_compile(c, &req, &res);
    if (st != PLJ110NMC_OK || res.status != PLJ110NMC_OK) {
        std::fprintf(stderr, "plj110nm_compile: %s (%s): %s\n", plj110nm_status_string(st), plj110nm_status_name(st),
                     res.error_detail ? res.error_detail : "no detail");
        plj110nm_result_free(&res);
        if (cache) plj110nm_cache_close(cache);
        plj110nm_compiler_destroy(c);
        return 2;
    }

    int rc = 0;
    if (!out_bin.empty() && !write_file(out_bin, res.binary, res.binary_size)) {
        std::fprintf(stderr, "plj110nm_compile: cannot write %s\n", out_bin.c_str());
        rc = 1;
    }
    if (!out_nir.empty()) {
        const std::string nir = res.nir_text ? res.nir_text : "";
        if (!write_file(out_nir, nir.data(), nir.size())) {
            std::fprintf(stderr, "plj110nm_compile: cannot write %s\n", out_nir.c_str());
            rc = 1;
        }
    }
    const std::string refl = reflection_text(res.reflection);
    if (out_refl.empty()) {
        std::fwrite(refl.data(), 1, refl.size(), stdout);
    } else if (!write_file(out_refl, refl.data(), refl.size())) {
        std::fprintf(stderr, "plj110nm_compile: cannot write %s\n", out_refl.c_str());
        rc = 1;
    }
    if (want_disasm && res.disasm_text) std::fputs(res.disasm_text, stdout);
    std::fprintf(stderr, "plj110nm_compile: ok binary=%zu bytes stage=%s source=%s\n", res.binary_size,
                 stage_name(res.reflection.stage),
                 src == PLJ110NMC_CACHE_NONE ? "direct" : (src == PLJ110NMC_CACHE_COMPILED ? "compiled" : "cache"));

    plj110nm_result_free(&res);
    if (cache) plj110nm_cache_close(cache);
    plj110nm_compiler_destroy(c);
    return rc;
}

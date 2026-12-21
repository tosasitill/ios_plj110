// SPDX-License-Identifier: MIT
#pragma once

#include "air_to_nir/air_module.hpp"
#include "air_to_nir/air_to_nir_cabi.h"
#include "plj110nm_compiler.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace nm::air {

struct FuncConstBinding {
    uint32_t index = 0;
    uint32_t type = 0;
    uint32_t size = 0;
    uint8_t data[32] = {};
};

struct LinkedFunctionTarget {
    std::shared_ptr<AirModule> module;
    std::string entry_name;
    std::unordered_map<uint32_t, FuncConstBinding> func_constants;
    std::string stitched_symbol; // Non-empty when referencing a StitchGraphDef in LoweringOptions::stitched_functions
    bool is_empty_slot = false;  // True for sparse nil VFT slots
    // plj110nm_function_id of this target (0 = unknown: auto-resolved siblings and
    // stitched graphs). Runtime visible-function-table dispatch matches the id loaded
    // from the table buffer against these; id 0 targets are not dispatchable that way.
    uint64_t function_id = 0;
};

struct StitchArgDef {
    bool is_input = false;
    uint32_t index = 0;
};

struct StitchNodeDef {
    std::string callee_name;
    std::vector<StitchArgDef> args;
};

struct StitchGraphDef {
    std::string symbol_name;
    std::vector<StitchNodeDef> nodes;
    uint32_t output_node_index = 0;
    std::unordered_map<std::string, LinkedFunctionTarget> functions;
};

struct LoweringOptions {
    bool allow_fp16 = true;
    bool bindless = true;
    bool fs_desc_set_1 = false;
    bool single_sample = false;
    bool tier2_argbuf = false;
    bool capture_nir = false;
    bool capture_disasm = false;
    uint32_t raster_sample_count = 1u;
    uint32_t local_size_override[3] = {0, 0, 0};
    std::unordered_map<uint32_t, FuncConstBinding> func_constants;
    std::unordered_map<std::string, LinkedFunctionTarget> linked_functions;
    std::unordered_map<uint32_t, std::vector<LinkedFunctionTarget>> visible_function_tables;
    std::unordered_map<std::string, StitchGraphDef> stitched_functions;
    std::string standalone_stitch_symbol;
    uint32_t mtlb_function_count = 0; // Functions in the caller's MTLB (diagnostics only)
    // Render-pass tile kernel: colour attachment seed/writeback around the kernel body.
    // Masks name colour attachments; formats come from MaliCompileParams::color_formats
    // (injected by compile_air_entry_mali). Extent {0,0} = exact grid, no edge guard.
    uint32_t imageblock_seed_mask = 0;
    uint32_t imageblock_writeback_mask = 0;
    uint32_t imageblock_extent[2] = {0, 0};
    uint32_t imageblock_layers = 0;
    uint32_t imageblock_width = 0;  // 0 = local_size_override[0]
    uint32_t imageblock_height = 0; // 0 = local_size_override[1]
    uint32_t imageblock_color_formats[PLJ110NMC_MAX_COLOR_TARGETS] = {};
};

// Extracts the unmangled identifier from an Itanium C++ mangled symbol name:
//   "_Z16ColorConvert_f32Dv4_f"      -> "ColorConvert_f32"
//   "_ZN3PXG16ColorConvert_f32EDv4_f" -> "ColorConvert_f32"
// Returns an empty string if `sym` is not a recognized Itanium mangled name.
inline std::string extract_itanium_base_name(const std::string &sym) {
    if (sym.size() < 4 || sym[0] != '_' || sym[1] != 'Z') return {};
    size_t pos = 2;
    auto read_len_ident = [&](std::string &out) -> bool {
        if (pos >= sym.size() || sym[pos] < '1' || sym[pos] > '9') return false;
        size_t len = 0;
        while (pos < sym.size() && sym[pos] >= '0' && sym[pos] <= '9') {
            len = len * 10u + static_cast<size_t>(sym[pos] - '0');
            if (len > 4096u) return false;
            ++pos;
        }
        if (len == 0 || pos + len > sym.size()) return false;
        out.assign(sym, pos, len);
        pos += len;
        return true;
    };
    if (sym[pos] == 'N') {
        ++pos;
        // Skip optional CV/ref qualifiers (r, V, K, R, O)
        while (pos < sym.size() && (sym[pos] == 'r' || sym[pos] == 'V' || sym[pos] == 'K' ||
                                    sym[pos] == 'R' || sym[pos] == 'O')) {
            ++pos;
        }
        std::string last;
        for (int seg = 0; seg < 16 && pos < sym.size(); ++seg) {
            if (sym[pos] == 'E') return last;
            if (!read_len_ident(last)) return {};
        }
        return {};
    }
    std::string base;
    return read_len_ident(base) ? base : std::string{};
}

struct LoweredReflectionMeta {
    std::vector<NmAirBinding> bindings;
    std::vector<NmAirIoSlot> inputs;
    std::vector<NmAirIoSlot> outputs;
    std::vector<NmAirFuncConstInfo> func_constants;
    std::vector<NmAirInlineSamplerInfo> inline_samplers;
    std::unordered_map<uint32_t, uint32_t> output_compmask_by_slot;
    std::unordered_map<uint32_t, std::string> input_name_by_slot;
    std::unordered_map<uint32_t, std::string> output_name_by_slot;
    std::unordered_map<uint32_t, uint32_t> input_interp_by_slot;
    // [[threadgroup(N)]] -> byte offset inside the workgroup-local (WLS) area.
    std::unordered_map<uint32_t, uint32_t> threadgroup_offset_by_index;
    uint32_t dynamic_threadgroup_mask = 0; // [[threadgroup(N)]] sized at dispatch (setThreadgroupMemoryLength)
    uint32_t local_size[3] = {0, 0, 0};
    uint32_t fb_fetch_mask = 0;
    bool uses_bindless = false;
    bool uses_discard = false;
    bool uses_subgroups = false;
    bool uses_shared_mem = false;
    // Tile-kernel [[imageblock]] lowered to a workgroup-shared scratch area
    // (Mali has no cross-pixel tile addressing). With seed/writeback masks in
    // LoweringOptions the compiler prologue/epilogue move the colour
    // attachments (TEXTURE 120+i) through the scratch; without them the
    // scratch starts undefined (plain compute imageblock semantics).
    bool uses_imageblock_scratch = false;
    bool imageblock_explicit_layout = false;
    uint32_t imageblock_width = 0;
    uint32_t imageblock_height = 0;
    uint32_t imageblock_stride = 0;      // bytes per pixel per sample plane
    uint32_t imageblock_sample_count = 0;
    uint32_t imageblock_shared_offset = 0;
    uint32_t imageblock_color_mask = 0;  // implicit [[color(N)]] fields present
};

struct LoweringResult {
    NmAirStatus status = NM_AIR_OK;
    std::string error_detail;
    std::string nir_text;        // frontend NIR after generic canonicalization (pre-backend)
    std::string final_nir_text;  // NIR handed to the Panfrost backend
    std::string disasm_text;     // Panfrost (Valhall) disassembly
    std::vector<uint8_t> binary; // Mali v14 shader binary
    PLJ110NmReflection reflection{}; // scalar fields; table pointers stay null (see vectors below)
    std::vector<PLJ110NmBinding> bindings;
    std::vector<PLJ110NmSysval> sysvals;
    std::vector<PLJ110NmVarying> varyings;
    std::vector<PLJ110NmInlineSampler> inline_samplers;
    std::vector<PLJ110NmFuncConstInfo> func_constants;
    std::vector<uint32_t> fau_consts;
    std::vector<uint8_t> varying_layout; // VS: serialized pan_varying_layout
    LoweredReflectionMeta meta;          // frontend metadata (slot-level bindings, io names)
};

// Mali-specific compile parameters (render state / vertex descriptor) carried with a request.
struct MaliCompileParams {
    bool has_vertex_descriptor = false;
    PLJ110NmVertexDescriptor vertex_descriptor{};
    uint32_t color_formats[PLJ110NMC_MAX_COLOR_TARGETS] = {};
    uint32_t depth_format = 0;
    uint32_t stencil_format = 0;
    uint32_t sample_count = 0; // 0: take the raster sample count from the request flags
    bool no_idvs = false;
    std::vector<uint8_t> vs_varying_layout;
    bool is_blend = false; // blend shader: Panfrost is_blend (PanVK pan_compile_inputs.is_blend)
    bool blend_descriptors = false; // fragment: outputs through blend_pan, descriptors from FAU (PLJ110NMC_FLAG_BLEND_DESCRIPTORS)
};

// Encodes Apple AIR !air.function_constants type strings (e.g. "bool", "uchar4", "uint4",
// "half2", "packed_float3") into NM_AIR_FC_MAKE_TYPE(base, comps).
inline uint32_t encode_air_fc_type_str(const std::string &raw) {
    std::string s = raw;
    if (s.rfind("packed_", 0) == 0) s.erase(0, 7);
    uint32_t comps = 1u;
    if (!s.empty() && s.back() >= '2' && s.back() <= '4') {
        comps = static_cast<uint32_t>(s.back() - '0');
        s.pop_back();
    }
    uint32_t base = NM_AIR_FC_FLOAT;
    if (s == "bool") base = NM_AIR_FC_BOOL;
    else if (s == "char" || s == "int8_t") base = NM_AIR_FC_INT8;
    else if (s == "uchar" || s == "uint8_t") base = NM_AIR_FC_UINT8;
    else if (s == "short" || s == "int16_t") base = NM_AIR_FC_INT16;
    else if (s == "ushort" || s == "uint16_t") base = NM_AIR_FC_UINT16;
    else if (s == "int" || s == "int32_t") base = NM_AIR_FC_INT32;
    else if (s == "uint" || s == "uint32_t") base = NM_AIR_FC_UINT32;
    else if (s == "long" || s == "int64_t") base = NM_AIR_FC_INT64;
    else if (s == "ulong" || s == "uint64_t") base = NM_AIR_FC_UINT64;
    else if (s == "bfloat") base = NM_AIR_FC_BFLOAT;
    else if (s == "half") base = NM_AIR_FC_HALF;
    else if (s == "float") base = NM_AIR_FC_FLOAT;
    return NM_AIR_FC_MAKE_TYPE(base, comps);
}

// NIR complexity budget (blocks x SSA defs) applied before handing a shader to the backend
// register allocator.  Inherited from NativeMetal's IR3 spill-matrix guard (which protected
// ir3_spill's O(blocks*defs) distance matrix); the Bifrost/Valhall RA has the same quadratic
// liveness footprint, so the same stage-aware limits are kept as a memory-safety bound.
inline constexpr uint64_t kPreBackendBlockDefLimit = 128000000ull;
inline constexpr uint64_t kPostLowerBlockDefLimit = 16777216ull;
inline constexpr uint64_t kGfxPreBackendBlockDefLimit = 384000000ull;
inline constexpr uint64_t kGfxPostLowerBlockDefLimit = 256000000ull;

inline constexpr uint64_t nir_complexity_limit_for_stage(bool is_compute, bool is_post_lower) noexcept {
    if (is_compute) return is_post_lower ? kPostLowerBlockDefLimit : kPreBackendBlockDefLimit;
    return is_post_lower ? kGfxPostLowerBlockDefLimit : kGfxPreBackendBlockDefLimit;
}

inline bool nir_complexity_exceeds_budget(uint64_t num_blocks, uint64_t num_defs, uint64_t limit) noexcept {
    if (limit == 0u || num_blocks == 0u || num_defs == 0u) return false;
    return num_defs > (limit / num_blocks);
}

// Compiles a parsed AirModule entry function through Mesa NIR -> Panfrost (Valhall, arch 14).
LoweringResult compile_air_entry_mali(const AirModule &mod,
                                      const AirEntryPointMeta &entry,
                                      const LoweringOptions &opts,
                                      const MaliCompileParams &params);

} // namespace nm::air

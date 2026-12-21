// SPDX-License-Identifier: MIT
// AIR -> NIR -> Panfrost (Valhall, arch 14) pipeline for Mali v14 (MT6993).
// Replaces NativeMetal's ir3_pipeline.cpp.  Order follows Panfrost's contract
// (src/panfrost/compiler/pan_compiler.h):
//   1. frontend NIR + generic canonicalization (this file)
//   2. driver-specific early lowering: buffers -> FAU global addresses, vertex pulling,
//      bindless images -> Panfrost image intrinsics (mali_nir_passes.c)
//   3. pan_preprocess_nir()
//   4. (descriptor lowering: not needed, the frontend already emits pan_res_handle()s)
//   5. pan_postprocess_nir()
//   6. sysval lowering to FAU (the only thing allowed between postprocess and compile)
//   7. pan_shader_compile()
#include "air_to_nir_internal.hpp"
#include "air_to_nir/mtlb_parser.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "util/u_dynarray.h"
extern "C" {
#include "panfrost/model/pan_model.h"
}

namespace nm::air {

namespace {

std::string nir_to_string(nir_shader *s) {
    char *buf = nullptr;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (!f) return {};
    nir_print_shader(s, f);
    std::fclose(f);
    std::string out(buf ? buf : "", len);
    std::free(buf);
    return out;
}

std::string disasm_to_string(const uint8_t *code, size_t size, uint64_t gpu_id, bool verbose) {
    char *buf = nullptr;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (!f) return {};
    pan_disassemble(f, code, size, gpu_id, verbose);
    std::fclose(f);
    std::string out(buf ? buf : "", len);
    std::free(buf);
    return out;
}

uint32_t stage_to_plj110(AirStage st) {
    switch (st) {
        case AirStage::Vertex:   return PLJ110NMC_STAGE_VERTEX;
        case AirStage::Fragment: return PLJ110NMC_STAGE_FRAGMENT;
        default:                 return PLJ110NMC_STAGE_COMPUTE;
    }
}

void copy_name(char *dst, size_t cap, const std::string &s) {
    std::snprintf(dst, cap, "%s", s.c_str());
}

// A read-only buffer load may be reordered when nothing in the shader writes memory.
void promote_readonly_loads(nir_shader *nir) {
    bool has_write = false;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                switch (nir_instr_as_intrinsic(instr)->intrinsic) {
                    case nir_intrinsic_store_ssbo:
                    case nir_intrinsic_ssbo_atomic:
                    case nir_intrinsic_ssbo_atomic_swap:
                    case nir_intrinsic_store_global:
                    case nir_intrinsic_global_atomic:
                    case nir_intrinsic_global_atomic_swap:
                    case nir_intrinsic_image_store:
                    case nir_intrinsic_image_atomic:
                    case nir_intrinsic_image_atomic_swap:
                    case nir_intrinsic_bindless_image_store:
                    case nir_intrinsic_bindless_image_atomic:
                    case nir_intrinsic_bindless_image_atomic_swap:
                        has_write = true;
                        break;
                    default:
                        break;
                }
            }
        }
    }
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic != nir_intrinsic_load_ssbo && intr->intrinsic != nir_intrinsic_load_global)
                    continue;
                unsigned acc = static_cast<unsigned>(nir_intrinsic_access(intr));
                if (!has_write) acc |= ACCESS_NON_WRITEABLE;
                if (acc & ACCESS_NON_WRITEABLE) acc |= ACCESS_CAN_REORDER;
                nir_intrinsic_set_access(intr, static_cast<enum gl_access_qualifier>(acc));
            }
        }
    }
}

bool count_ssa_def_cb(nir_def *def, void *state) {
    (void)def;
    (*static_cast<uint64_t *>(state))++;
    return true;
}

bool exceeds_complexity_budget(const nir_shader *nir, uint64_t limit, const char *phase, std::string &detail) {
    nir_foreach_function_impl(impl, nir) {
        uint64_t nblocks = 0u, ndefs = 0u;
        nir_foreach_block(block, impl) {
            ++nblocks;
            nir_foreach_instr(instr, block) nir_foreach_def(instr, count_ssa_def_cb, &ndefs);
        }
        if (nir_complexity_exceeds_budget(nblocks, ndefs, limit)) {
            detail = std::string("NIR complexity budget exceeded before Valhall RA (") + phase +
                     ", blocks=" + std::to_string(nblocks) + ", defs=" + std::to_string(ndefs) +
                     ", limit=" + std::to_string(limit) + ")";
            return true;
        }
    }
    return false;
}

void opt_loop(nir_shader *nir, int max_iter) {
    nir_opt_peephole_select_options peephole_opts{};
    peephole_opts.limit = 16;
    peephole_opts.indirect_load_ok = true;
    peephole_opts.expensive_alu_ok = true;
    for (int iter = 0; iter < max_iter; ++iter) {
        bool progress = false;
        progress |= nir_opt_copy_prop(nir);
        progress |= nir_opt_constant_folding(nir);
        progress |= nir_opt_algebraic(nir);
        progress |= nir_opt_peephole_select(nir, &peephole_opts);
        progress |= nir_opt_intrinsics(nir);
        progress |= nir_opt_shrink_vectors(nir, false);
        progress |= nir_opt_dce(nir);
        progress |= nir_opt_cse(nir);
        progress |= nir_opt_dead_cf(nir);
        progress |= nir_opt_if(nir, nir_opt_if_optimize_phi_true_false);
        progress |= nir_opt_remove_phis(nir);
        progress |= nir_opt_undef(nir);
        if (!progress) break;
    }
}

void lower_locals(nir_shader *nir) {
    nir_opt_deref(nir);
    nir_opt_copy_prop_vars(nir);
    nir_opt_dead_write_vars(nir);
    nir_split_var_copies(nir);
    nir_lower_var_copies(nir);
    nir_opt_combine_stores(nir, nir_var_function_temp);
    nir_lower_vars_to_ssa(nir);
    nir_remove_dead_variables(nir, nir_var_function_temp, nullptr);
}

// Generic (backend-independent) canonicalization of the frontend NIR.
bool run_frontend_nir_passes(nir_shader *nir, std::string &budget_err) {
    promote_readonly_loads(nir);
    nir_lower_global_vars_to_local(nir);
    nir_opt_deref(nir);
    nir_opt_find_array_copies(nir);
    nir_opt_copy_prop_vars(nir);
    nir_opt_dead_write_vars(nir);
    nir_split_var_copies(nir);
    nir_lower_var_copies(nir);
    nir_opt_copy_prop_vars(nir);
    nir_opt_combine_stores(nir, nir_var_all);
    nir_lower_vars_to_ssa(nir);
    nir_remove_dead_variables(nir, nir_var_function_temp, nullptr);

    nir_lower_system_values(nir);
    if (nir->info.stage == MESA_SHADER_COMPUTE) {
        nir_lower_compute_system_values_options cs_opts{};
        cs_opts.has_base_workgroup_id = true;
        nir_lower_compute_system_values(nir, &cs_opts);
    }

    const uint64_t pre_limit = nir_complexity_limit_for_stage(nir->info.stage == MESA_SHADER_COMPUTE, false);
    for (int iter = 0; iter < 8; ++iter) {
        bool progress = false;
        opt_loop(nir, 1);
        if (nir_opt_loop(nir)) {
            progress = true;
            nir_opt_copy_prop(nir);
            nir_opt_dce(nir);
        }
        if (nir_opt_loop_unroll(nir)) {
            progress = true;
            nir_opt_constant_folding(nir);
            lower_locals(nir);
            if (exceeds_complexity_budget(nir, pre_limit, "post-unroll", budget_err)) return false;
        }
        progress |= nir_opt_copy_prop(nir);
        progress |= nir_opt_constant_folding(nir);
        progress |= nir_opt_algebraic(nir);
        progress |= nir_opt_dce(nir);
        if (!progress) break;
    }
    opt_loop(nir, 8);

    // Runtime-indexed local arrays (<= 128 elements) -> if/else trees (keeps them in registers;
    // Panfrost would otherwise spill them to TLS scratch).
    if (!exec_list_is_empty(&nir_shader_get_entrypoint(nir)->locals)) {
        if (nir_lower_indirect_derefs_to_if_else_trees(nir, nir_var_function_temp, 128)) {
            lower_locals(nir);
            opt_loop(nir, 4);
        }
    }
    promote_readonly_loads(nir);
    if (exceeds_complexity_budget(nir, pre_limit, "pre-backend", budget_err)) return false;
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    return true;
}

// MTLPixelFormat -> output class: 0 = float/normalized, 1 = sint, 2 = uint, -1 = unknown.
int mtl_pixel_format_class(uint32_t f) {
    switch (f) {
        case 13: case 23: case 33: case 53: case 63: case 73: case 91: case 103: case 113: case 123:
            return 2;
        case 14: case 24: case 34: case 54: case 64: case 74: case 104: case 114: case 124:
            return 1;
        case 1: case 10: case 11: case 12: case 20: case 22: case 25: case 30: case 31: case 32:
        case 40: case 41: case 42: case 43: case 55: case 60: case 62: case 65: case 70: case 71:
        case 72: case 80: case 81: case 90: case 92: case 93: case 94: case 105: case 110: case 112:
        case 115: case 125: case 552: case 553: case 554: case 555:
            return 0;
        default:
            return -1;
    }
}

struct FsOutputScan {
    uint32_t written_mask = 0;
    nir_alu_type type[8] = {};
    uint32_t ncomps[8] = {};
};

FsOutputScan scan_fs_outputs(nir_shader *nir) {
    FsOutputScan r;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic != nir_intrinsic_store_output) continue;
                const nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
                if (sem.location < FRAG_RESULT_DATA0 || sem.location >= FRAG_RESULT_DATA0 + 8) continue;
                const unsigned rt = sem.location - FRAG_RESULT_DATA0 + (sem.dual_source_blend_index ? 1 : 0);
                if (rt >= 8) continue;
                r.written_mask |= 1u << rt;
                r.type[rt] = nir_intrinsic_src_type(intr);
                const unsigned nc = nir_intrinsic_component(intr) + intr->src[0].ssa->num_components;
                r.ncomps[rt] = std::max(r.ncomps[rt], nc);
            }
        }
    }
    return r;
}

uint32_t scan_fau_words(nir_shader *nir) {
    uint32_t words = 0;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic != nir_intrinsic_load_push_constant) continue;
                if (!nir_src_is_const(intr->src[0])) continue;
                const uint32_t off = nir_src_as_uint(intr->src[0]);
                const uint32_t bytes = intr->def.num_components * intr->def.bit_size / 8u;
                words = std::max(words, (off + bytes + 3u) / 4u);
            }
        }
    }
    return words;
}

bool has_dynamic_push_constant(nir_shader *nir) {
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
                if (intr->intrinsic == nir_intrinsic_load_push_constant && !nir_src_is_const(intr->src[0]))
                    return true;
            }
        }
    }
    return false;
}

struct VsVaryingTag {
    uint32_t slot;
    char name[64];
};

struct VsVaryingTrailerHeader {
    uint32_t magic;
    uint32_t count;
};

static constexpr uint32_t kVaryingLinkMagic = 0x4C563958u; // "PLJ110VL"

void remap_fs_varyings_to_vs(nir_shader *nir,
                             LoweredReflectionMeta &meta,
                             const std::unordered_map<std::string, uint32_t> &vs_slot_by_name) {
    if (vs_slot_by_name.empty()) return;
    std::unordered_map<uint32_t, uint32_t> remap;
    for (const auto &kv : meta.input_name_by_slot) {
        const uint32_t fs_slot = kv.first;
        if (fs_slot < VARYING_SLOT_VAR0 || fs_slot >= VARYING_SLOT_VAR0 + 32u) continue;
        // Explicit [[user(locnN)]] bindings already carry their fixed slot; auto-allocated
        // [[stage_in]] struct fields (e.g. "generated(...)") must match the VS by tag name.
        if (kv.second.rfind("user(locn", 0) == 0) continue;
        auto it = vs_slot_by_name.find(kv.second);
        if (it != vs_slot_by_name.end() && it->second != fs_slot) {
            remap[fs_slot] = it->second;
        }
    }
    if (remap.empty()) return;

    nir_function_impl *impl = nir_shader_get_entrypoint(nir);
    nir_foreach_block(block, impl) {
        nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic) continue;
            nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
            if (intrin->intrinsic != nir_intrinsic_load_interpolated_input &&
                intrin->intrinsic != nir_intrinsic_load_input) {
                continue;
            }
            nir_io_semantics sem = nir_intrinsic_io_semantics(intrin);
            auto it = remap.find(sem.location);
            if (it == remap.end()) continue;
            const uint32_t new_slot = it->second;
            sem.location = new_slot;
            nir_intrinsic_set_io_semantics(intrin, sem);
            if (new_slot >= VARYING_SLOT_VAR0 && new_slot < VARYING_SLOT_VAR0 + 32u) {
                nir_intrinsic_set_base(intrin, static_cast<int>(new_slot - VARYING_SLOT_VAR0));
            }
        }
    }
    std::unordered_map<uint32_t, uint32_t> new_interp;
    for (const auto &kv : meta.input_interp_by_slot) {
        auto it = remap.find(kv.first);
        new_interp[it != remap.end() ? it->second : kv.first] = kv.second;
    }
    meta.input_interp_by_slot = std::move(new_interp);

    std::unordered_map<uint32_t, std::string> new_names;
    for (const auto &kv : meta.input_name_by_slot) {
        auto it = remap.find(kv.first);
        new_names[it != remap.end() ? it->second : kv.first] = kv.second;
    }
    meta.input_name_by_slot = std::move(new_names);

    nir_shader_gather_info(nir, impl);
}

LoweringResult fail_result(LoweringResult &&res, NmAirStatus st, std::string msg) {
    res.status = st;
    res.error_detail = std::move(msg);
    return std::move(res);
}

} // namespace

LoweringResult compile_air_entry_mali(const AirModule &mod,
                                      const AirEntryPointMeta &entry,
                                      const LoweringOptions &opts_in,
                                      const MaliCompileParams &params) {
    LoweringResult res;
    const BackendTarget &target = mali_v14_target();

    if (entry.stage != AirStage::Vertex && entry.stage != AirStage::Fragment && entry.stage != AirStage::Compute) {
        return fail_result(std::move(res), NM_AIR_ERR_UNSUPPORTED_STAGE,
                           "only vertex, fragment and compute entry points are supported on Mali v14 "
                           "(visible/intersection/mesh/object/tile stages are honest-unsupported)");
    }

    LoweringOptions opts = opts_in;
    opts.bindless = true; // textures/samplers/images use pan_res_handle() handles
    for (uint32_t i = 0; i < PLJ110NMC_MAX_COLOR_TARGETS; ++i)
        opts.imageblock_color_formats[i] = params.color_formats[i];

    NirBuildOutput built = lower_air_to_nir(target, mod, entry, opts);
    if (built.status != NM_AIR_OK || !built.nir) {
        if (built.nir) ralloc_free(built.nir);
        return fail_result(std::move(res), built.status != NM_AIR_OK ? built.status : NM_AIR_ERR_NIR_LOWERING_FAILED,
                           built.error_detail);
    }
    return compile_nir_mali(built.nir, entry.stage, std::move(built.meta), opts, params);
}

// Empty-binary triage (514: pyramid_downsample): how many memory stores, image stores and atomics a shader
// still has, so the failure says at which stage its side effects vanished.
struct SideEffectCounts {
    unsigned stores = 0, images = 0, atomics = 0, instrs = 0;
    bool none() const { return stores == 0 && images == 0 && atomics == 0; }
};

static SideEffectCounts count_side_effects(nir_shader *nir) {
    SideEffectCounts c;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                ++c.instrs;
                if (instr->type != nir_instr_type_intrinsic) continue;
                const char *n = nir_intrinsic_infos[nir_instr_as_intrinsic(instr)->intrinsic].name;
                if (std::strstr(n, "atomic")) ++c.atomics;
                else if (std::strstr(n, "image") && std::strstr(n, "store")) ++c.images;
                else if (!std::strncmp(n, "store_", 6)) ++c.stores;
            }
        }
    }
    return c;
}

// Valhall v9..v14 NOP.end (kraid isa-v9-v14.xml: dest_width=none, opcode1=NOP, class N0, flow=end; Mesa
// valhall/test/assembler-cases.txt "00 00 00 00 00 c0 00 78 NOP.end"), zero-padded to the 128-byte program
// alignment the Valhall/kraid packers use. The backend leaves side-effect-free programs empty so PanVK can omit
// them; the NativeMetal runtime always binds a program, so a compute kernel with no remaining side effects gets
// this terminal NOP instead of failing the whole pipeline.
static std::vector<uint8_t> valhall_noop_program() {
    std::vector<uint8_t> p(128, 0);
    const uint64_t nop_end = 0x7800C00000000000ull;
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(nop_end >> (8 * i));
    return p;
}

static std::string side_effect_census(nir_shader *nir) {
    unsigned stores = 0, images = 0, atomics = 0, instrs = 0;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                ++instrs;
                if (instr->type != nir_instr_type_intrinsic) continue;
                const char *n = nir_intrinsic_infos[nir_instr_as_intrinsic(instr)->intrinsic].name;
                if (std::strstr(n, "atomic")) ++atomics;
                else if (std::strstr(n, "image") && std::strstr(n, "store")) ++images;
                else if (!std::strncmp(n, "store_", 6)) ++stores;
            }
        }
    }
    return "stores=" + std::to_string(stores) + " image_stores=" + std::to_string(images) +
           " atomics=" + std::to_string(atomics) + " instrs=" + std::to_string(instrs);
}

LoweringResult compile_nir_mali(nir_shader *nir_in, AirStage stage, LoweredReflectionMeta &&meta,
                                const LoweringOptions &opts, const MaliCompileParams &params) {
    LoweringResult res;
    const BackendTarget &target = mali_v14_target();
    nir_shader *nir = nir_in;
    struct EntryStage { AirStage stage; } entry{stage};
    res.meta = std::move(meta);
    struct NirGuard {
        nir_shader *&n;
        ~NirGuard() { if (n) ralloc_free(n); }
    } guard{nir};

    nir_validate_shader(nir, "air-to-nir raw");
    const std::string census_raw = side_effect_census(nir);
    std::string budget_err;
    if (!run_frontend_nir_passes(nir, budget_err))
        return fail_result(std::move(res), NM_AIR_ERR_IR3_COMPILE_FAILED, budget_err);
    nir_validate_shader(nir, "air-to-nir post-frontend");
    const std::string census_front = side_effect_census(nir);
    if (opts.capture_nir) res.nir_text = nir_to_string(nir);

    // ---- driver-specific early lowering ------------------------------------------------
    char err[512] = {0};
    nm_mali_buffer_usage bufu{};
    if (!nm_mali_lower_buffers_to_global(nir, &bufu, err, sizeof(err)))
        return fail_result(std::move(res), NM_AIR_ERR_UNSUPPORTED_OPCODE, err);
    uint32_t attribs_used = 0, vbufs_used = 0;
    if (entry.stage == AirStage::Vertex) {
        nm_mali_vertex_desc vd{};
        const nm_mali_vertex_desc *vdp = nullptr;
        if (params.has_vertex_descriptor) {
            vd.attrib_mask = params.vertex_descriptor.attribute_mask;
            vd.layout_mask = params.vertex_descriptor.layout_mask;
            for (unsigned i = 0; i < NM_MALI_MAX_VERTEX_ATTRIBS; ++i) {
                vd.attribs[i].format = params.vertex_descriptor.attributes[i].format;
                vd.attribs[i].offset = params.vertex_descriptor.attributes[i].offset;
                vd.attribs[i].buffer_index = params.vertex_descriptor.attributes[i].buffer_index;
                vd.layouts[i].stride = params.vertex_descriptor.layouts[i].stride;
                vd.layouts[i].step_function = params.vertex_descriptor.layouts[i].step_function;
                vd.layouts[i].step_rate = params.vertex_descriptor.layouts[i].step_rate;
            }
            vdp = &vd;
        }
        if (!nm_mali_lower_vertex_pulling(nir, vdp, &attribs_used, &vbufs_used, err, sizeof(err)))
            return fail_result(std::move(res), static_cast<NmAirStatus>(PLJ110NMC_ERR_VERTEX_DESCRIPTOR), err);
        bufu.addr_mask |= vbufs_used;
    }
    nm_mali_lower_bindless_images(nir);
    const bool uses_dummy_sampler = nm_mali_add_dummy_samplers(nir, mali::kSamplerTable);
    nm_mali_lower_num_subgroups(nir, target.subgroup_size);
    if (const char *bad = nm_mali_find_unsupported(nir)) {
        return fail_result(std::move(res), NM_AIR_ERR_UNSUPPORTED_INTRINSIC,
                           std::string("intrinsic '") + bad + "' cannot be lowered for Mali v14");
    }
    opt_loop(nir, 4);
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

    // Fragment output vs. attachment format checks.
    FsOutputScan fso{};
    if (entry.stage == AirStage::Fragment) {
        fso = scan_fs_outputs(nir);
        for (unsigned rt = 0; rt < 8; ++rt) {
            if (!(fso.written_mask & (1u << rt))) continue;
            const uint32_t fmt = params.color_formats[rt];
            if (fmt == 0) continue; // Metal discards writes to unbound attachments
            const int cls = mtl_pixel_format_class(fmt);
            if (cls < 0) {
                return fail_result(std::move(res), static_cast<NmAirStatus>(PLJ110NMC_ERR_ATTACHMENT_FORMAT),
                                   "color attachment " + std::to_string(rt) + ": MTLPixelFormat " +
                                       std::to_string(fmt) + " is not a supported color render target format");
            }
            const nir_alu_type base = nir_alu_type_get_base_type(fso.type[rt]);
            const int out_cls = (base == nir_type_float) ? 0 : (base == nir_type_int ? 1 : 2);
            if (out_cls != cls && !(cls == 0 && base == nir_type_invalid)) {
                static const char *kCls[3] = {"float/normalized", "signed integer", "unsigned integer"};
                return fail_result(std::move(res), static_cast<NmAirStatus>(PLJ110NMC_ERR_ATTACHMENT_FORMAT),
                                   "[[color(" + std::to_string(rt) + ")]] writes a " + kCls[out_cls] +
                                       " value but attachment MTLPixelFormat " + std::to_string(fmt) + " is " +
                                       kCls[cls]);
            }
        }
    }

    // ---- Panfrost pipeline ----------------------------------------------------------------
    if (params.blend_descriptors) {
        if (entry.stage != AirStage::Fragment)
            return fail_result(std::move(res), NM_AIR_ERR_INVALID_ARGUMENT, "blend descriptors are a fragment-stage option");
        nm_mali_lower_blend_descriptors(nir); // PanVK panvk_vX_shader.c:1554-1557
    }
    pan_preprocess_nir(nir, target.arch);

    const struct pan_model *model = pan_get_model(target.gpu_id, 0, 1, 0);
    pan_compile_inputs inputs{};
    inputs.arch = target.arch;
    inputs.model = model;
    inputs.no_idvs = params.no_idvs;
    inputs.is_blend = params.is_blend;

    bool allow_merge = false;
    if (entry.stage == AirStage::Compute && !res.meta.uses_imageblock_scratch)
        allow_merge = nm_mali_prepare_merge_workgroups(nir, target.arch);

    pan_varying_layout vs_layout{};
    pan_varying_layout fs_link_layout{};
    std::unordered_map<std::string, uint32_t> vs_slot_by_name;
    if (entry.stage == AirStage::Vertex) {
        pan_varying_collect_formats(&vs_layout, nir, target.arch);
        pan_build_varying_layout_compact(&vs_layout, nir, target.arch);
        inputs.varying_layout = &vs_layout;
    } else if (entry.stage == AirStage::Fragment && !params.vs_varying_layout.empty()) {
        if (params.vs_varying_layout.size() < sizeof(pan_varying_layout)) {
            return fail_result(std::move(res), NM_AIR_ERR_INVALID_ARGUMENT,
                               "vs_varying_layout blob has the wrong size for this compiler revision");
        }
        std::memcpy(&fs_link_layout, params.vs_varying_layout.data(), sizeof(fs_link_layout));
        const size_t extra = params.vs_varying_layout.size() - sizeof(pan_varying_layout);
        if (extra != 0) {
            if (extra < sizeof(VsVaryingTrailerHeader)) {
                return fail_result(std::move(res), NM_AIR_ERR_INVALID_ARGUMENT,
                                   "vs_varying_layout trailer is truncated");
            }
            VsVaryingTrailerHeader hdr{};
            std::memcpy(&hdr, params.vs_varying_layout.data() + sizeof(pan_varying_layout), sizeof(hdr));
            if (hdr.magic != kVaryingLinkMagic || hdr.count > 32u ||
                extra != sizeof(VsVaryingTrailerHeader) + static_cast<size_t>(hdr.count) * sizeof(VsVaryingTag)) {
                return fail_result(std::move(res), NM_AIR_ERR_INVALID_ARGUMENT,
                                   "vs_varying_layout trailer is malformed");
            }
            const uint8_t *tag_ptr =
                params.vs_varying_layout.data() + sizeof(pan_varying_layout) + sizeof(VsVaryingTrailerHeader);
            for (uint32_t ti = 0; ti < hdr.count; ++ti) {
                VsVaryingTag tag{};
                std::memcpy(&tag, tag_ptr + ti * sizeof(VsVaryingTag), sizeof(tag));
                tag.name[sizeof(tag.name) - 1] = '\0';
                if (tag.name[0] != '\0') vs_slot_by_name[tag.name] = tag.slot;
            }
        }
        remap_fs_varyings_to_vs(nir, res.meta, vs_slot_by_name);
        inputs.varying_layout = &fs_link_layout;
    }

    uint32_t sysval_mask = 0;
    if (target.arch == 14 && entry.stage == AirStage::Vertex && !params.no_idvs &&
        nm_mali_guard_padded_vertices(nir))
        sysval_mask |= 1u << NM_MALI_SYSVAL_VERTEX_LIMIT;

    pan_shader_info info{};
    pan_postprocess_nir(nir, &inputs, &info);

    nm_mali_lower_sysvals(nir, &sysval_mask);
    if (has_dynamic_push_constant(nir)) {
        return fail_result(std::move(res), static_cast<NmAirStatus>(PLJ110NMC_ERR_RESOURCE_LIMIT),
                           "dynamically indexed push-uniform (FAU) access is not supported");
    }
    const uint32_t fau_words = scan_fau_words(nir);
    if (fau_words > 256u) {
        return fail_result(std::move(res), static_cast<NmAirStatus>(PLJ110NMC_ERR_RESOURCE_LIMIT),
                           "FAU usage of " + std::to_string(fau_words) + " words exceeds the 256-word (128 slot) limit");
    }
    inputs.fau.reserved = fau_words;
    // A blend shader runs on the calling fragment shader's FAU, so constants promoted into its FAU would read the
    // fragment's words (524: the LD_TILE conversion and BLEND descriptor of every blend shader came from the
    // fragment's buffer addresses). PanVK get_blend_shader (panvk_vX_blend.c:92-97) leaves promote_immediates off.
    inputs.fau.promote_immediates = !params.is_blend && fau_words + 8u <= PAN_MAX_PUSH;

    {
        const uint64_t post_limit = nir_complexity_limit_for_stage(entry.stage == AirStage::Compute, true);
        std::string e;
        if (exceeds_complexity_budget(nir, post_limit, "post-lowering", e))
            return fail_result(std::move(res), NM_AIR_ERR_IR3_COMPILE_FAILED, e);
    }
    if (opts.capture_nir) res.final_nir_text = nir_to_string(nir);

    const std::string census_back = side_effect_census(nir);
    util_dynarray binary;
    util_dynarray_init(&binary, nullptr);
    pan_shader_compile(nir, &inputs, &binary, &info);
    const size_t bin_size = util_dynarray_num_elements(&binary, uint8_t);
    if (bin_size == 0) {
        util_dynarray_fini(&binary);
        // 514/538/540/542 pyramid_downsample (mediaserverd): a function-constant specialization whose NIR has no
        // side effects left. Only a compute kernel with nothing observable may become a no-op; anything else (or
        // a shader that still had stores) keeps failing so a real lowering bug is not hidden.
        if (entry.stage == AirStage::Compute && target.arch >= 9 && target.arch <= 14 &&
            count_side_effects(nir).none()) {
            res.binary = valhall_noop_program();
        } else {
            return fail_result(std::move(res), NM_AIR_ERR_IR3_COMPILE_FAILED,
                               "Panfrost backend produced an empty binary (raw: " + census_raw + "; post-frontend: " +
                                   census_front + "; pre-backend: " + census_back + ")");
        }
    } else {
        const uint8_t *bin_ptr = static_cast<const uint8_t *>(binary.data);
        res.binary.assign(bin_ptr, bin_ptr + bin_size);
        util_dynarray_fini(&binary);
    }
    if (opts.capture_disasm) res.disasm_text = disasm_to_string(res.binary.data(), res.binary.size(), target.gpu_id, false);

    // ---- reflection -----------------------------------------------------------------------
    PLJ110NmReflection &r = res.reflection;
    r.gpu_id = target.gpu_id;
    r.arch = target.arch;
    r.stage = stage_to_plj110(entry.stage);
    r.binary_size = static_cast<uint32_t>(res.binary.size());
    sha256_bytes(res.binary.data(), res.binary.size(), r.binary_sha256);
    r.work_reg_count = info.work_reg_count;
    r.tls_size = info.tls_size;
    r.wls_size = info.wls_size;
    for (int i = 0; i < 3; ++i) r.local_size[i] = res.meta.local_size[i];
    r.subgroup_size = pan_subgroup_size(target.arch);
    r.preload = info.preload;
    r.texture_table = mali::kTextureTable;
    r.sampler_table = mali::kSamplerTable;
    r.buffer_addr_mask = bufu.addr_mask;
    r.buffer_len_mask = bufu.len_mask;
    r.fau_words = info.fau.count;
    r.fau_const_offset = info.fau.reserved;
    for (unsigned w = info.fau.reserved; w < info.fau.count && w < PAN_MAX_PUSH; ++w) {
        if (BITSET_TEST(info.fau.is_const, w)) res.fau_consts.push_back(info.fau.words[w].constant);
        else res.fau_consts.push_back(0u);
    }
    r.fau_const_count = static_cast<uint32_t>(res.fau_consts.size());

    uint32_t flags = 0;
    if (info.contains_barrier) flags |= PLJ110NMC_REFL_CONTAINS_BARRIER;
    if (info.writes_global) flags |= PLJ110NMC_REFL_WRITES_GLOBAL;
    if (info.ftz_fp16) flags |= PLJ110NMC_REFL_FTZ_FP16;
    if (info.ftz_fp32) flags |= PLJ110NMC_REFL_FTZ_FP32;
    if (res.meta.uses_subgroups) flags |= PLJ110NMC_REFL_USES_SUBGROUPS;
    if (info.bifrost.uses_flat_shading) flags |= PLJ110NMC_REFL_USES_FLAT_SHADING;
    if (nir->info.bit_sizes_float & 16) flags |= PLJ110NMC_REFL_USES_FP16;
    if (entry.stage == AirStage::Compute) {
        if (nir->info.workgroup_size_variable) flags |= PLJ110NMC_REFL_WG_SIZE_VARIABLE;
        if (allow_merge) flags |= PLJ110NMC_REFL_ALLOW_MERGE_WG;
    } else if (entry.stage == AirStage::Fragment) {
        if (info.fs.can_discard) flags |= PLJ110NMC_REFL_CAN_DISCARD;
        if (info.fs.writes_depth) flags |= PLJ110NMC_REFL_WRITES_DEPTH;
        if (info.fs.writes_stencil) flags |= PLJ110NMC_REFL_WRITES_STENCIL;
        if (info.fs.writes_coverage) flags |= PLJ110NMC_REFL_WRITES_SAMPLE_MASK;
        if (info.fs.reads_frag_coord) flags |= PLJ110NMC_REFL_READS_FRAG_COORD;
        if (info.fs.reads_face) flags |= PLJ110NMC_REFL_READS_FACE;
        if (info.fs.reads_point_coord) flags |= PLJ110NMC_REFL_READS_POINT_COORD;
        if (info.fs.reads_primitive_id) flags |= PLJ110NMC_REFL_READS_PRIMITIVE_ID;
        if (info.fs.sample_shading) flags |= PLJ110NMC_REFL_SAMPLE_SHADING;
        if (info.fs.early_fragment_tests) flags |= PLJ110NMC_REFL_EARLY_FRAGMENT_TESTS;
        if (info.fs.can_early_z) flags |= PLJ110NMC_REFL_CAN_EARLY_Z;
        if (info.fs.can_fpk) flags |= PLJ110NMC_REFL_CAN_FPK;
        if (info.fs.sidefx) flags |= PLJ110NMC_REFL_SIDE_EFFECTS;
        if (info.fs.untyped_color_outputs) flags |= PLJ110NMC_REFL_UNTYPED_COLOR_OUT;
        if (info.bifrost.uses_ld_var) flags |= PLJ110NMC_REFL_USES_LD_VAR;
        if (res.meta.fb_fetch_mask) flags |= PLJ110NMC_REFL_USES_FB_FETCH;
        if (params.blend_descriptors) flags |= PLJ110NMC_REFL_BLEND_DESCRIPTORS;
        r.fb_fetch_mask = res.meta.fb_fetch_mask;
        r.outputs_read = static_cast<uint32_t>(info.fs.outputs_read >> FRAG_RESULT_DATA0);
        r.depth_format = params.depth_format;
        r.stencil_format = params.stencil_format;
        r.sample_count = params.sample_count ? params.sample_count : opts.raster_sample_count;
        for (unsigned rt = 0; rt < 8; ++rt) {
            r.color[rt].written = (fso.written_mask >> rt) & 1u;
            r.color[rt].alu_type = fso.type[rt];
            r.color[rt].ncomps = fso.ncomps[rt];
            r.color[rt].format = params.color_formats[rt];
        }
    } else {
        if (info.vs.idvs) flags |= PLJ110NMC_REFL_IDVS;
        if (info.vs.secondary_enable) flags |= PLJ110NMC_REFL_IDVS_SECONDARY;
        if (info.vs.writes_point_size) flags |= PLJ110NMC_REFL_WRITES_POINT_SIZE;
        if (info.vs.needs_extended_fifo) flags |= PLJ110NMC_REFL_NEEDS_EXT_FIFO;
        r.secondary_offset = info.vs.secondary_offset;
        r.secondary_work_reg_count = info.vs.secondary_work_reg_count;
        r.secondary_preload = info.vs.secondary_preload;
        r.no_psiz_offset = info.vs.no_psiz_offset;
        r.vertex_attribs_used = attribs_used;
        r.vertex_buffers_used = vbufs_used;
    }
    r.flags = flags;
    if (res.meta.uses_imageblock_scratch) {
        r.imageblock_width = res.meta.imageblock_width;
        r.imageblock_height = res.meta.imageblock_height;
        r.imageblock_stride = res.meta.imageblock_stride;
        r.imageblock_sample_count = res.meta.imageblock_sample_count;
        r.imageblock_shared_offset = res.meta.imageblock_shared_offset;
        r.imageblock_color_mask = res.meta.imageblock_color_mask;
        r.imageblock_explicit_layout = res.meta.imageblock_explicit_layout ? 1u : 0u;
    }

    // Varyings: VS outputs (with memory layout) or FS inputs (formats, layout if linked).
    {
        const pan_varying_layout &L = info.varyings.formats;
        if (entry.stage == AirStage::Vertex) r.varying_generic_size = L.generic_size_B;
        if (entry.stage != AirStage::Compute) {
            for (unsigned i = 0; i < L.count; ++i) {
                const pan_varying_slot &sl = L.slots[i];
                if (pan_varying_slot_is_empty(&sl)) continue;
                PLJ110NmVarying v{};
                v.slot = sl.location;
                v.metal_location = (sl.location >= VARYING_SLOT_VAR0 && sl.location < VARYING_SLOT_VAR0 + 32)
                                       ? static_cast<uint32_t>(sl.location - VARYING_SLOT_VAR0)
                                       : UINT32_MAX;
                v.alu_type = sl.alu_type;
                v.ncomps = sl.ncomps;
                v.format = pan_varying_format(static_cast<nir_alu_type>(sl.alu_type), sl.ncomps);
                v.section = sl.section;
                v.offset = (L.known & PAN_VARYING_LAYOUT_KNOWN) ? sl.offset : -1;
                if (entry.stage == AirStage::Fragment && !params.vs_varying_layout.empty()) {
                    // Linked FS: pan_postprocess_nir keeps the FS-side formats only; the layout
                    // (offsets) comes from the VS blob the caller supplied, so look the slot up there.
                    const pan_varying_slot *lk = (fs_link_layout.known & PAN_VARYING_LAYOUT_KNOWN)
                                                     ? pan_varying_layout_find_slot(&fs_link_layout, sl.location)
                                                     : nullptr;
                    v.offset = lk ? lk->offset : -1;
                    if (lk) {
                        // The FS reads the varying in the VS's memory format: the FS base type with the VS bit size
                        // and component count (PanVK panvk_vX_cmd_draw.c emit_varying_descs, pan_varying_format).
                        const nir_alu_type mem_type = static_cast<nir_alu_type>(
                            nir_alu_type_get_base_type(static_cast<nir_alu_type>(sl.alu_type)) |
                            nir_alu_type_get_type_size(static_cast<nir_alu_type>(lk->alu_type)));
                        v.format = pan_varying_format(mem_type, lk->ncomps);
                    }
                }
                if (entry.stage == AirStage::Fragment) {
                    auto it = res.meta.input_interp_by_slot.find(sl.location);
                    if (it != res.meta.input_interp_by_slot.end()) v.interp = it->second;
                    auto nt = res.meta.input_name_by_slot.find(sl.location);
                    if (nt != res.meta.input_name_by_slot.end()) copy_name(v.name, sizeof(v.name), nt->second);
                } else {
                    auto nt = res.meta.output_name_by_slot.find(sl.location);
                    if (nt != res.meta.output_name_by_slot.end()) copy_name(v.name, sizeof(v.name), nt->second);
                }
                res.varyings.push_back(v);
            }
        }
        if (entry.stage == AirStage::Vertex) {
            std::vector<VsVaryingTag> tags;
            for (const auto &kv : res.meta.output_name_by_slot) {
                if (kv.first < VARYING_SLOT_VAR0 || kv.first >= VARYING_SLOT_VAR0 + 32u) continue;
                if (tags.size() >= 32u) break;
                VsVaryingTag tag{};
                tag.slot = kv.first;
                copy_name(tag.name, sizeof(tag.name), kv.second);
                tags.push_back(tag);
            }
            const VsVaryingTrailerHeader hdr{kVaryingLinkMagic, static_cast<uint32_t>(tags.size())};
            res.varying_layout.resize(sizeof(pan_varying_layout) + sizeof(hdr) + tags.size() * sizeof(VsVaryingTag));
            std::memcpy(res.varying_layout.data(), &vs_layout, sizeof(vs_layout));
            std::memcpy(res.varying_layout.data() + sizeof(pan_varying_layout), &hdr, sizeof(hdr));
            if (!tags.empty()) {
                std::memcpy(res.varying_layout.data() + sizeof(pan_varying_layout) + sizeof(hdr), tags.data(),
                            tags.size() * sizeof(VsVaryingTag));
            }
        }
    }

    // Sysvals.
    for (uint32_t sv = 0; sv < NM_MALI_SYSVAL_COUNT; ++sv) {
        if (!(sysval_mask & (1u << sv))) continue;
        PLJ110NmSysval s{};
        s.id = sv;
        s.fau_offset = nm_mali_sysval_offset(static_cast<nm_mali_sysval>(sv));
        s.size = nm_mali_sysval_size(static_cast<nm_mali_sysval>(sv));
        copy_name(s.name, sizeof(s.name), nm_mali_sysval_name(static_cast<nm_mali_sysval>(sv)));
        res.sysvals.push_back(s);
    }

    // Bindings with their Mali locations.
    uint32_t tex_count = 0, samp_count = 0;
    for (const NmAirBinding &b : res.meta.bindings) {
        PLJ110NmBinding xb{};
        xb.kind = b.kind;
        xb.metal_index = b.metal_index;
        xb.parent_buffer = UINT32_MAX;
        xb.access = b.access;
        xb.address_space = b.address_space;
        xb.tex_dim = b.tex_dim;
        xb.tex_array = b.tex_array;
        xb.type_size = b.type_size;
        xb.buffer_size = b.buffer_size;
        xb.fau_len_offset = UINT32_MAX;
        copy_name(xb.name, sizeof(xb.name), b.name);
        const uint32_t s = b.desc_slot;
        const bool argbuf_field = s >= slots::kArgbufBase;
        if (argbuf_field) xb.parent_buffer = (s - slots::kArgbufBase) / 32u;
        switch (b.kind) {
            case NM_AIR_BIND_BUFFER_DEVICE:
            case NM_AIR_BIND_BUFFER_CONSTANT:
            case NM_AIR_BIND_ARGUMENT_BUFFER:
            case NM_AIR_BIND_VISIBLE_FN_TABLE:
                if (!argbuf_field && b.metal_index < mali::kMaxBufferSlots) {
                    xb.location = PLJ110NMC_LOC_FAU_ADDRESS;
                    xb.fau_offset = mali::kFauBufferAddrBase + 8u * b.metal_index;
                    if (bufu.len_mask & (1u << b.metal_index))
                        xb.fau_len_offset = mali::kFauBufferLenBase + 4u * b.metal_index;
                }
                break;
            case NM_AIR_BIND_BUFFER_THREADGROUP: {
                xb.location = PLJ110NMC_LOC_SHARED;
                auto it = res.meta.threadgroup_offset_by_index.find(b.metal_index);
                xb.table_index = it != res.meta.threadgroup_offset_by_index.end() ? it->second : 0u;
                if (b.metal_index < 32u && (res.meta.dynamic_threadgroup_mask & (1u << b.metal_index)))
                    xb.buffer_size = 0u; // sized by setThreadgroupMemoryLength:atIndex:
                break;
            }
            case NM_AIR_BIND_TEXTURE: {
                const uint32_t h = target_resource_handle(target, ResClass::Texture, s);
                if (h != UINT32_MAX) {
                    xb.location = PLJ110NMC_LOC_TEXTURE_TABLE;
                    xb.table = pan_res_handle_get_table(h);
                    xb.table_index = pan_res_handle_get_index(h);
                    tex_count = std::max(tex_count, xb.table_index + 1u);
                }
                break;
            }
            case NM_AIR_BIND_SAMPLER:
            case NM_AIR_BIND_INLINE_SAMPLER: {
                const uint32_t h = target_resource_handle(target, ResClass::Sampler, s);
                if (h != UINT32_MAX) {
                    xb.location = PLJ110NMC_LOC_SAMPLER_TABLE;
                    xb.table = pan_res_handle_get_table(h);
                    xb.table_index = pan_res_handle_get_index(h);
                    samp_count = std::max(samp_count, xb.table_index + 1u);
                }
                break;
            }
            case NM_AIR_BIND_FRAMEBUFFER_FETCH:
                xb.location = PLJ110NMC_LOC_TILE_BUFFER;
                xb.table_index = b.metal_index & 7u;
                break;
            case NM_AIR_BIND_IMAGEBLOCK_ATTACHMENT: {
                const uint32_t h = target_resource_handle(target, ResClass::Texture, s);
                if (h != UINT32_MAX) {
                    xb.location = PLJ110NMC_LOC_TEXTURE_TABLE;
                    xb.table = pan_res_handle_get_table(h);
                    xb.table_index = pan_res_handle_get_index(h);
                    tex_count = std::max(tex_count, xb.table_index + 1u);
                }
                break;
            }
            default:
                break;
        }
        res.bindings.push_back(xb);
    }
    for (uint32_t vb = 0; vb < 31u; ++vb) {
        if (!(vbufs_used & (1u << vb))) continue;
        PLJ110NmBinding xb{};
        xb.kind = PLJ110NMC_BIND_VERTEX_BUFFER;
        xb.metal_index = vb;
        xb.parent_buffer = UINT32_MAX;
        xb.access = NM_AIR_ACCESS_READ;
        xb.address_space = 1;
        xb.location = PLJ110NMC_LOC_FAU_ADDRESS;
        xb.fau_offset = mali::kFauBufferAddrBase + 8u * vb;
        xb.fau_len_offset = UINT32_MAX;
        std::snprintf(xb.name, sizeof(xb.name), "vertex_buffer_%u", vb);
        res.bindings.push_back(xb);
    }
    if (uses_dummy_sampler) {
        PLJ110NmBinding xb{};
        xb.kind = PLJ110NMC_BIND_DUMMY_SAMPLER;
        xb.metal_index = UINT32_MAX;
        xb.parent_buffer = UINT32_MAX;
        xb.access = NM_AIR_ACCESS_READ;
        xb.location = PLJ110NMC_LOC_SAMPLER_TABLE;
        xb.table = mali::kSamplerTable;
        xb.table_index = NM_MALI_DUMMY_SAMPLER;
        xb.fau_len_offset = UINT32_MAX;
        std::snprintf(xb.name, sizeof(xb.name), "dummy_sampler");
        res.bindings.push_back(xb);
        samp_count = std::max(samp_count, NM_MALI_DUMMY_SAMPLER + 1u);
    }
    for (const NmAirInlineSamplerInfo &is : res.meta.inline_samplers) {
        PLJ110NmInlineSampler x{};
        const uint32_t h = target_resource_handle(target, ResClass::Sampler, is.desc_slot);
        x.sampler_table_index = h == UINT32_MAX ? UINT32_MAX : pan_res_handle_get_index(h);
        if (h != UINT32_MAX) samp_count = std::max(samp_count, x.sampler_table_index + 1u);
        x.address_s = is.address_s;
        x.address_t = is.address_t;
        x.address_r = is.address_r;
        x.mag_filter = is.mag_filter;
        x.min_filter = is.min_filter;
        x.mip_filter = is.mip_filter;
        x.unnormalized_coords = is.unnormalized_coords;
        x.compare_func = is.compare_func;
        x.max_anisotropy = is.max_anisotropy;
        x.border_color = is.border_color;
        x.lod_min = is.lod_min;
        x.lod_max = is.lod_max;
        x.raw_state[0] = is.raw_state[0];
        x.raw_state[1] = is.raw_state[1];
        res.inline_samplers.push_back(x);
    }
    r.texture_count = tex_count;
    r.sampler_count = samp_count;
    for (const NmAirFuncConstInfo &fc : res.meta.func_constants) {
        PLJ110NmFuncConstInfo x{};
        x.index = fc.index;
        x.type = fc.type;
        x.required = fc.required;
        x.specialized = fc.specialized;
        std::memcpy(x.name, fc.name, sizeof(x.name));
        res.func_constants.push_back(x);
    }

    res.status = NM_AIR_OK;
    return res;
}

} // namespace nm::air

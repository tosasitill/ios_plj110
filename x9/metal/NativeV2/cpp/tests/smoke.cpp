#include "air_mod_builder.hpp"
#include "air_to_nir/air_to_nir.hpp"
#include "air_to_nir_internal.hpp"
#include <cstdio>
using namespace nm::air;
using namespace nm::air::test;
int main() {
    glsl_type_singleton_init_or_ref();
    // compute: out[tid] = in[tid] * 2 + 1 (float)
    ModBuilder mb;
    const uint32_t tv = mb.t_void();
    const uint32_t ti32 = mb.t_int(32);
    const uint32_t tf = mb.t_float();
    const uint32_t tp = mb.t_ptr(tf, 1);
    const uint32_t fn_t = mb.t_fn(tv, {tp, tp, ti32});
    const uint32_t fidx = mb.add_func("smoke_cs", fn_t, false);
    const uint32_t c2 = mb.add_const_float(tf, 2.0f);
    mb.begin_func_body(fidx, 1);
    const auto args = mb.mod.functions[fidx].arg_value_ids;
    AirInst g{}; g.kind = InstKind::Gep; g.type_id = tp; g.aux_type_id = tf; g.operands = {args[0], args[2]};
    const uint32_t pin = mb.emit(fidx, 0, g);
    AirInst ld{}; ld.kind = InstKind::Load; ld.type_id = tf; ld.operands = {pin}; ld.alignment = 4;
    const uint32_t v = mb.emit(fidx, 0, ld);
    AirInst mul{}; mul.kind = InstKind::BinOp; mul.opcode = 2; mul.type_id = tf; mul.operands = {v, c2};
    const uint32_t m = mb.emit(fidx, 0, mul);
    AirInst g2{}; g2.kind = InstKind::Gep; g2.type_id = tp; g2.aux_type_id = tf; g2.operands = {args[1], args[2]};
    const uint32_t pout = mb.emit(fidx, 0, g2);
    AirInst st{}; st.kind = InstKind::Store; st.type_id = tv; st.operands = {pout, m}; st.alignment = 4;
    mb.emit(fidx, 0, st, false);
    AirInst ret{}; ret.kind = InstKind::Ret; ret.type_id = tv; mb.emit(fidx, 0, ret, false);
    AirEntryPointMeta ep; ep.stage = AirStage::Compute; ep.func_val_id = mb.mod.functions[fidx].value_id; ep.func_name = "smoke_cs";
    ep.reqd_workgroup_size[0] = 64; ep.reqd_workgroup_size[1] = 1; ep.reqd_workgroup_size[2] = 1;
    AirArgMeta a0; a0.arg_index=0; a0.kind=AirArgKind::Buffer; a0.location_index=0; a0.has_location_index=true; a0.address_space=1; a0.access=1; a0.type_size=4;
    AirArgMeta a1 = a0; a1.arg_index=1; a1.location_index=1; a1.access=2;
    AirArgMeta a2; a2.arg_index=2; a2.kind=AirArgKind::ThreadPosInGrid;
    ep.inputs = {a0, a1, a2};
    LoweringOptions opts; opts.capture_nir = true; opts.capture_disasm = true;
    MaliCompileParams params;
    LoweringResult r = compile_air_entry_mali(mb.mod, ep, opts, params);
    std::printf("status=%d err=%s bin=%zu regs=%u fau=%u\n", r.status, r.error_detail.c_str(), r.binary.size(), r.reflection.work_reg_count, r.reflection.fau_words);
    std::printf("%s\n%s\n%s\n", r.nir_text.c_str(), r.final_nir_text.c_str(), r.disasm_text.c_str());
    return r.status == 0 ? 0 : 1;
}

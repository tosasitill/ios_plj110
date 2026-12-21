// SPDX-License-Identifier: MIT
// Tile-kernel [[imageblock]] shared-scratch lowering (synthetic AIR modules
// shaped like metalfe output; see air_to_nir.cpp ImageBlockScratch).
#include "air_mod_builder.hpp"
#include "air_to_nir/air_to_nir.hpp"
#include "air_to_nir_internal.hpp"

#include <cstdio>
#include <string>

using namespace nm::air;
using namespace nm::air::test;

namespace {

int failures = 0;
void check(bool cond, const char *what, const LoweringResult &r) {
    std::printf("[%s] %s (status=%d err=%s)\n", cond ? "PASS" : "FAIL", what,
                static_cast<int>(r.status), r.error_detail.c_str());
    if (!cond) ++failures;
}
bool contains(const std::string &s, const char *sub) {
    return s.find(sub) != std::string::npos;
}

AirArgMeta imageblock_arg(bool explicit_layout) {
    AirArgMeta a;
    a.arg_index = 0;
    a.kind = AirArgKind::ImageBlock;
    a.arg_name = "blk";
    a.type_name = explicit_layout ? "imageblock<ExpData, layout_explicit>"
                                  : "imageblock<GBuf, layout_implicit>";
    a.type_align = explicit_layout ? 8 : 16;
    a.imageblock_layout_known = true;
    a.imageblock_explicit = explicit_layout;
    if (explicit_layout) {
        a.imageblock_data_size = 16;
        AirArgBufField c; c.byte_offset = 0; c.byte_size = 8;
        c.field_name = "color"; c.type_name = "half4";
        AirArgBufField e; e.byte_offset = 8; e.byte_size = 4;
        e.field_name = "extra"; e.type_name = "float";
        a.argbuf_fields = {c, e};
    } else {
        AirArgBufField c; c.byte_offset = 0; c.byte_size = 8;
        c.field_name = "albedo"; c.type_name = "half4"; c.render_target_index = 0;
        AirArgBufField n; n.byte_offset = 16; n.byte_size = 16;
        n.field_name = "normal"; n.type_name = "float4"; n.render_target_index = 1;
        a.argbuf_fields = {c, n};
    }
    return a;
}

// Implicit layout: read colour 0 at the thread's tile coordinate, write it
// back, query the imageblock width into out[0]. Cross-pixel addressing is
// exercised by using the coordinate operand as-is (not a sysval).
LoweringResult run_implicit(bool with_dims, bool coverage_query, bool seed_writeback = false) {
    ModBuilder mb;
    const uint32_t tv = mb.t_void();
    const uint32_t ti16 = mb.t_int(16);
    const uint32_t ti32 = mb.t_int(32);
    const uint32_t thalf = mb.t_half();
    const uint32_t tf = mb.t_float();
    const uint32_t tv2i16 = mb.t_vec(ti16, 2);
    const uint32_t tv4f16 = mb.t_vec(thalf, 4);
    const uint32_t tib = mb.t_ptr(mb.t_opaque("struct._imageblock_t"), 4);
    const uint32_t tout = mb.t_ptr(tf, 1);
    const uint32_t load_t = mb.t_fn(tv4f16, {ti32, tv2i16, ti32, ti16});
    const uint32_t load_f = mb.add_func("air.load.implicit_imageblock.v4f16", load_t, true);
    const uint32_t store_t = mb.t_fn(tv, {tv4f16, ti32, tv2i16, ti32, ti16});
    const uint32_t store_f = mb.add_func("air.store.implicit_imageblock.v4f16", store_t, true);
    const uint32_t width_t = mb.t_fn(ti16, {});
    const uint32_t width_f = mb.add_func(
        coverage_query ? "air.get_color_coverage_mask" : "air.get_imageblock_width",
        coverage_query ? mb.t_fn(ti16, {tv2i16, ti16}) : width_t, true);
    const uint32_t fn_t = mb.t_fn(tv, {tib, tv2i16, tout});
    const uint32_t fidx = mb.add_func("tile_kernel", fn_t, false);
    const uint32_t c0 = mb.add_const_int(ti32, 0);
    const uint32_t c0_16 = mb.add_const_int(ti16, 0);
    const uint32_t c1_16 = mb.add_const_int(ti16, 1);
    mb.begin_func_body(fidx, 1);
    const auto args = mb.mod.functions[fidx].arg_value_ids;
    AirInst ld{}; ld.kind = InstKind::Call; ld.type_id = tv4f16; ld.aux_type_id = load_t;
    ld.callee_val_id = mb.mod.functions[load_f].value_id;
    ld.operands = {c0, args[1], c0, c0_16};
    const uint32_t v = mb.emit(fidx, 0, ld);
    AirInst st{}; st.kind = InstKind::Call; st.type_id = tv; st.aux_type_id = store_t;
    st.callee_val_id = mb.mod.functions[store_f].value_id;
    st.operands = {v, c0, args[1], c0, c0_16};
    mb.emit(fidx, 0, st, false);
    AirInst w{}; w.kind = InstKind::Call; w.type_id = ti16;
    w.callee_val_id = mb.mod.functions[width_f].value_id;
    if (coverage_query) w.operands = {args[1], c1_16};
    const uint32_t wv = mb.emit(fidx, 0, w);
    AirInst cv{}; cv.kind = InstKind::Cast; cv.opcode = 5; cv.type_id = tf;
    cv.operands = {wv};
    const uint32_t fv = mb.emit(fidx, 0, cv);
    AirInst so{}; so.kind = InstKind::Store; so.type_id = tv;
    so.operands = {args[2], fv}; so.alignment = 4;
    mb.emit(fidx, 0, so, false);
    AirInst ret{}; ret.kind = InstKind::Ret; ret.type_id = tv;
    mb.emit(fidx, 0, ret, false);

    AirEntryPointMeta ep;
    ep.stage = AirStage::Compute;
    ep.func_val_id = mb.mod.functions[fidx].value_id;
    ep.func_name = "tile_kernel";
    ep.inputs = {imageblock_arg(false), make_sys_arg(1, AirArgKind::ThreadPosInThreadgroup),
                 make_buf_arg(2, 0, 1)};
    LoweringOptions opts;
    opts.capture_nir = true;
    if (with_dims) {
        opts.local_size_override[0] = 16;
        opts.local_size_override[1] = 16;
        opts.local_size_override[2] = 1;
    }
    MaliCompileParams params;
    if (seed_writeback) {
        // Render-pass tile variant: 16x16 tile, 8x8 threads (strided seed),
        // pass 40x24 (edge tiles), colour 0 RGBA16Float, colour 1 RGBA32Float.
        opts.local_size_override[0] = 8;
        opts.local_size_override[1] = 8;
        opts.imageblock_width = 16;
        opts.imageblock_height = 16;
        opts.imageblock_seed_mask = 0x3;
        opts.imageblock_writeback_mask = 0x3;
        opts.imageblock_extent[0] = 40;
        opts.imageblock_extent[1] = 24;
        params.color_formats[0] = 115; // MTLPixelFormatRGBA16Float
        params.color_formats[1] = 125; // MTLPixelFormatRGBA32Float
        params.sample_count = 1;
    }
    return compile_air_entry_mali(mb.mod, ep, opts, params);
}

// Explicit layout: air.imageblock_data(coord, 0, 0) -> addrspace(4) pointer,
// load the float field at +8, mask-store it back, write it to out[0].
LoweringResult run_explicit() {
    ModBuilder mb;
    const uint32_t tv = mb.t_void();
    const uint32_t ti8 = mb.t_int(8);
    const uint32_t ti16 = mb.t_int(16);
    const uint32_t ti32 = mb.t_int(32);
    const uint32_t ti1 = mb.t_int(1);
    const uint32_t tf = mb.t_float();
    const uint32_t tv2i16 = mb.t_vec(ti16, 2);
    const uint32_t tib = mb.t_ptr(mb.t_opaque("struct._imageblock_t"), 4);
    const uint32_t ti8p4 = mb.t_ptr(ti8, 4);
    const uint32_t tfp4 = mb.t_ptr(tf, 4);
    const uint32_t tout = mb.t_ptr(tf, 1);
    const uint32_t data_t = mb.t_fn(ti8p4, {tv2i16, ti32, ti16});
    const uint32_t data_f = mb.add_func("air.imageblock_data", data_t, true);
    const uint32_t mask_t = mb.t_fn(tv, {tf, tfp4, ti16, ti32, ti1});
    const uint32_t mask_f = mb.add_func("air.store.imageblock.mask.f32", mask_t, true);
    const uint32_t fn_t = mb.t_fn(tv, {tib, tv2i16, tout});
    const uint32_t fidx = mb.add_func("tile_kernel_exp", fn_t, false);
    const uint32_t c0 = mb.add_const_int(ti32, 0);
    const uint32_t c0_16 = mb.add_const_int(ti16, 0);
    const uint32_t c8 = mb.add_const_int(mb.t_int(64), 8);
    const uint32_t cmask = mb.add_const_int(ti16, 1);
    const uint32_t calign = mb.add_const_int(ti32, 8);
    const uint32_t cfalse = mb.add_const_int(ti1, 0);
    mb.begin_func_body(fidx, 1);
    const auto args = mb.mod.functions[fidx].arg_value_ids;
    AirInst d{}; d.kind = InstKind::Call; d.type_id = ti8p4; d.aux_type_id = data_t;
    d.callee_val_id = mb.mod.functions[data_f].value_id;
    d.operands = {args[1], c0, c0_16};
    const uint32_t base = mb.emit(fidx, 0, d);
    AirInst g{}; g.kind = InstKind::Gep; g.type_id = ti8p4; g.aux_type_id = ti8;
    g.operands = {base, c8};
    const uint32_t field = mb.emit(fidx, 0, g);
    AirInst bc{}; bc.kind = InstKind::Cast; bc.opcode = 11; bc.type_id = tfp4;
    bc.operands = {field};
    const uint32_t fptr = mb.emit(fidx, 0, bc);
    AirInst ld{}; ld.kind = InstKind::Load; ld.type_id = tf;
    ld.operands = {fptr}; ld.alignment = 4;
    const uint32_t v = mb.emit(fidx, 0, ld);
    AirInst ms{}; ms.kind = InstKind::Call; ms.type_id = tv; ms.aux_type_id = mask_t;
    ms.callee_val_id = mb.mod.functions[mask_f].value_id;
    ms.operands = {v, fptr, cmask, calign, cfalse};
    mb.emit(fidx, 0, ms, false);
    AirInst so{}; so.kind = InstKind::Store; so.type_id = tv;
    so.operands = {args[2], v}; so.alignment = 4;
    mb.emit(fidx, 0, so, false);
    AirInst ret{}; ret.kind = InstKind::Ret; ret.type_id = tv;
    mb.emit(fidx, 0, ret, false);

    AirEntryPointMeta ep;
    ep.stage = AirStage::Compute;
    ep.func_val_id = mb.mod.functions[fidx].value_id;
    ep.func_name = "tile_kernel_exp";
    ep.inputs = {imageblock_arg(true), make_sys_arg(1, AirArgKind::ThreadPosInThreadgroup),
                 make_buf_arg(2, 0, 1)};
    LoweringOptions opts;
    opts.capture_nir = true;
    opts.local_size_override[0] = 16;
    opts.local_size_override[1] = 16;
    opts.local_size_override[2] = 1;
    MaliCompileParams params;
    return compile_air_entry_mali(mb.mod, ep, opts, params);
}

} // namespace

int main() {
    glsl_type_singleton_init_or_ref();

    LoweringResult r = run_implicit(true, false);
    check(r.status == NM_AIR_OK, "implicit tile kernel compiles", r);
    check(r.meta.uses_imageblock_scratch && r.meta.imageblock_width == 16 &&
              r.meta.imageblock_height == 16 && r.meta.imageblock_stride == 32 &&
              r.meta.imageblock_sample_count == 1 && r.meta.imageblock_color_mask == 0x3,
          "implicit scratch meta (16x16, stride 32, colours 0|1)", r);
    check(contains(r.nir_text, "load_shared") && contains(r.nir_text, "store_shared"),
          "implicit access lowers to shared load/store", r);
    check(!r.binary.empty(), "implicit tile kernel produces a Mali binary", r);

    r = run_implicit(false, false);
    check(r.status != NM_AIR_OK && contains(r.error_detail, "tile dimensions unknown"),
          "missing tile dimensions fail closed", r);

    r = run_implicit(true, true);
    check(r.status == NM_AIR_OK, "coverage query compiles (full sample mask)", r);

    r = run_implicit(true, false, true);
    check(r.status == NM_AIR_OK, "tile seed/writeback variant compiles", r);
    check(contains(r.nir_text, "tex") && contains(r.nir_text, "bindless_image_store"),
          "seed txf + writeback bindless_image_store in NIR", r);
    check(contains(r.nir_text, "barrier"), "seed/writeback barriers in NIR", r);
    {
        int attach = 0;
        for (const auto &b : r.bindings)
            if (b.kind == PLJ110NMC_BIND_IMAGEBLOCK_ATTACHMENT) ++attach;
        check(attach == 2, "two imageblock attachment bindings exported", r);
        check(r.reflection.imageblock_width == 16 && r.reflection.imageblock_stride == 32 &&
                  r.reflection.imageblock_color_mask == 0x3,
              "reflection imageblock layout exported", r);
        check(!(r.reflection.flags & PLJ110NMC_REFL_ALLOW_MERGE_WG),
              "imageblock kernel does not allow workgroup merge", r);
    }
    check(!r.binary.empty(), "tile seed/writeback variant produces a Mali binary", r);

    r = run_explicit();
    check(r.status == NM_AIR_OK, "explicit tile kernel compiles", r);
    check(r.meta.uses_imageblock_scratch && r.meta.imageblock_explicit_layout &&
              r.meta.imageblock_stride == 16,
          "explicit scratch meta (data_size stride 16)", r);
    check(contains(r.nir_text, "load_shared") && contains(r.nir_text, "store_shared"),
          "explicit data pointer lowers to shared load/store", r);
    check(!r.binary.empty(), "explicit tile kernel produces a Mali binary", r);

    std::printf(failures ? "test_imageblock_scratch FAILED (%d)\n"
                         : "test_imageblock_scratch ok\n", failures);
    return failures ? 1 : 0;
}

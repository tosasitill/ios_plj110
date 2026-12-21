// SPDX-License-Identifier: MIT
#pragma once

#include "air_to_nir/air_to_nir.hpp"
#include "backend_target.hpp"

#ifdef NM_AIR_HAS_MESA
/* Match the Mesa build ABI exactly (prevent PACKED/ENUM_PACKED struct drift!). */
#ifndef HAVE_FUNC_ATTRIBUTE_PACKED
#define HAVE_FUNC_ATTRIBUTE_PACKED 1
#endif
#ifndef MESA_DEBUG
#define MESA_DEBUG 0
#endif
#ifndef UTIL_ARCH_LITTLE_ENDIAN
#define UTIL_ARCH_LITTLE_ENDIAN 1
#endif
#ifndef UTIL_ARCH_BIG_ENDIAN
#define UTIL_ARCH_BIG_ENDIAN 0
#endif
#ifndef HAVE_PTHREAD
#define HAVE_PTHREAD 1
#endif
#ifndef HAVE_TIMESPEC_GET
#define HAVE_TIMESPEC_GET 1
#endif
#ifndef HAVE_STRUCT_TIMESPEC
#define HAVE_STRUCT_TIMESPEC 1
#endif
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
extern "C" {
#include "panfrost/compiler/pan_compiler.h"
}
#include "mali_nir_passes.h"
#include "util/ralloc.h"
static_assert(sizeof(nir_instr_type) == 1, "ENUM_PACKED mismatch with Mesa libnir.a!");
#endif

// Compiler revision: part of every cache key.  Bump on any change that alters emitted code.
#define PLJ110NMC_COMPILER_REVISION "plj110nm-air-to-nir-2+mali-v14+nativemetal-f884d7ea+mesa-300b5fd7b441+va-fau-page-p1+blend-nopromote+ptrtoint-va+ptrtoint-sel+up-e6fc480+blend-fmts+early-fragment-tests+vertex-pad+argbuf-heap-tables+bindless-null+sgmat-mmul+vft-runtime-id"

namespace nm::air {

NmAirStatus compile_request(NmAirCompiler *compiler, const NmAirCompileRequest *req,
                            const MaliCompileParams &params, PLJ110NmCompileResult *out);
NmAirStatus compile_request_impl(NmAirCompiler *compiler, const NmAirCompileRequest *req,
                                 const MaliCompileParams &params, PLJ110NmCompileResult *out);
bool export_result(const LoweringResult &res, PLJ110NmCompileResult *out);

#ifdef NM_AIR_HAS_MESA
struct NirBuildOutput {
    NmAirStatus status = NM_AIR_OK;
    std::string error_detail;
    nir_shader *nir = nullptr;
    LoweredReflectionMeta meta;
};

NirBuildOutput lower_air_to_nir(const BackendTarget &target,
                                const AirModule &mod,
                                const AirEntryPointMeta &entry,
                                const LoweringOptions &opts);

// Backend half of the pipeline (generic canonicalization, Mali early lowering, Panfrost
// pre/postprocess, sysvals, pan_shader_compile, reflection).  Takes ownership of nir.  Used by
// compile_air_entry_mali and by the NIR-built meta shaders (plj110nm_meta.cpp).
LoweringResult compile_nir_mali(nir_shader *nir, AirStage stage, LoweredReflectionMeta &&meta,
                                const LoweringOptions &opts, const MaliCompileParams &params);
#endif

} // namespace nm::air

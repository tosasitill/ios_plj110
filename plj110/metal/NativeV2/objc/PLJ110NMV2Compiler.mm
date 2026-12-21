// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2, Phase 3/4 compiler glue: one PLJ110NmCompiler (AIR -> NIR -> Mali v14) and one
// Format-v3 PLJ110NmCache per device, MSL -> AIR through the stock MTLCompiler.framework (dlopen, the
// way the legacy line's NativeMetalCompiler.inc does it), PLJ110NmReflection -> PLJ110NmShaderInfo ->
// plj110nm_shader_create, the meta-shader provider for the planner (plj110nm_device_set_meta_ops), and
// per-shader failure accounting.
//
// There is no per-shader fallback to the legacy line inside the new line at run time: a stage that
// does not compile makes its pipeline creation fail with an NSError, and the shader is listed in
// plj110nmv2_compiler_failures() with its status, count and detail.
//
// Cache lookup order (plj110nm_compile_cached): per-user dir <Caches>/com.plj110.nativemetal/v3, read-only
// system dir /System/Library/Caches/com.plj110.nativemetal, then every *.nmairpk seed pack (NMAIRPK1)
// in /System/Library/Caches/com.plj110.nativemetal/seed. NATIVE_METAL_NO_SHADER_CACHE=1 disables the
// writable directories (lookups in the read-only ones stay on).
//
// UNCOMPILED: written against the iOS 16 SDK without one on the Linux host.
#import "PLJ110NMV2Internal.h"
#include "PLJ110NMV2CompilerWorker.h"
#include "PLJ110NMV2StitchedCore.h"
#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <string>
#include <unordered_map>

#ifndef PLJ110NM_META_OPS_ABI
#define PLJ110NM_META_OPS_ABI 1u
#endif

static std::atomic<uint64_t> g_cc_compiled{0}, g_cc_hit_user{0}, g_cc_hit_system{0}, g_cc_hit_seed{0}, g_cc_hit_archive{0},
    g_cc_reused{0}, g_cc_failed{0}, g_cc_meta_built{0}, g_cc_meta_failed{0}, g_cc_msl{0}, g_cc_msl_cached{0}, g_cc_msl_failed{0},
    g_cc_stitch{0}, g_cc_stitch_failed{0};

extern "C" NSError *plj110nmv2_error(NSString *domain, NSInteger code, NSString *what) {
    return [NSError errorWithDomain:domain ?: @"PLJ110NativeMetalV2" code:code
                           userInfo:@{NSLocalizedDescriptionKey: what ?: @"PLJ110 NativeMetal V2"}];
}

// ---------------------------------------------------------------------------------------------
// Failure accounting (process wide; one entry per shader name).

static std::mutex g_fail_lock;
static NSMutableDictionary<NSString *, NSMutableDictionary *> *g_failures;

static void plj110nmv2_record_failure(NSString *name, int32_t status, NSString *detail) {
    ++g_cc_failed;
    uint64_t count = 0;
    {
        std::lock_guard<std::mutex> g(g_fail_lock);
        if (!g_failures) g_failures = [NSMutableDictionary dictionary];
        NSString *key = name ?: @"<anonymous>";
        NSMutableDictionary *e = g_failures[key];
        if (!e) g_failures[key] = e = [NSMutableDictionary dictionaryWithDictionary:@{@"count": @0}];
        count = [e[@"count"] unsignedLongLongValue] + 1;
        e[@"count"] = @(count);
        e[@"status"] = @(status);
        e[@"detail"] = detail ?: @"";
    }
    if (count <= 2 || count % 64 == 0)
        plj110nmv2_log("shader FAILED name=%s status=%d (%s) count=%llu detail=%s", name.UTF8String ?: "?", status,
                   plj110nm_status_string((PLJ110NmcStatus)status), (unsigned long long)count, detail.UTF8String ?: "");
}

extern "C" NSArray<NSString *> *plj110nmv2_compiler_failures(void) {
    std::lock_guard<std::mutex> g(g_fail_lock);
    NSMutableArray *out = [NSMutableArray array];
    for (NSString *name in [g_failures.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
        NSDictionary *e = g_failures[name];
        [out addObject:[NSString stringWithFormat:@"%@: %@ status=%@ %@", name, e[@"count"], e[@"status"], e[@"detail"]]];
    }
    return out;
}

extern "C" size_t plj110nmv2_compiler_status(char *out, size_t size) {
    size_t failedNames;
    { std::lock_guard<std::mutex> g(g_fail_lock); failedNames = g_failures.count; }
    return (size_t)snprintf(out, size,
        "shaders compiled=%llu hit_user=%llu hit_system=%llu hit_seed=%llu hit_archive=%llu reused=%llu failed=%llu failed_names=%zu "
        "meta=%llu meta_failed=%llu msl=%llu msl_cached=%llu msl_failed=%llu stitch=%llu stitch_failed=%llu rev=%s",
        (unsigned long long)g_cc_compiled.load(), (unsigned long long)g_cc_hit_user.load(), (unsigned long long)g_cc_hit_system.load(),
        (unsigned long long)g_cc_hit_seed.load(), (unsigned long long)g_cc_hit_archive.load(), (unsigned long long)g_cc_reused.load(),
        (unsigned long long)g_cc_failed.load(), failedNames, (unsigned long long)g_cc_meta_built.load(),
        (unsigned long long)g_cc_meta_failed.load(), (unsigned long long)g_cc_msl.load(), (unsigned long long)g_cc_msl_cached.load(),
        (unsigned long long)g_cc_msl_failed.load(), (unsigned long long)g_cc_stitch.load(),
        (unsigned long long)g_cc_stitch_failed.load(), plj110nm_compiler_revision());
}

// ---------------------------------------------------------------------------------------------
// Per-device context.

@interface PLJ110NMV2CompilerContext : NSObject {
@public
    __weak id _device;
    PLJ110NmCompiler *_compiler;
    PLJ110NmCache *_cache;
    std::mutex _compileLock;                         // PLJ110NmCompiler is used from one thread at a time
    NSMapTable<NSData *, PLJ110NMV2Shader *> *_shaders;  // cache key -> live shader (dedupe across pipelines)
    NSMapTable<NSData *, PLJ110NMV2Shader *> *_fastShaders; // (libraryId, fn, state) -> live shader (avoids metallib scan)
    std::mutex _shaderLock;
    std::unordered_map<const uint8_t *, PLJ110NmCompileResult *> _meta;   // blob binary -> owning result
    std::mutex _metaLock;
    PLJ110NmMetaOps _metaOps;
}
@end

@implementation PLJ110NMV2CompilerContext
- (void)dealloc {
    for (auto &kv : _meta) { plj110nm_result_free(kv.second); delete kv.second; }
    if (_cache) plj110nm_cache_close(_cache);
    if (_compiler) plj110nm_compiler_destroy(_compiler);
}
@end

static char kPLJ110NMV2CompilerKey;
static PLJ110NMV2CompilerContext *plj110nmv2_cc(id device) {
    return device ? objc_getAssociatedObject(device, &kPLJ110NMV2CompilerKey) : nil;
}
extern "C" PLJ110NmCompiler *plj110nmv2_compiler(id device) { PLJ110NMV2CompilerContext *c = plj110nmv2_cc(device); return c ? c->_compiler : NULL; }
extern "C" PLJ110NmCache *plj110nmv2_compiler_cache(id device) { PLJ110NMV2CompilerContext *c = plj110nmv2_cc(device); return c ? c->_cache : NULL; }

static NSString *const kPLJ110SystemCacheDir = @"/System/Library/Caches/com.plj110.nativemetal";

static NSString *plj110nmv2_user_cache_dir(NSString *leaf) {
    if (getenv("NATIVE_METAL_NO_SHADER_CACHE")) return nil;
    NSString *caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
    if (!caches) caches = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches"];
    NSString *base = [caches stringByAppendingPathComponent:@"com.plj110.nativemetal"];
    NSString *path = leaf.length ? [base stringByAppendingPathComponent:leaf] : base;
    if (![[NSFileManager defaultManager] createDirectoryAtPath:path withIntermediateDirectories:YES attributes:nil error:nil]) return nil;
    return path;
}

// ---------------------------------------------------------------------------------------------
// Reflection -> PLJ110NmShaderInfo (contract section 3).

static bool plj110nmv2_fill_shader_info(const PLJ110NmReflection *r, PLJ110NmShaderInfo *o, NSString **why) {
    memset(o, 0, sizeof *o);
    if (r->sysval_count > 16 || r->varying_count > 32) {
        if (why) *why = [NSString stringWithFormat:@"reflection exceeds PLJ110NmShaderInfo (sysvals %u > 16 or varyings %u > 32)", r->sysval_count, r->varying_count];
        return false;
    }
    o->stage = r->stage;
    o->flags = r->flags;
    o->work_reg_count = r->work_reg_count;
    o->tls_size = r->tls_size;
    o->wls_size = r->wls_size;
    for (int i = 0; i < 3; ++i) o->local_size[i] = r->local_size[i];
    o->preload = r->preload;
    o->secondary_offset = r->secondary_offset;
    o->secondary_work_reg_count = r->secondary_work_reg_count;
    o->secondary_preload = r->secondary_preload;
    o->no_psiz_offset = r->no_psiz_offset;
    o->varying_generic_size = r->varying_generic_size;
    o->fau_words = r->fau_words;
    o->buffer_addr_mask = r->buffer_addr_mask;
    o->buffer_len_mask = r->buffer_len_mask;
    o->fau_const_offset = r->fau_const_offset;
    o->fau_const_count = r->fau_const_count;
    o->texture_table = r->texture_table;
    o->sampler_table = r->sampler_table;
    o->texture_count = r->texture_count;
    o->sampler_count = r->sampler_count;
    o->fb_fetch_mask = r->fb_fetch_mask;
    o->vertex_buffers_used = r->vertex_buffers_used;
    o->sysval_count = r->sysval_count;
    for (uint32_t i = 0; i < r->sysval_count; ++i) {
        o->sysvals[i].id = r->sysvals[i].id;
        o->sysvals[i].fau_offset = r->sysvals[i].fau_offset;
        o->sysvals[i].size = r->sysvals[i].size;
    }
    o->varying_count = r->varying_count;
    for (uint32_t i = 0; i < r->varying_count; ++i) {
        const PLJ110NmVarying &v = r->varyings[i];
        o->varyings[i].slot = v.slot;
        o->varyings[i].metal_location = v.metal_location;
        o->varyings[i].format = v.format;
        o->varyings[i].section = v.section;
        o->varyings[i].offset = v.offset;
        o->varyings[i].ncomps = v.ncomps;
        o->varyings[i].interp = v.interp;
    }
    for (int i = 0; i < 8; ++i) {
        o->color[i].written = r->color[i].written;
        o->color[i].alu_type = r->color[i].alu_type;
        o->color[i].ncomps = r->color[i].ncomps;
        o->color[i].format = r->color[i].format;
    }
    o->fau_consts = r->fau_consts;
    return true;
}

extern "C" bool plj110nmv2_shader_info(const PLJ110NmReflection *r, PLJ110NmShaderInfo *out) { return plj110nmv2_fill_shader_info(r, out, NULL); }

// ---------------------------------------------------------------------------------------------
// Shader objects.

@implementation PLJ110NMV2Shader
- (void)dealloc {
    PLJ110NMV2State *st = plj110nmv2_state(_device);
    if (st && st->_dev && _handle) plj110nm_shader_destroy(st->_dev, _handle);   // deferred by Rust until no commit uses it
    plj110nm_result_free(&_result);
}
@end

static NSString *plj110nmv2_detail(const PLJ110NmCompileResult *r, int32_t status) {
    NSString *s = r->error_detail ? @(r->error_detail) : nil;
    return s.length ? s : @(plj110nm_status_string((PLJ110NmcStatus)status));
}

static NSData *plj110nmv2_fast_shader_key(PLJ110NMV2Function *fn, const PLJ110NmCompileRequest *req) {
    if (!fn || !fn->_library || !fn->_library->_libraryId || req->linked_function_count != 0) return nil;
    NSMutableData *buf = [NSMutableData dataWithCapacity:256];
    const uint64_t libId = fn->_library->_libraryId;
    [buf appendBytes:&libId length:sizeof libId];
    const char *name = req->function_name ? req->function_name : "";
    const uint32_t nameLen = (uint32_t)strlen(name);
    [buf appendBytes:&nameLen length:sizeof nameLen];
    [buf appendBytes:name length:nameLen];
    [buf appendBytes:req->color_formats length:sizeof req->color_formats];
    [buf appendBytes:&req->depth_format length:sizeof req->depth_format];
    [buf appendBytes:&req->stencil_format length:sizeof req->stencil_format];
    [buf appendBytes:&req->sample_count length:sizeof req->sample_count];
    [buf appendBytes:req->local_size_override length:sizeof req->local_size_override];
    [buf appendBytes:&req->imageblock_seed_mask length:sizeof req->imageblock_seed_mask];
    [buf appendBytes:&req->imageblock_writeback_mask length:sizeof req->imageblock_writeback_mask];
    [buf appendBytes:req->imageblock_extent length:sizeof req->imageblock_extent];
    [buf appendBytes:&req->imageblock_layers length:sizeof req->imageblock_layers];
    [buf appendBytes:&req->imageblock_width length:sizeof req->imageblock_width];
    [buf appendBytes:&req->imageblock_height length:sizeof req->imageblock_height];
    [buf appendBytes:&req->flags length:sizeof req->flags];
    const uint32_t fcCount = req->function_constant_count;
    [buf appendBytes:&fcCount length:sizeof fcCount];
    for (uint32_t i = 0; i < fcCount; ++i) {
        const PLJ110NmFunctionConstant &fc = req->function_constants[i];
        [buf appendBytes:&fc.index length:sizeof fc.index];
        [buf appendBytes:&fc.type length:sizeof fc.type];
        const uint32_t sz = fc.size <= sizeof fc.data ? fc.size : (uint32_t)sizeof fc.data;
        [buf appendBytes:&sz length:sizeof sz];
        if (sz) [buf appendBytes:fc.data length:sz];
    }
    const uint8_t hasVd = req->vertex_descriptor ? 1 : 0;
    [buf appendBytes:&hasVd length:1];
    if (req->vertex_descriptor) {
        const PLJ110NmVertexDescriptor *vd = req->vertex_descriptor;
        [buf appendBytes:&vd->attribute_mask length:sizeof vd->attribute_mask];
        [buf appendBytes:&vd->layout_mask length:sizeof vd->layout_mask];
        for (uint32_t m = vd->attribute_mask; m; m &= m - 1) {
            const unsigned a = (unsigned)__builtin_ctz(m);
            if (a < PLJ110NMC_MAX_VERTEX_ATTRIBS)
                [buf appendBytes:&vd->attributes[a] length:sizeof(PLJ110NmVertexAttribute)];
        }
        for (uint32_t m = vd->layout_mask; m; m &= m - 1) {
            const unsigned l = (unsigned)__builtin_ctz(m);
            if (l < PLJ110NMC_MAX_VERTEX_BUFFERS)
                [buf appendBytes:&vd->layouts[l] length:sizeof(PLJ110NmVertexLayout)];
        }
    }
    const uint32_t vlSize = (uint32_t)req->vs_varying_layout_size;
    [buf appendBytes:&vlSize length:sizeof vlSize];
    if (vlSize && req->vs_varying_layout) [buf appendBytes:req->vs_varying_layout length:vlSize];
    return buf;
}

extern "C" PLJ110NMV2Shader *plj110nmv2_compile_stage(id device, const PLJ110NMV2StageRequest *sr, NSError **error) {
    if (error) *error = nil;
    PLJ110NMV2CompilerContext *cc = plj110nmv2_cc(device);
    PLJ110NMV2State *st = plj110nmv2_state(device);
    PLJ110NMV2Function *fn = sr->function;
    if (!cc || !cc->_compiler || !st) {
        if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorInternal, @"the NativeMetal V2 compiler is not available");
        return nil;
    }
    if (![(id)fn isKindOfClass:[PLJ110NMV2Function class]] || !fn->_library->_metallib.length) {
        if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound, @"foreign or empty MTLFunction");
        return nil;
    }
    PLJ110NmCompileRequest req;
    memset(&req, 0, sizeof req);
    req.metallib_bytes = (const uint8_t *)fn->_library->_metallib.bytes;
    req.metallib_size = fn->_library->_metallib.length;
    req.function_name = fn->_name.UTF8String;
    req.function_constants = fn->_constants.empty() ? NULL : fn->_constants.data();
    req.function_constant_count = (uint32_t)fn->_constants.size();
    req.vertex_descriptor = sr->vertex_descriptor;
    for (int i = 0; i < 8; ++i) req.color_formats[i] = sr->color_formats[i];
    req.depth_format = sr->depth_format;
    req.stencil_format = sr->stencil_format;
    req.sample_count = sr->sample_count ?: 1;
    for (int i = 0; i < 3; ++i) req.local_size_override[i] = sr->local_size[i];
    req.imageblock_seed_mask = sr->imageblock_seed_mask;
    req.imageblock_writeback_mask = sr->imageblock_writeback_mask;
    req.imageblock_extent[0] = sr->imageblock_extent[0];
    req.imageblock_extent[1] = sr->imageblock_extent[1];
    req.imageblock_layers = sr->imageblock_layers;
    req.imageblock_width = sr->imageblock_width;
    req.imageblock_height = sr->imageblock_height;
    req.vs_varying_layout = sr->vs_varying_layout;
    req.vs_varying_layout_size = sr->vs_varying_layout_size;
    if ([device respondsToSelector:@selector(argumentBuffersSupport)] &&
        [(id<MTLDevice>)device argumentBuffersSupport] == MTLArgumentBuffersTier2)
        req.flags |= PLJ110NMC_FLAG_TIER2_ARGBUF;
    req.flags |= sr->compile_flags;
    // Dynamic libraries: preloaded + recorded dependencies expand into linked functions, so
    // their bodies are compiled into this stage and hashed into the shader cache key.
    NSMutableArray *linkedFunctions = [NSMutableArray arrayWithArray:sr->linked ?: @[]];
    {
        NSString *why = nil;
        if (!plj110nmv2_dynamic_expand(device, fn->_library, sr->preloaded, linkedFunctions, &why)) {
            if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure,
                                                 why ?: @"dynamic library resolution failed");
            return nil;
        }
    }
    std::vector<PLJ110NmLinkedFunction> linked;
    for (id f in linkedFunctions) {
        if (![f isKindOfClass:[PLJ110NMV2Function class]]) {
            if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound, @"foreign linked function");
            return nil;
        }
        PLJ110NMV2Function *lf = (PLJ110NMV2Function *)f;
        PLJ110NmLinkedFunction l;
        memset(&l, 0, sizeof l);
        // The caller references the exported name. Look up the body by its original entry.
        l.symbol_name = lf.name.UTF8String;
        if (lf->_specializedName) {
            static std::atomic<unsigned> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 12)
                plj110nmv2_log("linked symbol=%s entry=%s", l.symbol_name, lf->_name.UTF8String);
        }
        l.metallib_bytes = (const uint8_t *)lf->_library->_metallib.bytes;
        l.metallib_size = lf->_library->_metallib.length;
        l.entry_name = lf->_name.UTF8String;
        l.function_constants = lf->_constants.empty() ? NULL : lf->_constants.data();
        l.function_constant_count = (uint32_t)lf->_constants.size();
        linked.push_back(l);
    }
    req.linked_functions = linked.empty() ? NULL : linked.data();
    req.linked_function_count = (uint32_t)linked.size();

    NSData *fastKey = (!sr->store_archive && !(req.flags & PLJ110NMC_FLAG_CAPTURE_NIR))
                      ? plj110nmv2_fast_shader_key(fn, &req) : nil;
    if (fastKey) {
        std::lock_guard<std::mutex> g(cc->_shaderLock);
        PLJ110NMV2Shader *live = [cc->_fastShaders objectForKey:fastKey];
        if (live) { ++g_cc_reused; return live; }
    }

    PLJ110NmCacheKey key;
    const bool haveKey = plj110nm_cache_key(&req, &key) == PLJ110NMC_OK;
    if (!haveKey) memset(&key, 0, sizeof key);
    NSData *keyData = [NSData dataWithBytes:key.bytes length:sizeof key.bytes];
    {
        std::lock_guard<std::mutex> g(cc->_shaderLock);
        PLJ110NMV2Shader *live = [cc->_shaders objectForKey:keyData];
        if (live && !sr->store_archive) {
            if (fastKey) [cc->_fastShaders setObject:live forKey:fastKey];
            ++g_cc_reused;
            return live;
        }
        if (live) {
            PLJ110NMV2BinaryArchive *dst = sr->store_archive;
            std::lock_guard<std::mutex> ga(dst->_lock);
            PLJ110NmcStatus ss = dst->_cache ? plj110nm_cache_store(dst->_cache, &key, &live->_result) : PLJ110NMC_ERR_IO;
            if (ss != PLJ110NMC_OK) {
                if (error) *error = plj110nmv2_error(MTLBinaryArchiveDomain, MTLBinaryArchiveErrorUnexpectedElement,
                                                 [NSString stringWithFormat:@"%@: archive store failed (%s)", fn->_name, plj110nm_status_string(ss)]);
                return nil;
            }
            ++g_cc_reused;
            return live;
        }
    }

    PLJ110NMV2Shader *sh = [PLJ110NMV2Shader new];
    sh->_device = device;
    sh->_name = fn->_name;
    memset(&sh->_result, 0, sizeof sh->_result);
    bool have = false;
    // Binary archives first (MTLBinaryArchive semantics: a hit needs no compile).
    for (id a in sr->archives) {
        if (![a isKindOfClass:[PLJ110NMV2BinaryArchive class]]) {
            if (error) *error = plj110nmv2_error(MTLBinaryArchiveDomain, MTLBinaryArchiveErrorInvalidFile, @"foreign binary archive");
            return nil;
        }
        PLJ110NMV2BinaryArchive *ar = (PLJ110NMV2BinaryArchive *)a;
        PLJ110NmcCacheSource src = PLJ110NMC_CACHE_NONE;
        std::lock_guard<std::mutex> g(ar->_lock);
        if (ar->_cache && plj110nm_cache_lookup(ar->_cache, &key, &sh->_result, &src) == PLJ110NMC_OK && sh->_result.status == PLJ110NMC_OK) {
            have = true;
            sh->_source = src;
            ++g_cc_hit_archive;
            break;
        }
        plj110nm_result_free(&sh->_result);
        memset(&sh->_result, 0, sizeof sh->_result);
    }
    if (!have && sr->fail_on_archive_miss && sr->archives.count) {
        if (error) *error = plj110nmv2_error(MTLBinaryArchiveDomain, MTLBinaryArchiveErrorCompilationFailure,
                                         [NSString stringWithFormat:@"%@: not in the binary archives (MTLPipelineOptionFailOnBinaryArchiveMiss)", fn->_name]);
        return nil;
    }
    if (!have) {
        PLJ110NmcCacheSource src = PLJ110NMC_CACHE_NONE;
        PLJ110NmcStatus s = PLJ110NMC_ERR_CACHE_MISS;
        const bool useDiskCache = cc->_cache && haveKey && !(req.flags & PLJ110NMC_FLAG_CAPTURE_NIR);
        if (useDiskCache) {
            s = plj110nm_cache_lookup(cc->_cache, &key, &sh->_result, &src);
            if (s != PLJ110NMC_OK || sh->_result.status != PLJ110NMC_OK) {
                plj110nm_result_free(&sh->_result);
                memset(&sh->_result, 0, sizeof sh->_result);
                s = PLJ110NMC_ERR_CACHE_MISS;
            } else if (req.flags & PLJ110NMC_FLAG_CAPTURE_DISASM) {
                sh->_result.disasm_text = plj110nm_disassemble(sh->_result.binary, sh->_result.binary_size, 0);
            }
        }
        if (s != PLJ110NMC_OK) {
            {
                std::lock_guard<std::mutex> g(cc->_compileLock);
                s = plj110nm_compile(cc->_compiler, &req, &sh->_result);
            }
            if (s == PLJ110NMC_OK && sh->_result.status == PLJ110NMC_OK) {
                src = PLJ110NMC_CACHE_COMPILED;
                if (useDiskCache) (void)plj110nm_cache_store(cc->_cache, &key, &sh->_result);
            }
        }
        if (s != PLJ110NMC_OK || sh->_result.status != PLJ110NMC_OK) {
            int32_t code = s != PLJ110NMC_OK ? s : sh->_result.status;
            NSString *detail = plj110nmv2_detail(&sh->_result, code);
            plj110nmv2_record_failure(fn->_name, code, detail);
            if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure,
                                             [NSString stringWithFormat:@"%@: %@", fn->_name, detail]);
            return nil;   // sh's dealloc frees the result
        }
        sh->_source = src;
        switch (src) {
        case PLJ110NMC_CACHE_USER: ++g_cc_hit_user; break;
        case PLJ110NMC_CACHE_SYSTEM: ++g_cc_hit_system; break;
        case PLJ110NMC_CACHE_SEED_PACK: ++g_cc_hit_seed; break;
        default: ++g_cc_compiled; break;
        }
    }
    if (PLJ110NMV2BinaryArchive *dst = sr->store_archive) {
        std::lock_guard<std::mutex> ga(dst->_lock);
        PLJ110NmcStatus ss = dst->_cache ? plj110nm_cache_store(dst->_cache, &key, &sh->_result) : PLJ110NMC_ERR_IO;
        if (ss != PLJ110NMC_OK) {
            if (error) *error = plj110nmv2_error(MTLBinaryArchiveDomain, MTLBinaryArchiveErrorUnexpectedElement,
                                             [NSString stringWithFormat:@"%@: archive store failed (%s)", fn->_name, plj110nm_status_string(ss)]);
            return nil;
        }
    }
    PLJ110NmShaderInfo info;
    NSString *why = nil;
    if (!plj110nmv2_fill_shader_info(&sh->_result.reflection, &info, &why)) {
        plj110nmv2_record_failure(fn->_name, PLJ110NMC_ERR_RESOURCE_LIMIT, why);
        if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, why);
        return nil;
    }
    const auto &reflection = sh->_result.reflection;
    PLJ110NmInlineSamplerDesc inlineSamplers[16];
    if (reflection.inline_sampler_count > sizeof inlineSamplers / sizeof inlineSamplers[0] ||
        (reflection.inline_sampler_count && !reflection.inline_samplers)) {
        NSString *detail = @"Invalid constexpr sampler reflection";
        plj110nmv2_record_failure(fn->_name, PLJ110NMC_ERR_RESOURCE_LIMIT, detail);
        if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, detail);
        return nil;
    }
    for (uint32_t i = 0; i < reflection.inline_sampler_count; ++i) {
        const auto &s = reflection.inline_samplers[i];
        inlineSamplers[i] = {s.sampler_table_index, s.address_s, s.address_t, s.address_r,
                             s.mag_filter, s.min_filter, s.mip_filter, s.unnormalized_coords,
                             s.compare_func, s.max_anisotropy, s.border_color, s.lod_min, s.lod_max};
    }
    int32_t r = plj110nm_shader_create_with_inline_samplers(st->_dev, sh->_result.binary, sh->_result.binary_size, &info,
                                                       inlineSamplers, reflection.inline_sampler_count, &sh->_handle);
    if (r != PLJ110NM_OK) {
        NSString *detail = [NSString stringWithFormat:@"plj110nm_shader_create r=%d %@", r, plj110nmv2_last_error(st)];
        plj110nmv2_record_failure(fn->_name, r, detail);
        if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorInternal, detail);
        return nil;
    }
    // 528: the fault dump names shaders by handle (SPD/BIN shader=N); this line maps it to the function.
    if (plj110nmv2_diagnostics()) plj110nmv2_log("shader id=%llu name=%s bytes=%llu", (unsigned long long)sh->_handle, fn->_name.UTF8String ?: "?",
               (unsigned long long)sh->_result.binary_size);
    NSString *name = fn->_name;
    if ([name isEqualToString:@"st_fs"] || [name isEqualToString:@"st_fse"]) {
        const auto *code = sh->_result.binary;
        size_t size = sh->_result.binary_size;
        plj110nmv2_log("DBG shader %s req=%x refl=%x source=%u samples=%u rt0=%u depth=%u stencil=%u",
                   name.UTF8String, req.flags, info.flags, (unsigned)sh->_source, req.sample_count,
                   req.color_formats[0], req.depth_format, req.stencil_format);
        for (size_t offset = 0; offset < size; offset += 16) {
            char hex[33] = {};
            uint32_t hash = 0x811c9dc5u;
            for (size_t i = 0; i < 16 && offset + i < size; ++i) {
                uint8_t byte = code[offset + i];
                static constexpr char digits[] = "0123456789abcdef";
                hex[2 * i] = digits[byte >> 4];
                hex[2 * i + 1] = digits[byte & 15];
                hash = (hash ^ byte) * 0x01000193u;
            }
            plj110nmv2_log("DBG code %s off=%zx %s h=%08x", name.UTF8String, offset, hex, hash);
        }
    }
    {
        std::lock_guard<std::mutex> g(cc->_shaderLock);
        [cc->_shaders setObject:sh forKey:keyData];
        if (fastKey) [cc->_fastShaders setObject:sh forKey:fastKey];
    }
    return sh;
}

// ---------------------------------------------------------------------------------------------
// Meta shaders for the planner (contract section 4).

// Publishes a meta compile result to the planner's blob (the binary stays owned by cc until release).
static int32_t plj110nmv2_meta_publish(PLJ110NMV2CompilerContext *cc, PLJ110NmcStatus s, PLJ110NmCompileResult *res, PLJ110NmMetaBlob *out, NSString *name) {
    NSString *why = nil;
    if (s != PLJ110NMC_OK || res->status != PLJ110NMC_OK || !res->binary || !plj110nmv2_fill_shader_info(&res->reflection, &out->info, &why)) {
        ++g_cc_meta_failed;
        plj110nmv2_record_failure(name, s != PLJ110NMC_OK ? s : res->status, why ?: plj110nmv2_detail(res, s != PLJ110NMC_OK ? s : res->status));
        plj110nm_result_free(res);
        delete res;
        return PLJ110NM_ERR_UNSUPPORTED;
    }
    out->binary = res->binary;
    out->size = res->binary_size;
    {
        std::lock_guard<std::mutex> g(cc->_metaLock);
        cc->_meta[res->binary] = res;
    }
    ++g_cc_meta_built;
    return PLJ110NM_OK;
}

static int32_t plj110nmv2_meta_build(void *ctx, uint32_t kind, uint32_t pixel_format, uint32_t dim, uint32_t flags, PLJ110NmMetaBlob *out) {
    PLJ110NMV2CompilerContext *cc = (__bridge PLJ110NMV2CompilerContext *)ctx;
    if (!cc || !cc->_compiler || !out) return PLJ110NM_ERR_INVALID_ARG;
    PLJ110NmcMetaKey key = {kind, pixel_format, dim, flags};
    PLJ110NmCompileResult *res = new PLJ110NmCompileResult();
    memset(res, 0, sizeof *res);
    PLJ110NmcStatus s;
    {
        std::lock_guard<std::mutex> g(cc->_compileLock);
        s = plj110nm_compile_meta(cc->_compiler, &key, res);
    }
    NSString *name = [NSString stringWithFormat:@"<meta kind=%u fmt=%u dim=%u flags=%u>", kind, pixel_format, dim, flags];
    return plj110nmv2_meta_publish(cc, s, res, out, name);
}

// Kind 9: the multi-output colour preload (ABI 2). The key carries one pixel format per colour output.
static int32_t plj110nmv2_meta_build_mrt(void *ctx, const PLJ110NmMetaKeyMrt *key, PLJ110NmMetaBlob *out) {
    PLJ110NMV2CompilerContext *cc = (__bridge PLJ110NMV2CompilerContext *)ctx;
    if (!cc || !cc->_compiler || !key || !out) return PLJ110NM_ERR_INVALID_ARG;
    PLJ110NmcMetaKeyMrt k;
    memset(&k, 0, sizeof k);
    k.kind = key->kind;
    k.loaded_mask = key->loaded_mask;
    for (int i = 0; i < 8; ++i) k.pixel_format[i] = key->pixel_format[i];
    k.flags = key->flags;
    PLJ110NmCompileResult *res = new PLJ110NmCompileResult();
    memset(res, 0, sizeof *res);
    PLJ110NmcStatus s;
    {
        std::lock_guard<std::mutex> g(cc->_compileLock);
        s = plj110nm_compile_meta_mrt(cc->_compiler, &k, res);
    }
    NSString *name = [NSString stringWithFormat:@"<meta kind=9 loaded=0x%x>", key->loaded_mask];
    return plj110nmv2_meta_publish(cc, s, res, out, name);
}

static int32_t plj110nmv2_meta_build_blend(void *ctx, const PLJ110NmMetaKeyBlend *key, PLJ110NmMetaBlob *out) {
    PLJ110NMV2CompilerContext *cc = (__bridge PLJ110NMV2CompilerContext *)ctx;
    if (!cc || !cc->_compiler || !key || !out) return PLJ110NM_ERR_INVALID_ARG;
    PLJ110NmcBlendKey k;
    memset(&k, 0, sizeof k);
    k.rt = key->rt;
    k.pixel_format = key->pixel_format;
    k.src0_type = key->src0_type;
    k.src1_type = key->src1_type;
    k.blend_enable = key->blend_enable;
    k.rgb_op = key->rgb_op;
    k.rgb_src = key->rgb_src;
    k.rgb_dst = key->rgb_dst;
    k.alpha_op = key->alpha_op;
    k.alpha_src = key->alpha_src;
    k.alpha_dst = key->alpha_dst;
    k.color_mask = key->color_mask;
    k.sample_count = key->sample_count;
    k.internal_desc = key->internal_desc;
    k.flags = key->flags;
    PLJ110NmCompileResult *res = new PLJ110NmCompileResult();
    memset(res, 0, sizeof *res);
    PLJ110NmcStatus s;
    {
        std::lock_guard<std::mutex> g(cc->_compileLock);
        s = plj110nm_compile_blend(cc->_compiler, &k, res);
    }
    NSString *name = [NSString stringWithFormat:@"<blend rt=%u fmt=%u>", key->rt, key->pixel_format];
    return plj110nmv2_meta_publish(cc, s, res, out, name);
}

static void plj110nmv2_meta_release(void *ctx, PLJ110NmMetaBlob *blob) {
    PLJ110NMV2CompilerContext *cc = (__bridge PLJ110NMV2CompilerContext *)ctx;
    if (!cc || !blob || !blob->binary) return;
    PLJ110NmCompileResult *res = NULL;
    {
        std::lock_guard<std::mutex> g(cc->_metaLock);
        auto it = cc->_meta.find(blob->binary);
        if (it != cc->_meta.end()) { res = it->second; cc->_meta.erase(it); }
    }
    if (res) { plj110nm_result_free(res); delete res; }
    blob->binary = NULL;
    blob->size = 0;
}

extern "C" void plj110nmv2_compiler_attach(id device) {
    PLJ110NMV2State *st = plj110nmv2_state(device);
    if (!st || plj110nmv2_cc(device)) return;
    PLJ110NMV2CompilerContext *cc = [PLJ110NMV2CompilerContext new];
    cc->_device = device;
    cc->_shaders = [NSMapTable strongToWeakObjectsMapTable];
    cc->_fastShaders = [NSMapTable strongToWeakObjectsMapTable];
    PLJ110NmcStatus s = plj110nm_compiler_create(st->_info.gpu_id, &cc->_compiler);
    if (s != PLJ110NMC_OK) {
        plj110nmv2_log("compiler unavailable gpu_id=0x%llx status=%d (%s): every pipeline will fail with an NSError",
                   (unsigned long long)st->_info.gpu_id, s, plj110nm_status_string(s));
        cc->_compiler = NULL;
    }
    NSString *user = plj110nmv2_user_cache_dir(nil);
    NSMutableArray<NSString *> *packs = [NSMutableArray array];
    NSString *seedDir = [kPLJ110SystemCacheDir stringByAppendingPathComponent:@"seed"];
    for (NSString *f in [[[NSFileManager defaultManager] contentsOfDirectoryAtPath:seedDir error:nil] sortedArrayUsingSelector:@selector(compare:)])
        if ([f.pathExtension isEqualToString:@"nmairpk"]) [packs addObject:[seedDir stringByAppendingPathComponent:f]];
    std::vector<const char *> packPaths;
    for (NSString *p in packs) packPaths.push_back(p.fileSystemRepresentation);
    BOOL isDir = NO;
    BOOL hasSystem = [[NSFileManager defaultManager] fileExistsAtPath:kPLJ110SystemCacheDir isDirectory:&isDir] && isDir;
    PLJ110NmCacheConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.user_dir = user.fileSystemRepresentation;
    cfg.system_dir = hasSystem ? kPLJ110SystemCacheDir.fileSystemRepresentation : NULL;
    cfg.seed_packs = packPaths.empty() ? NULL : packPaths.data();
    cfg.seed_pack_count = (uint32_t)packPaths.size();
    s = plj110nm_cache_open(&cfg, &cc->_cache);
    if (s != PLJ110NMC_OK) {
        plj110nmv2_log("shader cache unavailable status=%d (%s); compiling without a disk cache", s, plj110nm_status_string(s));
        cc->_cache = NULL;
    }
    objc_setAssociatedObject(device, &kPLJ110NMV2CompilerKey, cc, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (cc->_compiler) {
        memset(&cc->_metaOps, 0, sizeof cc->_metaOps);
        cc->_metaOps.abi = PLJ110NM_META_OPS_ABI;
        cc->_metaOps.ctx = (__bridge void *)cc;   // the context lives as long as the device (associated, retained)
        cc->_metaOps.build = plj110nmv2_meta_build;
        cc->_metaOps.release = plj110nmv2_meta_release;
        cc->_metaOps.build_preload_mrt = plj110nmv2_meta_build_mrt;
        cc->_metaOps.build_blend = plj110nmv2_meta_build_blend;
        int32_t r = plj110nm_device_set_meta_ops(st->_dev, &cc->_metaOps);
        if (r != PLJ110NM_OK) plj110nmv2_log("meta-shader provider refused r=%d %s", r, plj110nmv2_last_error(st).UTF8String);
    }
    plj110nmv2_log("compiler attached rev=%s cache=%s user=%s system=%s seed_packs=%lu", plj110nm_compiler_revision(),
               cc->_cache ? "on" : "off", user ? user.UTF8String : "-", hasSystem ? kPLJ110SystemCacheDir.UTF8String : "-",
               (unsigned long)packs.count);
}

// ---------------------------------------------------------------------------------------------
// MSL -> AIR (metallib) through the stock MTLCompiler.framework (port of the legacy
// NativeMetalCompiler.inc). Replies are cached per compiler LC_UUID + request bytes.

typedef void (^PLJ110NMV2CodeGenReply)(int32_t status, const void *reply, size_t length, const char *message);

struct PLJ110NMV2MslCacheHeader { uint32_t magic, warningBytes; uint64_t metallibBytes; unsigned char digest[CC_SHA256_DIGEST_LENGTH]; };
static const uint32_t kPLJ110MslCacheMagic = 0x32435358;   // "XSC2"

static NSString *plj110nmv2_msl_cache_path(const unsigned char uuid[16], uint32_t type, const std::vector<uint8_t> &request) {
    static NSString *dir;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ dir = plj110nmv2_user_cache_dir(@"msl"); });
    if (!dir) return nil;
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    CC_SHA256_Update(&c, uuid, 16);
    CC_SHA256_Update(&c, &type, sizeof type);
    CC_SHA256_Update(&c, request.data(), (CC_LONG)request.size());
    unsigned char key[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(key, &c);
    char name[2 * CC_SHA256_DIGEST_LENGTH + 8];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) snprintf(name + 2 * i, 3, "%02x", key[i]);
    strlcat(name, ".reply", sizeof name);
    return [dir stringByAppendingPathComponent:@(name)];
}

static bool plj110nmv2_msl_cache_read(NSString *path, NSData **metallib, NSString **warnings) {
    NSData *file = path ? [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil] : nil;
    PLJ110NMV2MslCacheHeader h;
    if (file.length < sizeof h || file.length > (256u << 20)) return false;
    memcpy(&h, file.bytes, sizeof h);
    if (h.magic != kPLJ110MslCacheMagic || h.metallibBytes < 4 || h.warningBytes > file.length - sizeof h ||
        h.metallibBytes != file.length - sizeof h - h.warningBytes) return false;
    const uint8_t *payload = (const uint8_t *)file.bytes + sizeof h;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(payload, (CC_LONG)(h.warningBytes + h.metallibBytes), digest);
    if (memcmp(digest, h.digest, sizeof digest) || memcmp(payload + h.warningBytes, "MTLB", 4)) return false;
    *warnings = h.warningBytes ? [[NSString alloc] initWithBytes:payload length:h.warningBytes encoding:NSUTF8StringEncoding] : nil;
    *metallib = [NSData dataWithBytes:payload + h.warningBytes length:(NSUInteger)h.metallibBytes];
    return true;
}

static void plj110nmv2_msl_cache_write(NSString *path, NSData *metallib, NSString *warnings) {
    if (!path || !metallib.length || metallib.length > (256u << 20) || warnings.length > (1u << 20)) return;
    NSData *warned = [warnings dataUsingEncoding:NSUTF8StringEncoding];
    PLJ110NMV2MslCacheHeader h = {kPLJ110MslCacheMagic, (uint32_t)warned.length, metallib.length, {}};
    NSMutableData *file = [NSMutableData dataWithCapacity:sizeof h + warned.length + metallib.length];
    [file appendBytes:&h length:sizeof h];
    if (warned.length) [file appendData:warned];
    [file appendData:metallib];
    uint8_t *bytes = (uint8_t *)file.mutableBytes;
    CC_SHA256(bytes + sizeof h, (CC_LONG)(warned.length + metallib.length), ((PLJ110NMV2MslCacheHeader *)bytes)->digest);
    NSString *tmp = [path stringByAppendingFormat:@".%d.%u.tmp", getpid(), pthread_mach_thread_np(pthread_self())];
    if (![file writeToFile:tmp atomically:NO] || rename(tmp.fileSystemRepresentation, path.fileSystemRepresentation))
        unlink(tmp.fileSystemRepresentation);
}

static NSData *plj110nmv2_codegen_request(uint32_t type, const std::vector<uint8_t> &request, NSString **warnings, NSString **failure) {
    if (request.empty() || request.size() > (256u << 20)) { *failure = @"Metal compiler request exceeds the 256 MiB budget"; return nil; }
    static void *service;
    static void (*build)(void *, void *, uint32_t, const void *, size_t, PLJ110NMV2CodeGenReply);
    static unsigned char compilerUuid[16];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        static const char kFramework[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework";
        // The system top-level path, the version Metal.framework itself names, or Current; never a guess
        // at the highest installed compiler's private wire ABI.
        std::string path = std::string(kFramework) + "/MTLCompiler";
        void *library = dlopen(path.c_str(), RTLD_NOW);
        if (!library) {
            static const char kPrefix[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/";
            for (uint32_t i = 0, n = _dyld_image_count(); i < n && !library; i++) {
                const char *name = _dyld_get_image_name(i);
                if (!name || !strstr(name, "/Metal.framework/") || strcmp(strrchr(name, '/'), "/Metal")) continue;
                unsigned long size = 0;
                const char *strings = (const char *)getsectiondata((const struct mach_header_64 *)_dyld_get_image_header(i), "__TEXT", "__cstring", &size);
                for (unsigned long at = 0; strings && at + sizeof kPrefix < size;) {
                    const char *text = strings + at;
                    const size_t length = strnlen(text, size - at);
                    if (!strncmp(text, kPrefix, sizeof kPrefix - 1) && length > sizeof kPrefix && !strcmp(text + length - 12, "/MTLCompiler")) {
                        path.assign(text, length);
                        library = dlopen(path.c_str(), RTLD_NOW);
                        break;
                    }
                    at += length + 1;
                }
            }
        }
        if (!library && !access((std::string(kFramework) + "/Versions/Current/MTLCompiler").c_str(), R_OK)) {
            path = std::string(kFramework) + "/Versions/Current/MTLCompiler";
            library = dlopen(path.c_str(), RTLD_NOW);
        }
        void *(*create)(const char *) = library ? (void *(*)(const char *))dlsym(library, "MTLCodeGenServiceCreate") : nullptr;
        build = library ? (void (*)(void *, void *, uint32_t, const void *, size_t, PLJ110NMV2CodeGenReply))dlsym(library, "MTLCodeGenServiceBuildRequest") : nullptr;
        service = create && build ? create("plj110-nativemetal-v2") : nullptr;
        Dl_info info;
        if (build && dladdr((const void *)build, &info) && info.dli_fbase) {
            const mach_header_64 *header = (const mach_header_64 *)info.dli_fbase;
            const uint8_t *command = (const uint8_t *)(header + 1);
            for (uint32_t i = 0; i < header->ncmds; i++, command += ((const load_command *)command)->cmdsize)
                if (((const load_command *)command)->cmd == LC_UUID) { memcpy(compilerUuid, ((const uuid_command *)command)->uuid, 16); break; }
        }
        plj110nmv2_log("MTLCompiler %s path=%s", service ? "loaded" : "UNAVAILABLE", library ? path.c_str() : "-");
    });
    if (!service) { *failure = @"the system's Metal compiler (MTLCompiler.framework) is not available"; return nil; }
    NSString *cached = plj110nmv2_msl_cache_path(compilerUuid, type, request);
    NSData *kept = nil;
    NSString *keptWarnings = nil;
    if (plj110nmv2_msl_cache_read(cached, &kept, &keptWarnings)) {
        ++g_cc_msl_cached;
        *warnings = keptWarnings;
        *failure = nil;
        return kept;
    }
    __block NSData *metallib = nil;
    __block NSString *warned = nil, *message = nil;
    __block bool called = false;
    {
        static PLJ110NMV2CompilerWorker worker;
        const bool ran = worker.run(^{
            build(service, nullptr, type, request.data(), request.size(), ^(int32_t status, const void *reply, size_t length, const char *why) {
                called = true;
                uint32_t header = 0, warning = 0;
                if (reply && length >= 16) { memcpy(&header, (const uint8_t *)reply + 8, 4); memcpy(&warning, (const uint8_t *)reply + 12, 4); }
                if (status || !reply || length < 16 || length > (256u << 20) || header < 16 || (uint64_t)header + warning > length) {
                    message = why && *why ? @(why) : [NSString stringWithFormat:@"the Metal compiler failed (status %d)", status];
                    return;
                }
                if (length - header - warning < 4 || memcmp((const uint8_t *)reply + header + warning, "MTLB", 4)) { message = @"Metal compiler returned no metallib"; return; }
                if (warning) warned = [[NSString alloc] initWithBytes:(const uint8_t *)reply + header length:warning encoding:NSUTF8StringEncoding];
                metallib = [NSData dataWithBytes:(const uint8_t *)reply + header + warning length:length - header - warning];
            });
        });
        if (!ran) message = @"Metal compiler worker could not run on its 16 MiB stack";
    }
    if (!called && !message) message = @"the Metal compiler did not answer synchronously";
    *warnings = warned;
    *failure = message;
    if (!message) plj110nmv2_msl_cache_write(cached, metallib, warned);
    return message ? nil : metallib;
}

static NSString *plj110nmv2_compile_argument(NSString *text) {
    if ([text rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@" \t\"\\'"]].location == NSNotFound) return text;
    NSString *escaped = [[text stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"] stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    return [NSString stringWithFormat:@"\"%@\"", escaped];
}

// Front-end arguments for a set of compile options, as Metal passes them.
static NSString *plj110nmv2_compile_arguments(MTLCompileOptions *options) {
    NSMutableArray<NSString *> *args = [NSMutableArray arrayWithObjects:@"--driver-mode=metal", @"-x", @"metal", nil];
    const NSUInteger version = options && options.languageVersion ? (NSUInteger)options.languageVersion : (NSUInteger)MTLLanguageVersion3_0;
    const unsigned major = (unsigned)(version >> 16), minor = (unsigned)(version & 0xffff);
    [args addObject:[NSString stringWithFormat:major >= 3 ? @"-std=metal%u.%u" : @"-std=ios-metal%u.%u", major, minor]];
    const BOOL fast = options ? ((BOOL (*)(id, SEL))objc_msgSend)(options, sel_registerName("fastMathEnabled")) : YES;
    [args addObject:fast ? @"-ffast-math" : @"-fno-fast-math"];
    if (options.preserveInvariance) [args addObject:@"-fpreserve-invariance"];
    if (options.optimizationLevel == MTLLibraryOptimizationLevelSize) [args addObject:@"-Os"];
    [options.preprocessorMacros enumerateKeysAndObjectsUsingBlock:^(NSString *name, NSObject *value, BOOL *) {
        [args addObject:plj110nmv2_compile_argument([NSString stringWithFormat:@"-D%@=%@", name, value])];
    }];
    [args addObject:plj110nmv2_compile_argument([@"-fmodules-cache-path=" stringByAppendingString:
                                             [NSTemporaryDirectory() stringByAppendingPathComponent:@"plj110nmv2-msl"]])];
    return [args componentsJoinedByString:@" "];
}

// Metal source request (type 13): two little-endian u64 lengths, the source NUL-padded to a multiple of
// 4 bytes, then the NUL-terminated arguments.
extern "C" NSData *plj110nmv2_compile_msl(id device, NSString *source, MTLCompileOptions *options, NSString **warnings, NSError **error) {
    if (warnings) *warnings = nil;
    if (error) *error = nil;
    ++g_cc_msl;
    {
        // Dynamic libraries compile to ordinary AIR metallibs here; type/installName/libraries
        // are recorded on the MTLLibrary and linked at pipeline creation. Validate up front so
        // a missing install name or foreign dependency fails before the compiler runs.
        if (NSString *why = plj110nmv2_library_attach_options(nil, options)) {
            ++g_cc_msl_failed;
            if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, why);
            return nil;
        }
    }
    NSData *text = [source dataUsingEncoding:NSUTF8StringEncoding];
    NSString *arguments = plj110nmv2_compile_arguments(options);
    const char *opts = arguments.UTF8String;
    if (!text || !opts || text.length > (128u << 20) || strlen(opts) > (1u << 20)) {
        ++g_cc_msl_failed;
        if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, @"invalid or oversized Metal source");
        return nil;
    }
    const uint64_t sourceBytes = (text.length + 1 + 3) & ~uint64_t(3), optionBytes = strlen(opts) + 1;
    std::vector<uint8_t> request(16 + sourceBytes + optionBytes, 0);
    memcpy(request.data(), &sourceBytes, 8);
    memcpy(request.data() + 8, &optionBytes, 8);
    memcpy(request.data() + 16, text.bytes, text.length);
    memcpy(request.data() + 16 + sourceBytes, opts, optionBytes);
    NSString *warned = nil, *failure = nil;
    NSData *metallib = plj110nmv2_codegen_request(13, request, &warned, &failure);
    if (warnings) *warnings = warned;
    if (!metallib) {
        ++g_cc_msl_failed;
        if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, failure);
    }
    return metallib;
}

// Function stitching request (type 14): the stock compiler stitches the graphs
// (DAG text from _MTLDevice's newDagStringWithGraphs:, one wrapped bitcode per
// descriptor function) into a real metallib, exactly as it compiles MSL above.
// The result is an ordinary metallib: library, reflection and pipeline creation
// downstream need no stitching awareness. Request layout and bitcode extraction
// are the host-tested core in PLJ110NMV2StitchedCore.h.
extern "C" NSData *plj110nmv2_stitch_metallib(NSString *dag, NSArray<NSData *> *bitcodes,
                                              NSString **warnings, NSError **error) {
    if (warnings) *warnings = nil;
    if (error) *error = nil;
    ++g_cc_stitch;
    std::vector<std::pair<const uint8_t *, size_t>> parts;
    parts.reserve(bitcodes.count);
    for (NSData *b in bitcodes) parts.emplace_back((const uint8_t *)b.bytes, (size_t)b.length);
    std::vector<uint8_t> request;
    const char *why = nullptr;
    if (!plj110nmv2_stitch::build_stitch_request(dag.UTF8String, parts, &request, &why)) {
        ++g_cc_stitch_failed;
        if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure,
                                             [NSString stringWithFormat:@"stitched library request: %s", why ?: "invalid"]);
        return nil;
    }
    NSString *warned = nil, *failure = nil;
    NSData *metallib = plj110nmv2_codegen_request(14, request, &warned, &failure);
    if (warnings) *warnings = warned;
    if (!metallib) {
        ++g_cc_stitch_failed;
        plj110nmv2_log("PLJ110 NMV2 STITCH refused: compiler stitch failed: %s",
                       failure.UTF8String ?: "unknown");
        if (error) *error = plj110nmv2_error(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure,
                                             [NSString stringWithFormat:@"stitched library: %@", failure ?: @"the Metal compiler failed"]);
    }
    return metallib;
}

@implementation PLJ110NMV2DeviceMethods (OECompiler)
// Drops the in-memory dedupe table; live pipelines keep their shaders, disk caches are untouched.
- (void)unloadShaderCaches {
    PLJ110NMV2CompilerContext *cc = plj110nmv2_cc(self);
    if (!cc) return;
    std::lock_guard<std::mutex> g(cc->_shaderLock);
    [cc->_shaders removeAllObjects];
    [cc->_fastShaders removeAllObjects];
}
@end

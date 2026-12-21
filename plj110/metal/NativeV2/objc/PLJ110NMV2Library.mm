// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2: MTLLibrary / MTLFunction over Apple metallibs (AIR). Libraries keep the MTLB
// bytes; functions are (library, name, function-constant values). Nothing is compiled here: the
// Mali binary is made per pipeline (PLJ110NMV2Compiler.mm), keyed by the render state.
//
//  - newLibraryWithSource: MSL -> AIR through the stock MTLCompiler.framework (plj110nmv2_compile_msl).
//  - newLibraryWithData/URL/File, newDefaultLibrary(WithBundle): metallib files.
//  - Function constants: MTLFunctionConstantValues read through its own accessors
//    (newIndexedConstantArray / newNamedConstantArray, ABI checked before use, as the legacy line does).
//  - functionConstantsDictionary and reflection come from the AIR metadata (nm_air_* inspection).
//  - Stitched libraries: the stock MTLCompiler stitches the function graphs into a real metallib
//    (plj110nmv2_stitch_metallib, PLJ110NMV2StitchedCore.h); see docs/stitched-libraries.md.
//  - Dynamic libraries: libraryType/installName/libraries recorded on the library object
//    (PLJ110NMV2FunctionTables.mm); linking happens at pipeline creation.
//  - Honest refusals: CI-filter libraries, intersection functions.
//    vertexAttributes / stageInputAttributes answer nil: the compiler C ABI has no stage-input
//    listing yet (requested from CC, see the OE report).
//
// UNCOMPILED: written against the iOS 16 SDK without one on the Linux host.
#import "PLJ110NMV2Internal.h"
#include "../cpp/air-to-nir/include/air_to_nir/air_to_nir_cabi.h"
#include "PLJ110NMV2StitchedCore.h"
#include <algorithm>

static std::atomic<uint64_t> g_lib_made{0}, g_lib_refused{0}, g_fn_made{0}, g_fn_refused{0};

static NSError *plj110nmv2_lib_error(NSInteger code, NSString *what) { return plj110nmv2_error(MTLLibraryErrorDomain, code, what); }

static MTLFunctionType plj110nmv2_function_type(uint32_t stage, bool *known) {
    *known = true;
    switch (stage) {
    case NM_AIR_STAGE_VERTEX: return MTLFunctionTypeVertex;
    case NM_AIR_STAGE_FRAGMENT: return MTLFunctionTypeFragment;
    case NM_AIR_STAGE_COMPUTE: return MTLFunctionTypeKernel;
    case NM_AIR_STAGE_VISIBLE: return MTLFunctionTypeVisible;
    case 3: return MTLFunctionTypeVisible;  // serialized MTLDynamicLibrary record (unqualified/visible)
    default: *known = false; return MTLFunctionTypeKernel;
    }
}

extern "C" PLJ110NMV2Library *plj110nmv2_library_with_metallib(id device, NSData *metallib, NSError **error) {
    if (error) *error = nil;
    // QuartzCore ships a FAT32 container. Let parse_mtlb validate the
    // archive and select its AIR slice, just as it does for pipeline compilation.
    NmAirFunctionDesc *funcs = NULL;
    uint32_t count = 0;
    NmAirStatus s = nm_air_metallib_list_functions((const uint8_t *)metallib.bytes, metallib.length, 0, &funcs, &count);
    if (s != NM_AIR_OK) {
        ++g_lib_refused;
        static std::atomic<uint32_t> failures{0};
        if (failures.fetch_add(1) < 8)
            plj110nmv2_log("metallib parse failed bytes=%lu status=%d", (unsigned long)metallib.length, s);
        if (error) *error = plj110nmv2_lib_error(MTLLibraryErrorCompileFailure, [NSString stringWithFormat:@"metallib parse failed (status %d)", s]);
        return nil;
    }
    NSMutableArray *names = [NSMutableArray arrayWithCapacity:count];
    NSMutableDictionary *stages = [NSMutableDictionary dictionaryWithCapacity:count];
    NSMutableArray<NSString *> *externNames = [NSMutableArray array];
    uint32_t unknown = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (!funcs[i].name || !funcs[i].name[0]) continue;   // >255B names arrive whole (80ef94b)
        NSString *name = [NSString stringWithUTF8String:funcs[i].name];
        if (!name.length) continue;
        // MTLB TYPE 5 declares an external symbol, not a callable entry point.
        if (funcs[i].stage == 5) { [externNames addObject:name]; continue; }
        bool known;
        MTLFunctionType t = plj110nmv2_function_type(funcs[i].stage, &known);
        if (!known) { ++unknown; continue; }   // not a callable entry point of this line (logged below)
        [names addObject:name];
        stages[name] = @(t);
    }
    nm_air_metallib_free_functions(funcs);
    if (unknown) plj110nmv2_log("library: %u metallib entries of unsupported stage skipped", unknown);
    PLJ110NMV2Library *lib = [PLJ110NMV2Library new];
    lib->_device = device;
    lib->_metallib = [metallib copy];
    lib->_libraryId = ++g_lib_made;
    lib->_names = names;
    lib->_externNames = [externNames copy];
    lib->_stages = stages;
    return lib;
}

// ---------------------------------------------------------------------------------------------
// Function constants.

// The target's own accessors of MTLFunctionConstantValues; their ABI is checked before any call.
@interface MTLFunctionConstantValues (PLJ110NMV2ConstantAccess)
- (NSArray *)newIndexedConstantArray;
- (NSArray *)newNamedConstantArray;
@end
@protocol PLJ110NMV2ConstantValue
- (NSUInteger)dataType;
- (void *)data;
- (NSUInteger)index;
- (NSString *)name;
@end

static bool plj110nmv2_method_abi(id object, SEL selector, const char *encoding) {
    Method m = class_getInstanceMethod(object_getClass(object), selector);
    return m && !strcmp(method_getTypeEncoding(m), encoding);
}

// MTLDataType -> (NM_AIR_FC base type, components, packed bytes). false: not a constant type.
static bool plj110nmv2_constant_type(NSUInteger t, uint32_t *base, uint32_t *comps, uint32_t *bytes) {
    struct Row { NSUInteger first; uint32_t base, width; };
    static const Row rows[] = {
        {MTLDataTypeFloat, NM_AIR_FC_FLOAT, 4}, {MTLDataTypeHalf, NM_AIR_FC_HALF, 2},
        {MTLDataTypeInt, NM_AIR_FC_INT32, 4}, {MTLDataTypeUInt, NM_AIR_FC_UINT32, 4},
        {MTLDataTypeShort, NM_AIR_FC_INT16, 2}, {MTLDataTypeUShort, NM_AIR_FC_UINT16, 2},
        {MTLDataTypeChar, NM_AIR_FC_INT8, 1}, {MTLDataTypeUChar, NM_AIR_FC_UINT8, 1},
        {MTLDataTypeBool, NM_AIR_FC_BOOL, 1},
        {MTLDataTypeLong, NM_AIR_FC_INT64, 8}, {MTLDataTypeULong, NM_AIR_FC_UINT64, 8},
    };
    for (const Row &r : rows) {
        if (t >= r.first && t < r.first + 4) {
            *base = r.base;
            *comps = (uint32_t)(t - r.first) + 1;
            *bytes = r.width * *comps;
            return true;
        }
    }
    return false;
}

static MTLDataType plj110nmv2_constant_data_type(uint32_t type) {
    uint32_t base = NM_AIR_FC_TYPE_BASE(type), n = NM_AIR_FC_TYPE_COMPONENTS(type) - 1;
    if (n > 3) n = 3;
    switch (base) {
    case NM_AIR_FC_BOOL: return (MTLDataType)(MTLDataTypeBool + n);
    case NM_AIR_FC_INT8: return (MTLDataType)(MTLDataTypeChar + n);
    case NM_AIR_FC_UINT8: return (MTLDataType)(MTLDataTypeUChar + n);
    case NM_AIR_FC_INT16: return (MTLDataType)(MTLDataTypeShort + n);
    case NM_AIR_FC_UINT16: return (MTLDataType)(MTLDataTypeUShort + n);
    case NM_AIR_FC_INT32: return (MTLDataType)(MTLDataTypeInt + n);
    case NM_AIR_FC_UINT32: return (MTLDataType)(MTLDataTypeUInt + n);
    case NM_AIR_FC_FLOAT: return (MTLDataType)(MTLDataTypeFloat + n);
    case NM_AIR_FC_HALF: return (MTLDataType)(MTLDataTypeHalf + n);
    case NM_AIR_FC_INT64: return (MTLDataType)(MTLDataTypeLong + n);
    case NM_AIR_FC_UINT64: return (MTLDataType)(MTLDataTypeULong + n);
    default: return MTLDataTypeNone;
    }
}

@interface PLJ110NMV2FunctionConstant : MTLFunctionConstant {
@public
    NSString *_plj110name;
    MTLDataType _plj110type;
    NSUInteger _plj110index;
    BOOL _plj110required;
}
@end
@implementation PLJ110NMV2FunctionConstant
- (NSString *)name { return _plj110name; }
- (MTLDataType)type { return _plj110type; }
- (NSUInteger)index { return _plj110index; }
- (BOOL)required { return _plj110required; }
@end

// The function's declared constants (AIR metadata). nil + error on a parse failure.
static NSArray<PLJ110NMV2FunctionConstant *> *plj110nmv2_declared_constants(PLJ110NMV2Library *lib, NSString *name, NSError **error) {
    NmAirFuncConstInfo *fcs = NULL;
    uint32_t n = 0;
    NmAirStatus s = nm_air_metallib_list_function_constants((const uint8_t *)lib->_metallib.bytes, lib->_metallib.length, name.UTF8String, &fcs, &n);
    if (s != NM_AIR_OK) {
        if (error) *error = plj110nmv2_lib_error(MTLLibraryErrorCompileFailure, [NSString stringWithFormat:@"%@: function constant metadata (status %d)", name, s]);
        return nil;
    }
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:n];
    for (uint32_t i = 0; i < n; ++i) {
        PLJ110NMV2FunctionConstant *c = [PLJ110NMV2FunctionConstant new];
        c->_plj110name = [[NSString alloc] initWithBytes:fcs[i].name length:strnlen(fcs[i].name, sizeof fcs[i].name) encoding:NSUTF8StringEncoding] ?: @"";
        c->_plj110type = plj110nmv2_constant_data_type(fcs[i].type);
        c->_plj110index = fcs[i].index;
        c->_plj110required = fcs[i].required != 0;
        [out addObject:c];
    }
    nm_air_metallib_free_function_constants(fcs);
    return out;
}

// MTLFunctionConstantValues -> PLJ110NmFunctionConstant list (sorted by index, checked against the declarations).
static bool plj110nmv2_specialize(PLJ110NMV2Library *lib, NSString *name, MTLFunctionConstantValues *values,
                              std::vector<PLJ110NmFunctionConstant> &out, NSError **error) {
    NSArray<PLJ110NMV2FunctionConstant *> *declared = plj110nmv2_declared_constants(lib, name, error);
    if (!declared) return false;
    if (values && (!plj110nmv2_method_abi(values, @selector(newIndexedConstantArray), "@16@0:8") ||
                   !plj110nmv2_method_abi(values, @selector(newNamedConstantArray), "@16@0:8"))) {
        if (error) *error = plj110nmv2_lib_error(MTLLibraryErrorInternal, @"unrecognized MTLFunctionConstantValues layout");
        return false;
    }
    MTLFunctionConstantValues *snapshot = [values copy];
    NSArray *indexed = snapshot ? [snapshot newIndexedConstantArray] : @[];
    NSArray *named = snapshot ? [snapshot newNamedConstantArray] : @[];
    for (unsigned group = 0; group < 2; ++group) {
        for (id value in group ? named : indexed) {
            if (!plj110nmv2_method_abi(value, @selector(dataType), "Q16@0:8") || !plj110nmv2_method_abi(value, @selector(data), "^v16@0:8") ||
                !plj110nmv2_method_abi(value, group ? @selector(name) : @selector(index), group ? "@16@0:8" : "Q16@0:8")) {
                if (error) *error = plj110nmv2_lib_error(MTLLibraryErrorInternal, @"unrecognized function constant value layout");
                return false;
            }
            id<PLJ110NMV2ConstantValue> v = value;
            uint32_t base, comps, bytes;
            if (!plj110nmv2_constant_type(v.dataType, &base, &comps, &bytes) || !v.data || bytes > 32) {
                if (error) *error = plj110nmv2_lib_error(MTLLibraryErrorCompileFailure, [NSString stringWithFormat:@"%@: constant data type %lu is not supported", name, (unsigned long)v.dataType]);
                return false;
            }
            NSUInteger index = NSNotFound;
            if (group) {
                for (PLJ110NMV2FunctionConstant *c in declared) if ([c->_plj110name isEqualToString:v.name]) { index = c->_plj110index; break; }
                if (index == NSNotFound) continue;   // Metal ignores values the function does not declare
            } else {
                index = v.index;
            }
            PLJ110NmFunctionConstant fc;
            memset(&fc, 0, sizeof fc);
            fc.index = (uint32_t)index;
            fc.type = NM_AIR_FC_MAKE_TYPE(base, comps);
            fc.size = bytes;
            memcpy(fc.data, v.data, bytes);
            bool replaced = false;
            for (auto &e : out) if (e.index == fc.index) { e = fc; replaced = true; }
            if (!replaced) out.push_back(fc);
        }
    }
    for (PLJ110NMV2FunctionConstant *c in declared) {
        if (!c->_plj110required) continue;
        bool have = false;
        for (auto &e : out) if (e.index == c->_plj110index) have = true;
        if (!have) {
            if (error) *error = plj110nmv2_lib_error(MTLLibraryErrorFunctionNotFound,
                                                 [NSString stringWithFormat:@"%@: required function constant %@ (index %lu) has no value", name, c->_plj110name, (unsigned long)c->_plj110index]);
            return false;
        }
    }
    std::sort(out.begin(), out.end(), [](const PLJ110NmFunctionConstant &a, const PLJ110NmFunctionConstant &b) { return a.index < b.index; });
    return true;
}

// ---------------------------------------------------------------------------------------------
// MTLFunction.

@implementation PLJ110NMV2Function
- (MTLFunctionType)functionType { return _functionType; }
- (NSString *)name { return _specializedName ?: _name; }
- (MTLFunctionOptions)options { return _options; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }          // tessellation is not supported
- (NSInteger)patchControlPointCount { return -1; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes {
    static std::atomic<bool> told{false};
    if (!told.exchange(true)) plj110nmv2_log("MTLFunction.vertexAttributes: no stage-input listing in the compiler ABI yet (nil)");
    return nil;
}
- (NSArray<MTLAttribute *> *)stageInputAttributes { return (NSArray<MTLAttribute *> *)[self vertexAttributes]; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary {
    @synchronized(self) {
        if (!_constantsDictionary) {
            NSError *error = nil;
            NSArray<PLJ110NMV2FunctionConstant *> *declared = plj110nmv2_declared_constants(_library, _name, &error);
            if (!declared) { plj110nmv2_log("functionConstantsDictionary %s: %s", _name.UTF8String, error.localizedDescription.UTF8String); return nil; }
            NSMutableDictionary *d = [NSMutableDictionary dictionaryWithCapacity:declared.count];
            for (PLJ110NMV2FunctionConstant *c in declared) d[c->_plj110name] = c;
            _constantsDictionary = d;
        }
        return _constantsDictionary;
    }
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex {
    return plj110nmv2_argument_encoder_with_function(self, bufferIndex);
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex reflection:(MTLAutoreleasedArgument *)reflection {
    if (reflection) {
        *reflection = nil;
        NSArray *args = plj110nmv2_function_arguments(self, NULL);
        for (MTLArgument *arg in args) {
            if (arg.type == MTLArgumentTypeBuffer && arg.index == bufferIndex) {
                *reflection = arg;
                break;
            }
        }
    }
    return [self newArgumentEncoderWithBufferIndex:bufferIndex];
}
- (NSString *)description { return [NSString stringWithFormat:@"<PLJ110NMV2Function %@ type %lu constants %zu>", _name, (unsigned long)_functionType, _constants.size()]; }
@end

// ---------------------------------------------------------------------------------------------
// MTLLibrary.

@implementation PLJ110NMV2Library
- (NSArray<NSString *> *)functionNames { return _names; }
- (MTLLibraryType)type { return plj110nmv2_library_type(self); }
- (NSString *)installName { return _installName; }
- (NSArray<NSString *> *)externFunctionNames { return _externNames ?: @[]; }
- (PLJ110NMV2Function *)plj110nmv2_function:(NSString *)name constants:(MTLFunctionConstantValues *)values error:(NSError **)error {
    if (error) *error = nil;
    NSNumber *type = name ? _stages[name] : nil;
    if (!type) {
        ++g_fn_refused;
        if (error) *error = plj110nmv2_lib_error(MTLLibraryErrorFunctionNotFound, [NSString stringWithFormat:@"function %@ not found", name]);
        return nil;
    }
    PLJ110NMV2Function *f = [PLJ110NMV2Function new];
    f->_device = _device;
    f->_library = self;
    f->_name = [name copy];
    f->_functionType = (MTLFunctionType)type.unsignedIntegerValue;
    if (values) {
        NSError *why = nil;
        if (!plj110nmv2_specialize(self, name, values, f->_constants, &why)) {
            ++g_fn_refused;
            // 502: CA aborts "Metal failed to specialize fragment function" with nothing logged here.
            plj110nmv2_log("function specialization refused name=%s library=%s why=\"%s\" values=%s", name.UTF8String, _installName.UTF8String ?: "-",
                       why.localizedDescription.UTF8String ?: "-", [[values description] UTF8String] ?: "-");
            if (error) *error = why;
            return nil;
        }
    }
    ++g_fn_made;
    return f;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name { return [self plj110nmv2_function:name constants:nil error:NULL]; }
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values error:(NSError **)error {
    return [self plj110nmv2_function:name constants:values ?: [MTLFunctionConstantValues new] error:error];
}
- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values
          completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLFunction> f = [self newFunctionWithName:name constantValues:values error:&error];
        if (handler) handler(f, error);
    });
}
// iOS 16 _MTLLibrary SPI overloads: the pipeline library / function cache are opaque hints here.
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values pipelineLibrary:(id)pl error:(NSError **)error {
    return [self newFunctionWithName:name constantValues:values error:error];
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values functionCache:(id)cache error:(NSError **)error {
    return [self newFunctionWithName:name constantValues:values error:error];
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d error:(NSError **)error {
    if (!d.name) { if (error) *error = plj110nmv2_lib_error(MTLLibraryErrorFunctionNotFound, @"a function name is required"); return nil; }
    if (d.binaryArchives.count || (d.options & MTLFunctionOptionCompileToBinary)) {
        // Binary-archive specialization is not done here; function pointers themselves
        // are real via function-id dispatch (PLJ110NMV2FunctionTables.mm).
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) plj110nmv2_log("MTLFunctionDescriptor binary options ignored: binary-archive specialization is not supported");
    }
    PLJ110NMV2Function *f = [self plj110nmv2_function:d.name constants:d.constantValues error:error];
    if (f) {
        f->_options = d.options;
        NSString *alias = d.specializedName;
        if (alias.length) f->_specializedName = [alias copy];
    }
    return f;
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLFunction> f = [self newFunctionWithDescriptor:d error:&error];
        if (handler) handler(f, error);
    });
}
- (id<MTLFunction>)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)d error:(NSError **)error {
    ++g_fn_refused;
    if (error) *error = plj110nmv2_lib_error(MTLLibraryErrorUnsupported, @"intersection functions (ray tracing) are not supported");
    return nil;
}
- (void)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)d completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    NSError *error = nil;
    id<MTLFunction> f = [self newIntersectionFunctionWithDescriptor:d error:&error];
    if (handler) handler(f, error);
}
@end

// ---------------------------------------------------------------------------------------------
// Device methods.

static id<MTLLibrary> plj110nmv2_refuse_library(NSError **error, NSInteger code, NSString *what) {
    ++g_lib_refused;
    static std::atomic<uint32_t> told{0};
    if (told.fetch_add(1) < 8) plj110nmv2_log("library refused: %s", what.UTF8String);
    if (error) *error = plj110nmv2_lib_error(code, what);
    return nil;
}

@protocol PLJ110NMV2StitchingDAG
- (NSString *)newDagStringWithGraphs:(NSArray<MTLFunctionStitchingGraph *> *)graphs;
@end

extern "C" NSData *plj110nmv2_stitch_metallib(NSString *dag, NSArray<NSData *> *bitcodes,
                                              NSString **warnings, NSError **error);

static id<MTLLibrary> plj110nmv2_stitch_refuse(NSError **error, NSString *what) {
    plj110nmv2_log("PLJ110 NMV2 STITCH refused: %s", what.UTF8String);
    return plj110nmv2_refuse_library(error, MTLLibraryErrorCompileFailure,
                                     [NSString stringWithFormat:@"stitched library: %@", what]);
}

@implementation PLJ110NMV2DeviceMethods (OELibrary)
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
    if (!data) return plj110nmv2_refuse_library(error, MTLLibraryErrorFileNotFound, @"nil library data");
    __block NSMutableData *bytes = [NSMutableData dataWithCapacity:dispatch_data_get_size(data)];
    dispatch_data_apply(data, ^bool(dispatch_data_t region, size_t offset, const void *buffer, size_t size) {
        [bytes appendBytes:buffer length:size];
        return true;
    });
    PLJ110NMV2Library *lib = plj110nmv2_library_with_metallib(self, bytes, error);
    if (lib) plj110nmv2_library_note_file(lib, nil);  // recover serialize trailer / dynamic file_type
    return lib;
}
- (id<MTLLibrary>)newLibraryWithFile:(NSString *)path error:(NSError **)error {
    NSData *data = path ? [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:error] : nil;
    if (!data) return plj110nmv2_refuse_library(error, MTLLibraryErrorFileNotFound, [NSString stringWithFormat:@"metallib %@ not readable", path]);
    PLJ110NMV2Library *lib = plj110nmv2_library_with_metallib(self, data, error);
    if (lib) plj110nmv2_library_note_file(lib, path);
    return lib;
}
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
    if (!url.isFileURL) return plj110nmv2_refuse_library(error, MTLLibraryErrorFileNotFound, @"a file URL is required");
    return [self newLibraryWithFile:url.path error:error];
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
    NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];
    if (!url) return plj110nmv2_refuse_library(error, MTLLibraryErrorFileNotFound, [NSString stringWithFormat:@"no default.metallib in %@", bundle.bundlePath]);
    return [self newLibraryWithURL:url error:error];
}
- (id<MTLLibrary>)newDefaultLibrary { return [self newDefaultLibraryWithBundle:[NSBundle mainBundle] error:NULL]; }
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error {
    if (error) *error = nil;
    NSString *warnings = nil;
    NSError *e = nil;
    NSData *metallib = plj110nmv2_compile_msl(self, source, options, &warnings, &e);
    if (!metallib) { if (error) *error = e; return nil; }
    PLJ110NMV2Library *lib = plj110nmv2_library_with_metallib(self, metallib, error);
    if (lib && options.installName) lib->_installName = options.installName;
    if (lib) {
        if (NSString *why = plj110nmv2_library_attach_options(lib, options)) {
            if (error) *error = plj110nmv2_lib_error(MTLLibraryErrorCompileFailure, why);
            return nil;
        }
    }
    // Metal reports warnings through *error with a non-nil library.
    if (lib && warnings.length && error) *error = plj110nmv2_lib_error(MTLLibraryErrorCompileWarning, warnings);
    return lib;
}
- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options completionHandler:(MTLNewLibraryCompletionHandler)handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLLibrary> lib = [self newLibraryWithSource:source options:options error:&error];
        if (handler) handler(lib, error);
    });
}
// ---------------------------------------------------------------------------------------------
// Stitched libraries (MTLStitchedLibraryDescriptor / MTLFunctionStitchingGraph).
//
// The graphs are stitched by the stock MTLCompiler.framework into a real metallib
// (codegen request 14, the legacy line's Core Image path), and that metallib is
// wrapped by plj110nmv2_library_with_metallib like any other. Stitching is
// compile-time inlining of [[stitchable]] functions: no GPU feature is claimed,
// stitching itself claims no function-pointer capability, nothing emulated on compute.
//
// Quantified refusals (each logged once per call, counted in libraries_refused):
//  - a descriptor function that is not one of ours (foreign MTLFunction: no bitcode here);
//  - a descriptor function carrying function-constant values or a specialized-name
//    alias (the stitch request carries plain bitcode; baking constants is not done,
//    and silently dropping them would miscompile);
//  - a graph node naming neither a descriptor function nor another graph, an
//    output/argument/control node that is not in its graph's node list;
//  - MTLStitchedLibraryOptionFailOnBinaryArchiveMiss (archives are not searched
//    for stitched libraries yet; without the option they are a cache hint and
//    compiling fresh is the documented fallback);
//  - _MTLDevice's DAG serializer (newDagStringWithGraphs:) missing or a different ABI.
// Binary archives passed for lookup, and a destination archive, are not populated:
// storing a stitched library into an archive is MTLBinaryArchive
// addLibraryWithDescriptor: (PLJ110NMV2Pipelines.mm), still refusing there.

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)d error:(NSError **)error {
    if (error) *error = nil;
    NSArray<MTLFunctionStitchingGraph *> *graphs = d.functionGraphs;
    NSArray<id<MTLFunction>> *functions = d.functions;
    if (!graphs.count || !functions.count)
        return plj110nmv2_stitch_refuse(error, @"a stitched library needs function graphs and functions");
    if (graphs.count > 4096 || functions.count > 65536)
        return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"%lu graphs / %lu functions exceeds budget",
                                                (unsigned long)graphs.count, (unsigned long)functions.count]);
    // iOS 18 descriptor additions, read only when the object actually has them.
    if ([d respondsToSelector:@selector(options)] &&
        ((NSUInteger (*)(id, SEL))objc_msgSend)(d, sel_registerName("options")) & 1u /* FailOnBinaryArchiveMiss */)
        return plj110nmv2_stitch_refuse(error, @"MTLStitchedLibraryOptionFailOnBinaryArchiveMiss: binary archives are not searched for stitched libraries yet");

    // Descriptor functions by name, with their wrapped bitcode. Duplicates of the
    // same function collapse; the same name with different bitcode is ambiguous.
    NSMutableDictionary<NSString *, NSData *> *bitcodeByName = [NSMutableDictionary dictionary];
    NSMutableArray<NSData *> *bitcodes = [NSMutableArray array];
    for (id f in functions) {
        if (![f isKindOfClass:[PLJ110NMV2Function class]])
            return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"function %@ is not a NativeMetal V2 function (no bitcode here)", [f name]]);
        PLJ110NMV2Function *fn = (PLJ110NMV2Function *)f;
        if (!fn->_constants.empty())
            return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"function %@ carries %zu function-constant values; baking constants into a stitch is not supported yet",
                                                    fn->_name, fn->_constants.size()]);
        if (fn->_specializedName.length && ![fn->_specializedName isEqualToString:fn->_name])
            return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"function %@ has specialized name %@; stitching an alias is not supported yet",
                                                    fn->_name, fn->_specializedName]);
        NSData *metallib = fn->_library->_metallib;
        plj110nmv2_stitch::Slice slice;
        const char *why = nullptr;
        if (!plj110nmv2_stitch::extract_wrapped_bitcode((const uint8_t *)metallib.bytes, metallib.length,
                                                        fn->_name.UTF8String, &slice, &why))
            return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"function %@: %s", fn->_name, why ?: "no bitcode"]);
        NSData *bitcode = [metallib subdataWithRange:NSMakeRange(slice.offset, slice.size)];
        NSData *kept = bitcodeByName[fn->_name];
        if (kept) {
            if (![kept isEqualToData:bitcode])
                return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"function %@ appears with two different bodies", fn->_name]);
            continue;
        }
        bitcodeByName[fn->_name] = bitcode;
        [bitcodes addObject:bitcode];
    }

    // Graph validation: every node names a descriptor function or another graph in
    // this descriptor; output, argument and control nodes are members of the
    // graph's node list (by identity, as Metal builds them).
    NSMutableSet<NSString *> *graphNames = [NSMutableSet set];
    for (MTLFunctionStitchingGraph *g in graphs) {
        if (!g.functionName.length)
            return plj110nmv2_stitch_refuse(error, @"a stitching graph has no function name");
        if ([graphNames containsObject:g.functionName])
            return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"duplicate stitching graph %@", g.functionName]);
        [graphNames addObject:g.functionName];
    }
    for (MTLFunctionStitchingGraph *g in graphs) {
        NSArray<MTLFunctionStitchingFunctionNode *> *nodes = g.nodes;
        if (!nodes.count)
            return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"graph %@ has no nodes", g.functionName]);
        NSHashTable *members = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
        for (MTLFunctionStitchingFunctionNode *n in nodes) [members addObject:n];
        if (!g.outputNode || ![members containsObject:g.outputNode])
            return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"graph %@ output node is not in its node list", g.functionName]);
        for (MTLFunctionStitchingFunctionNode *n in nodes) {
            if (!n.name.length)
                return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"graph %@ has a node with no name", g.functionName]);
            if (!bitcodeByName[n.name] && ![graphNames containsObject:n.name])
                return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"graph %@ node %@ is neither a descriptor function nor a graph",
                                                        g.functionName, n.name]);
            for (id arg in n.arguments) {
                if ([arg isKindOfClass:[MTLFunctionStitchingInputNode class]]) continue;
                if ([arg isKindOfClass:[MTLFunctionStitchingFunctionNode class]] && [members containsObject:arg]) continue;
                return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"graph %@ node %@ has an argument that is not an input node or a member function node",
                                                        g.functionName, n.name]);
            }
            for (MTLFunctionStitchingFunctionNode *dep in n.controlDependencies)
                if (![members containsObject:dep])
                    return plj110nmv2_stitch_refuse(error, [NSString stringWithFormat:@"graph %@ node %@ has a control dependency outside its node list",
                                                            g.functionName, n.name]);
        }
    }

    if (!plj110nmv2_method_abi(self, sel_registerName("newDagStringWithGraphs:"), "@24@0:8@16"))
        return plj110nmv2_stitch_refuse(error, @"the original Metal DAG serializer (newDagStringWithGraphs:) is unavailable");
    NSString *dag = [(id<PLJ110NMV2StitchingDAG>)self newDagStringWithGraphs:graphs];
    if (!dag.length)
        return plj110nmv2_stitch_refuse(error, @"the stitching graphs have no DAG text");

    NSString *warnings = nil;
    NSError *stitchError = nil;
    NSData *metallib = plj110nmv2_stitch_metallib(dag, bitcodes, &warnings, &stitchError);
    if (!metallib) {
        ++g_lib_refused;
        if (error) *error = stitchError;
        return nil;
    }
    PLJ110NMV2Library *lib = plj110nmv2_library_with_metallib(self, metallib, error);
    if (!lib) {
        plj110nmv2_log("PLJ110 NMV2 STITCH refused: stitched metallib (%lu B) did not parse as a library",
                       (unsigned long)metallib.length);
        return nil;
    }
    // The stitcher must actually have produced every graph's entry point.
    for (MTLFunctionStitchingGraph *g in graphs) {
        if (!lib->_stages[g.functionName]) {
            plj110nmv2_log("PLJ110 NMV2 STITCH refused: stitched metallib has no entry %s (has: %s)",
                           g.functionName.UTF8String, [lib->_names componentsJoinedByString:@","].UTF8String ?: "-");
            ++g_lib_refused;
            if (error) *error = plj110nmv2_lib_error(MTLLibraryErrorFunctionNotFound,
                                                     [NSString stringWithFormat:@"stitched library has no function %@", g.functionName]);
            return nil;
        }
    }
    NSMutableArray<NSString *> *made = [NSMutableArray array];
    for (MTLFunctionStitchingGraph *g in graphs)
        [made addObject:[NSString stringWithFormat:@"%@:%lu", g.functionName,
                         (unsigned long)lib->_stages[g.functionName].unsignedIntegerValue]];
    plj110nmv2_log("PLJ110 NMV2 STITCH: graphs=%lu functions=%lu bitcodes=%lu dag=%luB metallib=%luB entries=%s",
                   (unsigned long)graphs.count, (unsigned long)functions.count, (unsigned long)bitcodes.count,
                   (unsigned long)dag.length, (unsigned long)metallib.length,
                   [made componentsJoinedByString:@","].UTF8String);
    if (warnings.length && error) *error = plj110nmv2_lib_error(MTLLibraryErrorCompileWarning, warnings);
    return lib;
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)d
                          destinationBinaryArchive:(id<MTLBinaryArchive>)archive error:(NSError **)error {
    if (archive) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true))
            plj110nmv2_log("PLJ110 NMV2 STITCH: destination binary archive not populated (addLibraryWithDescriptor: is not implemented yet)");
    }
    return [self newLibraryWithStitchedDescriptor:d error:error];
}
- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)d
                destinationBinaryArchive:(id<MTLBinaryArchive>)archive
                       completionHandler:(MTLNewLibraryCompletionHandler)handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:d destinationBinaryArchive:archive error:&error];
        if (handler) handler(lib, error);
    });
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptorSPI:(MTLStitchedLibraryDescriptor *)d error:(NSError **)error {
    return [self newLibraryWithStitchedDescriptor:d error:error];
}
- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)d completionHandler:(MTLNewLibraryCompletionHandler)handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:d error:&error];
        if (handler) handler(lib, error);
    });
}
@end

extern "C" size_t plj110nmv2_library_status(char *out, size_t size) {
    return (size_t)snprintf(out, size, "libraries=%llu libraries_refused=%llu functions=%llu functions_refused=%llu",
                            (unsigned long long)g_lib_made.load(), (unsigned long long)g_lib_refused.load(),
                            (unsigned long long)g_fn_made.load(), (unsigned long long)g_fn_refused.load());
}

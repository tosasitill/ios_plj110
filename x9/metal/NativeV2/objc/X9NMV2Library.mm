// SPDX-License-Identifier: MIT
// X9 NativeMetal V2: MTLLibrary / MTLFunction over Apple metallibs (AIR). Libraries keep the MTLB
// bytes; functions are (library, name, function-constant values). Nothing is compiled here: the
// Mali binary is made per pipeline (X9NMV2Compiler.mm), keyed by the render state.
//
//  - newLibraryWithSource: MSL -> AIR through the stock MTLCompiler.framework (x9nmv2_compile_msl).
//  - newLibraryWithData/URL/File, newDefaultLibrary(WithBundle): metallib files.
//  - Function constants: MTLFunctionConstantValues read through its own accessors
//    (newIndexedConstantArray / newNamedConstantArray, ABI checked before use, as the legacy line does).
//  - functionConstantsDictionary and reflection come from the AIR metadata (nm_air_* inspection).
//  - Honest refusals: stitched / CI-filter libraries, dynamic libraries, intersection functions.
//    vertexAttributes / stageInputAttributes answer nil: the compiler C ABI has no stage-input
//    listing yet (requested from CC, see the OE report).
//
// UNCOMPILED: written against the iOS 16 SDK without one on the Linux host.
#import "X9NMV2Internal.h"
#include "../cpp/air-to-nir/include/air_to_nir/air_to_nir_cabi.h"
#include <algorithm>

static std::atomic<uint64_t> g_lib_made{0}, g_lib_refused{0}, g_fn_made{0}, g_fn_refused{0};

static NSError *x9nmv2_lib_error(NSInteger code, NSString *what) { return x9nmv2_error(MTLLibraryErrorDomain, code, what); }

static MTLFunctionType x9nmv2_function_type(uint32_t stage, bool *known) {
    *known = true;
    switch (stage) {
    case NM_AIR_STAGE_VERTEX: return MTLFunctionTypeVertex;
    case NM_AIR_STAGE_FRAGMENT: return MTLFunctionTypeFragment;
    case NM_AIR_STAGE_COMPUTE: return MTLFunctionTypeKernel;
    case NM_AIR_STAGE_VISIBLE: return MTLFunctionTypeVisible;
    default: *known = false; return MTLFunctionTypeKernel;
    }
}

extern "C" X9NMV2Library *x9nmv2_library_with_metallib(id device, NSData *metallib, NSError **error) {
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
            x9nmv2_log("metallib parse failed bytes=%lu status=%d", (unsigned long)metallib.length, s);
        if (error) *error = x9nmv2_lib_error(MTLLibraryErrorCompileFailure, [NSString stringWithFormat:@"metallib parse failed (status %d)", s]);
        return nil;
    }
    NSMutableArray *names = [NSMutableArray arrayWithCapacity:count];
    NSMutableDictionary *stages = [NSMutableDictionary dictionaryWithCapacity:count];
    NSMutableArray<NSString *> *externNames = [NSMutableArray array];
    uint32_t unknown = 0;
    for (uint32_t i = 0; i < count; ++i) {
        NSString *name = [[NSString alloc] initWithBytes:funcs[i].name length:strnlen(funcs[i].name, sizeof funcs[i].name) encoding:NSUTF8StringEncoding];
        if (!name.length) continue;
        // MTLB TYPE 5 declares an external symbol, not a callable entry point.
        if (funcs[i].stage == 5) { [externNames addObject:name]; continue; }
        bool known;
        MTLFunctionType t = x9nmv2_function_type(funcs[i].stage, &known);
        if (!known) { ++unknown; continue; }   // not a callable entry point of this line (logged below)
        [names addObject:name];
        stages[name] = @(t);
    }
    nm_air_metallib_free_functions(funcs);
    if (unknown) x9nmv2_log("library: %u metallib entries of unsupported stage skipped", unknown);
    X9NMV2Library *lib = [X9NMV2Library new];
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
@interface MTLFunctionConstantValues (X9NMV2ConstantAccess)
- (NSArray *)newIndexedConstantArray;
- (NSArray *)newNamedConstantArray;
@end
@protocol X9NMV2ConstantValue
- (NSUInteger)dataType;
- (void *)data;
- (NSUInteger)index;
- (NSString *)name;
@end

static bool x9nmv2_method_abi(id object, SEL selector, const char *encoding) {
    Method m = class_getInstanceMethod(object_getClass(object), selector);
    return m && !strcmp(method_getTypeEncoding(m), encoding);
}

// MTLDataType -> (NM_AIR_FC base type, components, packed bytes). false: not a constant type.
static bool x9nmv2_constant_type(NSUInteger t, uint32_t *base, uint32_t *comps, uint32_t *bytes) {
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

static MTLDataType x9nmv2_constant_data_type(uint32_t type) {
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

@interface X9NMV2FunctionConstant : MTLFunctionConstant {
@public
    NSString *_x9name;
    MTLDataType _x9type;
    NSUInteger _x9index;
    BOOL _x9required;
}
@end
@implementation X9NMV2FunctionConstant
- (NSString *)name { return _x9name; }
- (MTLDataType)type { return _x9type; }
- (NSUInteger)index { return _x9index; }
- (BOOL)required { return _x9required; }
@end

// The function's declared constants (AIR metadata). nil + error on a parse failure.
static NSArray<X9NMV2FunctionConstant *> *x9nmv2_declared_constants(X9NMV2Library *lib, NSString *name, NSError **error) {
    NmAirFuncConstInfo *fcs = NULL;
    uint32_t n = 0;
    NmAirStatus s = nm_air_metallib_list_function_constants((const uint8_t *)lib->_metallib.bytes, lib->_metallib.length, name.UTF8String, &fcs, &n);
    if (s != NM_AIR_OK) {
        if (error) *error = x9nmv2_lib_error(MTLLibraryErrorCompileFailure, [NSString stringWithFormat:@"%@: function constant metadata (status %d)", name, s]);
        return nil;
    }
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:n];
    for (uint32_t i = 0; i < n; ++i) {
        X9NMV2FunctionConstant *c = [X9NMV2FunctionConstant new];
        c->_x9name = [[NSString alloc] initWithBytes:fcs[i].name length:strnlen(fcs[i].name, sizeof fcs[i].name) encoding:NSUTF8StringEncoding] ?: @"";
        c->_x9type = x9nmv2_constant_data_type(fcs[i].type);
        c->_x9index = fcs[i].index;
        c->_x9required = fcs[i].required != 0;
        [out addObject:c];
    }
    nm_air_metallib_free_function_constants(fcs);
    return out;
}

// MTLFunctionConstantValues -> X9nmFunctionConstant list (sorted by index, checked against the declarations).
static bool x9nmv2_specialize(X9NMV2Library *lib, NSString *name, MTLFunctionConstantValues *values,
                              std::vector<X9nmFunctionConstant> &out, NSError **error) {
    NSArray<X9NMV2FunctionConstant *> *declared = x9nmv2_declared_constants(lib, name, error);
    if (!declared) return false;
    if (values && (!x9nmv2_method_abi(values, @selector(newIndexedConstantArray), "@16@0:8") ||
                   !x9nmv2_method_abi(values, @selector(newNamedConstantArray), "@16@0:8"))) {
        if (error) *error = x9nmv2_lib_error(MTLLibraryErrorInternal, @"unrecognized MTLFunctionConstantValues layout");
        return false;
    }
    MTLFunctionConstantValues *snapshot = [values copy];
    NSArray *indexed = snapshot ? [snapshot newIndexedConstantArray] : @[];
    NSArray *named = snapshot ? [snapshot newNamedConstantArray] : @[];
    for (unsigned group = 0; group < 2; ++group) {
        for (id value in group ? named : indexed) {
            if (!x9nmv2_method_abi(value, @selector(dataType), "Q16@0:8") || !x9nmv2_method_abi(value, @selector(data), "^v16@0:8") ||
                !x9nmv2_method_abi(value, group ? @selector(name) : @selector(index), group ? "@16@0:8" : "Q16@0:8")) {
                if (error) *error = x9nmv2_lib_error(MTLLibraryErrorInternal, @"unrecognized function constant value layout");
                return false;
            }
            id<X9NMV2ConstantValue> v = value;
            uint32_t base, comps, bytes;
            if (!x9nmv2_constant_type(v.dataType, &base, &comps, &bytes) || !v.data || bytes > 32) {
                if (error) *error = x9nmv2_lib_error(MTLLibraryErrorCompileFailure, [NSString stringWithFormat:@"%@: constant data type %lu is not supported", name, (unsigned long)v.dataType]);
                return false;
            }
            NSUInteger index = NSNotFound;
            if (group) {
                for (X9NMV2FunctionConstant *c in declared) if ([c->_x9name isEqualToString:v.name]) { index = c->_x9index; break; }
                if (index == NSNotFound) continue;   // Metal ignores values the function does not declare
            } else {
                index = v.index;
            }
            X9nmFunctionConstant fc;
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
    for (X9NMV2FunctionConstant *c in declared) {
        if (!c->_x9required) continue;
        bool have = false;
        for (auto &e : out) if (e.index == c->_x9index) have = true;
        if (!have) {
            if (error) *error = x9nmv2_lib_error(MTLLibraryErrorFunctionNotFound,
                                                 [NSString stringWithFormat:@"%@: required function constant %@ (index %lu) has no value", name, c->_x9name, (unsigned long)c->_x9index]);
            return false;
        }
    }
    std::sort(out.begin(), out.end(), [](const X9nmFunctionConstant &a, const X9nmFunctionConstant &b) { return a.index < b.index; });
    return true;
}

// ---------------------------------------------------------------------------------------------
// MTLFunction.

@implementation X9NMV2Function
- (MTLFunctionType)functionType { return _functionType; }
- (NSString *)name { return _specializedName ?: _name; }
- (MTLFunctionOptions)options { return _options; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }          // tessellation is not supported
- (NSInteger)patchControlPointCount { return -1; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes {
    static std::atomic<bool> told{false};
    if (!told.exchange(true)) x9nmv2_log("MTLFunction.vertexAttributes: no stage-input listing in the compiler ABI yet (nil)");
    return nil;
}
- (NSArray<MTLAttribute *> *)stageInputAttributes { return (NSArray<MTLAttribute *> *)[self vertexAttributes]; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary {
    @synchronized(self) {
        if (!_constantsDictionary) {
            NSError *error = nil;
            NSArray<X9NMV2FunctionConstant *> *declared = x9nmv2_declared_constants(_library, _name, &error);
            if (!declared) { x9nmv2_log("functionConstantsDictionary %s: %s", _name.UTF8String, error.localizedDescription.UTF8String); return nil; }
            NSMutableDictionary *d = [NSMutableDictionary dictionaryWithCapacity:declared.count];
            for (X9NMV2FunctionConstant *c in declared) d[c->_x9name] = c;
            _constantsDictionary = d;
        }
        return _constantsDictionary;
    }
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex {
    return x9nmv2_argument_encoder_with_function(self, bufferIndex);
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex reflection:(MTLAutoreleasedArgument *)reflection {
    if (reflection) {
        *reflection = nil;
        NSArray *args = x9nmv2_function_arguments(self, NULL);
        for (MTLArgument *arg in args) {
            if (arg.type == MTLArgumentTypeBuffer && arg.index == bufferIndex) {
                *reflection = arg;
                break;
            }
        }
    }
    return [self newArgumentEncoderWithBufferIndex:bufferIndex];
}
- (NSString *)description { return [NSString stringWithFormat:@"<X9NMV2Function %@ type %lu constants %zu>", _name, (unsigned long)_functionType, _constants.size()]; }
@end

// ---------------------------------------------------------------------------------------------
// MTLLibrary.

@implementation X9NMV2Library
- (NSArray<NSString *> *)functionNames { return _names; }
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return _installName; }
- (NSArray<NSString *> *)externFunctionNames { return _externNames ?: @[]; }
- (X9NMV2Function *)x9nmv2_function:(NSString *)name constants:(MTLFunctionConstantValues *)values error:(NSError **)error {
    if (error) *error = nil;
    NSNumber *type = name ? _stages[name] : nil;
    if (!type) {
        ++g_fn_refused;
        if (error) *error = x9nmv2_lib_error(MTLLibraryErrorFunctionNotFound, [NSString stringWithFormat:@"function %@ not found", name]);
        return nil;
    }
    X9NMV2Function *f = [X9NMV2Function new];
    f->_device = _device;
    f->_library = self;
    f->_name = [name copy];
    f->_functionType = (MTLFunctionType)type.unsignedIntegerValue;
    if (values) {
        NSError *why = nil;
        if (!x9nmv2_specialize(self, name, values, f->_constants, &why)) {
            ++g_fn_refused;
            // 502: CA aborts "Metal failed to specialize fragment function" with nothing logged here.
            x9nmv2_log("function specialization refused name=%s library=%s why=\"%s\" values=%s", name.UTF8String, _installName.UTF8String ?: "-",
                       why.localizedDescription.UTF8String ?: "-", [[values description] UTF8String] ?: "-");
            if (error) *error = why;
            return nil;
        }
    }
    ++g_fn_made;
    return f;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name { return [self x9nmv2_function:name constants:nil error:NULL]; }
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values error:(NSError **)error {
    return [self x9nmv2_function:name constants:values ?: [MTLFunctionConstantValues new] error:error];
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
    if (!d.name) { if (error) *error = x9nmv2_lib_error(MTLLibraryErrorFunctionNotFound, @"a function name is required"); return nil; }
    if (d.binaryArchives.count || (d.options & MTLFunctionOptionCompileToBinary)) {
        // Binary functions exist for function pointers (supportsFunctionPointers = NO).
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) x9nmv2_log("MTLFunctionDescriptor binary options ignored: function pointers are not supported");
    }
    X9NMV2Function *f = [self x9nmv2_function:d.name constants:d.constantValues error:error];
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
    if (error) *error = x9nmv2_lib_error(MTLLibraryErrorUnsupported, @"intersection functions (ray tracing) are not supported");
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

static id<MTLLibrary> x9nmv2_refuse_library(NSError **error, NSInteger code, NSString *what) {
    ++g_lib_refused;
    static std::atomic<uint32_t> told{0};
    if (told.fetch_add(1) < 8) x9nmv2_log("library refused: %s", what.UTF8String);
    if (error) *error = x9nmv2_lib_error(code, what);
    return nil;
}

@implementation X9NMV2DeviceMethods (OELibrary)
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
    if (!data) return x9nmv2_refuse_library(error, MTLLibraryErrorFileNotFound, @"nil library data");
    __block NSMutableData *bytes = [NSMutableData dataWithCapacity:dispatch_data_get_size(data)];
    dispatch_data_apply(data, ^bool(dispatch_data_t region, size_t offset, const void *buffer, size_t size) {
        [bytes appendBytes:buffer length:size];
        return true;
    });
    return x9nmv2_library_with_metallib(self, bytes, error);
}
- (id<MTLLibrary>)newLibraryWithFile:(NSString *)path error:(NSError **)error {
    NSData *data = path ? [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:error] : nil;
    if (!data) return x9nmv2_refuse_library(error, MTLLibraryErrorFileNotFound, [NSString stringWithFormat:@"metallib %@ not readable", path]);
    X9NMV2Library *lib = x9nmv2_library_with_metallib(self, data, error);
    if (lib) lib->_installName = path;
    return lib;
}
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
    if (!url.isFileURL) return x9nmv2_refuse_library(error, MTLLibraryErrorFileNotFound, @"a file URL is required");
    return [self newLibraryWithFile:url.path error:error];
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
    NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];
    if (!url) return x9nmv2_refuse_library(error, MTLLibraryErrorFileNotFound, [NSString stringWithFormat:@"no default.metallib in %@", bundle.bundlePath]);
    return [self newLibraryWithURL:url error:error];
}
- (id<MTLLibrary>)newDefaultLibrary { return [self newDefaultLibraryWithBundle:[NSBundle mainBundle] error:NULL]; }
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error {
    if (error) *error = nil;
    NSString *warnings = nil;
    NSError *e = nil;
    NSData *metallib = x9nmv2_compile_msl(self, source, options, &warnings, &e);
    if (!metallib) { if (error) *error = e; return nil; }
    X9NMV2Library *lib = x9nmv2_library_with_metallib(self, metallib, error);
    if (lib && options.installName) lib->_installName = options.installName;
    // Metal reports warnings through *error with a non-nil library.
    if (lib && warnings.length && error) *error = x9nmv2_lib_error(MTLLibraryErrorCompileWarning, warnings);
    return lib;
}
- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options completionHandler:(MTLNewLibraryCompletionHandler)handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id<MTLLibrary> lib = [self newLibraryWithSource:source options:options error:&error];
        if (handler) handler(lib, error);
    });
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)d error:(NSError **)error {
    return x9nmv2_refuse_library(error, MTLLibraryErrorUnsupported, @"stitched libraries are not supported on the new line yet (compiler request has no stitch graph)");
}
- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)d completionHandler:(MTLNewLibraryCompletionHandler)handler {
    NSError *error = nil;
    id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:d error:&error];
    if (handler) handler(lib, error);
}
@end

extern "C" size_t x9nmv2_library_status(char *out, size_t size) {
    return (size_t)snprintf(out, size, "libraries=%llu libraries_refused=%llu functions=%llu functions_refused=%llu",
                            (unsigned long long)g_lib_made.load(), (unsigned long long)g_lib_refused.load(),
                            (unsigned long long)g_fn_made.load(), (unsigned long long)g_fn_refused.load());
}

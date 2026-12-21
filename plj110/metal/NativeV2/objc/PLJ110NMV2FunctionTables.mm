// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2, Phase 6 (owner OX): MTLFunctionHandle, MTLVisibleFunctionTable,
// MTLDynamicLibrary; MTLIntersectionFunctionTable is refused.
//
//  - MTLFunctionHandle: (function, type, name) with gpuResourceID = plj110nm_function_id
//    (cpp/include/plj110nm_function_id.h): a deterministic hash of the exported name, the
//    metallib entry, the metallib bytes and the function-constant specialization. The
//    compiler stamps the same id on every MTLLinkedFunctions target, so the shader can
//    match the id it loads out of a table against the linked universe.
//  - MTLVisibleFunctionTable: entries are really written: functionCount 64-bit words in a
//    shared buffer of this device, entry i = gpuResourceID of the handle set at i (0 =
//    empty). gpuResourceID = the entry array's GPU address, which is what an argument
//    buffer stores and what PLJ110NMV2Encoders.mm binds when the table is set as a buffer
//    (PLJ110NMV2FunctionTableBacking). The compiled dispatch loads the id from this buffer
//    at dispatch time, so rewriting/reordering entries between dispatches works, as does
//    a direct function pointer loaded from a buffer/argument buffer. Calling an empty
//    slot (or an id outside the linked universe) yields a defined zero result.
//  - MTLIntersectionFunctionTable: refused. There is no ray tracing on this line (no
//    acceleration structures, no intersector lowering), so a table object could never be
//    called through; supportsRaytracing stays NO and creation fails honestly.
//  - MTLDynamicLibrary: real linking. A dynamic library is the producer's AIR metallib plus its
//    recorded install name and dependencies; at pipeline creation its exported functions are handed
//    to the AIR compiler as linked functions (plj110nmv2_dynamic_expand, called from
//    PLJ110NMV2Compiler.mm), so the consumer stage is compiled with the dynamic library's actual
//    bodies inlined/lowered. Resolution order: descriptor preloadedLibraries, then the consumer's
//    recorded MTLCompileOptions.libraries, then dependency install names (in-process registry,
//    then the file system), transitively; a file-loaded consumer with visible references also
//    scans its own directory for sibling dynamic metallibs (@loader_path bundle layout). The
//    shader cache key hashes every linked body, and file-backed libraries reload when their
//    size/mtime moves, so a rebuilt dynamic library never hits a stale cached shader.
//    supportsDynamicLibraries / supportsRenderDynamicLibraries are YES. Mutable global variables
//    in a dynamic library are not supported (supportsStatefulDynamicLibraries stays NO): a shader
//    that needs one fails compilation honestly instead of reading a fabricated value.

#import "PLJ110NMV2Internal.h"
#include "../cpp/include/plj110nm_function_id.h"
#include "PLJ110NMV2DynamicCore.h"
#include <string.h>
#include <sys/stat.h>

@protocol PLJ110NMV2FunctionTableBacking
- (id<MTLBuffer>)plj110nmv2_tableBuffer;
@end

static std::atomic<uint64_t> g_ox_handle_ids{0}, g_ox_tables{0}, g_ox_table_writes{0};

// ---------------------------------------------------------------------------------------------
// Function handle.

@interface PLJ110NMV2FunctionHandle : PLJ110NMV2Object <MTLFunctionHandle> {
@public
    id<MTLFunction> _function;
    MTLFunctionType _functionType;
    NSString *_name;
    uint64_t _id;
}
@end

@implementation PLJ110NMV2FunctionHandle
- (MTLFunctionType)functionType { return _functionType; }
- (NSString *)name { return _name; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _id; return r; }
@end

static uint64_t plj110nmv2_function_id(id<MTLFunction> function) {
    if ([(id)function isKindOfClass:[PLJ110NMV2Function class]]) {
        PLJ110NMV2Function *f = (PLJ110NMV2Function *)function;
        NSData *metallib = f->_library ? f->_library->_metallib : nil;
        static_assert(sizeof(Plj110NmFuncIdConst) == sizeof(PLJ110NmFunctionConstant),
                      "function-id constant layout must match PLJ110NmFunctionConstant");
        // Same inputs PLJ110NMV2Compiler.mm passes for a linked function (symbol =
        // exported name, entry = metallib entry), so this equals the compiler's stamp.
        return plj110nm_function_id(f.name.UTF8String, f->_name.UTF8String,
                                    (const uint8_t *)metallib.bytes, metallib.length,
                                    (const Plj110NmFuncIdConst *)f->_constants.data(),
                                    (uint32_t)f->_constants.size());
    }
    // Foreign function: an id no compiled dispatch can match (defined zero result).
    return (1ull << 63) | ++g_ox_handle_ids;
}

extern "C" id<MTLFunctionHandle> plj110nmv2_function_handle(id device, id<MTLFunction> function, uint64_t shader) {
    if (!function) return nil;
    PLJ110NMV2FunctionHandle *h = [PLJ110NMV2FunctionHandle new];
    h->_device = device;
    h->_function = function;
    h->_functionType = function.functionType;
    h->_name = [function.name copy];
    h->_id = shader ? shader : plj110nmv2_function_id(function);
    return h;
}

// ---------------------------------------------------------------------------------------------
// Visible function table: an PLJ110NMV2Resource view of its own entry buffer, so encoders name it in a
// batch like any buffer (plj110nmv2_token -> the buffer's resource id).

@interface PLJ110NMV2VisibleFunctionTable : PLJ110NMV2Resource <MTLVisibleFunctionTable, PLJ110NMV2FunctionTableBacking> {
@public
    PLJ110NMV2Buffer *_entries;
    NSUInteger _count;
    NSMutableArray *_handles;   // keeps every handle set in the table alive (NSNull = empty)
    std::mutex _lock;
}
@end

@implementation PLJ110NMV2VisibleFunctionTable
- (id<MTLBuffer>)plj110nmv2_tableBuffer { return _entries; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _gpuVA; return r; }
- (void)setFunction:(id<MTLFunctionHandle>)function atIndex:(NSUInteger)index {
    if (index >= _count) { plj110nmv2_ox_refuse("visible function table: index out of range"); return; }
    uint64_t word = 0;
    if (function) {
        if (![(id)function isKindOfClass:[PLJ110NMV2FunctionHandle class]]) { plj110nmv2_ox_refuse("visible function table: foreign function handle"); return; }
        word = ((PLJ110NMV2FunctionHandle *)function)->_id;
    }
    std::lock_guard<std::mutex> g(_lock);
    memcpy(_cpu + index * sizeof word, &word, sizeof word);
    _handles[index] = function ? (id)function : (id)[NSNull null];
    [_entries plj110nmv2_didModifyRange:NSMakeRange(index * sizeof word, sizeof word)];
    ++g_ox_table_writes;
}
- (void)setFunctions:(const id<MTLFunctionHandle> __nullable [])functions withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) [self setFunction:functions ? functions[i] : nil atIndex:range.location + i];
}
@end

extern "C" id<MTLVisibleFunctionTable> plj110nmv2_visible_function_table(id device, MTLVisibleFunctionTableDescriptor *descriptor) {
    if (!descriptor) return nil;
    NSUInteger count = descriptor.functionCount;
    if (count > (NSUIntegerMax / 8)) return nil;
    id<MTLBuffer> buf = [(id<MTLDevice>)device newBufferWithLength:MAX(count, (NSUInteger)1) * 8 options:MTLResourceStorageModeShared];
    if (![(id)buf isKindOfClass:[PLJ110NMV2Buffer class]] || !((PLJ110NMV2Buffer *)buf)->_cpu) {
        plj110nmv2_ox_refuse("visible function table: entry buffer allocation failed");
        return nil;
    }
    PLJ110NMV2Buffer *b = (PLJ110NMV2Buffer *)buf;
    memset(b->_cpu, 0, (size_t)b->_length);
    [b plj110nmv2_didModifyRange:NSMakeRange(0, (NSUInteger)b->_length)];
    PLJ110NMV2VisibleFunctionTable *t = [PLJ110NMV2VisibleFunctionTable new];
    t->_device = device;
    t->_id = 0;                 // memory owned by the entry buffer (released with it)
    t->_info = b->_info;        // plj110nmv2_resourceID / tokens name the buffer's resource
    t->_options = b->_options;
    t->_owner = b;
    t->_gpuVA = b->_gpuVA;
    t->_cpu = b->_cpu;
    t->_length = b->_length;
    t->_entries = b;
    t->_count = count;
    t->_handles = [NSMutableArray arrayWithCapacity:count];
    for (NSUInteger i = 0; i < count; ++i) [t->_handles addObject:[NSNull null]];
    ++g_ox_tables;
    return t;
}

// ---------------------------------------------------------------------------------------------
// Dynamic libraries.
//
// Metadata that MTLLibrary itself does not carry (library type, recorded dependencies, loader
// path) lives in associated objects on the PLJ110NMV2Library, written by
// plj110nmv2_library_attach_options (source libraries) and plj110nmv2_library_note_file
// (file libraries, incl. our serialize trailer and the MTLB file_type byte).

@interface PLJ110NMV2DynamicLibrary : PLJ110NMV2Object <MTLDynamicLibrary> {
@public
    PLJ110NMV2Library *_library;
    NSString *_installName;
}
@end

static std::atomic<uint64_t> g_dyn_made{0}, g_dyn_refused{0}, g_dyn_expanded{0}, g_dyn_exports{0},
    g_dyn_file_loads{0}, g_dyn_file_reloads{0}, g_dyn_sibling_scans{0};

static char kDynTypeKey, kDynDepsKey, kDynDepNamesKey, kDynLoaderPathKey;

static void plj110nmv2_dyn_set(id object, void *key, id value) {
    objc_setAssociatedObject(object, key, value, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static id plj110nmv2_dyn_get(id object, void *key) { return objc_getAssociatedObject(object, key); }

extern "C" MTLLibraryType plj110nmv2_library_type(id library) {
    NSNumber *t = plj110nmv2_dyn_get(library, &kDynTypeKey);
    if (t) return (MTLLibraryType)t.unsignedIntegerValue;
    PLJ110NMV2Library *lib = (PLJ110NMV2Library *)library;
    if ([lib isKindOfClass:[PLJ110NMV2Library class]] &&
        plj110nmv2_dyn::mtlb_is_dynamic((const uint8_t *)lib->_metallib.bytes, lib->_metallib.length))
        return MTLLibraryTypeDynamic;
    return MTLLibraryTypeExecutable;
}

// Records MTLCompileOptions metadata on a source-created library. Returns nil on success or a
// refusal reason. The metallib itself is unchanged: MTLCompiler compiles producer and consumer
// sources to ordinary AIR metallibs (visible definitions / visible references), and linking
// happens at pipeline creation, so the MSL reply cache needs no dynamic-library input.
extern "C" NSString *plj110nmv2_library_attach_options(id library, MTLCompileOptions *options) {
    if (!options) return nil;
    if (options.libraryType == MTLLibraryTypeDynamic && !options.installName.length)
        return @"options.installName cannot be nil or empty when options.libraryType is MTLLibraryTypeDynamic.";
    NSMutableArray *deps = [NSMutableArray array];
    for (id dep in options.libraries) {
        if (![dep isKindOfClass:[PLJ110NMV2DynamicLibrary class]])
            return @"MTLCompileOptions.libraries contains a dynamic library not created by this device";
        [deps addObject:dep];
    }
    if (library) {
        plj110nmv2_dyn_set(library, &kDynTypeKey, @(options.libraryType));
        if (deps.count) plj110nmv2_dyn_set(library, &kDynDepsKey, [deps copy]);
        if (options.installName.length && [library isKindOfClass:[PLJ110NMV2Library class]])
            ((PLJ110NMV2Library *)library)->_installName = [options.installName copy];
    }
    return nil;
}

// Records where a file library was loaded from and recovers dynamic metadata: our serialize
// trailer (exact install name + dependency install names) wins, then the MTLB file_type byte
// (a foreign serialized dynamic library; its install name is taken as the file path, which is
// also what its embedded name resolves to in the bundle layout).
extern "C" void plj110nmv2_library_note_file(id library, NSString *path) {
    if (![library isKindOfClass:[PLJ110NMV2Library class]]) return;
    PLJ110NMV2Library *lib = (PLJ110NMV2Library *)library;
    if (path.length) plj110nmv2_dyn_set(lib, &kDynLoaderPathKey, [path copy]);
    plj110nmv2_dyn::Trailer trailer;
    size_t metallib_size = 0;
    if (plj110nmv2_dyn::trailer_decode((const uint8_t *)lib->_metallib.bytes, lib->_metallib.length,
                                       &trailer, &metallib_size)) {
        plj110nmv2_dyn_set(lib, &kDynTypeKey, @(MTLLibraryTypeDynamic));
        lib->_installName = @(trailer.install_name.c_str());
        NSMutableArray *names = [NSMutableArray array];
        for (const std::string &d : trailer.dependencies) [names addObject:@(d.c_str())];
        if (names.count) plj110nmv2_dyn_set(lib, &kDynDepNamesKey, [names copy]);
    } else if (plj110nmv2_dyn::mtlb_is_dynamic((const uint8_t *)lib->_metallib.bytes, lib->_metallib.length)) {
        plj110nmv2_dyn_set(lib, &kDynTypeKey, @(MTLLibraryTypeDynamic));
        if (!lib->_installName.length && path.length) lib->_installName = [path copy];
    }
}

static NSArray<NSString *> *plj110nmv2_dyn_dep_names(PLJ110NMV2Library *lib) {
    NSMutableArray *names = [NSMutableArray array];
    for (PLJ110NMV2DynamicLibrary *dep in plj110nmv2_dyn_get(lib, &kDynDepsKey))
        if (dep->_installName.length) [names addObject:dep->_installName];
    for (NSString *name in plj110nmv2_dyn_get(lib, &kDynDepNamesKey))
        if (![names containsObject:name]) [names addObject:name];
    return names;
}

// Registry (install name -> live dynamic library) and file cache (path -> stamp + library).
// The file cache is the dynamic cache: a rebuilt metallib at the same path reloads on the next
// resolution instead of serving the old body for the process lifetime.
static std::mutex g_dyn_lock;
static NSMapTable<NSString *, PLJ110NMV2DynamicLibrary *> *g_dyn_registry;
static NSMutableDictionary<NSString *, NSArray *> *g_dyn_files;  // path -> [mtime_ns, size, dynlib]

static void plj110nmv2_dyn_register(PLJ110NMV2DynamicLibrary *dl) {
    if (!dl->_installName.length) return;
    std::lock_guard<std::mutex> g(g_dyn_lock);
    if (!g_dyn_registry) g_dyn_registry = [NSMapTable strongToWeakObjectsMapTable];
    [g_dyn_registry setObject:dl forKey:dl->_installName];
}
static PLJ110NMV2DynamicLibrary *plj110nmv2_dyn_registered(NSString *installName) {
    std::lock_guard<std::mutex> g(g_dyn_lock);
    return installName.length ? [g_dyn_registry objectForKey:installName] : nil;
}

static NSError *plj110nmv2_dylib_error(NSInteger code, NSString *what) {
    return [NSError errorWithDomain:MTLDynamicLibraryDomain code:code
                           userInfo:@{NSLocalizedDescriptionKey: what}];
}
static NSError *plj110nmv2_dyn_type_error(void) {
    // Same domain/code/message shape as the stock driver for an executable library.
    return [NSError errorWithDomain:MTLBinaryArchiveDomain code:5
                           userInfo:@{NSLocalizedDescriptionKey:
                               @"Expected a library with type MTLLibraryTypeDynamic, found invalid type: null"}];
}

static PLJ110NMV2DynamicLibrary *plj110nmv2_dyn_make(id device, PLJ110NMV2Library *lib, NSString *installName) {
    PLJ110NMV2DynamicLibrary *dl = [PLJ110NMV2DynamicLibrary new];
    dl->_device = device;
    dl->_library = lib;
    dl->_installName = [installName copy];
    dl.label = lib.label;
    ++g_dyn_made;
    plj110nmv2_dyn_register(dl);
    return dl;
}

static plj110nmv2_dyn::FileStamp plj110nmv2_dyn_stamp(NSString *path) {
    plj110nmv2_dyn::FileStamp stamp;
    struct stat st;
    if (path.length && !stat(path.fileSystemRepresentation, &st)) {
        stamp.mtime_ns = int64_t(st.st_mtimespec.tv_sec) * 1000000000ll + st.st_mtimespec.tv_nsec;
        stamp.size = uint64_t(st.st_size);
        stamp.valid = true;
    }
    return stamp;
}

// Loads (or reuses) the dynamic library at a concrete file path. nil + *error on failure:
// missing/unreadable file keeps the Cocoa error, an executable metallib gets the type error.
static PLJ110NMV2DynamicLibrary *plj110nmv2_dyn_load_file(id device, NSString *path, NSError **error) {
    const plj110nmv2_dyn::FileStamp stamp = plj110nmv2_dyn_stamp(path);
    {
        std::lock_guard<std::mutex> g(g_dyn_lock);
        NSArray *hit = g_dyn_files[path];
        if (hit) {
            plj110nmv2_dyn::FileStamp cached{[(NSNumber *)hit[0] longLongValue],
                                             [(NSNumber *)hit[1] unsignedLongLongValue], true};
            if (plj110nmv2_dyn::stamp_fresh(cached, stamp)) return hit[2];
            ++g_dyn_file_reloads;
        }
    }
    NSError *readError = nil;
    NSData *data = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:&readError];
    if (!data) {
        ++g_dyn_refused;
        if (error) *error = readError ?: plj110nmv2_dylib_error(MTLDynamicLibraryErrorInvalidFile,
                                                                [NSString stringWithFormat:@"%@ not readable", path]);
        return nil;
    }
    PLJ110NMV2Library *lib = plj110nmv2_library_with_metallib(device, data, error);
    if (!lib) { ++g_dyn_refused; return nil; }
    plj110nmv2_library_note_file(lib, path);
    if (plj110nmv2_library_type(lib) != MTLLibraryTypeDynamic) {
        ++g_dyn_refused;
        if (error) *error = plj110nmv2_dyn_type_error();
        return nil;
    }
    PLJ110NMV2DynamicLibrary *dl = plj110nmv2_dyn_make(device, lib, lib->_installName.length ? lib->_installName : path);
    ++g_dyn_file_loads;
    if (stamp.valid) {
        std::lock_guard<std::mutex> g(g_dyn_lock);
        if (!g_dyn_files) g_dyn_files = [NSMutableDictionary dictionary];
        g_dyn_files[path] = @[@(stamp.mtime_ns), @(stamp.size), dl];
    }
    return dl;
}

// Resolves one dependency install name: live registry first, then install-name path candidates
// (@loader_path relative to the consumer, @executable_path/@rpath relative to the bundle).
static PLJ110NMV2DynamicLibrary *plj110nmv2_dyn_resolve_name(id device, NSString *installName,
                                                             NSString *loaderPath) {
    if (PLJ110NMV2DynamicLibrary *hit = plj110nmv2_dyn_registered(installName)) return hit;
    NSString *loaderDir = loaderPath.stringByDeletingLastPathComponent;
    NSString *exeDir = [NSBundle mainBundle].bundlePath;
    auto candidates = plj110nmv2_dyn::install_name_candidates(
        installName.UTF8String ?: "", loaderDir.UTF8String ?: "", exeDir.UTF8String ?: "");
    for (const std::string &candidate : candidates) {
        NSString *path = @(candidate.c_str());
        if (!plj110nmv2_dyn_stamp(path).valid) continue;
        NSError *error = nil;
        if (PLJ110NMV2DynamicLibrary *dl = plj110nmv2_dyn_load_file(device, path, &error)) return dl;
        plj110nmv2_log("dynamic library dependency %s at %s refused: %s", installName.UTF8String,
                       path.UTF8String, error.localizedDescription.UTF8String ?: "?");
        return nil;  // the named file exists but is not a dynamic library: do not guess further
    }
    return nil;
}

@implementation PLJ110NMV2DynamicLibrary
- (NSString *)installName { return _installName; }
- (PLJ110NMV2Library *)library { return _library; }
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {
    NSData *metallib = _library ? _library->_metallib : nil;
    if (!url.isFileURL || metallib.length == 0) {
        if (error) *error = plj110nmv2_dylib_error(MTLDynamicLibraryErrorInvalidFile,
                                                   @"dynamic library has no metallib data or the URL is not a file URL");
        return NO;
    }
    NSMutableData *out = [metallib mutableCopy];
    // Mark a plain MTLB as a dynamic library (file_type byte) so any loader, including ours
    // without the trailer, recognises it; a FAT container already carries its slice type.
    if (out.length >= 88 && !memcmp(out.bytes, "MTLB", 4)) ((uint8_t *)out.mutableBytes)[10] = 2;
    plj110nmv2_dyn::Trailer trailer;
    trailer.install_name = _installName.UTF8String ?: "";
    for (NSString *name in plj110nmv2_dyn_dep_names(_library)) trailer.dependencies.push_back(name.UTF8String ?: "");
    auto encoded = plj110nmv2_dyn::trailer_encode(trailer);
    [out appendBytes:encoded.data() length:encoded.size()];
    if (![out writeToURL:url options:NSDataWritingAtomic error:error]) return NO;
    // Drop any cached body for this path: the next load must read the file just written
    // (its trailer carries the install name), not a stale earlier body.
    {
        std::lock_guard<std::mutex> g(g_dyn_lock);
        [g_dyn_files removeObjectForKey:url.path];
    }
    plj110nmv2_dyn_register(self);
    return YES;
}
@end

static id<MTLDynamicLibrary> plj110nmv2_dynamic_library(id device, id<MTLLibrary> library, NSError **error) {
    if (![(id)library isKindOfClass:[PLJ110NMV2Library class]]) {
        ++g_dyn_refused;
        if (error) *error = plj110nmv2_dylib_error(MTLDynamicLibraryErrorUnsupported,
                                                   @"library was not created by this device");
        return nil;
    }
    PLJ110NMV2Library *lib = (PLJ110NMV2Library *)library;
    if (plj110nmv2_library_type(lib) != MTLLibraryTypeDynamic) {
        ++g_dyn_refused;
        if (error) *error = plj110nmv2_dyn_type_error();
        return nil;
    }
    if (!lib->_installName.length) {
        ++g_dyn_refused;
        if (error) *error = plj110nmv2_dylib_error(MTLDynamicLibraryErrorUnresolvedInstallName,
                                                   @"dynamic library has no install name");
        return nil;
    }
    return plj110nmv2_dyn_make(device, lib, lib->_installName);
}

// Expands the dynamic-library pool for one consumer stage into linked functions. `linked` is
// in/out: explicit MTLLinkedFunctions already present keep precedence and are never taken over.
// Returns false with *why when a recorded dependency cannot be loaded or a preloaded library is
// foreign; unresolved visible symbols with no recorded dependency are left to the compiler,
// which reports them by name (missing linked function).
extern "C" bool plj110nmv2_dynamic_expand(id device, PLJ110NMV2Library *consumer, NSArray *preloaded,
                                          NSMutableArray *linked, NSString **why) {
    NSMutableArray<PLJ110NMV2DynamicLibrary *> *pool = [NSMutableArray array];
    NSMutableSet<NSString *> *poolNames = [NSMutableSet set];
    auto add_pool = [&](PLJ110NMV2DynamicLibrary *dl) {
        if (!dl || [pool containsObject:dl]) return;
        // Same install name twice: the earlier (higher-precedence) body wins, e.g. a preloaded
        // rebuilt library over the file at its install-name path.
        if (dl->_installName.length && [poolNames containsObject:dl->_installName]) return;
        if (dl->_installName.length) [poolNames addObject:dl->_installName];
        [pool addObject:dl];
    };
    for (id dep in preloaded) {
        if (![dep isKindOfClass:[PLJ110NMV2DynamicLibrary class]]) {
            if (why) *why = @"preloadedLibraries contains a dynamic library not created by this device";
            return false;
        }
        add_pool(dep);
    }
    // Recorded dependencies (objects) of the consumer, then of every pool library (transitive).
    for (PLJ110NMV2DynamicLibrary *dep in plj110nmv2_dyn_get(consumer, &kDynDepsKey)) add_pool(dep);
    // Dependency install names (trailer-loaded libraries, and recorded objects by name for the
    // case the object is gone): resolve through registry/file system, transitively.
    NSMutableArray<NSString *> *pending = [NSMutableArray array];
    for (NSString *name in plj110nmv2_dyn_get(consumer, &kDynDepNamesKey)) [pending addObject:name];
    NSString *consumerLoader = plj110nmv2_dyn_get(consumer, &kDynLoaderPathKey);
    for (NSUInteger i = 0; i < pool.count; ++i) {
        PLJ110NMV2DynamicLibrary *dl = pool[i];
        for (PLJ110NMV2DynamicLibrary *dep in plj110nmv2_dyn_get(dl->_library, &kDynDepsKey)) add_pool(dep);
        for (NSString *name in plj110nmv2_dyn_get(dl->_library, &kDynDepNamesKey))
            if (![pending containsObject:name]) [pending addObject:name];
    }
    for (NSUInteger pi = 0; pi < pending.count; ++pi) {
        NSString *name = pending[pi];
        if ([poolNames containsObject:name]) continue;  // preloaded/recorded body already wins
        PLJ110NMV2DynamicLibrary *dl = plj110nmv2_dyn_resolve_name(device, name, consumerLoader);
        if (!dl) {
            if (why) *why = [NSString stringWithFormat:
                @"dynamic library dependency %@ could not be loaded (undefined symbols may remain)", name];
            return false;
        }
        add_pool(dl);
        // Transitive names of the newly loaded library join the queue.
        for (NSString *next in plj110nmv2_dyn_get(dl->_library, &kDynDepNamesKey))
            if (![pending containsObject:next] && ![poolNames containsObject:next]) [pending addObject:next];
        for (PLJ110NMV2DynamicLibrary *dep in plj110nmv2_dyn_get(dl->_library, &kDynDepsKey)) add_pool(dep);
    }
    // Bundle layout: a file-loaded consumer with visible references and no recorded dependency
    // (offline-compiled metallib; the dependency list is only in its AIR dyld table) resolves
    // against sibling dynamic metallibs in its own directory.
    if (!pool.count && consumerLoader.length &&
        plj110nmv2_dyn::metallib_has_visible_refs((const uint8_t *)consumer->_metallib.bytes,
                                                  consumer->_metallib.length)) {
        ++g_dyn_sibling_scans;
        NSString *dir = consumerLoader.stringByDeletingLastPathComponent;
        NSArray<NSString *> *files = [[[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:nil]
            sortedArrayUsingSelector:@selector(compare:)];
        for (NSString *file in files) {
            if (![file.pathExtension isEqualToString:@"metallib"]) continue;
            NSString *path = [dir stringByAppendingPathComponent:file];
            if ([path isEqualToString:consumerLoader]) continue;
            NSError *error = nil;
            if (PLJ110NMV2DynamicLibrary *dl = plj110nmv2_dyn_load_file(device, path, &error)) add_pool(dl);
        }
        if (pool.count)
            plj110nmv2_log("dynamic libraries: %lu sibling librar%s in %s for %s",
                           (unsigned long)pool.count, pool.count == 1 ? "y" : "ies",
                           dir.UTF8String, consumerLoader.lastPathComponent.UTF8String);
    }
    if (!pool.count) return true;
    std::vector<std::vector<std::string>> poolExports;
    for (PLJ110NMV2DynamicLibrary *dl in pool) {
        std::vector<std::string> names;
        for (NSString *name in dl->_library->_names) names.push_back(name.UTF8String ?: "");
        poolExports.push_back(std::move(names));
    }
    std::vector<std::string> already;
    for (id f in linked) if ([f isKindOfClass:[PLJ110NMV2Function class]])
        already.push_back(((PLJ110NMV2Function *)f).name.UTF8String ?: "");
    auto exports = plj110nmv2_dyn::resolve_exports(poolExports, already);
    for (const auto &e : exports) {
        PLJ110NMV2DynamicLibrary *dl = pool[e.library_index];
        PLJ110NMV2Function *f = [PLJ110NMV2Function new];
        f->_device = device;
        f->_library = dl->_library;
        f->_name = @(e.symbol.c_str());
        NSNumber *stage = dl->_library->_stages[f->_name];
        f->_functionType = stage ? (MTLFunctionType)stage.unsignedIntegerValue : MTLFunctionTypeVisible;
        [linked addObject:f];
    }
    ++g_dyn_expanded;
    g_dyn_exports += exports.size();
    return true;
}

extern "C" size_t plj110nmv2_dynamic_status(char *out, size_t size) {
    return (size_t)snprintf(out, size,
        "dynamic_libraries=%llu refused=%llu expanded=%llu exports=%llu file_loads=%llu file_reloads=%llu sibling_scans=%llu",
        (unsigned long long)g_dyn_made.load(), (unsigned long long)g_dyn_refused.load(),
        (unsigned long long)g_dyn_expanded.load(), (unsigned long long)g_dyn_exports.load(),
        (unsigned long long)g_dyn_file_loads.load(), (unsigned long long)g_dyn_file_reloads.load(),
        (unsigned long long)g_dyn_sibling_scans.load());
}

// ---------------------------------------------------------------------------------------------
// Device methods.

@implementation PLJ110NMV2DeviceMethods (FunctionTables)
- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library error:(NSError **)error {
    return plj110nmv2_dynamic_library(self, library, error);
}
- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)error {
    if (!url.isFileURL) {
        ++g_dyn_refused;
        if (error) *error = plj110nmv2_dylib_error(MTLDynamicLibraryErrorInvalidFile, @"a file URL is required");
        return nil;
    }
    return plj110nmv2_dyn_load_file(self, url.path, error);
}
// Device-level SPI of NativeMetal's list; pipeline states call plj110nmv2_visible_function_table too.
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor {
    return plj110nmv2_visible_function_table(self, descriptor);
}
- (id)newIntersectionFunctionTableWithDescriptor:(id)descriptor {
    plj110nmv2_ox_refuse("intersection function tables are not supported (no ray tracing)");
    return nil;
}
@end

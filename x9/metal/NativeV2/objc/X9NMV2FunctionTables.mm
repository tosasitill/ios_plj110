// SPDX-License-Identifier: MIT
// X9 NativeMetal V2, Phase 6 (owner OX): MTLFunctionHandle, MTLVisibleFunctionTable,
// MTLDynamicLibrary; MTLIntersectionFunctionTable is refused.
//
//  - MTLFunctionHandle: holder (function, type, name) with a stable 64-bit gpuResourceID: the x9nm
//    shader handle of the compiled function when the pipeline knows it, otherwise a unique id
//    (bit 63 set, never a GPU address).
//  - MTLVisibleFunctionTable: holder whose entries are really written: functionCount 64-bit words
//    in a shared buffer of this device, entry i = gpuResourceID of the handle set at i (0 = empty).
//    gpuResourceID = the entry array's GPU address, which is what an argument buffer stores and
//    what X9NMV2Encoders.mm binds when the table is set as a buffer (X9NMV2FunctionTableBacking).
//    supportsFunctionPointers stays NO: no shader of this line calls through a table.
//  - MTLDynamicLibrary: holder (library, install name, serializeToURL writes the metallib).
//    supportsDynamicLibraries / supportsRenderDynamicLibraries stay NO and the compiler does not link
//    dynamic libraries, so newDynamicLibrary: returns an honest error (MTLDynamicLibraryErrorUnsupported).
// Not compiled yet: no iOS SDK on the Linux host.

#import "X9NMV2Internal.h"
#include <string.h>

@protocol X9NMV2FunctionTableBacking
- (id<MTLBuffer>)x9nmv2_tableBuffer;
@end

// Flip when the compiler links MTLCompileOptions.libraries / preloadedLibraries into a pipeline
// (cpp/, X9NMV2Compiler.mm). Until then a dynamic library object would be silently ignored.
static const bool kX9NMV2CompilerLinksDynamicLibraries = false;

static std::atomic<uint64_t> g_ox_handle_ids{0}, g_ox_tables{0}, g_ox_table_writes{0};

// ---------------------------------------------------------------------------------------------
// Function handle.

@interface X9NMV2FunctionHandle : X9NMV2Object <MTLFunctionHandle> {
@public
    id<MTLFunction> _function;
    MTLFunctionType _functionType;
    NSString *_name;
    uint64_t _id;
}
@end

@implementation X9NMV2FunctionHandle
- (MTLFunctionType)functionType { return _functionType; }
- (NSString *)name { return _name; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _id; return r; }
@end

extern "C" id<MTLFunctionHandle> x9nmv2_function_handle(id device, id<MTLFunction> function, uint64_t shader) {
    if (!function) return nil;
    X9NMV2FunctionHandle *h = [X9NMV2FunctionHandle new];
    h->_device = device;
    h->_function = function;
    h->_functionType = function.functionType;
    h->_name = [function.name copy];
    h->_id = shader ? shader : ((1ull << 63) | ++g_ox_handle_ids);
    return h;
}

// ---------------------------------------------------------------------------------------------
// Visible function table: an X9NMV2Resource view of its own entry buffer, so encoders name it in a
// batch like any buffer (x9nmv2_token -> the buffer's resource id).

@interface X9NMV2VisibleFunctionTable : X9NMV2Resource <MTLVisibleFunctionTable, X9NMV2FunctionTableBacking> {
@public
    X9NMV2Buffer *_entries;
    NSUInteger _count;
    NSMutableArray *_handles;   // keeps every handle set in the table alive (NSNull = empty)
    std::mutex _lock;
}
@end

@implementation X9NMV2VisibleFunctionTable
- (id<MTLBuffer>)x9nmv2_tableBuffer { return _entries; }
- (MTLResourceID)gpuResourceID { MTLResourceID r; r._impl = _gpuVA; return r; }
- (void)setFunction:(id<MTLFunctionHandle>)function atIndex:(NSUInteger)index {
    if (index >= _count) { x9nmv2_ox_refuse("visible function table: index out of range"); return; }
    uint64_t word = 0;
    if (function) {
        if (![(id)function isKindOfClass:[X9NMV2FunctionHandle class]]) { x9nmv2_ox_refuse("visible function table: foreign function handle"); return; }
        word = ((X9NMV2FunctionHandle *)function)->_id;
    }
    std::lock_guard<std::mutex> g(_lock);
    memcpy(_cpu + index * sizeof word, &word, sizeof word);
    _handles[index] = function ? (id)function : (id)[NSNull null];
    [_entries x9nmv2_didModifyRange:NSMakeRange(index * sizeof word, sizeof word)];
    ++g_ox_table_writes;
}
- (void)setFunctions:(const id<MTLFunctionHandle> __nullable [])functions withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) [self setFunction:functions ? functions[i] : nil atIndex:range.location + i];
}
@end

extern "C" id<MTLVisibleFunctionTable> x9nmv2_visible_function_table(id device, MTLVisibleFunctionTableDescriptor *descriptor) {
    if (!descriptor) return nil;
    NSUInteger count = descriptor.functionCount;
    if (count > (NSUIntegerMax / 8)) return nil;
    id<MTLBuffer> buf = [(id<MTLDevice>)device newBufferWithLength:MAX(count, (NSUInteger)1) * 8 options:MTLResourceStorageModeShared];
    if (![(id)buf isKindOfClass:[X9NMV2Buffer class]] || !((X9NMV2Buffer *)buf)->_cpu) {
        x9nmv2_ox_refuse("visible function table: entry buffer allocation failed");
        return nil;
    }
    X9NMV2Buffer *b = (X9NMV2Buffer *)buf;
    memset(b->_cpu, 0, (size_t)b->_length);
    [b x9nmv2_didModifyRange:NSMakeRange(0, (NSUInteger)b->_length)];
    X9NMV2VisibleFunctionTable *t = [X9NMV2VisibleFunctionTable new];
    t->_device = device;
    t->_id = 0;                 // memory owned by the entry buffer (released with it)
    t->_info = b->_info;        // x9nmv2_resourceID / tokens name the buffer's resource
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
// Dynamic library holder.

@interface X9NMV2DynamicLibrary : X9NMV2Object <MTLDynamicLibrary> {
@public
    X9NMV2Library *_library;
    NSString *_installName;
}
@end

@implementation X9NMV2DynamicLibrary
- (NSString *)installName { return _installName; }
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {
    NSData *metallib = _library ? _library->_metallib : nil;
    if (!url || metallib.length == 0) {
        if (error) *error = [NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorInvalidFile
                                            userInfo:@{NSLocalizedDescriptionKey: @"dynamic library has no metallib data"}];
        return NO;
    }
    return [metallib writeToURL:url options:NSDataWritingAtomic error:error];
}
@end

static NSError *x9nmv2_dylib_error(NSString *what) {
    return [NSError errorWithDomain:MTLDynamicLibraryDomain code:MTLDynamicLibraryErrorUnsupported
                           userInfo:@{NSLocalizedDescriptionKey: what}];
}

static id<MTLDynamicLibrary> x9nmv2_dynamic_library(id device, id<MTLLibrary> library, NSString *installName, NSError **error) {
    if (!kX9NMV2CompilerLinksDynamicLibraries) {
        x9nmv2_ox_refuse("dynamic libraries are not supported (supportsDynamicLibraries=NO)");
        if (error) *error = x9nmv2_dylib_error(@"X9 NativeMetal V2: dynamic libraries are not supported (supportsDynamicLibraries=NO)");
        return nil;
    }
    if (![(id)library isKindOfClass:[X9NMV2Library class]]) {
        if (error) *error = x9nmv2_dylib_error(@"library was not created by this device");
        return nil;
    }
    X9NMV2Library *lib = (X9NMV2Library *)library;
    X9NMV2DynamicLibrary *dl = [X9NMV2DynamicLibrary new];
    dl->_device = device;
    dl->_library = lib;
    NSString *name = installName.length ? installName : lib->_installName.length ? lib->_installName : lib.label;
    dl->_installName = [name copy];
    dl.label = lib.label;
    return dl;
}

// ---------------------------------------------------------------------------------------------
// Device methods.

@implementation X9NMV2DeviceMethods (FunctionTables)
- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library error:(NSError **)error {
    return x9nmv2_dynamic_library(self, library, nil, error);
}
- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)error {
    if (!kX9NMV2CompilerLinksDynamicLibraries) return x9nmv2_dynamic_library(self, nil, nil, error);
    id<MTLLibrary> lib = [(id<MTLDevice>)self newLibraryWithURL:url error:error];
    return lib ? x9nmv2_dynamic_library(self, lib, url.path, error) : nil;
}
// Device-level SPI of NativeMetal's list; pipeline states call x9nmv2_visible_function_table too.
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor {
    return x9nmv2_visible_function_table(self, descriptor);
}
- (id)newIntersectionFunctionTableWithDescriptor:(id)descriptor {
    x9nmv2_ox_refuse("intersection function tables are not supported (no ray tracing)");
    return nil;
}
@end

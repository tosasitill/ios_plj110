// Host test for dynamic-library metadata/linking glue (macOS, real Metal metallibs as fixtures).
// Not part of the iOS plugin. Build (Mac):
//   DEV=~/Downloads/Xcode.app/Contents/Developer; $DEV/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang++ -isysroot $DEV/Platforms/MacOSX.platform/Developer/SDKs/MacOSX14.sdk -mmacosx-version-min=14.0 -std=c++17 \
//     -fobjc-arc -fblocks -I objc -I cpp/include tools/tests/test_dynamic_library_host.mm \
//     objc/PLJ110NMV2FunctionTables.mm objc/PLJ110NMV2Library.mm /tmp/mtlb_parser_dyn.o \
//     cpp/build/libplj110nm_compiler.a <mesa host libs> -framework Metal -framework Foundation \
//     -o /tmp/test_dynamic_library_host && /tmp/test_dynamic_library_host /tmp/plj110dyn
// Fixtures: cg_prod.metallib (visible add_one), cg_cons.metallib (kernel k calling add_one),
// libadd.metallib / libmid.metallib (real serialized dynamic libraries).
#import "PLJ110NMV2Internal.h"
#include <cstdio>
#include <cstring>

// ---- stubs for classes/functions outside the dynamic-library slice
@implementation PLJ110NMV2Object
@synthesize label;
@end
@implementation PLJ110NMV2Resource
- (uint64_t)plj110nmv2_resourceID { return _id; }
@end
@implementation PLJ110NMV2Buffer
- (void)plj110nmv2_didModifyRange:(NSRange)range { (void)range; }
@end
@implementation PLJ110NMV2DeviceMethods
@end
extern "C" void plj110nmv2_log(const char *, ...) {}
extern "C" NSError *plj110nmv2_error(NSString *domain, NSInteger code, NSString *what) {
    return [NSError errorWithDomain:domain ?: @"PLJ110NMV2" code:code
                           userInfo:@{NSLocalizedDescriptionKey: what ?: @""}];
}
extern "C" NSData *plj110nmv2_compile_msl(id, NSString *, MTLCompileOptions *, NSString **, NSError **error) {
    if (error) *error = plj110nmv2_error(nil, 1, @"stub: no MSL compiler in host test"); return nil;
}
extern "C" NSData *plj110nmv2_stitch_metallib(NSData *, NSDictionary *, NSString **why) {
    if (why) *why = @"stub"; return nil;
}
extern "C" id<MTLArgumentEncoder> plj110nmv2_argument_encoder_with_function(PLJ110NMV2Function *, NSUInteger) { return nil; }
extern "C" NSArray *plj110nmv2_function_arguments(PLJ110NMV2Function *, NSError **) { return @[]; }
extern "C" bool plj110nmv2_diagnostics(void) { return false; }
extern "C" void plj110nmv2_ox_refuse(const char *) {}

@interface NSObject (PLJ110DynLibTest)
- (PLJ110NMV2Library *)library;
@end
static int failures = 0;
#define CHECK(c, m) do { if (!(c)) { std::fprintf(stderr, "FAIL: %s\n", m); ++failures; } \
                         else std::printf("ok: %s\n", m); } while (0)

int main(int argc, char **argv) {
    @autoreleasepool {
        NSString *dir = argc > 1 ? @(argv[1]) : @"/tmp/plj110dyn";
        id device = [[PLJ110NMV2DeviceMethods alloc] init];
        auto load = [&](NSString *name) {
            NSData *d = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:name]];
            NSError *e = nil;
            PLJ110NMV2Library *lib = plj110nmv2_library_with_metallib(device, d, &e);
            if (!lib) std::fprintf(stderr, "load %s: %s\n", name.UTF8String, e.localizedDescription.UTF8String);
            return lib;
        };
        PLJ110NMV2Library *prod = load(@"cg_prod.metallib");
        PLJ110NMV2Library *cons = load(@"cg_cons.metallib");
        CHECK(prod && cons, "producer/consumer libraries load");
        CHECK(prod.type == MTLLibraryTypeExecutable, "producer starts executable");

        // Executable library refused as dynamic library (real Metal: BinaryArchiveDomain 5).
        NSError *err = nil;
        CHECK([device newDynamicLibrary:prod error:&err] == nil && err.code == 5,
              "executable library refused with type error");

        // Dynamic options without install name refused at attach time.
        MTLCompileOptions *noName = [[MTLCompileOptions alloc] init];
        noName.libraryType = MTLLibraryTypeDynamic;
        CHECK(plj110nmv2_library_attach_options(nil, noName) != nil,
              "dynamic library without installName refused");

        // Record dynamic metadata, then wrap.
        NSString *install = [dir stringByAppendingPathComponent:@"libplj110test.metallib"];
        MTLCompileOptions *dynOpts = [[MTLCompileOptions alloc] init];
        dynOpts.libraryType = MTLLibraryTypeDynamic;
        dynOpts.installName = install;
        CHECK(plj110nmv2_library_attach_options(prod, dynOpts) == nil, "attach dynamic options");
        CHECK(prod.type == MTLLibraryTypeDynamic, "library type dynamic");
        err = nil;
        id<MTLDynamicLibrary> dyn = [device newDynamicLibrary:prod error:&err];
        CHECK(dyn != nil, "newDynamicLibrary wraps producer");
        CHECK([dyn.installName isEqualToString:install], "install name recorded");

        // Serialize + reload by a different filename: trailer recovers install name.
        NSURL *outURL = [NSURL fileURLWithPath:[dir stringByAppendingPathComponent:@"renamed-out.bin"]];
        err = nil;
        CHECK([dyn serializeToURL:outURL error:&err], "serializeToURL writes");
        err = nil;
        id<MTLDynamicLibrary> reloaded = [device newDynamicLibraryWithURL:outURL error:&err];
        CHECK(reloaded != nil, "newDynamicLibraryWithURL reloads serialized library");
        CHECK([reloaded.installName isEqualToString:install], "trailer recovers install name after rename");
        CHECK([(id)reloaded library].type == MTLLibraryTypeDynamic, "reloaded library type dynamic");
        CHECK([[(id)reloaded library].functionNames containsObject:@"add_one"], "reloaded exports add_one (TYPE 3)");

        // Real serialized dynamic library from Apple Metal loads too.
        err = nil;
        id<MTLDynamicLibrary> apple = [device newDynamicLibraryWithURL:
            [NSURL fileURLWithPath:[dir stringByAppendingPathComponent:@"libadd.metallib"]] error:&err];
        CHECK(apple != nil && [[(id)apple library].functionNames containsObject:@"add_one"],
              "Apple serialized dynamic library loads");

        // Consumer records dependency via options.libraries; expand feeds linked functions.
        MTLCompileOptions *consOpts = [[MTLCompileOptions alloc] init];
        consOpts.libraries = @[dyn];
        CHECK(plj110nmv2_library_attach_options(cons, consOpts) == nil, "consumer records dependency");
        NSMutableArray *linked = [NSMutableArray array];
        NSString *why = nil;
        CHECK(plj110nmv2_dynamic_expand(device, cons, nil, linked, &why), "expand recorded dependency");
        bool hasAddOne = false;
        for (PLJ110NMV2Function *f in linked) if ([f.name isEqualToString:@"add_one"]) hasAddOne = true;
        CHECK(hasAddOne, "expand exports add_one as linked function");

        // Preloaded wins over recorded for the same install name (body identity differs).
        NSMutableArray *linked2 = [NSMutableArray array];
        CHECK(plj110nmv2_dynamic_expand(device, cons, @[reloaded], linked2, &why),
              "expand with preloaded library");
        NSData *preBody = nil, *recBody = nil;
        for (PLJ110NMV2Function *f in linked2) if ([f.name isEqualToString:@"add_one"]) preBody = f->_library->_metallib;
        for (PLJ110NMV2Function *f in linked) if ([f.name isEqualToString:@"add_one"]) recBody = f->_library->_metallib;
        CHECK(preBody && recBody && ![preBody isEqualToData:recBody],
              "preloaded body wins over recorded body");

        // Missing file: honest error, no fabricated library.
        err = nil;
        CHECK([device newDynamicLibraryWithURL:[NSURL fileURLWithPath:@"/nonexistent/libx.metallib"]
                                         error:&err] == nil && err != nil,
              "missing dynamic library file errors honestly");

        char status[256];
        plj110nmv2_dynamic_status(status, sizeof status);
        std::printf("status: %s\n", status);
    }
    if (failures) { std::fprintf(stderr, "%d failures\n", failures); return 1; }
    std::printf("PASS: dynamic library host glue\n");
    return 0;
}

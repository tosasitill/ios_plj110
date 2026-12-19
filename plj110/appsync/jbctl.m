// SPDX-License-Identifier: MIT
// plj110-jbctl: environment status and LaunchServices registration of PLJ110's own
// system apps (uicache). No root password, SSH daemon or fabricated trust.
// The registration dictionary follows TrollStore's uicache (MIT,
// opa334/TrollStore RootHelper/uicache.m): an ad-hoc signed, non-containerized
// app under /Applications registered as ApplicationType System.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <dlfcn.h>
#import <unistd.h>
#import <dispatch/dispatch.h>
#import <spawn.h>
#import <sys/wait.h>
#import <errno.h>
extern int __mac_syscall(const char *, int, void *);

@interface NSObject (PLJ110FileProviderManager)
+ (id)defaultManager;
- (void)getDomainsWithCompletionHandler:(void (^)(NSArray *domains, NSError *error))handler;
@end

@interface NSObject (PLJ110FileProviderDomain)
- (NSString *)identifier;
- (BOOL)userEnabled;
@end

@interface NSObject (PLJ110LaunchServices)
+ (id)defaultWorkspace;
- (BOOL)registerApplicationDictionary:(NSDictionary *)dict;
- (BOOL)unregisterApplication:(NSURL *)url;
- (BOOL)applicationIsInstalled:(NSString *)bundleID;
- (BOOL)registerApplication:(NSURL *)url;
+ (id)applicationProxyForIdentifier:(NSString *)bundleID;
- (NSURL *)dataContainerURL;
- (NSURL *)bundleURL;
@end

#ifndef AS_PREFIX
#define AS_PREFIX "/private/var/plj110/jailbreak/20H392"
#endif
static const char *const kPrefix = AS_PREFIX;

static int status(void) {
    uint64_t flags = 0;
    int result = __mac_syscall("AMFI", 0x60, &flags);
    printf("uid=%u AMFI.query=%d errno=%d flags=0x%llx\n", getuid(), result,
           result ? errno : 0, (unsigned long long)flags);
    const char *paths[] = {
        AS_PREFIX "/lib/UniXNUAppSync.dylib",
        AS_PREFIX "/lib/libunixnu-ldid.dylib",
        AS_PREFIX "/bin/plj110-appinst",
        "/Applications/PLJ110Installer.app/PLJ110Installer",
        "/bin/sh", "/usr/sbin/sshd",
        "/private/var/plj110/storm/prep.sh",
        "/private/var/mobile/Library/PLJ110Storm/current",
        "/var/storm/usr/bin/sh", "/var/storm/usr/bin/dpkg",
        "/var/storm/usr/bin/apt-get", "/var/storm/usr/bin/uicache",
        "/var/storm/Library/dpkg/status"
    };
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i)
        printf("%s: %s\n", paths[i], access(paths[i], F_OK) ? "absent" : "present (not execution verification)");
    printf("Native USB/Trust/AppSync hook activation requires separate runtime evidence.\n");
    char linkbuf[1024];
    ssize_t n = readlink("/private/var/storm", linkbuf, sizeof(linkbuf) - 1);
    if (n >= 0) { linkbuf[n] = 0; printf("/private/var/storm -> %s\n", linkbuf); }
    n = readlink("/private/var/mobile/Library/PLJ110Storm/current", linkbuf, sizeof(linkbuf) - 1);
    if (n >= 0) { linkbuf[n] = 0; printf("PLJ110Storm/current -> %s\n", linkbuf); }
    return result ? 1 : 0;
}

// Materialize the staged storm payload onto the Data volume by running the
// payload's own prep.sh with the payload's own shell (the stock root has no
// /bin/sh). jbctl already runs as root in this environment.
static int stormPrep(void) {
    NSString *root = @"/private/var/plj110/storm/payload";
    NSArray *versions = [NSFileManager.defaultManager contentsOfDirectoryAtPath:root error:nil];
    NSString *version = versions.count ? versions.firstObject : nil;
    NSString *sh = version ? [NSString stringWithFormat:@"%@/%@/usr/bin/sh", root, version] : nil;
    NSString *prep = @"/private/var/plj110/storm/prep.sh";
    if (!version || access(sh.UTF8String, X_OK) || access(prep.UTF8String, R_OK)) {
        fprintf(stderr, "plj110-jbctl: storm payload incomplete under %s\n", root.UTF8String);
        return 2;
    }
    char *const args[] = { (char *)sh.UTF8String, (char *)prep.UTF8String,
                           (char *)version.UTF8String, NULL };
    pid_t pid;
    extern char **environ;
    if (posix_spawn(&pid, sh.UTF8String, NULL, NULL, args, environ)) {
        fprintf(stderr, "plj110-jbctl: posix_spawn storm prep failed\n");
        return 1;
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

static id workspace(void) {
    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
    Class cls = objc_getClass("LSApplicationWorkspace");
    return [cls respondsToSelector:@selector(defaultWorkspace)] ? [cls defaultWorkspace] : nil;
}

// Only PLJ110's own apps: /Applications/<Name>.app with entitlements recorded at
// build time under the runtime prefix (share/<Name>.entitlements).
static int registerApp(NSString *path) {
    path = path.stringByStandardizingPath;
    if (![path hasPrefix:@"/Applications/"] || ![path.pathExtension isEqual:@"app"] ||
        path.pathComponents.count != 3) {
        fprintf(stderr, "plj110-jbctl: refusing %s (only /Applications/<Name>.app)\n", path.UTF8String);
        return 2;
    }
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[path stringByAppendingPathComponent:@"Info.plist"]];
    NSString *bundleID = info[@"CFBundleIdentifier"];
    if (![bundleID isKindOfClass:NSString.class] ||
        (![bundleID hasPrefix:@"org.plj110."] && ![bundleID isEqual:@"org.coolstar.SileoStore"])) {
        fprintf(stderr, "plj110-jbctl: %s bundle id %s not registrable\n",
                path.UTF8String, bundleID.UTF8String ?: "(none)");
        return 2;
    }
    // Fast path: already registered with the right bundle URL. A stale
    // record (installed=YES but bundleURL missing/other) is exactly the
    // no-icon state, so it must not short-circuit registration.
    {
        id ws0 = workspace();
        Class proxyClass = objc_getClass("LSApplicationProxy");
        id proxy = [proxyClass respondsToSelector:@selector(applicationProxyForIdentifier:)]
            ? [proxyClass applicationProxyForIdentifier:bundleID] : nil;
        NSURL *bundle = [proxy respondsToSelector:@selector(bundleURL)] ? [proxy bundleURL] : nil;
        BOOL installed0 = [ws0 respondsToSelector:@selector(applicationIsInstalled:)] &&
                          [ws0 applicationIsInstalled:bundleID];
        if (installed0 && [bundle.path.stringByStandardizingPath isEqual:path]) {
            printf("plj110-jbctl: register %s (%s) -> already registered, bundle=%s\n",
                   path.UTF8String, bundleID.UTF8String, bundle.path.UTF8String);
            return 0;
        }
        NSLog(@"[PLJ110 JBCTL] register %@ stale/missing record installed=%d bundle=%@",
              bundleID, installed0, bundle.path);
    }
    NSString *name = path.lastPathComponent.stringByDeletingPathExtension;
    NSString *entPath = [NSString stringWithFormat:@"%s/share/%@.entitlements", kPrefix, name];
    NSDictionary *entitlements = [NSDictionary dictionaryWithContentsOfFile:entPath] ?: @{};
    id ws = workspace();
    if (![ws respondsToSelector:@selector(registerApplicationDictionary:)]) {
        fprintf(stderr, "plj110-jbctl: LSApplicationWorkspace registration API unavailable\n");
        return 3;
    }
    NSMutableDictionary *dict = [NSMutableDictionary dictionary];
    [dict addEntriesFromDictionary:info];
    dict[@"ApplicationType"] = @"System";
    dict[@"CFBundleIdentifier"] = bundleID;
    dict[@"CodeInfoIdentifier"] = bundleID;
    dict[@"CompatibilityState"] = @0;
    dict[@"IsDeletable"] = @NO;
    dict[@"Path"] = path;
    dict[@"IsContainerized"] = @NO;
    dict[@"SignerOrganization"] = @"Apple Inc.";
    dict[@"SignatureVersion"] = @132352;
    dict[@"SignerIdentity"] = @"Apple iPhone OS Application Signing";
    dict[@"IsAdHocSigned"] = @YES;
    dict[@"LSInstallType"] = @1;
    dict[@"HasMIDBasedSINF"] = @0;
    dict[@"MissingSINF"] = @0;
    dict[@"FamilyID"] = @0;
    dict[@"IsOnDemandInstallCapable"] = @0;
    dict[@"Entitlements"] = entitlements;
    dict[@"_LSBundlePlugins"] = @{};
    BOOL ok = [ws registerApplicationDictionary:dict];
    // iOS 27: registerApplicationDictionary: is hard-deprecated ("You cannot
    // use ... to register applications anymore", DSC string) and returns NO
    // (exit=1). Fall back to rebuilding the LS databases (jbctl carries
    // com.apple.lsapplicationworkspace.rebuildappdatabases), which reseeds
    // from /Applications and registers the bundle.
    if (!ok) {
        SEL rebuild = NSSelectorFromString(@"rebuildApplicationDatabasesForSystem:internal:user:completionHandler:");
        SEL rebuild2 = NSSelectorFromString(@"_rebuildApplicationDatabasesForSystem:internal:user:completionHandler:");
        id target = [ws respondsToSelector:rebuild] ? ws : ([ws respondsToSelector:rebuild2] ? ws : nil);
        SEL sel = [ws respondsToSelector:rebuild] ? rebuild : rebuild2;
        if (target) {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block BOOL rebuilt = NO;
            ((void (*)(id, SEL, BOOL, BOOL, BOOL, id))objc_msgSend)(target, sel, YES, NO, YES, ^(BOOL success, NSError *error) {
                rebuilt = success;
                NSLog(@"[PLJ110 JBCTL] rebuild databases -> %d error=%@", success, error);
                dispatch_semaphore_signal(sem);
            });
            dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC));
            ok = rebuilt;
        } else {
            NSLog(@"[PLJ110 JBCTL] no rebuild-databases selector on workspace %@", ws);
        }
    }
    // LaunchServices applies registration/rebuild asynchronously; poll
    // for the record to point at this bundle instead of trusting the
    // immediate return value (the old code reported ok on installed=YES
    // alone, which is also true for a stale no-icon record).
    BOOL installed = NO;
    NSString *bundlePath = nil;
    for (int attempt = 0; attempt < 20; attempt++) {
        installed = [ws respondsToSelector:@selector(applicationIsInstalled:)] &&
                    [ws applicationIsInstalled:bundleID];
        Class proxyClass = objc_getClass("LSApplicationProxy");
        id proxy = [proxyClass respondsToSelector:@selector(applicationProxyForIdentifier:)]
            ? [proxyClass applicationProxyForIdentifier:bundleID] : nil;
        NSURL *bundle = [proxy respondsToSelector:@selector(bundleURL)] ? [proxy bundleURL] : nil;
        bundlePath = bundle.path.stringByStandardizingPath;
        if (installed && [bundlePath isEqual:path]) break;
        [NSThread sleepForTimeInterval:0.5];
    }
    ok = installed && [bundlePath isEqual:path];
    printf("plj110-jbctl: register %s (%s) -> %s, installed=%d bundle=%s\n",
           path.UTF8String, bundleID.UTF8String, ok ? "ok" : "failed", installed,
           bundlePath.UTF8String ?: "(none)");
    NSLog(@"[PLJ110 JBCTL] register %@ (%@) -> %d installed=%d bundle=%@",
          path, bundleID, ok, installed, bundlePath);
    return ok ? 0 : 1;
}

// An Apple app under /Applications whose LaunchServices record has no data
// container (MobileSafari here: SafariCore then builds a URL from nil and
// aborts, so downloads report "storage not available") is registered again
// from its bundle, as uicache does; LaunchServices then asks containermanagerd
// for the container. Does nothing when the record already has one.
static int repairContainer(NSString *bundleID) {
    if (![bundleID hasPrefix:@"com.apple."]) {
        fprintf(stderr, "plj110-jbctl: refusing %s (only com.apple.* apps)\n", bundleID.UTF8String);
        return 2;
    }
    id ws = workspace();
    Class proxyClass = objc_getClass("LSApplicationProxy");
    if (![proxyClass respondsToSelector:@selector(applicationProxyForIdentifier:)] ||
        ![ws respondsToSelector:@selector(registerApplication:)]) {
        fprintf(stderr, "plj110-jbctl: LaunchServices proxy/registration API unavailable\n");
        return 3;
    }
    id proxy = [proxyClass applicationProxyForIdentifier:bundleID];
    NSURL *container = [proxy respondsToSelector:@selector(dataContainerURL)] ? [proxy dataContainerURL] : nil;
    NSURL *bundle = [proxy respondsToSelector:@selector(bundleURL)] ? [proxy bundleURL] : nil;
    printf("plj110-jbctl: %s bundle=%s container=%s\n", bundleID.UTF8String,
           bundle.path.UTF8String ?: "(none)", container.path.UTF8String ?: "(none)");
    if (container) return 0;
    NSString *path = bundle.path.stringByStandardizingPath;
    if (![path hasPrefix:@"/Applications/"] || path.pathComponents.count != 3) {
        fprintf(stderr, "plj110-jbctl: %s is not /Applications/<Name>.app; not re-registered\n", path.UTF8String ?: "(none)");
        return 2;
    }
    BOOL ok = [ws registerApplication:[NSURL fileURLWithPath:path]];
    id after = [proxyClass applicationProxyForIdentifier:bundleID];
    NSURL *now = [after respondsToSelector:@selector(dataContainerURL)] ? [after dataContainerURL] : nil;
    printf("plj110-jbctl: re-register %s -> %s, container=%s\n", path.UTF8String, ok ? "ok" : "failed",
           now.path.UTF8String ?: "(none)");
    NSLog(@"[PLJ110 JBCTL] repair-container %@ register=%d container=%@", bundleID, ok, now.path);
    return now ? 0 : 1;
}

// Read-only FileProvider domain census, logged with the storage repair so a
// device log shows whether fileproviderd actually serves the LocalStorage
// default domain after the folders exist. Never mutates FP state; every
// step is selector-guarded and failure only changes the log line.
static void reportFileProviderDomain(void) {
    dlopen("/System/Library/Frameworks/FileProvider.framework/FileProvider", RTLD_NOW);
    Class mgrClass = objc_getClass("FPFileProviderManager");
    id manager = [mgrClass respondsToSelector:@selector(defaultManager)] ? [mgrClass defaultManager] : nil;
    if (![manager respondsToSelector:@selector(getDomainsWithCompletionHandler:)]) {
        printf("plj110-jbctl: fp domains unavailable (manager API missing)\n");
        NSLog(@"[PLJ110 JBCTL] fp domains unavailable (manager API missing)");
        return;
    }
    __block NSArray *domains = nil;
    __block NSError *queryError = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [(NSObject *)manager getDomainsWithCompletionHandler:^(NSArray *found, NSError *error) {
        domains = found;
        queryError = error;
        dispatch_semaphore_signal(done);
    }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) {
        printf("plj110-jbctl: fp domains query timed out\n");
        NSLog(@"[PLJ110 JBCTL] fp domains query timed out");
        return;
    }
    int localStorage = 0, localEnabled = 0;
    for (id domain in domains ?: @[]) {
        NSString *identifier = [domain respondsToSelector:@selector(identifier)] ? [domain identifier] : nil;
        if ([identifier containsString:@"LocalStorage"]) {
            localStorage = 1;
            localEnabled = [domain respondsToSelector:@selector(userEnabled)] && [domain userEnabled];
        }
    }
    printf("plj110-jbctl: fp domains count=%lu localStorage=%d userEnabled=%d error=%s\n",
           (unsigned long)(domains ? domains.count : 0), localStorage, localEnabled,
           queryError.localizedDescription.UTF8String ?: "(none)");
    NSLog(@"[PLJ110 JBCTL] fp domains count=%lu localStorage=%d userEnabled=%d error=%@",
          (unsigned long)(domains ? domains.count : 0), localStorage, localEnabled, queryError);
}

// "On My iPhone" is the Files local-storage provider's root: the app group
// container group.com.apple.FileProvider.LocalStorage, folder "File Provider
// Storage". On this root the group exists without that folder, so Files cannot
// open "On My iPhone" and Safari, whose default download folder is
// "On My iPhone/Downloads", reports "storage not available". Create both as
// the mobile user; existing folders are left alone.
static int ensureLocalStorage(void) {
    static NSString *const groups = @"/private/var/mobile/Containers/Shared/AppGroup";
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *found = nil;
    for (NSString *name in [fm contentsOfDirectoryAtPath:groups error:NULL]) {
        NSString *dir = [groups stringByAppendingPathComponent:name];
        NSDictionary *meta = [NSDictionary dictionaryWithContentsOfFile:
            [dir stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"]];
        if ([meta[@"MCMMetadataIdentifier"] isEqual:@"group.com.apple.FileProvider.LocalStorage"]) { found = dir; break; }
    }
    if (!found) {
        fprintf(stderr, "plj110-jbctl: group.com.apple.FileProvider.LocalStorage container not found\n");
        return 1;
    }
    if (getuid() != 501) {
        fprintf(stderr, "plj110-jbctl: local storage must be created as mobile (uid %u)\n", getuid());
        return 2;
    }
    int created = 0, failed = 0;
    for (NSString *sub in @[@"File Provider Storage", @"File Provider Storage/Downloads"]) {
        NSString *path = [found stringByAppendingPathComponent:sub];
        BOOL isDir = NO;
        if ([fm fileExistsAtPath:path isDirectory:&isDir]) {
            if (!isDir) { fprintf(stderr, "plj110-jbctl: %s exists and is not a folder\n", path.UTF8String); failed++; }
            continue;
        }
        NSError *error = nil;
        if ([fm createDirectoryAtPath:path withIntermediateDirectories:NO
                           attributes:@{NSFilePosixPermissions: @0755} error:&error]) created++;
        else { fprintf(stderr, "plj110-jbctl: mkdir %s: %s\n", path.UTF8String, error.localizedDescription.UTF8String); failed++; }
    }

    printf("plj110-jbctl: local storage %s created=%d failed=%d\n", found.UTF8String, created, failed);
    NSLog(@"[PLJ110 JBCTL] local storage %@ created=%d failed=%d", found, created, failed);
    reportFileProviderDomain();
    return failed ? 1 : 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--status")) return status();
        if (argc == 3 && !strcmp(argv[1], "--register")) return registerApp(@(argv[2]));
        if (argc == 3 && !strcmp(argv[1], "--repair-container")) return repairContainer(@(argv[2]));
        if (argc == 2 && !strcmp(argv[1], "--ensure-local-storage")) return ensureLocalStorage();
        if (argc == 2 && !strcmp(argv[1], "--storm-prep")) return stormPrep();
        fprintf(stderr, "usage: plj110-jbctl --status | --register /Applications/<Name>.app | --repair-container com.apple.<id> | --ensure-local-storage | --storm-prep\n");
        return 2;
    }
}

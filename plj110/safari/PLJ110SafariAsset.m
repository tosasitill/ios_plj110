/* 24A446: SafariServices synchronously waits on _populateSearchEngines.
 * Its worker repeatedly enumerates localized bundle resources from the
 * SafariCore string helper. Keep the native provider definitions and
 * preference observer. Use the raw dictionary for program metadata in this MobileSafari build. */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <os/log.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <sys/sysctl.h>
#include <dlfcn.h>

#import <mach-o/dyld.h>
#import <mach-o/loader.h>
#import <ptrauth.h>
static IMP originalLocalized;
static uintptr_t stringCaller;
/* Observable even if os_log format strings are not extracted offline:
 * marker in the app container tmp (sandbox-writable) plus subsystem log. */
static void plj110_mark(const char *stage)
{
    const char *tmp = getenv("TMPDIR");
    char path[1024];
    if (tmp && snprintf(path, sizeof(path), "%s/plj110-safari-asset.log", tmp) > 0) {
        int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            char buf[160];
            int n = snprintf(buf, sizeof(buf), "pid=%d stage=%s\n",
                             (int)getpid(), stage);
            if (n > 0) (void)write(fd, buf, (size_t)n);
            close(fd);
        }
    }
    os_log(OS_LOG_DEFAULT, "PLJ110 SAFARI ASSET: stage %{public}s", stage);
    char note[192]; int nn=snprintf(note,sizeof(note),"safari pid=%d stage=%s",(int)getpid(),stage);
    if(nn>0) sysctlbyname("kern.plj110_ui_note",NULL,NULL,note,(size_t)nn);
}

static IMP originalInfo;
static uintptr_t infoCaller;
static uintptr_t lookupCaller(const char *suffix,const unsigned char expected[16],uintptr_t offset)
{
    for (uint32_t i=0; i<_dyld_image_count(); ++i) {
        const char *path = _dyld_get_image_name(i);
        if (!path || !strstr(path,suffix)) continue;
        const struct mach_header_64 *h=(const void *)_dyld_get_image_header(i);
        if (!h || h->magic!=MH_MAGIC_64) continue;
        const uint8_t *c=(const uint8_t *)(h+1), *end=c+h->sizeofcmds;
        for (uint32_t j=0;j<h->ncmds && (size_t)(end-c)>=sizeof(struct load_command);j++) {
            const struct load_command *lc=(const void *)c;
            if(lc->cmdsize<sizeof(*lc) || lc->cmdsize>(size_t)(end-c)) break;
            if(lc->cmd==LC_UUID && lc->cmdsize>=sizeof(struct uuid_command) &&
                !memcmp(((const struct uuid_command *)c)->uuid,expected,16))
                return (uintptr_t)h+offset;
            c+=lc->cmdsize;
        }
    }
    return 0;
}

static id resourceValue(NSBundle *bundle, NSString *key, NSString *resource)
{
    NSString *base=bundle.bundlePath;
    NSString *lang=NSLocale.preferredLanguages.firstObject;
    NSString *primary=[lang componentsSeparatedByString:@"-"].firstObject ?: @"en";
    NSString *region=[lang stringByReplacingOccurrencesOfString:@"-" withString:@"_"];
    if ([lang hasPrefix:@"zh-Hans"]) region=@"zh_CN";
    else if ([lang hasPrefix:@"zh-Hant"]) region=[lang hasSuffix:@"HK"]?@"zh_HK":@"zh_TW";
    for (NSString *locale in @[region ?: @"en", primary, @"en"]) {
        if (!locale.length || [locale containsString:@"/"] || [locale containsString:@".."]) continue;
        NSString *file=[base stringByAppendingPathComponent:
            [locale stringByAppendingString:resource]];
        NSData *data=[NSData dataWithContentsOfFile:file options:NSDataReadingMappedIfSafe error:NULL];
        if (!data || data.length>8*1024*1024) continue;
        id strings=[NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:NULL];
        if (![strings isKindOfClass:NSDictionary.class]) continue;
        id result=[strings objectForKey:key];
        if (result) return result;
    }
    return nil;
}

static id infoValue(NSBundle *bundle, SEL sel, NSString *key)
{
    /* Machine metadata is not localized. Keep localized names,
     * permission prompts and document descriptions on Foundation's path. */
    if (!key.length || [key isEqualToString:@"CFBundleName"] ||
        [key isEqualToString:@"CFBundleDisplayName"] || [key hasSuffix:@"UsageDescription"] ||
        [key isEqualToString:@"NSHumanReadableCopyright"] ||
        [key isEqualToString:@"CFBundleGetInfoString"] || [key isEqualToString:@"CFBundleDocumentTypes"])
        return ((id (*)(id,SEL,id))originalInfo)(bundle,sel,key);
    uintptr_t caller=(uintptr_t)ptrauth_strip(__builtin_return_address(0),ptrauth_key_return_address);
    if (caller==infoCaller || caller==infoCaller-0x13c884+0x7578) {
        static dispatch_once_t version,desktop;
        dispatch_once(caller==infoCaller ? &version : &desktop, ^{
            plj110_mark(caller==infoCaller ? "extension-version" : "desktop-metadata");
        });
    }
    return [bundle.infoDictionary objectForKey:key];
}

static NSString *localized(NSBundle *bundle, SEL sel, NSString *key,
                           NSString *value, NSString *table)
{
    uintptr_t caller=(uintptr_t)ptrauth_strip(__builtin_return_address(0),ptrauth_key_return_address);
    if (caller!=stringCaller || table.length || !key.length)
        return ((NSString *(*)(id,SEL,id,id,id))originalLocalized)(bundle,sel,key,value,table);
    static dispatch_once_t once;
    dispatch_once(&once, ^{ plj110_mark("search-localization"); });
    id result=resourceValue(bundle,key,@".lproj/Localizable.strings");
    if ([result isKindOfClass:NSString.class]) return result;
    return value.length ? value : key;
}

static bool infoInstalled, searchInstalled, waitingMarked;
static volatile int installLock;

static bool imagePresent(const char *suffix)
{
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const char *path = _dyld_get_image_name(i);
        if (path && strstr(path, suffix)) return true;
    }
    return false;
}

/* SafariCore/MobileSafari may not be mapped yet when the inserted
 * dylib constructor runs (lazy framework load). The old code gave up
 * permanently in that case, so the hook silently never installed and
 * _populateSearchEngines kept enumerating bundle resources on the
 * main thread. Retry on every dyld image-add until both hooks land;
 * each hook installs at most once. */
static void tryInstall(void)
{
    if (__sync_lock_test_and_set(&installLock, 1)) return;
    static const unsigned char expected[16] = {
        0x80,0x63,0x86,0x9f,0x89,0x26,0x38,0xb3,
        0x92,0x44,0x4e,0x13,0x3c,0x32,0x46,0x6d
    };
    static const unsigned char mobile[16]={
        0xed,0x64,0x6e,0xdf,0x2c,0x28,0x3d,0x57,
        0xba,0x00,0x65,0xcf,0x97,0x51,0x14,0xcd
    };
    if (!infoInstalled) {
        if (!infoCaller)
            infoCaller = lookupCaller("/MobileSafari.framework/MobileSafari", mobile, 0x13c884);
        Method info = class_getInstanceMethod(NSBundle.class, @selector(objectForInfoDictionaryKey:));
        if (infoCaller && info && method_getNumberOfArguments(info) == 3) {
            originalInfo = method_getImplementation(info);
            method_setImplementation(info, (IMP)infoValue);
            infoInstalled = true;
            plj110_mark("extension-installed");
        } else if (imagePresent("/MobileSafari.framework/MobileSafari")) {
            plj110_mark("extension-contract-mismatch");
            infoInstalled = true; /* present but wrong build: stop retrying */
        }
    }
    if (!searchInstalled) {
        if (!stringCaller)
            stringCaller = lookupCaller("/SafariCore.framework/SafariCore", expected, 0x59dc);
        Method m = class_getInstanceMethod(NSBundle.class, @selector(localizedStringForKey:value:table:));
        if (stringCaller && m && method_getNumberOfArguments(m) == 5) {
            originalLocalized = method_getImplementation(m);
            method_setImplementation(m, (IMP)localized);
            searchInstalled = true;
            plj110_mark("search-installed");
        } else if (imagePresent("/SafariCore.framework/SafariCore")) {
            plj110_mark("search-contract-mismatch");
            searchInstalled = true; /* present but wrong build: stop retrying */
        }
    }
    if ((!infoInstalled || !searchInstalled) && !waitingMarked) {
        waitingMarked = true;
        plj110_mark("waiting-images");
    }
    __sync_lock_release(&installLock);
}

static void imageAdded(const struct mach_header *mh, intptr_t slide)
{
    (void)mh; (void)slide;
    if (!infoInstalled || !searchInstalled) tryInstall();
}

__attribute__((constructor))
static void plj110_safari_asset_init(void)
{
    const char *prog = getprogname(), *opt = getenv("PLJ110_SAFARI_ASSET");
    plj110_mark("ctor");
    if (!prog || strcmp(prog, "MobileSafari")) {
        plj110_mark("ctor-prog-mismatch");
        return;
    }
    if (opt && !strcmp(opt, "0")) {
        plj110_mark("ctor-disabled");
        return;
    }
    tryInstall();
    if (!infoInstalled || !searchInstalled)
        _dyld_register_func_for_add_image(imageAdded);
}

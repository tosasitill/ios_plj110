/* Safari launch unblock: ASAssetQuery startQuery: synchronously waits
 * for mobileassetd catalog load/download (cellular, expensive path) on
 * the main thread during UIApplication launch, so the scene never
 * builds (24A446 sample: main thread in -[ASAssetQuery startQuery:]
 * via MobileAsset, WebContent never launched). Run the original query
 * on a background queue and return immediately; background-image
 * assets simply arrive late or not at all. Only injected into
 * MobileSafari by the kernel exec-env hook, default on,
 * x9_safari_asset=0 disables. */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <os/log.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <sys/sysctl.h>

static IMP orig_startQuery;

/* Observable even if os_log format strings are not extracted offline:
 * marker in the app container tmp (sandbox-writable) plus subsystem log. */
static void x9_mark(const char *stage)
{
    const char *tmp = getenv("TMPDIR");
    char path[1024];
    if (tmp && snprintf(path, sizeof(path), "%s/x9-safari-asset.log", tmp) > 0) {
        int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) {
            char buf[160];
            int n = snprintf(buf, sizeof(buf), "pid=%d stage=%s\n",
                             (int)getpid(), stage);
            if (n > 0) (void)write(fd, buf, (size_t)n);
            close(fd);
        }
    }
    os_log(OS_LOG_DEFAULT, "X9 SAFARI ASSET: stage %{public}s", stage);
    char note[192]; int nn=snprintf(note,sizeof(note),"safari pid=%d stage=%s",(int)getpid(),stage);
    if(nn>0) sysctlbyname("kern.x9_ui_note",NULL,NULL,note,(size_t)nn);
}

static void x9_startQuery(id self, SEL _cmd, id arg)
{
    if (!orig_startQuery) return;
    x9_mark("startQuery-called");
    id retainedSelf = self;
    id retainedArg = arg;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        ((void (*)(id, SEL, id))orig_startQuery)(retainedSelf, _cmd, retainedArg);
    });
}

__attribute__((constructor))
static void x9_safari_asset_init(void)
{
    x9_mark("constructor-enter");
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "MobileSafari") != 0) { x9_mark("prog-mismatch"); return; }
    const char *off = getenv("X9_SAFARI_ASSET");
    if (off && strcmp(off, "0") == 0) { x9_mark("disabled-env"); return; }
    Class cls = NSClassFromString(@"ASAssetQuery");
    if (!cls) {
        x9_mark("class-not-found");
        return;
    }
    Method m = class_getInstanceMethod(cls, NSSelectorFromString(@"startQuery:"));
    if (!m) {
        x9_mark("method-not-found");
        return;
    }
    orig_startQuery = method_setImplementation(m, (IMP)x9_startQuery);
    x9_mark("hook-installed");
}

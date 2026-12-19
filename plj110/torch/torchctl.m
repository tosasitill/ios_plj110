/* SPDX-License-Identifier: MIT. Manual on-device utility, not an auto-run job.
 * torchctl status
 * torchctl raw 250 wait 1 raw 0 status       (root; no mediaserverd writer)
 * torchctl av 0.25 wait 1 av 0 status        (real AVFlashlight/RPC path)
 */
#import <Foundation/Foundation.h>
#ifndef PLJ110_TORCH_STANDALONE
#include <objc/message.h>
#include <objc/runtime.h>
#include <dlfcn.h>
#endif
#include <fcntl.h>
#include <unistd.h>
#include <math.h>
#include <sys/ioctl.h>
#include "driver_io.h"

static int show_status(const struct PLJ110Torch27 *writer, uint32_t expected)
{
    struct plj110_torch_status st;
    int e = plj110_torch_status_read(writer, &st);
    if (e) { fprintf(stderr, "torch status: %s (%d)\n", strerror(e), e); return 1; }
    // Probe and self-test modes do not indicate a usable writer. Report
    // inhibition separately from the last known physical setting.
    const char *state =
        !(st.flags & PLJ110_TORCH_READY) ? "not-ready" :
        (st.flags & (PLJ110_TORCH_OFF_FAILED | PLJ110_TORCH_LEVEL_UNKNOWN)) ? "unknown" :
        (st.flags & PLJ110_TORCH_LATCHED) ? "latched" :
        (st.flags & PLJ110_TORCH_NEEDS_ZERO) ? "needs-zero" :
        st.mode == 1 ? "probe-only" : st.mode == 2 ? "self-test" : "manual-mode";
    printf("v%u mode=%u flags=%x ch=%u state=%s ", st.version,st.mode,st.flags,st.channel,state);
    if (!(st.flags & PLJ110_TORCH_READY) || (st.flags & (PLJ110_TORCH_LEVEL_UNKNOWN | PLJ110_TORCH_OFF_FAILED)))
        printf("confirmed=unknown current=unknown ");
    else printf("confirmed=%u current=%uuA ",st.level,st.current_ua);
    printf("max=%uuA/%us dev=%02x enable=%02x fault=%06x errno=%u\n",
           st.max_current_ua,st.max_seconds,st.device_info,st.enable,st.fault,st.last_errno);
    if (writer && (!plj110_torch_confirmed(&st, expected) || (st.flags & PLJ110_TORCH_NEEDS_ZERO))) {
        fprintf(stderr,"torch no longer confirms requested=%u\n", expected);
        return 1;
    }
    return 0;
}

static int request(struct PLJ110Torch27 *writer, uint32_t level)
{
    struct plj110_torch_status st;
    int e = plj110_torch_write_checked(writer, level, &st);
    if (e) {
        fprintf(stderr,"raw torch requested=%u: %s (%d)\n",level,strerror(e),e);
        return 1;
    }
    printf("raw torch requested=%u confirmed=%u ch=%u current=%uuA enable=%02x\n",
           level,st.level,st.channel,st.current_ua,st.enable);
    return 0;
}

// Reject invalid or mixed control paths before the first device operation.
static int valid_args(int argc, char **argv)
{
    const char *path = NULL;
    for (int i = 1; i < argc; ++i) {
        const char *cmd = argv[i];
        if (!strcmp(cmd,"status")) continue;
        if (++i == argc) return 0;
        char *end; errno = 0;
        double v = strtod(argv[i], &end);
        if (errno || *end || end == argv[i] || !isfinite(v) || v < 0) return 0;
        if (!strcmp(cmd,"wait") && v <= 30) continue;
        if (path && strcmp(path,cmd)) return 0;
        path = cmd;
        if (!strcmp(cmd,"raw") && v <= 1000 && v == floor(v)) continue;
#ifndef PLJ110_TORCH_STANDALONE
        if (!strcmp(cmd,"av") && v <= 1) continue;
#endif
        return 0;
    }
    return 1;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (!valid_args(argc,argv)) {
            fprintf(stderr,"usage: torchctl [status | raw 0..1000 | wait 0..30"
#ifndef PLJ110_TORCH_STANDALONE
                    " | av 0..1"
#endif
                    "]...\n");
            return 2;
        }
        struct PLJ110Torch27 writer = {.fd = -1};
        int rc = 0;
        uint32_t requested = 0;
#ifndef PLJ110_TORCH_STANDALONE
        id flashlight = nil;
#endif
        if (argc == 1) return show_status(NULL,0);
        for (int i = 1; i < argc; i++) {
            const char *cmd = argv[i];
            if (!strcmp(cmd,"status")) {
                if ((rc = show_status(writer.fd >= 0 ? &writer : NULL,requested))) break;
                continue;
            }
            double v = strtod(argv[++i], NULL);
            if (!strcmp(cmd,"wait")) {
                if (usleep((useconds_t)(v * 1000000))) { perror("wait"); rc = 1; break; }
                if (writer.fd >= 0 && (rc = show_status(&writer,requested))) break;
            } else if (!strcmp(cmd,"raw")) {
                if (writer.fd < 0) writer.fd = open(PLJ110_TORCH_DEVICE, O_WRONLY | O_CLOEXEC);
                if (writer.fd < 0) { perror("open torch writer"); rc = 1; break; }
                requested = (uint32_t)v;
                if ((rc = request(&writer,requested))) break;
#ifndef PLJ110_TORCH_STANDALONE
            } else if (!strcmp(cmd, "av") && v <= 1) {
                if (!flashlight) {
                    dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_NOW);
                    Class c = objc_getClass("AVFlashlight");
                    if (!c || !((BOOL (*)(id,SEL))objc_msgSend)(c, sel_registerName("hasFlashlight"))) {
                        fprintf(stderr,"AVFlashlight hasFlashlight=NO\n"); rc = 1; break;
                    }
                    flashlight = [[c alloc] init];
                }
                id error = nil;
                BOOL ok = ((BOOL (*)(id,SEL,float,id *))objc_msgSend)(flashlight,
                    sel_registerName("setFlashlightLevel:withError:"), (float)v, &error);
                printf("AVFlashlight level=%.3f result=%d error=%s\n",v,ok,error ? [[error description] UTF8String] : "none");
                if (!ok) { rc = 1; break; }
                if (v == 0) ((void (*)(id,SEL))objc_msgSend)(flashlight, sel_registerName("turnPowerOff"));
#endif
            }
        }
#ifndef PLJ110_TORCH_STANDALONE
        if (flashlight) {
            id error = nil;
            ((BOOL (*)(id,SEL,float,id *))objc_msgSend)(flashlight,
                sel_registerName("setFlashlightLevel:withError:"), 0.0f, &error);
            ((void (*)(id,SEL))objc_msgSend)(flashlight, sel_registerName("turnPowerOff"));
        }
#endif
        if (writer.fd >= 0) {
            // One checked off request even after an uncertain on write.
            // close remains the driver's independent shutdown safeguard.
            if (requested && request(&writer, 0)) rc = 1;
            if (close(writer.fd)) { perror("close torch writer"); rc = 1; }
        }
        return rc;
    }
}

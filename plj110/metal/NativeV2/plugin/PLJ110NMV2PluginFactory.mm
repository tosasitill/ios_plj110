// SPDX-License-Identifier: MIT
// Discovery factory of the NativeMetal V2 plugin (new line, revisions 2001+). Built only by the
// new-line path of plj110/build/scripts/build-general-metal.py; the legacy bundle keeps
// plj110/metal/General/PLJ110GeneralMetalFactory.mm. Same bundle name (PLJ110GeneralMetal<N>.bundle) and
// principal class, because the kernel's discovery answers MetalPluginClassName
// "PLJ110GeneralMetalFactory" for the one allowlisted PLJ110GeneralMetal<N> bundle.
//
// In this bundle NativeMetal V2 is the only line: no metal2vulkan, no PanVK, no Vulkan loader.
// Boot tokens: plj110_metal_render=1 (kernel discovery, as before) is required; plj110_metal_native=0
// disables the plugin (nil device: the system falls back as if no plugin were installed). Going
// back to the legacy line means installing the archived legacy revision (see plj110/metal/README.md).
// Not compiled yet: no iOS SDK on the Linux host.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

@protocol MTLDeviceSPI <MTLDevice> @end
@interface _MTLDevice : NSObject @end
@interface PLJ110GeneralMetalFactory : _MTLDevice <MTLDevice, MTLDeviceSPI>
- (instancetype)initWithAcceleratorPort:(unsigned)port;
@end

extern "C" id plj110nmv2_open_device(id shell, uint32_t accelerator_port);

static void plj110nmv2_factory_log(const char *line) {
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
    if (fd >= 0) { dprintf(fd, "PLJ110 NMV2 PLUGIN: %s caller=%s uid=%u\n", line, getprogname(), (unsigned)geteuid()); close(fd); }
}

// render: plj110_metal_render=1 present; native_off: plj110_metal_native=0 present.
static void plj110nmv2_factory_tokens(bool *render, bool *native_off) {
    *render = *native_off = false;
    char args[2048] = {0};
    size_t bytes = sizeof(args) - 1;
    if (sysctlbyname("kern.bootargs", args, &bytes, NULL, 0)) return;
    char *save = NULL;
    for (char *t = strtok_r(args, " \t\r\n", &save); t; t = strtok_r(NULL, " \t\r\n", &save)) {
        if (!strcmp(t, "plj110_metal_render=1")) *render = true;
        if (!strcmp(t, "plj110_metal_native=0")) *native_off = true;
    }
}

@implementation PLJ110GeneralMetalFactory
- (instancetype)initWithAcceleratorPort:(unsigned)port {
    self = [super init];
    if (!self || !port) return nil;
    bool render = false, off = false;
    plj110nmv2_factory_tokens(&render, &off);
    if (!render) return nil;
    if (off) { plj110nmv2_factory_log("disabled by plj110_metal_native=0"); return nil; }
#if defined(__arm64e__)
    // The PLJ110 scanout path expects uncompressed SDR surfaces. Keep these
    // hints local to the compositor and respect explicit launch settings.
    if (!strcmp(getprogname(), "backboardd")) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 0);
            setenv("CA_DISPLAY_EDR_HEADROOM", "1", 0);
            setenv("CA_FP16_MIN_HEADROOM", "1e30", 0);
            setenv("CA_ALLOW_EDR_MIRRORING", "0", 0);
        });
    }
#endif
    id device = plj110nmv2_open_device(self, port);   // the shell is kept alive inside
    plj110nmv2_factory_log(device ? "device published" : "device refused (see PLJ110 NMV2 lines)");
    return device;
}
@end

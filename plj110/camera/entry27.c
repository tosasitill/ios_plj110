// SPDX-License-Identifier: MIT
// Explicit 24A446 MediaCapture factory. No constructor or runtime hooks.
#include <CoreMedia/CoreMedia.h>
#include <mach-o/dyld.h>
#include "entry27_profile.h"
#include <string.h>
#include <unistd.h>
#include <stdlib.h>

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
extern OSStatus plj110_camera_device_create(CFAllocatorRef, CFDictionaryRef, CMBaseObjectRef *);
extern void hakios_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

static bool supported_host(void)
{
    // Compatibility checks only after the authorized system loader has
    // verified this component, never an authorization mechanism itself.
    const char *name = getprogname();
    uid_t euid = geteuid();
    if (!name || strcmp(name, "cameracaptured") || euid != 501) {
        hakios_camera_say("entry27: unsupported host proc=%s euid=%u", name ? name : "(null)", (unsigned)euid);
        return false;
    }
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const char *path = _dyld_get_image_name(i);
        if (!path || strcmp(path, "/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture"))
            continue;
        const struct mach_header_64 *h = (const void *)_dyld_get_image_header(i);
        bool matches = h && h->magic == MH_MAGIC_64 &&
            plj110_camera27_layout_matches(h,h+1,h->sizeofcmds);
        if (!matches) hakios_camera_say("entry27: CMCapture layout mismatch");
        return matches;
    }
    hakios_camera_say("entry27: CMCapture image not loaded");
    return false;
}

__attribute__((visibility("default")))
OSStatus ISPCaptureDeviceCreate(CFAllocatorRef allocator, CFTypeRef options,
                                CMBaseObjectRef *out)
{
    if (!out) return -12780;
    *out = NULL;
    if (!supported_host()) return -12782;
    CFDictionaryRef options_dict = NULL;
    if (options) {
        CFTypeID type = CFGetTypeID(options);
        if (type == CFDictionaryGetTypeID()) {
            options_dict = (CFDictionaryRef)options;
        } else if (type != CFStringGetTypeID()) {
            hakios_camera_say("entry27: ISPCaptureDeviceCreate unsupported options type=%lu",
                              (unsigned long)type);
            return -12780;
        }
    }
    OSStatus status = plj110_camera_device_create(allocator, options_dict, out);
    if (!status && !*out) status = -12783;
    hakios_camera_say("entry27: ISPCaptureDeviceCreate status=%d created=%d", (int)status, *out != NULL);
    return status;
}

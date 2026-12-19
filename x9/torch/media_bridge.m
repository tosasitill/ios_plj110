/* SPDX-License-Identifier: MIT
 * FigFlashlight vendor/stream design adapted from HakiOS inject_media.c.
 * Copyright (c) 2025-2026 the HakiOS authors; PLJ110 adaptation 2026.
 * See LICENSE.hakios. Narrow 20H392/CMCapture UUID + IMP + caller gates;
 * no fake camera, no blanket capture vendor, no Qualcomm MMIO.
 */
#import <Foundation/Foundation.h>
#include <objc/runtime.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <fcntl.h>
#include <unistd.h>
#include <math.h>
#include <pthread.h>
#include <errno.h>
#include <sys/ioctl.h>
#include "../kernel/src/bsd/dev/plj110_torch.h"
#include "media_callers.h"

static int torchFD = -1;
static uintptr_t cacheSlide;
static IMP originalVendor;
static id (*cameraVendorWithCaller)(id, SEL, uintptr_t);
static pthread_mutex_t torchLock = PTHREAD_MUTEX_INITIALIZER;
static bool vendorHooked, prewarmHooked;
/* Live-device 20H392 cache extraction, not hackios's 20F66 addresses. */
static const uint8_t cmUUID[16] = {0x45,0xd3,0x74,0x88,0x2c,0xc7,0x30,0x28,0x8a,0x4d,0x93,0x6b,0xce,0x7a,0x22,0x0b};
extern const void *_dyld_get_shared_cache_range(size_t *length);

static bool available(void) {
    struct plj110_torch_status s;
    return torchFD >= 0 && ioctl(torchFD, PLJ110_TORCH_GET_STATUS, &s) == 0 &&
        s.version == 1 && s.mode == 3 && (s.flags & PLJ110_TORCH_READY) &&
        !(s.flags & (PLJ110_TORCH_LATCHED | PLJ110_TORCH_OFF_FAILED));
}
static int setLevel(uint32_t level) {
    pthread_mutex_lock(&torchLock);
    ssize_t n = write(torchFD, &level, sizeof(level)); int e = n == sizeof(level) ? 0 : errno ? errno : EIO;
    struct plj110_torch_status s = {0};
    int se = ioctl(torchFD, PLJ110_TORCH_GET_STATUS, &s);
    dprintf(2, "PLJ110 TORCH MEDIA: requested=%u write_errno=%d status_errno=%d confirmed=%u flags=%x\n",
            level, e, se ? errno : 0, s.level, s.flags);
    pthread_mutex_unlock(&torchLock); return e ? -e : se ? -EIO : 0;
}
@interface PLJ110TorchDevice : NSObject @end
@implementation PLJ110TorchDevice @end
@interface PLJ110TorchStream : NSObject
- (NSDictionary *)supportedProperties;
- (int)setProperty:(id)key value:(id)value;
@end
@implementation PLJ110TorchStream
- (NSDictionary *)supportedProperties { return @{}; } /* No HighCurrentTorchEnabled. */
- (int)setProperty:(id)key value:(id)value {
    if (![key isKindOfClass:[NSString class]]) return -EINVAL;
    if (![key isEqual:@"TorchLevel"]) return 0; /* Unrequested optional properties. */
    if (![value isKindOfClass:[NSNumber class]]) return -EINVAL;
    double v = [value doubleValue];
    if (!isfinite(v) || v < 0 || v > 1) return -EINVAL;
    return setLevel((uint32_t)(v * 1000 + 0.5)); /* Propagate rejection to FigFlashlight. */
}
@end
@interface PLJ110TorchVendor : NSObject
- (int)registerClientWithPID:(int)pid clientDescription:(id)description clientPriority:(int)priority
    canStealFromClientsWithSamePriority:(BOOL)steal deviceSharingWithOtherClientsAllowed:(BOOL)share
    deviceAvailabilityChangedHandler:(id)handler;
- (id)copyDeviceForClient:(int)client informClientWhenDeviceAvailableAgain:(BOOL)inform error:(int *)error;
- (id)copyStreamForFlashlightWithPosition:(int)position deviceType:(int)type forDevice:(id)device;
- (void)takeBackDevice:(id)device forClient:(int)client informClientWhenDeviceAvailableAgain:(BOOL)inform;
- (BOOL)activeDeviceEquals:(id)device;
@end
@implementation PLJ110TorchVendor
- (int)registerClientWithPID:(int)pid clientDescription:(id)description clientPriority:(int)priority
    canStealFromClientsWithSamePriority:(BOOL)steal deviceSharingWithOtherClientsAllowed:(BOOL)share
    deviceAvailabilityChangedHandler:(id)handler { return 1; }
- (id)copyDeviceForClient:(int)client informClientWhenDeviceAvailableAgain:(BOOL)inform error:(int *)error {
    bool ok = available(); if (error) *error = ok ? 0 : -ENXIO;
    return ok ? [PLJ110TorchDevice new] : nil;
}
- (id)copyStreamForFlashlightWithPosition:(int)position deviceType:(int)type forDevice:(id)device {
    return [device isKindOfClass:[PLJ110TorchDevice class]] ? [PLJ110TorchStream new] : nil;
}
- (void)takeBackDevice:(id)device forClient:(int)client informClientWhenDeviceAvailableAgain:(BOOL)inform {
    (void)setLevel(0);
}
- (BOOL)activeDeviceEquals:(id)device {
    return available() && (!device || [device isKindOfClass:[PLJ110TorchDevice class]]);
}
@end

/* Camera may be installed after this hook. Its wrapper must forward the
 * ORIGINAL CMCapture caller: a nested IMP call otherwise destroys the narrow
 * FigFlashlight return-address gate. Export both entrypoints from this object. */
id plj110_torch_media_vendor_with_caller(id self, SEL selector, uintptr_t returnAddress) {
    id real = cameraVendorWithCaller ? cameraVendorWithCaller(self, selector, returnAddress) :
        ((id (*)(id, SEL))originalVendor)(self, selector);
    if (real) return real; /* Never replace a genuine device vendor. */
    if (plj110_media_flashlight_caller(returnAddress, cacheSlide)) {
        static PLJ110TorchVendor *ours; static dispatch_once_t once;
        dispatch_once(&once, ^{ ours = [PLJ110TorchVendor new];
            dprintf(2, "PLJ110 TORCH MEDIA: FigFlashlight-only vendor created\n"); });
        return ours;
    }
    return nil;
}
__attribute__((noinline)) id plj110_torch_media_shared_vendor(id self, SEL selector) {
    return plj110_torch_media_vendor_with_caller(self, selector,
        (uintptr_t)__builtin_return_address(0));
}
static void skipPortraitPrewarm(id self, SEL selector, int version, BOOL styles) {}
static bool matchingCMCapture(const struct mach_header *mh) {
    if (mh->magic != MH_MAGIC_64 || mh->sizeofcmds > 65536) return false;
    const uint8_t *p = (const uint8_t *)(mh + 1) + 4; /* mach_header_64 reserved */
    const uint8_t *end = p + mh->sizeofcmds;
    for (unsigned i = 0; i < mh->ncmds && p + sizeof(struct load_command) <= end; i++) {
        const struct load_command *c = (const void *)p;
        if (c->cmdsize < sizeof(*c) || c->cmdsize > (size_t)(end-p)) return false;
        if (c->cmd == LC_UUID && c->cmdsize == sizeof(struct uuid_command))
            return !memcmp(((const struct uuid_command *)c)->uuid, cmUUID, 16);
        p += c->cmdsize;
    }
    return false;
}
static void imageAdded(const struct mach_header *mh, intptr_t imageSlide) {
    if (torchFD < 0 || !matchingCMCapture(mh)) return;
    Method vendor = class_getClassMethod(objc_getClass("BWFigCaptureDeviceVendor"), sel_registerName("sharedCaptureDeviceVendor"));
    IMP current = vendor ? method_getImplementation(vendor) : NULL;
    IMP cameraHook = (IMP)dlsym(RTLD_DEFAULT, "plj110_camera_media_shared_vendor");
    id (*forward)(id, SEL, uintptr_t) = dlsym(RTLD_DEFAULT, "plj110_camera_media_vendor_with_caller");
    Dl_info cameraImage = {0}, forwardImage = {0};
    bool cameraChain = current && cameraHook && current == cameraHook && forward &&
        dladdr((const void *)cameraHook, &cameraImage) && dladdr((const void *)forward, &forwardImage) &&
        cameraImage.dli_fbase && cameraImage.dli_fbase == forwardImage.dli_fbase;
    if (!vendorHooked && vendor && method_getNumberOfArguments(vendor) == 2 &&
        ((uintptr_t)current == 0x1a1f40c84 + cacheSlide || cameraChain)) {
        cameraVendorWithCaller = cameraChain ? forward : NULL;
        originalVendor = method_setImplementation(vendor, (IMP)plj110_torch_media_shared_vendor); vendorHooked = true;
        dprintf(2, "PLJ110 TORCH MEDIA: 20H392 sharedCaptureDeviceVendor hook installed%s\n",
            cameraChain ? " (retaining camera hook)" : "");
    }
    /* hackios's narrow no-ISP portrait prewarm fix; not audio/video hooks. */
    Method prewarm = class_getClassMethod(objc_getClass("BWCoreImageFilterRenderer"),
        sel_registerName("prewarmPortraitFilterVersion:semanticStyleFilters:"));
    if (!prewarmHooked && prewarm && (uintptr_t)method_getImplementation(prewarm) == 0x1a2165b8c + cacheSlide) {
        method_setImplementation(prewarm, (IMP)skipPortraitPrewarm); prewarmHooked = true;
        dprintf(2, "PLJ110 TORCH MEDIA: 20H392 portrait prewarm skipped (no native camera)\n");
    }
}
__attribute__((constructor)) static void initTorch(void) {
    if (strcmp(getprogname(), "mediaserverd")) return;
    size_t length = 0; const void *cache = _dyld_get_shared_cache_range(&length);
    if (!cache || !length) return;
    cacheSlide = (uintptr_t)cache - 0x180000000;
    torchFD = open(PLJ110_TORCH_DEVICE, O_WRONLY | O_CLOEXEC);
    if (!available()) { if (torchFD >= 0) close(torchFD); torchFD = -1; return; }
    dprintf(2, "PLJ110 TORCH MEDIA: backend opened; waiting for exact 20H392 CMCapture\n");
    _dyld_register_func_for_add_image(imageAdded);
}
__attribute__((destructor)) static void stopTorch(void) {
    if (torchFD >= 0) { (void)setLevel(0); close(torchFD); torchFD = -1; }
}

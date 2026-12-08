// SPDX-License-Identifier: MIT
// NativeMetal V2 Phase 5 (KP): presentDrawable for the V2 command buffer. Path selection, the
// kernel scan-out and the display fence live in rust/x9nm-ffi/src/device/present.rs (x9nm_present_*);
// this file maps the MTLCommandBuffer present calls onto them. Design: docs/present.md.
#import "X9NMV2Internal.h"
#import <QuartzCore/QuartzCore.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include <cstring>
#include <map>
#include <mutex>

// Same numbering as present.rs PATH_* / STATUS_*.
enum { kKPPathRefuse = 0, kKPPathZeroCopy = 1, kKPPathResolve = 2, kKPPathCpuCopy = 3 };
enum { kKPStatusQueued = 1, kKPStatusDeferred = 2, kKPStatusDropped = 3, kKPStatusCpuCopy = 4 };

static char kX9NMV2PendingKey;
static std::mutex g_kp_lock;                                     // scan-outs (per device)
static std::map<const void *, X9nmScanoutInfo> g_kp_scanouts;    // the layer's scan-out, keyed by device
static std::atomic<uint64_t> g_kp_drawables{0}, g_kp_refused{0}, g_kp_queued{0}, g_kp_deferred{0},
    g_kp_cpu{0}, g_kp_dropped{0}, g_kp_ids{0};

// One drawable presented by one command buffer, path chosen at presentDrawable time.
@interface X9NMV2PendingPresent : NSObject {
@public
    id<MTLDrawable> _drawable;
    id<MTLTexture> _texture;
    uint32_t _mode;       // 0 asap, 1 atTime, 2 afterMinimumDuration
    CFTimeInterval _when;
    uint32_t _path;       // kKPPath*
    uint64_t _scanout;    // scan-out id the path was chosen against (0: none)
}
@end
@implementation X9NMV2PendingPresent
@end

// Boot token x9_present_cpu_copy=1 (exact token; x9_present_cpu_copy=10 does not match).
static bool kp_cpu_copy_boot_token(void) {
    static const bool on = [] {
        char args[1024] = {0};
        size_t bytes = sizeof args - 1;
        if (sysctlbyname("kern.bootargs", args, &bytes, NULL, 0)) return false;
        const char *tok = "x9_present_cpu_copy=1";
        const size_t n = strlen(tok);
        for (const char *p = strstr(args, tok); p; p = strstr(p + 1, tok)) {
            char end = p[n];
            if (end == '\0' || end == ' ' || end == '\t') return true;
        }
        return false;
    }();
    return on;
}

static uint64_t kp_mach_now_ns(void) {
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
}

// The layer's scan-out for this device and size. A refused create (CPU-copy token, kernel without
// scan-out) is remembered as id 0, so the frame takes the CPU-copy path without retrying per frame.
static X9nmScanoutInfo kp_scanout_for(X9nmDevice *dev, uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> g(g_kp_lock);
    auto it = g_kp_scanouts.find(dev);
    if (it != g_kp_scanouts.end() && it->second.width == w && it->second.height == h) return it->second;
    if (it != g_kp_scanouts.end()) {
        if (it->second.id) x9nm_scanout_destroy(dev, it->second.id);
        g_kp_scanouts.erase(it);
    }
    X9nmScanoutInfo info{};
    if (x9nm_scanout_create(dev, (uint32_t)MTLPixelFormatBGRA8Unorm, w, h, &info) != X9NM_OK) {
        info = X9nmScanoutInfo{};
        x9nmv2_log("scan-out unavailable %ux%u: CPU-copy present path", w, h);
    }
    info.width = w;
    info.height = h;
    g_kp_scanouts[dev] = info;
    return info;
}

// Counted refusal: fails the command buffer (never shown stale) and counts the drop in the kernel stats.
static void kp_refuse(X9nmDevice *dev, X9NMV2CommandBuffer *cb, NSString *why) {
    uint64_t n = ++g_kp_refused;
    if (n <= 8 || n % 256 == 0) x9nmv2_log("present refused total=%llu: %s", (unsigned long long)n, why.UTF8String);
    x9nmv2_cb_refuse(cb, why);
    if (dev) {
        X9nmPresentPayload pl{};
        X9nmPresentResult res{};
        X9nmFenceToken tok{};
        x9nm_present_queue(dev, &pl, tok, kKPPathRefuse, &res);
    }
}

extern "C" void x9nmv2_present_drawable(X9NMV2CommandBuffer *cb, id<MTLDrawable> drawable, uint32_t mode, CFTimeInterval when) {
    ++g_kp_drawables;
    X9NMV2State *st = x9nmv2_state(cb->_device);
    if (!st || !st->_dev) { kp_refuse(NULL, cb, @"presentDrawable: no native device"); return; }
    id<MTLTexture> tex = (drawable && [(id)drawable respondsToSelector:@selector(texture)]) ? [(id)drawable texture] : nil;
    if (!tex) { kp_refuse(st->_dev, cb, @"presentDrawable: drawable without a texture"); return; }
    if (kp_cpu_copy_boot_token()) x9nm_present_set_cpu_copy(st->_dev, 1);
    X9nmScanoutInfo sc = kp_scanout_for(st->_dev, (uint32_t)tex.width, (uint32_t)tex.height);
    // Path: classify the drawable texture against the layer's scan-out. No V2 texture is a scan-out
    // yet, so the source never carries SOURCE_IS_SCANOUT (zero copy stays unreachable from here).
    X9nmPresentSource src{};
    src.pixel_format = (uint32_t)tex.pixelFormat;
    src.width = (uint32_t)tex.width;
    src.height = (uint32_t)tex.height;
    src.sample_count = (uint32_t)tex.sampleCount;
    uint32_t path = kKPPathRefuse;
    if (x9nm_present_classify(st->_dev, sc.id, &src, &path) != X9NM_OK) path = kKPPathRefuse;
    if (path == kKPPathRefuse) { kp_refuse(st->_dev, cb, @"presentDrawable: format/size not expressible as a scan-out present"); return; }
    if (path == kKPPathResolve) {
        // Meta COPY_IMAGE into the scan-out, recorded into this buffer now (before commit) so it is part of
        // its final submission; the present is queued after that submission (x9nmv2_present_committed).
        uint32_t w = (uint32_t)tex.width < sc.width ? (uint32_t)tex.width : sc.width;
        uint32_t h = (uint32_t)tex.height < sc.height ? (uint32_t)tex.height : sc.height;
        if (!x9nmv2_cb_resolve_to_scanout(cb, tex, sc.id, w, h)) {
            kp_refuse(st->_dev, cb, @"presentDrawable: resolve into the scan-out refused (source is not a texture of this device)");
            return;
        }
    }
    X9NMV2PendingPresent *p = [X9NMV2PendingPresent new];
    p->_drawable = drawable;
    p->_texture = tex;
    p->_mode = mode;
    p->_when = when;
    p->_path = path;
    p->_scanout = sc.id;
    NSMutableArray<X9NMV2PendingPresent *> *list = objc_getAssociatedObject(cb, &kX9NMV2PendingKey);
    if (!list) {
        list = [NSMutableArray array];
        objc_setAssociatedObject(cb, &kX9NMV2PendingKey, list, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    [list addObject:p];
}

// Present on the drawable itself (CoreAnimation path), once the command buffer completed.
static void kp_show_on_completion(X9NMV2CommandBuffer *cb, X9NMV2PendingPresent *p) {
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
        if (b.status != MTLCommandBufferStatusCompleted) return;
        id<MTLDrawable> d = p->_drawable;
        if (p->_mode == 1) [d presentAtTime:p->_when];
        else if (p->_mode == 2) [d presentAfterMinimumDuration:p->_when];
        else [d present];
    }];
}

extern "C" void x9nmv2_present_committed(X9NMV2CommandBuffer *cb, X9nmFenceToken fence) {
    NSMutableArray<X9NMV2PendingPresent *> *list = objc_getAssociatedObject(cb, &kX9NMV2PendingKey);
    if (list.count == 0) return;
    objc_setAssociatedObject(cb, &kX9NMV2PendingKey, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    X9NMV2State *st = x9nmv2_state(cb->_device);
    if (!st || !st->_dev) return;
    for (X9NMV2PendingPresent *p in list) {
        X9nmPresentPayload pl{};
        pl.scanout = p->_scanout;
        pl.source = x9nmv2_token(p->_texture);
        pl.present_id = ++g_kp_ids;
        if (p->_mode == 1) {
            // CoreAnimation media time -> mach time (the kernel paces in mach-time ns; unverified on device).
            CFTimeInterval delta = p->_when - CACurrentMediaTime();
            if (delta > 0) pl.target_time_ns = kp_mach_now_ns() + (uint64_t)(delta * 1e9);
        } else if (p->_mode == 2 && p->_when > 0) {
            pl.min_duration_ns = (uint64_t)(p->_when * 1e9);
        }
        X9nmPresentResult res{};
        if (x9nm_present_queue(st->_dev, &pl, fence, p->_path, &res) != X9NM_OK) { ++g_kp_dropped; continue; }
        switch (res.status) {
        case kKPStatusQueued: ++g_kp_queued; break;
        case kKPStatusDeferred: ++g_kp_deferred; break;
        case kKPStatusCpuCopy: ++g_kp_cpu; kp_show_on_completion(cb, p); break;
        default: ++g_kp_dropped; break;
        }
    }
    // Retry presents held behind an event wait or a full display queue.
    x9nm_present_pump(st->_dev);
}

extern "C" size_t x9nmv2_present_status(char *out, size_t size) {
    return (size_t)snprintf(out, size, " present: drawables=%llu queued=%llu deferred=%llu cpu_copy=%llu dropped=%llu refused=%llu",
                            (unsigned long long)g_kp_drawables.load(), (unsigned long long)g_kp_queued.load(),
                            (unsigned long long)g_kp_deferred.load(), (unsigned long long)g_kp_cpu.load(),
                            (unsigned long long)g_kp_dropped.load(), (unsigned long long)g_kp_refused.load());
}

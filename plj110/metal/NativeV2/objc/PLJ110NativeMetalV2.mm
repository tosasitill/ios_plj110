// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2 frontend, Phase 1 skeleton: discovery shell, dynamic _MTLDevice subclass,
// CommandQueue / CommandBuffer / Event / SharedEvent over the plj110nm_* C ABI.
//
// Design (after UniXNU NativeMetal V2, objc/NativeAdrenoMetalV2):
//  - The object Metal hands to clients is an instance of "PLJ110NMV2MetalDevice", a subclass of
//    _MTLDevice built at runtime from the PLJ110NMV2DeviceMethods template (class_copyMethodList).
//    Everything not implemented here falls through to _MTLDevice; a selector neither side
//    knows is logged once and left unresolved (no fake stubs).
//  - Apple descriptor objects are consumed directly; nothing here re-implements them.
//  - The discovery shell (the bundle's principal class instance) is kept alive for the life
//    of the process, so its dealloc never runs on a half-initialized base object.
//  - Encoders record into an plj110nm batch arena; only create/commit/wait cross into the device.
//
// Phase 1 scope: no draw/dispatch/blit (needs the Phase 3 AIR->NIR->Mali compiler and the
// Phase 4 encoders). Encoder factories return nil and are counted; presentDrawable is refused
// at commit until Phase 5. See docs/reconciliation/ for the per-method status.
#import "PLJ110NMV2Internal.h"
#include "PLJ110NMV2Completion.h"
#include <cxxabi.h>
#include <exception>
#include <fcntl.h>
#include <os/log.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <string>

// MTLCommandBufferErrorDeviceRemoved (11) is marked unavailable in the iOS SDK; use the raw value.
#define PLJ110NMV2_CB_ERR_DEVICE_REMOVED ((MTLCommandBufferError)11)
extern "C" bool plj110nmv2_selftest(id<MTLDevice> device);
extern "C" void plj110nmv2_selftest_draw(id<MTLDevice> device);


// ---------------------------------------------------------------------------------------------
// Logging: one line per event, prefix "PLJ110 NMV2:" (grep target for on-device acceptance).
// Mirror to unified log as well as /dev/console: sandboxed clients (SpringBoard/PosterBoard)
// cannot open /dev/console, so console-only lines never reached the unified log extraction
// (r2175: zero newTextureLayout hits while ImageIO was failing on the wallpaper path).

extern "C" void plj110nmv2_log(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    os_log(OS_LOG_DEFAULT, "PLJ110 NMV2: %{public}s pid=%d caller=%{public}s", line, getpid(), getprogname());
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
    if (fd >= 0) {
        dprintf(fd, "PLJ110 NMV2: %s pid=%d caller=%s\n", line, getpid(), getprogname());
        close(fd);
    }
}

// Rate-limited capability probe (wallpaper W1): first few asks plus a periodic total, so one
// boot shows whether ImageIO/PosterBoard consults a capability at all without log spam.
static void plj110nmv2_capability_probe(std::atomic<uint64_t> &counter, const char *name, const char *answer) {
    uint64_t n = counter.fetch_add(1) + 1;
    if (n <= 4 || n % 1024 == 0)
        plj110nmv2_log("capability %s=%s asked total=%llu", name, answer, (unsigned long long)n);
}

static std::atomic<uint64_t> g_refused_encoders{0}, g_commits{0}, g_completed{0}, g_failed{0};
static std::atomic<uint64_t> g_commit_caller_ns{0}, g_commit_caller_max_ns{0}, g_commit_offload_count{0};
static void plj110nmv2_commit_probe_add(uint64_t ns) {
    g_commit_caller_ns.fetch_add(ns, std::memory_order_relaxed);
    uint64_t cur = g_commit_caller_max_ns.load(std::memory_order_relaxed);
    while (ns > cur && !g_commit_caller_max_ns.compare_exchange_weak(cur, ns, std::memory_order_relaxed)) {}
}

// ---------------------------------------------------------------------------------------------
// Boot gate: "plj110_metal_native=1" selects this line; anything else keeps the legacy line.

static bool plj110nmv2_has_token(const char *token) {
    char args[2048] = {0};
    size_t bytes = sizeof(args) - 1;
    if (sysctlbyname("kern.bootargs", args, &bytes, NULL, 0)) return false;
    char *save = NULL;
    for (char *t = strtok_r(args, " \t\r\n", &save); t; t = strtok_r(NULL, " \t\r\n", &save))
        if (!strcmp(t, token)) return true;
    return false;
}

extern "C" bool plj110nmv2_boot_selected(void) {
    return plj110nmv2_has_token("plj110_metal_native=1");
}

extern "C" bool plj110nmv2_diagnostics(void) {
    static const bool enabled = plj110nmv2_has_token("plj110_gpu_diag=1");
    return enabled;
}

// The IOKit seam lives in PLJ110NMV2Backend.mm; this file names no IOKit call.
extern "C" bool plj110nmv2_backend_open(PLJ110NmBackendOps *ops, uint64_t *registry_id, char *why, size_t why_size);
extern "C" void plj110nmv2_backend_discard(PLJ110NmBackendOps *ops);

// ---------------------------------------------------------------------------------------------
// Device state (associated with the dynamic device instance).

@class PLJ110NMV2SharedEvent;

@implementation PLJ110NMV2State
- (void)dealloc {
    if (_dev) plj110nm_device_close(_dev);
}
@end

static char kPLJ110NMV2StateKey;
extern "C" PLJ110NMV2State *plj110nmv2_state(id device) {
    return device ? (PLJ110NMV2State *)objc_getAssociatedObject(device, &kPLJ110NMV2StateKey) : nil;
}

extern "C" NSString *plj110nmv2_last_error(PLJ110NMV2State *st) {
    char buf[256] = {0};
    if (st && st->_dev) plj110nm_device_copy_last_error(st->_dev, buf, sizeof(buf));
    return [NSString stringWithUTF8String:buf];
}


// ---------------------------------------------------------------------------------------------
// Unimplemented-selector fallback (device and every PLJ110NMV2Object). A real message send to a
// selector nobody implements used to raise NSInvalidArgumentException and kill the client
// (498: backboardd died on -featureProfile at every launch). Now the send returns zero/nil and
// is logged once per class+selector as "fallback zero", so one boot lists every missing method.
// respondsToSelector: is unchanged (no method is installed), so feature probes still see NO.

static const char *plj110nmv2_protocol_types(Protocol *p, SEL sel, int depth) {
    if (!p || depth > 8) return NULL;
    for (int req = 1; req >= 0; --req) {
        struct objc_method_description d = protocol_getMethodDescription(p, sel, req, YES);
        if (d.types) return d.types;
    }
    unsigned n = 0;
    Protocol * __unsafe_unretained *list = protocol_copyProtocolList(p, &n);
    const char *t = NULL;
    for (unsigned i = 0; i < n && !t; ++i) t = plj110nmv2_protocol_types(list[i], sel, depth + 1);
    free(list);
    return t;
}

extern "C" NSMethodSignature *plj110nmv2_fallback_signature(id self, SEL sel) {
    Class cls = object_getClass(self);
    if (Method m = class_getInstanceMethod(cls, sel)) return [NSMethodSignature signatureWithObjCTypes:method_getTypeEncoding(m)];
    const char *types = NULL;
    for (Class c = cls; c && !types; c = class_getSuperclass(c)) {
        unsigned n = 0;
        Protocol * __unsafe_unretained *list = class_copyProtocolList(c, &n);
        for (unsigned i = 0; i < n && !types; ++i) types = plj110nmv2_protocol_types(list[i], sel, 0);
        free(list);
    }
    if (!types && ![NSStringFromSelector(sel) hasPrefix:@"_forward"]) {
        // Private selector outside every protocol: object return, one pointer-sized argument per ':'.
        // Integer-typed arguments: nothing in the forwarding path treats them as objects.
        std::string t = "@@:";
        for (const char *s = sel_getName(sel); *s; ++s) if (*s == ':') t += "q";
        return [NSMethodSignature signatureWithObjCTypes:t.c_str()];
    }
    return types ? [NSMethodSignature signatureWithObjCTypes:types] : nil;
}

static std::atomic<uint64_t> g_fallback_sends{0};
extern "C" void plj110nmv2_fallback_forward(id self, NSInvocation *inv) {
    static std::mutex lock;
    static NSMutableSet<NSString *> *told;
    SEL sel = inv.selector;
    ++g_fallback_sends;
    {
        std::lock_guard<std::mutex> g(lock);
        if (!told) told = [NSMutableSet set];
        NSString *key = [NSString stringWithFormat:@"%s %s", class_getName(object_getClass(self)), sel_getName(sel)];
        if (![told containsObject:key]) {
            [told addObject:key];
            plj110nmv2_log("fallback zero class=%s selector=%s ret=%s total=%llu", class_getName(object_getClass(self)), sel_getName(sel),
                       inv.methodSignature.methodReturnType, (unsigned long long)g_fallback_sends.load());
        }
    }
    NSUInteger n = inv.methodSignature.methodReturnLength;
    if (n) { void *z = calloc(1, n); [inv setReturnValue:z]; free(z); }
}

static NSMethodSignature *plj110nmv2_dev_sig_imp(id self, SEL _cmd, SEL sel) { return plj110nmv2_fallback_signature(self, sel); }
// iOS 16 Metal's MTLPipelineLibraryBuilder::newLibraryWithFile probes respondsToSelector:
// targetDeviceInfo and, on YES, dereferences the result at +0x10. _MTLDevice inherits an
// implementation that returns NULL (500: backboardd in CA::OGL::new_metal_context and mediaserverd
// in FigMetalContext both faulted at far 0x10). Report the selector absent so the builder takes its
// explicit fallback, as the legacy frontend does (NativeBridgeMetalFrontend.mm deviceRespondsToSelector).
static BOOL plj110nmv2_dev_responds_imp(id self, SEL _cmd, SEL query) {
    static SEL info = sel_registerName("targetDeviceInfo");
    if (query == info) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) plj110nmv2_log("targetDeviceInfo reported absent (framework fallback)");
        return NO;
    }
    struct objc_super parent = {self, class_getSuperclass(object_getClass(self))};
    return ((BOOL (*)(struct objc_super *, SEL, SEL))objc_msgSendSuper)(&parent, _cmd, query);
}
static void plj110nmv2_dev_forward_imp(id self, SEL _cmd, NSInvocation *inv) { plj110nmv2_fallback_forward(self, inv); }

// ---------------------------------------------------------------------------------------------
// Base object.

@implementation PLJ110NMV2Object
- (id<MTLDevice>)device { return _device; }
+ (BOOL)resolveInstanceMethod:(SEL)sel {
    // Honest gap report, once per class+selector; no stub is installed.
    static std::mutex lock;
    static NSMutableSet<NSString *> *told;
    std::lock_guard<std::mutex> g(lock);
    if (!told) told = [NSMutableSet set];
    NSString *key = [NSString stringWithFormat:@"%s %s", class_getName(self), sel_getName(sel)];
    if (![told containsObject:key]) {
        [told addObject:key];
        plj110nmv2_log("unimplemented class=%s selector=%s", class_getName(self), sel_getName(sel));
    }
    return [super resolveInstanceMethod:sel];
}
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel { return plj110nmv2_fallback_signature(self, sel); }
- (void)forwardInvocation:(NSInvocation *)inv { plj110nmv2_fallback_forward(self, inv); }
@end

// ---------------------------------------------------------------------------------------------
// Events.

@implementation PLJ110NMV2Event
- (void)dealloc {
    PLJ110NMV2State *st = plj110nmv2_state(_device);
    if (st && st->_dev && _event) plj110nm_event_destroy(st->_dev, _event);
}
@end

@implementation PLJ110NMV2Listener
@end

// IOSurfaceSharedEvent (IOSurface.framework, private): the kernel object behind cross-process
// MTLSharedEvent handles. PLJ110's kernel implements it behind boot-arg plj110_surf_events; without it the
// framework initializer returns nil and handles stay unavailable (honest nil, never a fake port).
@protocol PLJ110NMV2IOSurfaceSharedEvent <NSObject>
@optional
- (instancetype)initWithMachPort:(mach_port_t)port;
@property(readonly) mach_port_t eventPort;
@property uint64_t signaledValue;
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)ms;
@end
@interface MTLSharedEventHandle (PLJ110NMV2Private)
- (instancetype)initWithSharedEvent:(id)event;
- (mach_port_t)eventPort;
@end

extern "C" bool plj110nmv2_surface_events_enabled(void) {
    static int on = -1;
    if (on >= 0) return on;
    char args[2048] = {0};
    size_t bytes = sizeof(args) - 1;
    int v = 0;
    if (!sysctlbyname("kern.bootargs", args, &bytes, NULL, 0)) {
        char *save = NULL;
        for (char *t = strtok_r(args, " \t\r\n", &save); t; t = strtok_r(NULL, " \t\r\n", &save))
            if (!strncmp(t, "plj110_surf_events=", 15)) v = atoi(t + 15) != 0;
    }
    on = v;
    return on;
}

@implementation PLJ110NMV2SharedEvent
- (uint64_t)signaledValue {
    PLJ110NMV2State *st = plj110nmv2_state(_device);
    uint64_t v = 0;
    if (st && st->_dev) plj110nm_event_value(st->_dev, _event, &v);
    id s = _surface;
    if (s) {
        uint64_t r = [(id<PLJ110NMV2IOSurfaceSharedEvent>)s signaledValue];
        if (r > v) v = r;
    }
    return v;
}
- (void)plj110nmv2_mirror:(uint64_t)value {
    id s = _surface;
    if (s && value > [(id<PLJ110NMV2IOSurfaceSharedEvent>)s signaledValue]) [(id<PLJ110NMV2IOSurfaceSharedEvent>)s setSignaledValue:value];
}
- (void)setSignaledValue:(uint64_t)value {
    PLJ110NMV2State *st = plj110nmv2_state(_device);
    if (!st || !st->_dev) return;
    if (plj110nm_event_signal(st->_dev, _event, value) != PLJ110NM_OK)
        plj110nmv2_log("shared event signal failed: %s", plj110nmv2_last_error(st).UTF8String);
    [self plj110nmv2_mirror:value];
    plj110nmv2_poll_listeners(st);
}
- (void)plj110nmv2_track {
    PLJ110NMV2State *st = plj110nmv2_state(_device);
    if (!st) return;
    std::lock_guard<std::mutex> g(st->_listenLock);
    [st->_listenedEvents addObject:self];
}
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {
    if (!listener || !block) return;
    PLJ110NMV2Listener *l = [PLJ110NMV2Listener new];
    l->_listener = listener;
    l->_value = value;
    l->_block = [block copy];
    {
        std::lock_guard<std::mutex> g(_lock);
        if (!_listeners) _listeners = [NSMutableArray array];
        [_listeners addObject:l];
    }
    [self plj110nmv2_track];
    plj110nmv2_poll_listeners(plj110nmv2_state(_device));
}
- (mach_port_t)eventPort {
    id s = _surface;
    return s ? [(id<PLJ110NMV2IOSurfaceSharedEvent>)s eventPort] : MACH_PORT_NULL;
}
- (id)IOSurfaceSharedEvent { return _surface; }
// Cross-process handle: backed by a kernel IOSurfaceSharedEvent created on first request. Local
// GPU/CPU signals are mirrored into it (fire / setSignaledValue).
- (MTLSharedEventHandle *)newSharedEventHandle {
    if (!_surface) {
        Class c = NSClassFromString(@"IOSurfaceSharedEvent");
        if (!plj110nmv2_surface_events_enabled() || !c) {
            plj110nmv2_log("newSharedEventHandle: no kernel IOSurfaceSharedEvent (plj110_surf_events off); nil");
            return nil;
        }
        id s = [[c alloc] init];
        if (!s) { plj110nmv2_log("newSharedEventHandle: IOSurfaceSharedEvent init failed; nil"); return nil; }
        _surface = s;
        [self plj110nmv2_mirror:self.signaledValue];
        [self plj110nmv2_track];
    }
    Class h = NSClassFromString(@"MTLSharedEventHandle");
    if (!h || ![h instancesRespondToSelector:@selector(initWithSharedEvent:)] || self.eventPort == MACH_PORT_NULL) return nil;
    return [[h alloc] initWithSharedEvent:self];
}
- (void)fire {
    uint64_t now = self.signaledValue;
    [self plj110nmv2_mirror:now];
    NSArray<PLJ110NMV2Listener *> *due;
    {
        std::lock_guard<std::mutex> g(_lock);
        NSIndexSet *idx = [_listeners indexesOfObjectsPassingTest:^BOOL(PLJ110NMV2Listener *l, NSUInteger, BOOL *) { return l->_value <= now; }];
        due = [_listeners objectsAtIndexes:idx];
        [_listeners removeObjectsAtIndexes:idx];
    }
    for (PLJ110NMV2Listener *l in due) {
        MTLSharedEventNotificationBlock block = l->_block;
        dispatch_async(l->_listener.dispatchQueue, ^{ block(self, now); });
    }
}
// Imported event: a watcher forwards remote signals into the local event so held batches and
// listeners of this process see them. Ends when the event is released.
- (void)plj110nmv2_startForwarding {
    __weak PLJ110NMV2SharedEvent *weakSelf = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        uint64_t seen = 0;
        for (;;) {
            PLJ110NMV2SharedEvent *ev = weakSelf;
            if (!ev) return;
            id s = ev->_surface;
            PLJ110NMV2State *st = plj110nmv2_state(ev->_device);
            if (!s || !st || !st->_dev) return;
            uint64_t v = [(id<PLJ110NMV2IOSurfaceSharedEvent>)s signaledValue];
            if (v > seen) {
                seen = v;
                plj110nm_event_signal(st->_dev, ev->_event, v);
                plj110nmv2_poll_listeners(st);
            }
            ev = nil;
            [(id<PLJ110NMV2IOSurfaceSharedEvent>)s waitUntilSignaledValue:seen + 1 timeoutMS:500];
        }
    });
}
@end

extern "C" void plj110nmv2_poll_listeners(PLJ110NMV2State *st) {
    if (!st) return;
    NSArray<PLJ110NMV2SharedEvent *> *events;
    {
        std::lock_guard<std::mutex> g(st->_listenLock);
        events = st->_listenedEvents.allObjects;
    }
    for (PLJ110NMV2SharedEvent *e in events) [e fire];
}

// ---------------------------------------------------------------------------------------------
// Command queue and command buffer.



static NSError *plj110nmv2_cb_error(MTLCommandBufferError code, NSString *what) {
    return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:code userInfo:@{NSLocalizedDescriptionKey: what ?: @"PLJ110 NativeMetal V2"}];
}

@implementation PLJ110NMV2CommandBuffer
// This backend has no per-task attribution channel.
- (void)setResponsibleTaskIDs:(const uint32_t *)ids count:(uint32_t)count { (void)ids; (void)count; }
- (instancetype)initWithQueue:(PLJ110NMV2CommandQueue *)queue retained:(BOOL)retained {
    if (!(self = [super init])) return nil;
    _queue = queue;
    _device = queue->_device;
    PLJ110NMV2State *st = plj110nmv2_state(_device);
    if (!st || plj110nm_batch_create(st->_dev, queue->_queue, &_batch) != PLJ110NM_OK) { _slotReturned = true; return nil; } // caller returns the slot
    _status = MTLCommandBufferStatusNotEnqueued;
    _retainedReferences = retained;
    _scheduledSem = dispatch_semaphore_create(0);
    _completedSem = dispatch_semaphore_create(0);
    return self;
}
- (void)dealloc {
    [self plj110nmv2_returnSlot]; // created but never committed: give the queue slot back (501 dispatch_semaphore_dispose trap)
    if (_batch) plj110nm_batch_destroy(_batch); // released without commit
    plj110nmv2_cb_dealloc(self); // OE: recorder
}
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (BOOL)retainedReferences { return _retainedReferences; }
- (MTLCommandBufferErrorOption)errorOptions { return _errorOptions; }
- (MTLCommandBufferStatus)status { return _status.load(); }
- (NSError *)error { std::lock_guard<std::mutex> g(_lock); return _error; }
- (id<MTLLogContainer>)logs { return nil; } // shader logging needs the Phase 3 compiler
// GPU timing needs the Phase 5 timeline timestamps; 0 until then (documented holder).
- (CFTimeInterval)kernelStartTime { return 0; }
- (CFTimeInterval)kernelEndTime { return 0; }
- (CFTimeInterval)GPUStartTime { return 0; }
- (CFTimeInterval)GPUEndTime { return 0; }

- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    std::lock_guard<std::mutex> g(_lock);
    if (_status.load() >= MTLCommandBufferStatusScheduled) {
        dispatch_async(plj110nmv2_state(_device)->_completion, ^{ block(self); });
        return;
    }
    plj110nmv2_add_handler(_scheduled, block);
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    std::lock_guard<std::mutex> g(_lock);
    if (_status.load() >= MTLCommandBufferStatusCompleted) {
        dispatch_async(plj110nmv2_state(_device)->_completion, ^{ block(self); });
        return;
    }
    plj110nmv2_add_handler(_completed, block);
}

- (void)enqueue {
    // Ordering is commit order per queue in the planner; enqueue only advances the status here.
    // Reservation-at-enqueue semantics (enqueue A, enqueue B, commit B before A) arrive with the
    // Phase 4 queue planner; until then commit order decides.
    MTLCommandBufferStatus s = MTLCommandBufferStatusNotEnqueued;
    _status.compare_exchange_strong(s, MTLCommandBufferStatusEnqueued);
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    PLJ110NMV2Event *e = [(id)event isKindOfClass:[PLJ110NMV2Event class]] ? (PLJ110NMV2Event *)event : nil;
    if (!e || !plj110nmv2_cb_event(self, e->_event, value, false)) _refusal = @"encodeWaitForEvent: foreign or failed event"; // OE: same stream as the encoders
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    PLJ110NMV2Event *e = [(id)event isKindOfClass:[PLJ110NMV2Event class]] ? (PLJ110NMV2Event *)event : nil;
    if (!e || !plj110nmv2_cb_event(self, e->_event, value, true)) _refusal = @"encodeSignalEvent: foreign or failed event"; // OE: same stream as the encoders
}

- (void)pushDebugGroup:(NSString *)string { if (!_debugGroups) _debugGroups = [NSMutableArray array]; [_debugGroups addObject:string ?: @""]; }
- (void)popDebugGroup { [_debugGroups removeLastObject]; }

// Encoders: Phase 4. nil + a counted refusal (callers see a nil encoder, never a silent no-op one).
- (id)plj110nmv2_refuseEncoder:(const char *)what {
    uint64_t n = ++g_refused_encoders;
    if (n <= 8 || n % 256 == 0) plj110nmv2_log("encoder refused kind=%s total=%llu (Phase 4)", what, (unsigned long long)n);
    return nil;
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d { return plj110nmv2_cb_render_encoder(self, d); } // OE
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d { return plj110nmv2_cb_parallel_render_encoder(self, d); } // OX
- (id<MTLComputeCommandEncoder>)computeCommandEncoder { return plj110nmv2_cb_compute_encoder(self, MTLDispatchTypeSerial, nil); } // OE
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)t { return plj110nmv2_cb_compute_encoder(self, t, nil); } // OE
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)d { return plj110nmv2_cb_compute_encoder(self, MTLDispatchTypeSerial, d); } // OE
- (id<MTLBlitCommandEncoder>)blitCommandEncoder { return plj110nmv2_cb_blit_encoder(self, nil); } // OE
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)d { return plj110nmv2_cb_blit_encoder(self, d); } // OE
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder { return [self plj110nmv2_refuseEncoder:"resource-state"]; }
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder { return [self plj110nmv2_refuseEncoder:"acceleration-structure"]; }

// Present: Phase 5 (KP, PLJ110NMV2Present.mm). Recorded here, path chosen and queued at commit.
- (void)presentDrawable:(id<MTLDrawable>)drawable { plj110nmv2_present_drawable(self, drawable, 0, 0); }
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)t { plj110nmv2_present_drawable(self, drawable, 1, t); }
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)d { plj110nmv2_present_drawable(self, drawable, 2, d); }

- (void)plj110nmv2_finishWithError:(NSError *)error terminal:(BOOL)terminal {
    NSMutableArray<MTLCommandBufferHandler> *scheduled, *completed;
    {
        std::lock_guard<std::mutex> g(_lock);
        _error = error;
        scheduled = _scheduled;
        completed = _completed;
        _scheduled = nil;
        _completed = nil;
        _status = error ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
    }
    plj110nmv2_finish_handlers(self, _recording, scheduled, completed, _completedSem, terminal);
    dispatch_semaphore_signal(_scheduledSem);
    [self plj110nmv2_returnSlot];
}
- (void)plj110nmv2_returnSlot {
    if (!_slotReturned.exchange(true) && _queue && _queue->_inflight) dispatch_semaphore_signal(_queue->_inflight);
}

- (void)commit {
    const uint64_t commit_t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    MTLCommandBufferStatus s = _status.load();
    if (s != MTLCommandBufferStatusNotEnqueued && s != MTLCommandBufferStatusEnqueued) {
        plj110nmv2_log("commit on a committed command buffer refused");
        return;
    }
    _status = MTLCommandBufferStatusCommitted;
    PLJ110NMV2State *st = plj110nmv2_state(_device);
    PLJ110NmBatch *batch = _batch;
    _batch = NULL;
    ++g_commits;
    plj110nmv2_cb_will_commit(self); // OE: open-encoder check (must see caller thread), IOSurface seed sync
    if (_refusal) {
        plj110nm_batch_destroy(batch);
        ++g_failed;
        NSError *err = plj110nmv2_cb_error(MTLCommandBufferErrorNotPermitted, _refusal);
        // Batch destroyed without submission.
        dispatch_async(st->_completion, ^{ [self plj110nmv2_finishWithError:err terminal:YES]; });
        plj110nmv2_commit_probe_add(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - commit_t0);
        return;
    }
    dispatch_block_t submitWork = ^{
        int32_t r = plj110nmv2_cb_commit(self, batch, &_fence); // OE: recorded work -> plj110nm_batch_commit_recorded
        if (r != PLJ110NM_OK) {
            ++g_failed;
            NSError *err = plj110nmv2_cb_error(r == PLJ110NM_ERR_LOST ? PLJ110NMV2_CB_ERR_DEVICE_REMOVED : MTLCommandBufferErrorInternal, plj110nmv2_last_error(st));
            plj110nmv2_log("commit failed r=%d %s", r, err.localizedDescription.UTF8String);
            // A commit error can follow submission (e.g. failure releasing another held batch).
            dispatch_async(st->_completion, ^{ [self plj110nmv2_finishWithError:err terminal:NO]; });
            return;
        }
        plj110nmv2_present_committed(self, _fence); // KP: queue this buffer's presents (PLJ110NMV2Present.mm)
        // Scheduled: the batch is in the planner/kernel FIFO (or held behind an event wait, which
        // Metal also reports as scheduled once committed).
        NSArray<MTLCommandBufferHandler> *scheduled;
        {
            std::lock_guard<std::mutex> g(_lock);
            _status = MTLCommandBufferStatusScheduled;
            scheduled = _scheduled;
            _scheduled = nil;
        }
        dispatch_semaphore_signal(_scheduledSem);
        PLJ110NmFenceToken fence = _fence;
        if (scheduled) dispatch_async(st->_completion, ^{
            for (MTLCommandBufferHandler h in scheduled) h(self);
        });
        // Completion: wait off the caller's thread on the queue's serial waiter, so completion handlers run in
        // commit order (Metal's guarantee for one queue; upstream NativeMetal 6a24ac4 fixed the same FIFO break).
        dispatch_queue_t waitq = (_queue && _queue->_waiter) ? _queue->_waiter
                                                             : dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
        dispatch_async(waitq, ^{
            int32_t w = plj110nm_fence_wait(st->_dev, fence, 0);
            NSError *err = nil;
            if (w != PLJ110NM_OK) {
                ++g_failed;
                MTLCommandBufferError code = w == PLJ110NM_ERR_TIMEOUT ? MTLCommandBufferErrorTimeout
                    : w == PLJ110NM_ERR_FAULT ? MTLCommandBufferErrorPageFault
                    : w == PLJ110NM_ERR_LOST ? PLJ110NMV2_CB_ERR_DEVICE_REMOVED : MTLCommandBufferErrorInternal;
                err = plj110nmv2_cb_error(code, plj110nmv2_last_error(st));
                plj110nmv2_log("completion failed r=%d %s", w, err.localizedDescription.UTF8String);
                char line[256];
                // 526: an unpaced burst of thousands of console lines lost most of the dump. Pace it (failure path only).
                for (unsigned n = 1; plj110nm_device_take_dump_line(st->_dev, line, sizeof(line)); ++n) {
                    plj110nmv2_log("FT %s", line);
                    if (n % 32 == 0) usleep(4000);
                }
            } else {
                ++g_completed;
                // 530 diagnostics: post-completion tiler/heap readbacks ("DG" lines, first 16 render submissions).
                char line[256];
                for (unsigned n = 1; n <= 4096 && plj110nm_device_take_dump_line(st->_dev, line, sizeof(line)); ++n) {
                    plj110nmv2_log("FT %s", line);
                    if (n % 32 == 0) usleep(4000);
                }
            }
            uint32_t status = w == PLJ110NM_ERR_FAULT ? plj110nm_fence_status(st->_dev, fence) : PLJ110NM_FENCE_STATUS_PENDING;
            bool terminal = plj110nmv2_terminal_wait(w, status);
            dispatch_async(st->_completion, ^{
                [self plj110nmv2_finishWithError:err terminal:terminal];
                plj110nmv2_poll_listeners(st);
            });
        });
    };
    if (_queue && _queue->_submitter) {
        g_commit_offload_count.fetch_add(1, std::memory_order_relaxed);
        dispatch_async(_queue->_submitter, submitWork);
    } else {
        submitWork();
    }
    plj110nmv2_commit_probe_add(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - commit_t0);
}

- (void)waitUntilScheduled {
    if (_status.load() >= MTLCommandBufferStatusScheduled) return;
    dispatch_semaphore_wait(_scheduledSem, DISPATCH_TIME_FOREVER);
    dispatch_semaphore_signal(_scheduledSem);
}
- (void)waitUntilCompleted {
    plj110nmv2_wait_for_handlers(self, _completedSem);
}
@end

// Sweep of 20H392 QuartzCore/CoreImage/CMImaging/CMCapture/UIKitCore/CoreUI call sites against
// _MTLCommandBuffer SPI: these are called on every CA frame / Fig context and had no method.
@implementation PLJ110NMV2CommandBuffer (SPI)
static char kPLJ110NMV2UserDictKey, kPLJ110NMV2StatKey;
- (void)commitAndWaitUntilSubmitted { [self commit]; [self waitUntilScheduled]; }
static char kPLJ110NMV2ProtKey;
- (void)setProtectionOptions:(NSUInteger)o { objc_setAssociatedObject(self, &kPLJ110NMV2ProtKey, @(o), OBJC_ASSOCIATION_RETAIN_NONATOMIC); } // no protected-content path: stored and reported
- (NSUInteger)protectionOptions { return [objc_getAssociatedObject(self, &kPLJ110NMV2ProtKey) unsignedIntegerValue]; }
- (NSMutableDictionary *)userDictionary {
    @synchronized(self) {
        NSMutableDictionary *d = objc_getAssociatedObject(self, &kPLJ110NMV2UserDictKey);
        if (!d) { d = [NSMutableDictionary dictionary]; objc_setAssociatedObject(self, &kPLJ110NMV2UserDictKey, d, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
        return d;
    }
}
- (void)setStatEnabled:(BOOL)e { objc_setAssociatedObject(self, &kPLJ110NMV2StatKey, @(e), OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
- (BOOL)isStatEnabled { return [objc_getAssociatedObject(self, &kPLJ110NMV2StatKey) boolValue]; }
@end

@implementation PLJ110NMV2CommandQueue
// This backend has no per-task attribution channel.
- (void)setResponsibleProcess:(pid_t)pid { (void)pid; }
- (void)dealloc {
    PLJ110NMV2State *st = plj110nmv2_state(_device);
    if (st && st->_dev && _queue) plj110nm_queue_destroy(st->_dev, _queue);
}
- (id<MTLCommandBuffer>)plj110nmv2_newBuffer:(BOOL)retained {
    if (_inflight) dispatch_semaphore_wait(_inflight, DISPATCH_TIME_FOREVER);
    PLJ110NMV2CommandBuffer *cb = [[PLJ110NMV2CommandBuffer alloc] initWithQueue:self retained:retained];
    if (!cb && _inflight) dispatch_semaphore_signal(_inflight);
    return cb;
}
- (id<MTLCommandBuffer>)commandBuffer { return [self plj110nmv2_newBuffer:YES]; }
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self plj110nmv2_newBuffer:NO]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor {
    PLJ110NMV2CommandBuffer *cb = (PLJ110NMV2CommandBuffer *)[self plj110nmv2_newBuffer:descriptor ? descriptor.retainedReferences : YES];
    if (cb && descriptor) cb->_errorOptions = descriptor.errorOptions;
    return cb;
}
- (void)insertDebugCaptureBoundary {} // no capture tooling on this device: nothing to bracket
@end

// _MTLCommandQueue SPI (20H392 Metal) that system clients call on every queue. 499: backboardd
// set submission/completion queues and then crashed on the missing state; mediaserverd aborted
// at setBackgroundGPUPriority:. Values are stored and reported back; the planner schedules every
// queue the same, so priorities do not change submission order.
@implementation PLJ110NMV2CommandQueue (SPI)
- (void)setSubmissionQueue:(dispatch_queue_t)q { _submissionQueue = q; }
- (dispatch_queue_t)submissionQueue { return _submissionQueue; }
- (void)setCompletionQueue:(dispatch_queue_t)q { _completionQueue = q; }
- (dispatch_queue_t)completionQueue { return _completionQueue; }
- (void)setGPUPriority:(NSUInteger)p { _gpuPriority = p; }
- (NSUInteger)gpuPriority { return _gpuPriority; }
- (NSUInteger)getGPUPriority { return _gpuPriority; }
- (void)setBackgroundGPUPriority:(NSUInteger)p { _backgroundGPUPriority = p; }
- (NSUInteger)backgroundGPUPriority { return _backgroundGPUPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _backgroundGPUPriority; }
- (void)setGPUPriority:(NSUInteger)p offset:(NSUInteger)o { _gpuPriority = p; }
- (void)setBackgroundGPUPriority:(NSUInteger)p offset:(NSUInteger)o { _backgroundGPUPriority = p; }
- (NSUInteger)qosLevel { return _qosLevel; }
- (void)setQosLevel:(NSUInteger)q { _qosLevel = q; }
- (int)backgroundTrackingPID { return _backgroundTrackingPID; }
- (void)setBackgroundTrackingPID:(int)pid { _backgroundTrackingPID = pid; }
- (BOOL)executionEnabled { return !_executionDisabled; }
- (void)setExecutionEnabled:(BOOL)e { _executionDisabled = !e; }
- (BOOL)skipRender { return _skipRender; }
- (void)setSkipRender:(BOOL)s { _skipRender = s; }
- (BOOL)isProfilingEnabled { return _profilingEnabled; }
- (void)setProfilingEnabled:(BOOL)e { _profilingEnabled = e; }
- (BOOL)isStatEnabled { return _statEnabled; }
- (void)setStatEnabled:(BOOL)e { _statEnabled = e; }
- (NSUInteger)getStatLocations { return _statLocations; }
- (void)setStatLocations:(NSUInteger)l { _statLocations = l; }
- (NSUInteger)getStatOptions { return _statOptions; }
- (void)setStatOptions:(NSUInteger)o { _statOptions = o; }
- (NSUInteger)getListIndex { return _listIndex; }
- (void)setListIndex:(NSUInteger)i { _listIndex = i; }
- (BOOL)isOpenGLQueue { return NO; }
- (BOOL)supportsBackgroundAppRole { return YES; } // see device answer above
- (NSUInteger)maxCommandBufferCount { return _maxCommandBufferCount; }
- (void)disableCrossQueueHazardTracking {}
- (NSDictionary *)availableCounters { return @{}; }
- (BOOL)requestCounters:(NSArray *)counters { return NO; }
- (BOOL)requestCounters:(NSArray *)counters withIndex:(NSUInteger)i { return NO; }
- (void)addPerfSampleHandler:(id)handler {}
@end

// ---------------------------------------------------------------------------------------------
// Device method template, copied onto the dynamic _MTLDevice subclass.

@implementation PLJ110NMV2DeviceMethods
- (uint32_t)acceleratorPort { PLJ110NMV2State *st = plj110nmv2_state(self); return st ? st->_acceleratorPort : 0; }
- (void)_setAcceleratorService:(id)service { PLJ110NMV2State *st = plj110nmv2_state(self); if (st) st->_acceleratorService = service; }
- (void)_setDeviceWrapper:(id)wrapper { PLJ110NMV2State *st = plj110nmv2_state(self); if (st) st->_deviceWrapper = wrapper; }
- (id)_deviceWrapper { PLJ110NMV2State *st = plj110nmv2_state(self); id w = st ? st->_deviceWrapper : nil; return w ?: self; }
- (NSString *)name { return @"Mali MT6993 (PLJ110 NativeMetal V2)"; }
- (NSString *)vendorName { return @"ARM"; }
- (NSString *)productName { return @"Mali MT6993"; }
- (NSString *)familyName { return @"Mali CSF"; }
- (uint64_t)registryID { PLJ110NMV2State *st = plj110nmv2_state(self); return st ? st->_registryID : 0; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isHeadless { return NO; }
// PosterKit asks this on every MercuryPosterExtension snapshot worker (24x in r2194, all
// unimplemented -> forwarding failure read as NO). The render service already lets poster
// extensions open while gpu-denied/background (PLJ110RenderService), so the honest answer
// for this backend is YES; answering NO invites PosterKit to serialize/defer background
// snapshot rendering. Queue SPI below answers the same.
- (BOOL)supportsBackgroundAppRole { return YES; }
- (BOOL)isRemovable { return NO; }
- (BOOL)hasUnifiedMemory { return YES; }
- (NSUInteger)location { return 0; } // MTLDeviceLocationBuiltIn (type is macOS-only in the iOS SDK)
- (NSUInteger)locationNumber { return 0; }
- (uint64_t)maxTransferRate { return 0; }
- (uint64_t)peerGroupID { return 0; }
- (uint32_t)peerIndex { return 0; }
- (uint32_t)peerCount { return 1; }
- (uint64_t)recommendedMaxWorkingSetSize { PLJ110NMV2State *st = plj110nmv2_state(self); return st ? st->_info.max_client_bytes : 0; }
- (NSUInteger)maxBufferLength { PLJ110NMV2State *st = plj110nmv2_state(self); return st ? (NSUInteger)st->_info.max_buffer_bytes : 0; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTierNone; }
- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier2; } // OX: GPU-address layout + descriptor-heap resource IDs (PLJ110NMV2ArgumentEncoder.mm)
// Honest NO for the unsupported list (ray tracing, raster order groups, barycentrics,
// tessellation, sparse, mesh, rasterization rate). Function pointers are
// real: visible function tables and direct function pointers dispatch on the function id
// loaded from table/buffer memory against the MTLLinkedFunctions universe, in compute
// and in vertex/fragment stages (tile stages still refuse).
- (BOOL)supportsRaytracing { return NO; }
- (BOOL)supportsRaytracingFromRender { return NO; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
- (BOOL)supportsFunctionPointers { return YES; }
- (BOOL)supportsFunctionPointersFromRender { return YES; }
- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)supportsShaderBarycentricCoordinates { return NO; }
- (BOOL)areBarycentricCoordsSupported { return NO; }
- (BOOL)supportsDynamicLibraries { return YES; }
- (BOOL)supportsRenderDynamicLibraries { return YES; }
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count == 1; }
- (NSUInteger)sparseTileSizeInBytes { return 0; }
// counterSets / supportsCounterSampling: / newCounterSampleBufferWithDescriptor:error: /
// sampleTimestamps:gpuTimestamp: are real in PLJ110NMV2Counters.mm (timestamp counter set,
// sampled by CSF STORE_STATE TIMESTAMP).
// _MTLDevice's own feature-set chain ends in -featureProfile, which only a concrete (AGX) device
// class has; QuartzCore asks supportsFeatureSet: when backboardd starts (498 crash). Answer from
// supportsFamily: as the legacy frontend does; featureProfile itself is a neutral 0.
static BOOL plj110nmv2_feature_set(id self, NSUInteger set) {
    static const uint8_t families[] = {1,2,1,2,3,1,2,3,1,2,3,4,1,2,3,4,5};
    if (set >= sizeof families) return NO;
    return [(id<MTLDevice>)self supportsFamily:(MTLGPUFamily)(MTLGPUFamilyApple1 + families[set] - 1)];
}
- (BOOL)supportsFeatureSet:(MTLFeatureSet)set { return plj110nmv2_feature_set(self, (NSUInteger)set); }
- (BOOL)deviceSupportsFeatureSet:(NSUInteger)set { return plj110nmv2_feature_set(self, set); }
- (BOOL)deviceOrFeatureProfileSupportsFeatureSet:(NSUInteger)set { return plj110nmv2_feature_set(self, set); }
- (uint64_t)featureProfile {
    static std::atomic<uint64_t> asked{0};
    plj110nmv2_capability_probe(asked, "featureProfile", "0 (neutral, no Apple GPU profile)");
    return 0;
}
- (BOOL)isBuiltIn { return YES; }
- (BOOL)isSystemDefaultDevice { return YES; }
- (BOOL)supportsSampleCount:(NSUInteger)count { return count == 1 || count == 2 || count == 4; }
- (BOOL)isFramebufferReadSupported { return NO; }
// ASTC 2D LDR planes (Apple2 implies ASTC). supportsASTCTextureCompression below must agree:
// answering YES here and NO there left ImageIO's ATX writer failing at session-write time
// (r2175 Mercury Composite.atx finalizeDestination failures + snapshot retry storm).
- (BOOL)isASTCPixelFormatsSupported {
    static std::atomic<uint64_t> asked{0};
    plj110nmv2_capability_probe(asked, "isASTCPixelFormatsSupported", "YES");
    return YES;
}
- (BOOL)depth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)supportsArgumentBuffers { return YES; }
// Tier 2 is real: argument-buffer textures/samplers are descriptor-heap slots the shader loads
// from memory and indexes into the device heaps bound as SRT tables 3/4 (docs/binding-model.md).
- (BOOL)supportsArgumentBuffersTier2 { return YES; }
- (BOOL)supportsResourceHeaps { return YES; }
- (NSUInteger)commandQueueLimit { return 64; }
- (NSUInteger)gpuCoreCount { PLJ110NMV2State *st = plj110nmv2_state(self); return st ? st->_info.shader_cores : 0; }
- (id<MTLEvent>)newEventWithOptions:(NSUInteger)options { return [(id<MTLDevice>)self newEvent]; }
- (id<MTLSharedEvent>)newSharedEventWithOptions:(NSUInteger)options { return [(id<MTLDevice>)self newSharedEvent]; }
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane slice:(NSUInteger)slice {
    if (slice != 0) { plj110nmv2_log("newTextureWithDescriptor:iosurface:plane:slice: slice=%lu refused", (unsigned long)slice); return nil; }
    return [(id<MTLDevice>)self newTextureWithDescriptor:desc iosurface:surface plane:plane];
}
- (BOOL)supportsFamily:(MTLGPUFamily)family {
    // Apple1/Apple2 (A8 level): iOS MPSCore MPSDevice::GetMPSDevice (20H392) only accepts Apple2..Apple8
    // and returns nil otherwise, and MPSKernel initWithDevice: then aborts via MTLReportFailure (545:
    // mediaserverd/AppleCVAPhoto and MobileSlideShow sig 6, Photos black). Apple2 adds no tile shaders,
    // imageblocks or raster order groups (Apple4+). Upstream NativeMetal claims Common/Mac2 and never
    // Apple families, which leaves MPS without a device on iOS; Apple3+ stays NO like upstream.
    switch (family) {
    case MTLGPUFamilyCommon1:
    case MTLGPUFamilyApple1:
    case MTLGPUFamilyApple2:
        return YES;
    default:
        return NO;
    }
}
- (id<MTLCommandQueue>)newCommandQueue { return [self newCommandQueueWithMaxCommandBufferCount:64]; }
// _MTLDevice's own newCommandQueueWithDescriptor: is a stub returning nil (20H392); QuartzCore and
// CoreImage create queues through it.
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(id)desc {
    NSUInteger n = 64;
    if ([desc respondsToSelector:@selector(maxCommandBufferCount)]) n = [[desc valueForKey:@"maxCommandBufferCount"] unsignedIntegerValue] ?: 64;
    id<MTLCommandQueue> q = [self newCommandQueueWithMaxCommandBufferCount:n];
    if (q && [desc respondsToSelector:@selector(label)]) q.label = [desc valueForKey:@"label"];
    return q;
}
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {
    PLJ110NMV2State *st = plj110nmv2_state(self);
    uint32_t q = 0;
    if (!st || plj110nm_queue_create(st->_dev, &q) != PLJ110NM_OK) {
        plj110nmv2_log("newCommandQueue failed: %s", plj110nmv2_last_error(st).UTF8String);
        return nil;
    }
    PLJ110NMV2CommandQueue *queue = [PLJ110NMV2CommandQueue new];
    queue->_device = (id<MTLDevice>)self;
    queue->_queue = q;
    queue->_maxCommandBufferCount = count ?: 64;
    queue->_inflight = dispatch_semaphore_create((long)queue->_maxCommandBufferCount);
    queue->_submitter = dispatch_queue_create("plj110.nmv2.queue-submit",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    queue->_waiter = dispatch_queue_create("plj110.nmv2.queue-wait",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    return queue;
}
- (id<MTLEvent>)newEvent {
    PLJ110NMV2State *st = plj110nmv2_state(self);
    uint32_t e = 0;
    if (!st || plj110nm_event_create(st->_dev, 0, &e) != PLJ110NM_OK) return nil;
    PLJ110NMV2Event *ev = [PLJ110NMV2Event new];
    ev->_device = (id<MTLDevice>)self;
    ev->_event = e;
    return ev;
}
- (id<MTLSharedEvent>)newSharedEvent {
    PLJ110NMV2State *st = plj110nmv2_state(self);
    uint32_t e = 0;
    if (!st || plj110nm_event_create(st->_dev, 1, &e) != PLJ110NM_OK) return nil;
    PLJ110NMV2SharedEvent *ev = [PLJ110NMV2SharedEvent new];
    ev->_device = (id<MTLDevice>)self;
    ev->_event = e;
    return ev;
}
- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)handle {
    Class c = NSClassFromString(@"IOSurfaceSharedEvent");
    mach_port_t port = [handle respondsToSelector:@selector(eventPort)] ? [handle eventPort] : MACH_PORT_NULL;
    if (!plj110nmv2_surface_events_enabled() || !c || port == MACH_PORT_NULL) {
        plj110nmv2_log("newSharedEventWithHandle: no kernel IOSurfaceSharedEvent (plj110_surf_events off or empty handle); nil");
        return nil;
    }
    id s = [(id<PLJ110NMV2IOSurfaceSharedEvent>)[c alloc] initWithMachPort:port];
    if (!s) return nil;
    PLJ110NMV2SharedEvent *ev = (PLJ110NMV2SharedEvent *)[self newSharedEvent];
    if (!ev) return nil;
    ev->_surface = s;
    ev->_imported = YES;
    [ev plj110nmv2_track];
    [ev plj110nmv2_startForwarding];
    return ev;
}
@end

// ---------------------------------------------------------------------------------------------
// Capability answers. The plain-init _MTLDevice base answers these from an empty limits block
// (0 / NO). 503: QuartzCore's MetalContext reads them when it creates the context, and with
// supportsNativeHardwareFP16 = NO it drops its FP16 flag and asks for float-precision shader variants
// (fixed_frag_lpf_cpf) that iOS's QuartzCore default.metallib does not ship, so backboardd aborted with
// "Metal failed to specialize fragment function". Mali (Valhall/5th gen) has native FP16 ALUs. Limits
// follow what this backend accepts: encoder slots (31 buffers, 128 textures, 16 samplers), 8 colour
// targets (emit.rs), 16384 frame edge (render.rs MAX_FRAME_EDGE).
@implementation PLJ110NMV2DeviceMethods (Capabilities)
- (BOOL)supportsNativeHardwareFP16 { return YES; }
- (BOOL)supportsTileShaders { return NO; }
- (BOOL)supportsImageBlocks { return NO; }
- (BOOL)supportsRasterOrderGroups { return NO; }
- (BOOL)supportsProgrammableBlending { return NO; }
// SIMD/quad are real AIR lowerings (air_to_nir.cpp subgroup ops: simd/quad
// sum/product/min/max/and/or/xor, prefix scans, shuffle{,_down,_up,_xor,
// _rotate_*}, shuffle_and_fill_down, broadcast{,_first}, ballot/all/any,
// quad shuffle/broadcast/swap; simdgroup_matrix 8x8 via MMUL, see
// docs/simdgroup-matrix.md). Mali subgroup is 16 lanes, so
// threads_per_simdgroup reports 16, not Apple's 32. Family stays Apple2:
// these single-item answers do not imply the rest of any Apple generation.
- (BOOL)supportsSIMDGroup { return YES; }
- (BOOL)supportsSIMDShufflesAndBroadcast { return YES; }
- (BOOL)supportsSIMDReduction { return YES; }
- (BOOL)supportsQuadGroup { return YES; }
- (BOOL)supportsQuadShufflesAndBroadcast { return YES; }
- (BOOL)supportsQuadReduction { return YES; }
- (BOOL)supportsMeshShaders { return NO; }
// Mesh/ray/tessellation/rasterization-rate gates are not all met (planner
// pieces exist in rust mesh.rs/ray.rs/tessellation.rs/rate.rs, but compiler
// lowering + encoder + device proof are incomplete): keep honest NO.
- (BOOL)supportsTessellation { return NO; }
- (BOOL)supportsIndirectTessellation { return NO; }
- (NSUInteger)maxTessellationFactor { return 0; }
- (BOOL)supportsRasterizationRateMapWithLayerCount:(NSUInteger)layerCount { (void)layerCount; return NO; }
- (BOOL)supportsYCBCRFormats { return NO; }
- (BOOL)supportsYCBCRFormats12 { return NO; }
- (BOOL)supportsYCBCRPackedFormats12 { return NO; }
// BC1-BC7 sampled textures: Mali v14 generic planes with clump formats 48-57 (Mesa pan_format.c
// FMTC + pan_texture.c special_clump_formats), the same encoding path as ETC2/EAC. Sample-only
// (bind SAMPLER_VIEW, no render target), matching the format rows.
- (BOOL)supportsBCTextureCompression { return YES; }
- (BOOL)isBCTextureCompressionSupported { return YES; }
- (BOOL)supportsASTCTextureCompression {
    static std::atomic<uint64_t> asked{0};
    plj110nmv2_capability_probe(asked, "supportsASTCTextureCompression", "YES");
    return YES;   // W2: consistent with isASTCPixelFormatsSupported; ASTC 2D LDR plane is implemented
}
- (BOOL)supportsMemorylessRenderTargets { return NO; } // memoryless textures are backed like private ones (r2011)
- (BOOL)supportsTextureSwizzle { return YES; }
- (BOOL)supportsSRGBwrites { return YES; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)isFloat32FilteringSupported { return YES; }
- (BOOL)supportsBaseVertexInstanceDrawing { return YES; }
- (BOOL)supportsSamplerCompareFunction { return YES; }
- (BOOL)supportsBinaryArchives { return NO; }
- (BOOL)supportsPipelineLibraries { return NO; }
- (BOOL)supportsVertexAmplification { return NO; }
- (BOOL)supportsDynamicAttributeStride { return NO; }
- (BOOL)supportsSharedTextureHandles { return NO; }
- (BOOL)supportsResourceDetachBacking { return NO; }
- (NSUInteger)maxColorAttachments { return 8; }
- (NSUInteger)maxVertexBuffers { return 31; }
- (NSUInteger)maxFragmentBuffers { return 31; }
- (NSUInteger)maxComputeBuffers { return 31; }
- (NSUInteger)maxConstantBufferArguments { return 31; }
- (NSUInteger)maxVertexTextures { return 128; }
- (NSUInteger)maxFragmentTextures { return 128; }
- (NSUInteger)maxComputeTextures { return 128; }
- (NSUInteger)maxVertexSamplers { return 16; }
- (NSUInteger)maxFragmentSamplers { return 16; }
- (NSUInteger)maxComputeSamplers { return 16; }
- (NSUInteger)maxVertexAttributes { return 31; }
- (NSUInteger)maxInterpolants { return 15; }
- (NSUInteger)maxInterpolatedComponents { return 60; }
- (NSUInteger)maxViewportCount { return 1; }
- (NSUInteger)maxTextureWidth1D { return 16384; }
- (NSUInteger)maxTextureWidth2D { return 16384; }
- (NSUInteger)maxTextureHeight2D { return 16384; }
- (NSUInteger)maxTextureDimensionCube { return 16384; }
- (NSUInteger)maxTextureWidth3D { return 2048; }
- (NSUInteger)maxTextureHeight3D { return 2048; }
- (NSUInteger)maxTextureDepth3D { return 2048; }
- (NSUInteger)maxTextureLayers { return 2048; }
- (NSUInteger)maxTextureBufferWidth { return 1u << 26; }
- (NSUInteger)maxTotalComputeThreadsPerThreadgroup { return [(id<MTLDevice>)self maxThreadsPerThreadgroup].width; }
- (NSUInteger)maxComputeThreadgroupMemory { return [(id<MTLDevice>)self maxThreadgroupMemoryLength]; }
- (NSUInteger)maxComputeThreadgroupMemoryAlignmentBytes { return 16; }
- (NSUInteger)maxFunctionConstantIndices { return 65536; }
- (NSUInteger)maxVertexAmplificationCount { return 1; }
- (NSUInteger)maxLineWidth { return 1; }
- (NSUInteger)maxPointSize { return 511; }
- (NSUInteger)minConstantBufferAlignmentBytes { return 16; }
- (NSUInteger)minBufferNoCopyAlignmentBytes { return 16384; }
// Metal clients may supply 32-byte IOSurface pitches. The importer
// shadows planes that need a stricter GPU stride, including copy-back.
- (NSUInteger)iosurfaceTextureAlignmentBytes { return 32; }
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 32; }
- (id)targetDeviceArchitecture {
    static id cached = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class archClass = objc_getClass("MTLTargetDeviceArchitecture");
        if (archClass) cached = [[archClass alloc] init];
    });
    return cached;
}
@end

// ---------------------------------------------------------------------------------------------
// Dynamic device class.

static BOOL plj110nmv2_device_resolve(id cls, SEL _cmd, SEL selector) {
    static std::mutex lock;
    static NSMutableSet<NSString *> *told;
    std::lock_guard<std::mutex> g(lock);
    if (!told) told = [NSMutableSet set];
    NSString *key = NSStringFromSelector(selector);
    if (![told containsObject:key]) {
        [told addObject:key];
        plj110nmv2_log("unimplemented class=PLJ110NMV2MetalDevice selector=%s", sel_getName(selector));
    }
    return NO;
}

static Class plj110nmv2_device_class(void) {
    static Class cls;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class base = objc_getClass("_MTLDevice");
        if (!base) { plj110nmv2_log("_MTLDevice missing; device class not built"); return; }
        Class c = objc_allocateClassPair(base, "PLJ110NMV2MetalDevice", 0);
        if (!c) { cls = objc_getClass("PLJ110NMV2MetalDevice"); return; }
        unsigned count = 0;
        Method *methods = class_copyMethodList([PLJ110NMV2DeviceMethods class], &count);
        for (unsigned i = 0; i < count; ++i)
            class_addMethod(c, method_getName(methods[i]), method_getImplementation(methods[i]), method_getTypeEncoding(methods[i]));
        free(methods);
        class_addProtocol(c, @protocol(MTLDevice));
        if (Protocol *spi = objc_getProtocol("MTLDeviceSPI")) class_addProtocol(c, spi);
        class_addMethod(object_getClass(c), @selector(resolveInstanceMethod:), (IMP)plj110nmv2_device_resolve, "B24@0:8:16");
        class_addMethod(c, @selector(methodSignatureForSelector:), (IMP)plj110nmv2_dev_sig_imp, "@24@0:8:16");
        class_addMethod(c, @selector(forwardInvocation:), (IMP)plj110nmv2_dev_forward_imp, "v24@0:8@16");
        class_addMethod(c, @selector(respondsToSelector:), (IMP)plj110nmv2_dev_responds_imp, "B24@0:8:16");
        objc_registerClassPair(c);
        cls = c;
        plj110nmv2_log("device class built methods=%u base=_MTLDevice", count);
    });
    return cls;
}

// ---------------------------------------------------------------------------------------------
// Entry point from the discovery factory. shell is retained for the life of the process.

static std::atomic<std::terminate_handler> plj110nmv2_aegir_previous_terminate{nullptr};

[[noreturn]] static void plj110nmv2_aegir_terminate() noexcept {
    const std::type_info *type = __cxxabiv1::__cxa_current_exception_type();
    plj110nmv2_log("AegirPoster terminate: active exception type=%s", type ? type->name() : "(none)");
    if (auto previous = plj110nmv2_aegir_previous_terminate.load())
        previous();
    abort();
}

extern "C" id plj110nmv2_open_device(id shell, uint32_t accelerator_port) {
    static NSMutableArray *keptShells;
    static std::mutex keptLock;
    {
        std::lock_guard<std::mutex> g(keptLock);
        if (!keptShells) keptShells = [NSMutableArray array];
        if (shell) [keptShells addObject:shell];
    }
    static id device; // one device per process
    static std::mutex deviceLock;
    std::lock_guard<std::mutex> g(deviceLock);
    if (device) return device;

    PLJ110NmBackendOps ops = {};
    uint64_t registryID = 0;
    char reason[160] = {0};
    if (!plj110nmv2_backend_open(&ops, &registryID, reason, sizeof(reason))) { plj110nmv2_log("open refused: %s", reason); return nil; }
    PLJ110NmDevice *dev = NULL;
    plj110nm_debug_draw_probes(plj110nmv2_diagnostics() ? 1 : 0);
    int32_t r = plj110nm_device_open(&ops, getenv("NATIVE_METAL_FENCE_WAIT_TIMEOUT_MS"), &dev);
    if (r != PLJ110NM_OK) {
        char why[256] = {0};
        plj110nm_copy_open_error(why, sizeof(why));
        plj110nmv2_log("open refused: r=%d %s", r, why);
        plj110nmv2_backend_discard(&ops);
        return nil;
    }
    PLJ110NMV2State *st = [PLJ110NMV2State new];
    st->_dev = dev;
    plj110nm_device_info(dev, &st->_info);
    st->_acceleratorPort = accelerator_port;
    st->_registryID = registryID;
    st->_completion = dispatch_queue_create("plj110.nmv2.completion", DISPATCH_QUEUE_SERIAL);
    st->_listenedEvents = [NSHashTable weakObjectsHashTable];
    Class cls = plj110nmv2_device_class();
    if (!cls) return nil;
    id obj = [[cls alloc] init];
    if (!obj) return nil;
    objc_setAssociatedObject(obj, &kPLJ110NMV2StateKey, st, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    plj110nmv2_resources_attach(obj);
    plj110nmv2_compiler_attach(obj); // OE: PLJ110NmCompiler + PLJ110NmCache, meta-shader provider
    if (!strcmp(getprogname(), "AegirPoster")) {
        plj110nmv2_aegir_previous_terminate.store(std::get_terminate());
        std::set_terminate(plj110nmv2_aegir_terminate);
    }
    device = obj;
    if (plj110nmv2_diagnostics()) dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        plj110nmv2_selftest((id<MTLDevice>)obj);
        // 529: draw self-test once, in backboardd only (it compiles MSL through MTLCompiler).
        if (!strcmp(getprogname(), "backboardd")) plj110nmv2_selftest_draw((id<MTLDevice>)obj);
    });
    plj110nmv2_log("device published gpu_id=0x%llx cores=%u kernel_abi=%u plj110nm_abi=%u fence_timeout_ms=%llu",
               (unsigned long long)st->_info.gpu_id, st->_info.shader_cores, st->_info.kernel_abi,
               st->_info.abi_version, (unsigned long long)st->_info.fence_wait_timeout_ms);
    return device;
}

// One status line for the plugin's periodic report.
extern "C" size_t plj110nmv2_status(char *out, size_t size) {
    const uint64_t commits = g_commits.load() ?: 1;
    size_t n = (size_t)snprintf(out, size, "commits=%llu completed=%llu failed=%llu refused_encoders=%llu offload=%llu commit_us_avg=%llu commit_us_max=%llu",
                                (unsigned long long)g_commits.load(), (unsigned long long)g_completed.load(),
                                (unsigned long long)g_failed.load(), (unsigned long long)g_refused_encoders.load(),
                                (unsigned long long)g_commit_offload_count.load(),
                                (unsigned long long)(g_commit_caller_ns.load() / commits / 1000),
                                (unsigned long long)(g_commit_caller_max_ns.load() / 1000));
    if (n < size) n += plj110nmv2_present_status(out + n, size - n);
    if (n < size) n += plj110nmv2_icb_status(out + n, size - n);
    if (n < size) n += plj110nmv2_cache_scope_status(out + n, size - n);
    return n;
}

// Self-test run once after publish (on-device acceptance for Phase 1): an empty command
// buffer and an event signal/wait pair must travel the real kernel submission path.
extern "C" bool plj110nmv2_selftest(id<MTLDevice> device) {
    id<MTLCommandQueue> q = [device newCommandQueue];
    id<MTLCommandQueue> q2 = [device newCommandQueue];
    id<MTLSharedEvent> ev = [device newSharedEvent];
    if (!q || !q2 || !ev) { plj110nmv2_log("selftest FAIL setup"); return false; }
    id<MTLCommandBuffer> waiter = [q2 commandBuffer];
    [waiter encodeWaitForEvent:ev value:1];
    [waiter commit];
    id<MTLCommandBuffer> empty = [q commandBuffer];
    [empty encodeSignalEvent:ev value:1];
    [empty commit];
    [empty waitUntilCompleted];
    [waiter waitUntilCompleted];
    bool ok = empty.status == MTLCommandBufferStatusCompleted && waiter.status == MTLCommandBufferStatusCompleted && ev.signaledValue == 1;
    plj110nmv2_log("selftest %s empty=%ld waiter=%ld event=%llu", ok ? "PASS" : "FAIL", (long)empty.status, (long)waiter.status,
               (unsigned long long)ev.signaledValue);
    return ok;
}

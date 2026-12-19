/* 20H392 UIKitCore and MobilePhone own-code method replacements, plus the
 * iOS 27 island/statusbar adaptation below (hakios components/island and
 * components/statusbar, oosexgang/hakios-xnu-kernel, adapted 2026-12-18:
 * D93 already has island identity, so MobileGestalt is only forced when it
 * currently answers no, no punch-hole geometry is assumed, and every hook
 * is contract-checked and fails closed with a log line). Default on via
 * x9_ui (kernel default 1); x9_ui=0 disables the whole bridge.
 */
#import <UIKit/UIKit.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <os/log.h>
#include <ptrauth.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <errno.h>
#include "statusbar_geometry.h"

static void (*original_layout)(id, SEL);
static SEL statusbar_selector;
static os_log_t ui_log;
static unsigned observations;
static unsigned keyboard_observations;
static void (*original_keyboard_frame)(id, SEL, CGRect);
static CGRect last_keyboard_frame;
static CGRect last_keyboard_bounds;

__attribute__((format(printf, 1, 2)))
static void ui_note(const char *format, ...)
{
    char text[192];
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (length < 0) return;
    size_t bytes = (size_t)length < sizeof(text) ? (size_t)length : sizeof(text) - 1;
    (void)sysctlbyname("kern.x9_ui_note", NULL, NULL, text, bytes + 1);
    os_log_with_type(ui_log, OS_LOG_TYPE_DEFAULT, "%{public}s", text);
}

static BOOL compatible_image(const char *path_fragment,
    const unsigned char expected[16])
{
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const char *name = _dyld_get_image_name(i);
        if (!name || !strstr(name, path_fragment)) continue;
        const struct mach_header_64 *h = (const void *)_dyld_get_image_header(i);
        if (!h || h->magic != MH_MAGIC_64) return NO;
        const unsigned char *p = (const void *)(h + 1);
        const unsigned char *end = p + h->sizeofcmds;
        for (uint32_t j = 0; j < h->ncmds; ++j) {
            if ((size_t)(end - p) < sizeof(struct load_command)) return NO;
            const struct load_command *c = (const void *)p;
            if (c->cmdsize < sizeof(*c) || c->cmdsize > (size_t)(end - p)) return NO;
            if (c->cmd == LC_UUID && c->cmdsize == sizeof(struct uuid_command))
                return memcmp(((const struct uuid_command *)c)->uuid, expected, 16) == 0;
            p += c->cmdsize;
        }
        return NO;
    }
    return NO;
}

static const unsigned char d93UIKit[16] = {
    0xaa,0xc8,0x4a,0x00,0x13,0xab,0x3b,0x06,
    0xb6,0x22,0xa4,0xe6,0x76,0x97,0x1e,0xb8
};

static BOOL compatible_uikit(void)
{
    static const unsigned char expected[16] = {
        0x12,0x42,0x97,0x8a,0x2c,0x2c,0x37,0x81,
        0x8d,0x6c,0x97,0x77,0xed,0xce,0x28,0x04
    };
    return compatible_image("/UIKitCore.framework/UIKitCore", expected) ||
           compatible_image("/UIKitCore.framework/UIKitCore", d93UIKit);
}

static BOOL compatible_mobile_phone(void)
{
    static const unsigned char expected[16] = {
        0x57,0x8b,0x55,0x52,0x73,0xdb,0x39,0x37,
        0xaf,0x87,0x6c,0xeb,0x88,0xd2,0xe6,0x90
    };
    return compatible_image("/Applications/MobilePhone.app/MobilePhone",
        expected);
}

static NSUInteger fixed_screen_size(__unused id self, __unused SEL sel)
{
    return 4;
}

static void keyboard_frame(id self, SEL sel, CGRect frame)
{
    original_keyboard_frame(self, sel, frame);
    if (![NSThread isMainThread] || keyboard_observations >= 16) return;
    UIView *keyboard = self;
    frame = keyboard.frame;
    CGRect bounds = keyboard.bounds;
    if (CGRectEqualToRect(frame, last_keyboard_frame) &&
        CGRectEqualToRect(bounds, last_keyboard_bounds)) return;
    last_keyboard_frame = frame;
    last_keyboard_bounds = bounds;
    keyboard_observations++;
    ui_note("X9 UI KBD: frame %.3f,%.3f %.3fx%.3f bounds %.3fx%.3f",
        (double)frame.origin.x, (double)frame.origin.y,
        (double)frame.size.width, (double)frame.size.height,
        (double)bounds.size.width, (double)bounds.size.height);
}

static void install_mobile_phone(void)
{
    if (!compatible_mobile_phone()) {
        ui_note("X9 UI: MobilePhone UUID mismatch; no layout override");
        return;
    }
    Class configuration = objc_getClass("PHUIConfiguration");
    SEL screen_size = sel_registerName("screenSize");
    Method method = class_getClassMethod(configuration, screen_size);
    const char *enc = method ? method_getTypeEncoding(method) : NULL;
    /* 20H392 encodes screenSize as unsigned (Q16@0:8); 554 rejected it as q. */
    if (!enc || (strcmp(enc, "Q16@0:8") && strcmp(enc, "q16@0:8"))) {
        ui_note("X9 UI: PHUIConfiguration screenSize contract mismatch; no override");
        return;
    }
    method_setImplementation(method, (IMP)fixed_screen_size);
    ui_note("X9 UI: MobilePhone PHUIConfiguration screenSize hook installed; "
        "D22 style 4");

    if (!compatible_uikit()) {
        ui_note("X9 UI KBD: UIKitCore UUID mismatch");
        return;
    }
    Class keyboard = objc_getClass("UIKeyboardImpl");
    SEL set_frame = @selector(setFrame:);
    Method frame_method = class_getInstanceMethod(keyboard, set_frame);
    if (!frame_method ||
        strcmp(method_getTypeEncoding(frame_method), "v48@0:8{CGRect={CGPoint=dd}{CGSize=dd}}16")) {
        ui_note("X9 UI KBD: UIKeyboardImpl setFrame: contract mismatch");
        return;
    }
    original_keyboard_frame = (void (*)(id, SEL, CGRect))method_getImplementation(frame_method);
    /* setFrame: can be inherited from UIView. Replace it on UIKeyboardImpl. */
    class_replaceMethod(keyboard, set_frame, (IMP)keyboard_frame, method_getTypeEncoding(frame_method));
    ui_note("X9 UI KBD: UIKeyboardImpl frame/bounds observation installed");
}

static void shifted_layout(UIView *wrapper, SEL sel)
{
    /* The original 0x189244f3c resets inner _UIStatusBar.frame to
     * wrapper.bounds on EVERY call. Hence this cannot accumulate +20 px.
     * Moving the inner root preserves all its item sizes/fonts/constraints.
     */
    original_layout(wrapper, sel);
    if (![NSThread isMainThread]) return;
    UIView *bar = ((id (*)(id, SEL))objc_msgSend)(wrapper, statusbar_selector);
    UIScreen *screen = wrapper.window.screen;
    if (!bar || bar.superview != wrapper || screen != UIScreen.mainScreen) return;
    CGRect bounds = screen.bounds;
    double dy = x9_statusbar_offset(screen.nativeScale, bounds.size.height > bounds.size.width);
    if (dy == 0.0) return;
    CGRect frame = bar.frame;
    frame.origin.y = CGRectGetMinY(wrapper.bounds) + dy;
    bar.frame = frame;
    if (observations++ < 4)
        ui_note("X9 UI: entire inner status bar shifted 20 native px (%.6f pt), y=%.6f; wrapper h=%.1f clips=%d screen h=%.1f",
            dy, (double)frame.origin.y, (double)wrapper.bounds.size.height,
            wrapper.clipsToBounds, (double)bounds.size.height);
}

/* Read-only 120 Hz probe: what QuartzCore/UIKit report in SpringBoard and how
 * often a real CADisplayLink fires. No behavior change. */
static void note_display_value(id object, const char *name)
{
    SEL sel = sel_registerName(name);
    Method m = object ? class_getInstanceMethod(object_getClass(object), sel) : NULL;
    const char *enc = m ? method_getTypeEncoding(m) : NULL;
    if (!enc) { ui_note("X9 UI FPS: %s missing", name); return; }
    if (enc[0] == 'd')
        ui_note("X9 UI FPS: CADisplay %s=%.9f (%s)", name, ((double (*)(id, SEL))objc_msgSend)(object, sel), enc);
    else if (strchr("qQiIlL", enc[0]))
        ui_note("X9 UI FPS: CADisplay %s=%lld (%s)", name, (long long)((long (*)(id, SEL))objc_msgSend)(object, sel), enc);
    else
        ui_note("X9 UI FPS: CADisplay %s enc=%s", name, enc);
}

@interface X9FPSProbe : NSObject
@property (nonatomic) unsigned ticks;
@property (nonatomic) CFTimeInterval first, last;
- (void)tick:(CADisplayLink *)link;
@end
@implementation X9FPSProbe
- (void)tick:(CADisplayLink *)link
{
    if (!self.ticks) self.first = link.timestamp;
    self.last = link.timestamp;
    self.ticks++;
}
@end

static void measure_link(BOOL request_120, void (^done)(void))
{
    X9FPSProbe *probe = [X9FPSProbe new];
    CADisplayLink *link = [CADisplayLink displayLinkWithTarget:probe selector:@selector(tick:)];
    if (request_120) {
        if (@available(iOS 15.0, *))
            link.preferredFrameRateRange = CAFrameRateRangeMake(120, 120, 120);
    }
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [link invalidate];
        double span = probe.last - probe.first;
        ui_note("X9 UI FPS: link %s ticks=%u span=%.4f s rate=%.1f/s duration=%.6f",
            request_120 ? "120-request" : "default", probe.ticks, span,
            span > 0 && probe.ticks > 1 ? (probe.ticks - 1) / span : 0.0, link.duration);
        if (done) done();
    });
}

static void probe_frame_rate(void)
{
    id display = ((id (*)(id, SEL))objc_msgSend)(objc_getClass("CADisplay"), sel_registerName("mainDisplay"));
    const char *names[] = { "refreshRate", "heartbeatRate", "hardwareRefreshRate",
        "minimumFrameDuration", "preferredFrameDuration" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) note_display_value(display, names[i]);
    ui_note("X9 UI FPS: UIScreen maximumFramesPerSecond=%ld", (long)UIScreen.mainScreen.maximumFramesPerSecond);
    measure_link(NO, ^{ measure_link(YES, NULL); });
}

/* ---- hakios island/statusbar adaptation (see header) ---- */

typedef CFTypeRef (*x9_mg_copy_fn)(CFStringRef);
typedef CFTypeRef (*x9_mg_copy_err_fn)(CFStringRef, void *, int *);
static x9_mg_copy_err_fn x9_mg_copy_with_error;

static BOOL x9_is_island_key(CFStringRef key)
{
    return key && CFGetTypeID(key) == CFStringGetTypeID() &&
        CFStringCompare(key, CFSTR("DeviceSupportsDynamicIsland"), 0) == kCFCompareEqualTo;
}

static BOOL x9_our_mg_bool(CFStringRef key)
{
    if (x9_is_island_key(key)) return YES;
    CFTypeRef answer = x9_mg_copy_with_error(key, NULL, NULL);
    BOOL yes = answer == kCFBooleanTrue;
    if (answer) CFRelease(answer);
    return yes;
}

static CFTypeRef x9_our_mg_copy(CFStringRef key)
{
    if (x9_is_island_key(key)) return kCFBooleanTrue;
    return x9_mg_copy_with_error(key, NULL, NULL);
}

/* Make the named MobileGestalt entry branch to ours (hakios island: DSC
 * callers bind libMobileGestalt directly, __interpose never reaches them).
 * Only called when the island answer is currently not yes. */
static BOOL x9_mg_branch(const char *name, const void *to)
{
    void *at = dlsym(RTLD_DEFAULT, name);
    if (!at) { ui_note("X9 ISLAND: no %s; MobileGestalt left alone", name); return NO; }
    uint64_t where = (uint64_t)(uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
    uint64_t target = (uint64_t)(uintptr_t)ptrauth_strip(to, ptrauth_key_function_pointer);
    uint32_t words[4] = { 0x58000050, 0xd61f0200, (uint32_t)target, (uint32_t)(target >> 32) };
    vm_address_t page = (vm_address_t)(where & ~(uint64_t)(vm_page_size - 1));
    vm_size_t len = (vm_size_t)(((where + sizeof(words) + vm_page_size - 1) &
        ~(uint64_t)(vm_page_size - 1)) - page);
    if (vm_protect(mach_task_self(), page, len, 0,
            VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
        ui_note("X9 ISLAND: %s not writable; left alone", name);
        return NO;
    }
    memcpy((void *)(uintptr_t)where, words, sizeof(words));
    vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
    sys_icache_invalidate((void *)(uintptr_t)where, sizeof(words));
    return YES;
}

static void x9_island_mg(void)
{
    x9_mg_copy_fn copy = (x9_mg_copy_fn)dlsym(RTLD_DEFAULT, "MGCopyAnswer");
    x9_mg_copy_with_error = (x9_mg_copy_err_fn)dlsym(RTLD_DEFAULT, "MGCopyAnswerWithError");
    if (!copy || !x9_mg_copy_with_error) {
        ui_note("X9 ISLAND: MGCopyAnswer%s missing; MobileGestalt left alone",
            copy ? "WithError" : "");
        return;
    }
    CFTypeRef answer = copy(CFSTR("DeviceSupportsDynamicIsland"));
    BOOL yes = answer == kCFBooleanTrue;
    ui_note("X9 ISLAND: MG DeviceSupportsDynamicIsland=%s",
        yes ? "yes (native, unforced)" : (answer ? "no/other" : "nil"));
    if (answer && answer != kCFBooleanTrue && answer != kCFBooleanFalse) CFRelease(answer);
    if (yes) return;
    if (x9_mg_branch("MGCopyAnswer", (const void *)x9_our_mg_copy) &&
        x9_mg_branch("MGGetBoolAnswer", (const void *)x9_our_mg_bool))
        ui_note("X9 ISLAND: MobileGestalt now answers DeviceSupportsDynamicIsland=yes");
}

/* Island black is a CAGainMapLayer the display pipe darkens; our render
 * path leaves gain maps out, so SpringBoard's own substitute view (kept
 * hidden, layer masked off-display) must draw it instead (hakios island
 * draw_black). Contract-checked; absent class logs and does nothing. */
static IMP x9_super_set_hidden;
static Class x9_substitute_layer;
static IMP x9_super_disable_mask;

static void x9_substitute_set_hidden(id self, SEL sel, BOOL hidden)
{
    (void)hidden;
    ((void (*)(id, SEL, BOOL))x9_super_set_hidden)(self, sel, NO);
}

static Class x9_substitute_layer_class(id self, SEL sel)
{
    (void)self; (void)sel;
    return x9_substitute_layer;
}

static void x9_substitute_disable_mask(id self, SEL sel, unsigned long long mask)
{
    (void)mask;
    ((void (*)(id, SEL, unsigned long long))x9_super_disable_mask)(self, sel, 0);
}

static BOOL x9_typed(Method m, const char *want)
{
    const char *t = m ? method_getTypeEncoding(m) : NULL;
    char types[64]; size_t n = 0;
    for (; t && *t && n + 1 < sizeof(types); t++)
        if (*t < '0' || *t > '9') types[n++] = *t;
    types[n] = '\0';
    return strcmp(types, want) == 0;
}

static void x9_island_draw_black(void)
{
    Class view = objc_getClass("SBGainMapSubstituteView");
    Class layer = objc_getClass("CALayer");
    SEL hidden = sel_registerName("setHidden:");
    SEL mask = sel_registerName("setDisableUpdateMask:");
    Method super_hidden = view ? class_getInstanceMethod(class_getSuperclass(view), hidden) : NULL;
    Method super_mask = layer ? class_getInstanceMethod(layer, mask) : NULL;
    BOOL mask_typed = x9_typed(super_mask, "v@:I") || x9_typed(super_mask, "v@:i") ||
        x9_typed(super_mask, "v@:Q") || x9_typed(super_mask, "v@:q");
    if (!view || !layer || !x9_typed(super_hidden, "v@:B") || !mask_typed ||
        class_getInstanceMethod(view, hidden) != super_hidden) {
        ui_note("X9 ISLAND: SBGainMapSubstituteView %s; island left to gain maps",
            view ? "contract mismatch" : "absent on this build");
        return;
    }
    x9_substitute_layer = objc_allocateClassPair(layer, "X9IslandSubstituteLayer", 0);
    if (!x9_substitute_layer) return;
    x9_super_disable_mask = method_getImplementation(super_mask);
    class_addMethod(x9_substitute_layer, mask, (IMP)x9_substitute_disable_mask,
        method_getTypeEncoding(super_mask));
    objc_registerClassPair(x9_substitute_layer);
    x9_super_set_hidden = method_getImplementation(super_hidden);
    class_addMethod(view, hidden, (IMP)x9_substitute_set_hidden,
        method_getTypeEncoding(super_hidden));
    class_addMethod(object_getClass((id)view), sel_registerName("layerClass"),
        (IMP)x9_substitute_layer_class, "#16@0:8");
    ui_note("X9 ISLAND: drawn black by substitute views, not gain maps");
}

/* SBApplication uses this getter both for the launching size and when it
 * prepares the display context returned to an application. Fix that decision
 * before the scene, hit regions and snapshots diverge. No resizing of layers.
 * The getter may run on a worker queue: never ask UIScreen there. */
#if X9_NATIVE_D93
static NSInteger (*originalClassicMode)(id, SEL);
static CGSize d93LaunchSize;
static NSInteger nativeSceneMode(id app, SEL sel)
{
    NSInteger mode = originalClassicMode(app, sel);
    NSInteger selected = x9_scene_mode(mode, X9_NATIVE_D93, d93LaunchSize.width, d93LaunchSize.height);
    if (selected == mode) return mode;
    static unsigned notes;
    if (__atomic_fetch_add(&notes, 1, __ATOMIC_RELAXED) < 4)
        ui_note("X9 SCENE: D93 mode=11 402x874 -> display bounds (mode=0)");
    return selected;
}

static void installNativeScenes(void)
{
    static const unsigned char uuid[16] = {
        0xa6,0x5b,0x93,0x09,0x2a,0x11,0x3a,0x22,
        0x85,0xb3,0xc5,0x7f,0x56,0x63,0x78,0xb0
    };
    if (!compatible_image("/SpringBoard.framework/SpringBoard", uuid)) {
        ui_note("X9 SCENE: SpringBoard framework mismatch");
        return;
    }
    Class cls = objc_getClass("SBApplication");
    SEL mode = sel_registerName("_classicMode");
    SEL size = sel_registerName("_defaultLaunchingSizeForClassicMode:");
    Method getter = class_getInstanceMethod(cls, mode);
    Method dimensions = class_getClassMethod(cls, size);
    if (!getter || !dimensions || getter == class_getInstanceMethod(class_getSuperclass(cls), mode) ||
        strcmp(method_getTypeEncoding(getter), "q16@0:8") ||
        strcmp(method_getTypeEncoding(dimensions), "{CGSize=dd}24@0:8q16")) {
        ui_note("X9 SCENE: SBApplication classic mode contract mismatch");
        return;
    }
    /* 24A446's class method is a constant CGSize table. Call its typed
     * implementation without starting SpringBoard or querying a display. */
    CGSize d93 = ((CGSize (*)(id, SEL, NSInteger))method_getImplementation(dimensions))(cls, size, 11);
    if (x9_scene_mode(11, X9_NATIVE_D93, d93.width, d93.height) != 0) {
        ui_note("X9 SCENE: unexpected mode 11 size %.1fx%.1f", d93.width, d93.height);
        return;
    }
    d93LaunchSize = d93;
    originalClassicMode = (NSInteger (*)(id, SEL))method_getImplementation(getter);
    method_setImplementation(getter, (IMP)nativeSceneMode);
    ui_note("X9 SCENE: D93 native sizing installed");
}
#endif

/* These are two separate ObjC protocols. Select the provider in the
 * phone factory before the system caches a class or constructs an instance.
 * The _setVisualProviderClass: setter alone only stores the class ivar. */
typedef Class (*PhoneFactory)(id, SEL, UIScreen *, id);
typedef struct {
    PhoneFactory original;
    Class phone, split;
    unsigned notes;
} X9PhoneProvider;
static X9PhoneProvider statusUI, uiKit;

static Class phoneProvider(X9PhoneProvider *family, id cls, SEL sel, UIScreen *screen, id info)
{
    Class selected = family->original(cls, sel, screen, info);
    if (cls != family->phone || !screen || screen != UIScreen.mainScreen) return selected;
    CGSize size = screen.bounds.size;
    if (!x9_phone_statusbar(size.width, size.height)) return selected;
    if (__atomic_fetch_add(&family->notes, 1, __ATOMIC_RELAXED) < 3)
        ui_note("X9 STATUSBAR: %s screen=%.0fx%.0f original=%s selected=%s",
                class_getName(cls), size.width, size.height, selected ? class_getName(selected) : "nil",
                class_getName(family->split));
    return family->split;
}
static Class statusPhone(id cls, SEL sel, UIScreen *screen, id info)
{
    return phoneProvider(&statusUI, cls, sel, screen, info);
}
static Class kitPhone(id cls, SEL sel, UIScreen *screen, id info)
{
    return phoneProvider(&uiKit, cls, sel, screen, info);
}
static bool installPhoneFactory(X9PhoneProvider *family, const char *phoneName,
                                const char *splitName, PhoneFactory replacement)
{
    if (family->original) return true;
    Class phone = objc_getClass(phoneName), split = objc_getClass(splitName);
    if (!phone || !split) return false;
    SEL selector = sel_registerName("visualProviderSubclassForScreen:visualProviderInfo:");
    Method method = class_getClassMethod(phone, selector);
    Class ancestor = split;
    while (ancestor && ancestor != phone) ancestor = class_getSuperclass(ancestor);
    if (!ancestor || !method || method == class_getClassMethod(class_getSuperclass(phone), selector) ||
        strcmp(method_getTypeEncoding(method), "#32@0:8@16@24")) {
        ui_note("X9 STATUSBAR: %s factory contract mismatch", phoneName);
        return false;
    }
    family->phone = phone;
    family->split = split;
    family->original = (PhoneFactory)method_getImplementation(method);
    method_setImplementation(method, (IMP)replacement);
    ui_note("X9 STATUSBAR: %s factory installed", phoneName);
    return true;
}

static bool statusui_installed;
static bool statusui_watcher;
static void installStatusUI(void);
static void statusui_image_added(const struct mach_header *mh, intptr_t slide)
{
    (void)slide;
    // An image-added notification can precede Objective-C class registration.
    // Retry on the main queue after dyld releases the loader lock.
    static int pending;
    if (!mh || __atomic_exchange_n(&pending, 1, __ATOMIC_ACQ_REL)) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        __atomic_store_n(&pending, 0, __ATOMIC_RELEASE);
        installStatusUI();
    });
}
static void installStatusUI(void)
{
    if (statusui_installed) return;
    if (!uiKit.original && compatible_image("/UIKitCore.framework/UIKitCore", d93UIKit))
        installPhoneFactory(&uiKit, "_UIStatusBarVisualProvider_Phone",
                            "_UIStatusBarVisualProvider_DynamicSplitMedium", kitPhone);
    static const unsigned char uuid[16]={0xe0,0xf4,0x0c,0xa4,0xaf,0x47,0x3c,0x85,
        0x9a,0x0f,0xc2,0x6f,0x2a,0x6f,0x54,0xe4};
    if (!compatible_image("/SystemStatusUI.framework/SystemStatusUI",uuid)) {
        if (!statusui_watcher) {
            statusui_watcher = true;
            _dyld_register_func_for_add_image(statusui_image_added);
        }
        return;
    }
    statusui_installed = installPhoneFactory(&statusUI, "STUIStatusBarVisualProvider_Phone",
                                             "STUIStatusBarVisualProvider_DynamicSplitMedium", statusPhone);
    if (!statusui_installed) {
        static bool retried;
        if (!retried) {
            retried = true;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC),
                           dispatch_get_main_queue(), ^{ installStatusUI(); });
        }
    }
}

static void install_springboard(void)
{
#if X9_NATIVE_D93
    installNativeScenes();
#endif
    x9_island_mg();
    x9_island_draw_black();
    installStatusUI();
    /* Aperture metrics require a running SpringBoard. Do not create them during dyld startup. */
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        int plist=access("/Applications/X9Installer.app/Info.plist",R_OK)?errno:0;
        int exe=access("/Applications/X9Installer.app/X9Installer",X_OK)?errno:0;
        ui_note("X9 INSTALLER: SpringBoard plist=%d executable=%d",plist,exe);
        Class workspace=objc_getClass("LSApplicationWorkspace");
        SEL shared=sel_registerName("defaultWorkspace");
        SEL installed=sel_registerName("applicationIsInstalled:");
        id ws=class_getClassMethod(workspace,shared) ?
            ((id(*)(id,SEL))objc_msgSend)(workspace,shared) : nil;
        if ([ws respondsToSelector:installed])
            ui_note("X9 INSTALLER: LaunchServices installed=%d",
                ((BOOL(*)(id,SEL,id))objc_msgSend)(ws,installed,@"org.x9.installer"));
        probe_frame_rate();
    });
    if (!compatible_uikit()) {
        ui_note("X9 UI: UIKitCore UUID mismatch; no hook");
        return;
    }
    Class cls = objc_getClass("UIStatusBar_Modern");
    SEL layout = sel_registerName("layoutSubviews");
    statusbar_selector = sel_registerName("statusBar");
    Method method = class_getInstanceMethod(cls, layout);
    Method getter = class_getInstanceMethod(cls, statusbar_selector);
    if (!method || !getter || method == class_getInstanceMethod(class_getSuperclass(cls), layout) ||
        strcmp(method_getTypeEncoding(method), "v16@0:8") ||
        strcmp(method_getTypeEncoding(getter), "@16@0:8")) {
        ui_note("X9 UI: original Modern layout/getter contract mismatch; no hook");
        return;
    }
    original_layout = (void (*)(id, SEL))method_getImplementation(method);
    method_setImplementation(method, (IMP)shifted_layout);
    ui_note("X9 UI: Modern root layout hook installed; 20 native px, portrait main display only");
}

static const char *main_executable_path(void)
{
    /* Under DYLD_INSERT_LIBRARIES on iOS 16 dyld4, image 0 is not guaranteed
     * to be the main executable; locate the MH_EXECUTE image explicitly. */
    uint32_t count = _dyld_image_count();
    for (uint32_t i = 0; i < count; ++i) {
        const struct mach_header_64 *h = (const void *)_dyld_get_image_header(i);
        if (h && h->magic == MH_MAGIC_64 && h->filetype == MH_EXECUTE)
            return _dyld_get_image_name(i);
    }
    return NULL;
}

__attribute__((constructor)) static void install_ui_bridge(void)
{
    const char *exe = main_executable_path();
    if (!exe) {
        ui_log = os_log_create("com.x9.display", "bridge");
        ui_note("X9 UI: no MH_EXECUTE image found; skipping hooks");
        return;
    }
    if (!strcmp(exe, "/System/Library/CoreServices/SpringBoard.app/SpringBoard")) {
        ui_log = os_log_create("com.x9.display", "statusbar");
        ui_note("X9 UI: SpringBoard bridge constructor entered");
        install_springboard();
    } else if (!strcmp(exe, "/Applications/MobilePhone.app/MobilePhone")) {
        ui_log = os_log_create("com.x9.display", "phone");
        ui_note("X9 UI: MobilePhone bridge constructor entered");
        install_mobile_phone();
        installStatusUI();
    } else {
        ui_log = os_log_create("com.x9.display", "statusbar");
        installStatusUI();
    }
}

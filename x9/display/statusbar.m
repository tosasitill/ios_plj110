/* 20H392 UIKitCore and MobilePhone own-code method replacements; no text
 * patch/W+X/SpringBoard aperture hook. Native SystemAperture is selected
 * separately by MG artwork.
 */
#import <UIKit/UIKit.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <os/log.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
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

static BOOL compatible_uikit(void)
{
    static const unsigned char expected[16] = {
        0x12,0x42,0x97,0x8a,0x2c,0x2c,0x37,0x81,
        0x8d,0x6c,0x97,0x77,0xed,0xce,0x28,0x04
    };
    return compatible_image("/UIKitCore.framework/UIKitCore", expected);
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
    frame.origin.y += dy;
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

static void install_springboard(void)
{
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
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
    if (!method || !getter || strcmp(method_getTypeEncoding(method), "v16@0:8") ||
        strcmp(method_getTypeEncoding(getter), "@16@0:8")) {
        ui_note("X9 UI: original Modern layout/getter contract mismatch; no hook");
        return;
    }
    original_layout = (void (*)(id, SEL))method_getImplementation(method);
    method_setImplementation(method, (IMP)shifted_layout);
    ui_note("X9 UI: 20H392 Modern root layout hook installed; 20 native px, portrait main display only");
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
    } else {
        ui_log = os_log_create("com.x9.display", "bridge");
        ui_note("X9 UI: bridge constructor skipped for exe=%.120s", exe);
    }
}

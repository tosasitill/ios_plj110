// SPDX-License-Identifier: MIT
// macOS only. No real camera or device descriptors. Only this translation
// unit uses the in-memory transport; the provider and media APIs are real.
#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "test_frame_header.h"
#include "test_raw10_color.h"
#include "../kernel/src/bsd/dev/x9_torch.h"
#if !TARGET_OS_OSX || defined(NDEBUG)
#error This test requires a macOS host and enabled assertions.
#endif

enum { Status = 51, Stream = 52, Torch = 53, Observer = 54 };
static struct {
    bool open, observing, badOn, badOff, changedChannel, changedLimit;
    int statusError;
    uint32_t request, closes, writes;
} lamp;
static struct {
    bool statusOpen, streamOpen;
    uint32_t sensor, retired, reads, stops, closes, tick;
    uint32_t starts, peeks, peekTimeouts, interruptPeek;
    unsigned statusOpens, statusCloses, capacityChecks, failCapacity;
    unsigned fullAttempts, streamChecks;
    int statusCloseError, streamCheckError;
    uint64_t generation;
    bool advanceOnTimeout, advanceOnPeek, faultOnTimeout, dualOnly;
    int readError, statusError;
    struct hakios_camera_frame head;
    const uint8_t *fixture;
    size_t fixtureBytes;
} source;

static int test_open(const char *path, int flags)
{
    if (!strcmp(path, X9_TORCH_DEVICE)) {
        if (flags == (O_RDONLY | O_CLOEXEC)) {
            assert(!lamp.observing && !lamp.open);
            lamp.observing = true;
            return Observer;
        }
        assert(!lamp.open && flags == (O_WRONLY | O_CLOEXEC));
        lamp.open = true;
        return Torch;
    }
    if (!strcmp(path, X9_CAMERA_STATUS_DEVICE)) {
        assert(!source.statusOpen && flags == (O_RDONLY | O_CLOEXEC));
        if (source.statusError) { errno = source.statusError; return -1; }
        ++source.statusOpens;
        source.statusOpen = true;
        return Status;
    }
    assert(!strcmp(path, X9_CAMERA_DEVICE) && !source.streamOpen && flags == (O_RDWR | O_CLOEXEC));
    source.streamOpen = true;
    return Stream;
}

static int test_close(int fd)
{
    if (fd == Observer) {
        assert(lamp.observing);
        lamp.observing = false;
    } else if (fd == Torch) {
        assert(lamp.open && lamp.request == 0);
        lamp.open = false;
        lamp.closes++;
    } else if (fd == Status) {
        assert(source.statusOpen);
        source.statusOpen = false;
        ++source.statusCloses;
        if (source.statusCloseError) { errno = source.statusCloseError; return -1; }
    } else {
        assert(fd == Stream && source.streamOpen);
        source.streamOpen = false;
        source.closes++;
    }
    return 0;
}

static int test_ioctl(int fd, unsigned long request, void *data)
{
    if (fd == Torch || fd == Observer) {
        assert((fd == Torch ? lamp.open : lamp.observing) && request == X9_TORCH_GET_STATUS);
        if (lamp.statusError) { errno = lamp.statusError; return -1; }
        struct x9_torch_status st = {.version=1,.mode=3,.channel=1,.flags=X9_TORCH_READY,
                                     .max_current_ua=100000,.max_seconds=15,.device_info=0x75};
        if (lamp.request) {
            assert(lamp.request == 537 || lamp.request == 1);
            st.enable = lamp.badOn ? 0x14 : 0x12;
            st.current_ua = lamp.request == 537 ? 50000 : 25000;
            st.level = st.current_ua / 100;
        } else if (lamp.badOff) st.flags |= X9_TORCH_OFF_FAILED;
        if (lamp.changedChannel) st.channel = 2;
        if (lamp.changedLimit) st.max_seconds = 10;
        *(struct x9_torch_status *)data = st;
        return 0;
    }
    assert(fd == Status ? source.statusOpen : fd == Stream && source.streamOpen);
    uint32_t mask = source.dualOnly ? X9_CAMERA_DUAL_MASK : X9_CAMERA_ALL_MASK;
    uint32_t live = X9_CAMERA_READY | X9_CAMERA_PROBED;
    uint32_t state = live | (source.sensor ? X9_CAMERA_STREAMING : 0);
    if (source.faultOnTimeout && source.peeks) state |= X9_CAMERA_FAULT;
    switch (request) {
    case X9_CAMERA_GET_STATUS:
        if (fd == Stream) {
            ++source.streamChecks;
            if (source.streamCheckError) { errno = source.streamCheckError; return -1; }
        }
        *(struct x9_camera_status *)data = (struct x9_camera_status){
            .version=1, .mode=2, .flags=state, .sensor=source.sensor,
            .supported_mask=mask, .generation=source.generation, .chip_id={0x9186,0x0615}};
        break;
    case X9_CAMERA_GET_LENSES:
        assert(fd == Status);
        *(struct x9_camera_lenses *)data = (struct x9_camera_lenses){
            1,4,mask,0,{{1,0x9186,live,0},{2,0x0615,live,0},
                        {3,source.dualOnly?0:0x38e5,source.dualOnly?0:live,0},
                        {4,source.dualOnly?0:0x8202,source.dualOnly?0:live,0}}};
        break;
    case X9_CAMERA_GET_SWITCH_CAPACITY:
        assert(fd == Status && source.retired <= 7);
        if (++source.capacityChecks == source.failCapacity) { errno = EIO; return -1; }
        *(struct x9_camera_switch_capacity *)data = (struct x9_camera_switch_capacity){
            1,X9_CAMERA_SWITCH_SERIAL,8,source.retired,7-source.retired,{0}};
        break;
    case X9_CAMERA_STOP: {
        struct x9_camera_stop *r = data;
        assert(fd == Stream && source.sensor && r->sensor == source.sensor);
        assert(r->version == 1 && r->generation_before == source.generation);
        r->generation_after = ++source.generation;
        r->state_before = state;
        r->state_after = state & ~X9_CAMERA_STREAMING;
        r->owned_before = X9_CAM_STOP_POWER | X9_CAM_STOP_CAPTURE | X9_CAM_STOP_STREAM;
        r->flags = X9_CAM_STOP_RETIRED;
        source.stops++;
        source.sensor = 0;
        break;
    }
    default: abort();
    }
    return 0;
}

static ssize_t test_write(int fd, const void *bytes, size_t n)
{
    if (fd == Torch) {
        assert(lamp.open && n == sizeof(lamp.request));
        memcpy(&lamp.request,bytes,n);
        lamp.writes++;
        return n;
    }
    const struct hakios_camera_command *cmd = bytes;
    assert(fd == Stream && source.streamOpen && n == sizeof(*cmd));
    assert(cmd->command == HAKIOS_CAMERA_SENSOR && cmd->b == ~0u && x9_camera_sensor_valid(cmd->a));
    if (source.sensor) source.retired++;
    source.starts++;
    source.generation++;
    source.sensor = cmd->a;
    source.head = test_frame_header(&modes[source.sensor-1]);
    source.head.sof_time_lo += source.tick;
    source.head.time += source.tick;
    return n;
}

static ssize_t test_read(int fd, void *bytes, size_t n)
{
    assert(fd == Stream && source.streamOpen && source.sensor);
    struct hakios_camera_frame *f = &source.head;
    if (n == sizeof(*f)) {
        source.peeks++;
        bool interrupted = source.peeks == source.interruptPeek;
        if (interrupted || source.peekTimeouts) {
            if (!interrupted) source.peekTimeouts--;
            if (source.advanceOnTimeout) source.generation++;
            errno = interrupted ? EINTR : EAGAIN;
            return -1;
        }
    } else {
        ++source.fullAttempts;
        if (source.advanceOnTimeout && (source.readError == EAGAIN || source.readError == EINTR))
            ++source.generation;
    }
    if (source.readError) { errno = source.readError; return -1; }
    memcpy(bytes, f, sizeof(*f));
    if (n == sizeof(*f)) {
        if (source.advanceOnPeek) source.generation++;
        return n; // Non-consuming peek.
    }
    size_t half = (size_t)f->height * f->stride / 2;
    assert(n == sizeof(*f) + 2*half);
    uint8_t *raw = (uint8_t *)bytes + sizeof(*f);
    if (source.fixture) {
        assert(source.fixtureBytes == 2 * half);
        memcpy(raw, source.fixture, 2 * half);
    } else {
        memset(raw, 24, half);
        memset(raw + half, 180, half);
    }
    source.reads++;
    source.tick += 100000;
    f->sof_time_lo += 100000;
    f->time += 100000;
    f->sequence++;
    return n;
}

// No real device discovery or permission lookup, even on a Mac with a camera.
static AVAuthorizationStatus accessStatus;
@interface MemoryDevice : NSObject
@property(nonatomic) BOOL isConnected, hasTorch, isTorchAvailable, isTorchActive;
@property(nonatomic) float torchLevel;
@end
@implementation MemoryDevice
+ (AVAuthorizationStatus)authorizationStatusForMediaType:(AVMediaType)type
{
    assert([type isEqual:AVMediaTypeVideo]);
    return accessStatus;
}
@end

#include "render27.h"
static unsigned renderCount;
static bool count_render(const struct isp *isp, const struct hakios_camera_frame *frame,
                         const uint8_t *raw, uint8_t *y, size_t ys, uint8_t *uv, size_t uvs,
                         uint32_t w, uint32_t h)
{
    ++renderCount;
    return x9_render27_size(isp,frame,raw,y,ys,uv,uvs,w,h);
}

// Keep the production build free of alternate sources, flags and exports.
#define AVCaptureDevice MemoryDevice
#define open test_open
#define close test_close
#define ioctl test_ioctl
#define read test_read
#define write test_write
#define x9_render27_size count_render
#include "capture27.m"
#undef x9_render27_size
#undef AVCaptureDevice
#undef open
#undef close
#undef ioctl
#undef read
#undef write

struct observer {
    unsigned updates, withdrawals;
    X9Capture27Capabilities last;
};
static void observe(void *context, const X9Capture27Capabilities *caps)
{
    struct observer *o = context;
    if (caps) { o->last = *caps; o->updates++; }
    else o->withdrawals++;
}

static void check_stop(X9Capture27 **session, struct observer *o)
{
    assert(!X9Capture27Stop(session) && !*session);
    assert(!X9Capture27Stop(session));
    assert(!source.statusOpen && !source.streamOpen && source.stops == 1 && source.closes == 1);
    assert(o->withdrawals == 1);
}

static void check_torch(void)
{
    X9Torch27DeviceState state = {.active=1};
    MemoryDevice *camera = [MemoryDevice new];
    assert(X9Torch27GetDeviceStatus(nil,&state) == ENODEV && !state.active);
    accessStatus = AVAuthorizationStatusNotDetermined;
    assert(X9Torch27GetDeviceStatus(camera,&state) == EACCES);
    accessStatus = AVAuthorizationStatusAuthorized;
    assert(X9Torch27GetDeviceStatus(camera,&state) == ENODEV);
    camera.isConnected = YES;
    assert(!X9Torch27GetDeviceStatus(camera,&state) && !state.hasTorch);
    camera.hasTorch = YES;
    assert(!X9Torch27GetDeviceStatus(camera,&state) && state.hasTorch && !state.available);
    camera.isTorchAvailable = camera.isTorchActive = YES;
    camera.torchLevel = 0.75f;
    assert(!X9Torch27GetDeviceStatus(camera,&state) && state.active && state.level == 0.75f);
    camera.torchLevel = NAN;
    assert(X9Torch27GetDeviceStatus(camera,&state) == EPROTO && !state.available && !state.active);
    assert(!lamp.open && !lamp.observing && !lamp.writes);
    X9Torch27 *t = NULL;
    struct x9_torch_status st;
    assert(X9Torch27GetStatus(NULL,NULL) == EINVAL);
    assert(!X9Torch27GetStatus(NULL,&st) && st.mode == 3 && st.level == 0);
    assert(!lamp.open && !lamp.observing && !lamp.writes);
    lamp.statusError = EACCES;
    assert(X9Torch27GetStatus(NULL,&st) == EACCES && !st.version && !st.flags);
    assert(!lamp.open && !lamp.observing && !lamp.writes);
    lamp.statusError = 0;
    assert(X9Torch27Set(&t,NAN) == EINVAL && X9Torch27Set(&t,1.1f) == EINVAL);
    assert(!X9Torch27Set(&t,0) && !t && !lamp.writes);
    assert(!X9Torch27Set(&t,0.537f) && lamp.request == 537);
    assert(!X9Torch27GetStatus(t,&st) && lamp.open && st.level == 500 && lamp.writes == 1);
    lamp.statusError = EIO;
    assert(X9Torch27GetStatus(t,&st) == EIO && !st.level && lamp.open && lamp.writes == 1);
    lamp.statusError = 0;
    assert(!X9Torch27Set(&t,0.001f) && lamp.request == 1);
    assert(!X9Torch27Stop(&t) && !t && lamp.closes == 1 && lamp.writes == 3);
    lamp.badOn = true;
    assert(X9Torch27Set(&t,0.537f) == EIO && !t && lamp.closes == 2 && lamp.writes == 5);
    lamp.badOn = false;
    assert(!X9Torch27Set(&t,0.537f));
    lamp.badOff = true;
    assert(X9Torch27Stop(&t) == EIO && !t && !lamp.open && lamp.closes == 3);
    assert(!X9Torch27Stop(&t) && lamp.writes == 7);
    // Mode and state remain plausible, but this is not our writer's channel.
    lamp.badOff = false;
    assert(!X9Torch27Set(&t,0.537f));
    lamp.changedChannel = true;
    assert(X9Torch27Stop(&t) == ESTALE && !t && !lamp.open);
    assert(lamp.closes == 4 && lamp.writes == 9);
    // Reject a new bound before writing an update; always attempt off once
    // via the original exclusive writer and close it even on a stale reply.
    lamp.changedChannel = false;
    assert(!X9Torch27Set(&t,0.537f));
    lamp.changedLimit = true;
    assert(X9Torch27GetStatus(t,&st) == ESTALE && !st.version && !st.level && lamp.open);
    assert(X9Torch27Set(&t,0.001f) == ESTALE && !t && !lamp.open);
    assert(lamp.closes == 5 && lamp.writes == 11);
    assert(!X9Torch27Stop(&t) && lamp.writes == 11);
    assert(!X9Torch27Set(&t,0.001f) && !X9Torch27Stop(&t));
    assert(lamp.closes == 6 && lamp.writes == 13);
}

static void check_failure(int error)
{
    memset(&source, 0, sizeof(source));
    X9Capture27 *s = NULL;
    struct observer o = {0};
    assert(!X9Capture27Start(X9_CAMERA_BACK, &s));
    assert(!X9Capture27Publish(s, observe, &o) && o.updates == 1);
    CMSampleBufferRef sample = NULL;
    source.readError = error;
    assert(X9Capture27CopySample(s, &sample) == error && !sample);
    assert(o.withdrawals == 1);
    source.readError = 0;
    assert(X9Capture27CapabilitiesForSession(s, &o.last) == EIO);
    assert(X9Capture27CopySample(s, &sample) == EIO && !sample && !source.reads);
    check_stop(&s, &o);
}

static void check_image(CVPixelBufferRef image, size_t width, size_t height)
{
    assert(image && CVPixelBufferGetWidth(image) == width && CVPixelBufferGetHeight(image) == height);
    assert(CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
    assert(CVPixelBufferGetPlaneCount(image) == 2);
    assert(!CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
    const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(image, 0);
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
    assert(y && stride >= width);
    int top = y[(height/4)*stride + width/2], bottom = y[(height*3/4)*stride + width/2];
    assert(abs(top - bottom) > 32);
    assert(!CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
}

static void check_color(CMSampleBufferRef sample)
{
    CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample);
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
    assert(image && format && CMVideoFormatDescriptionMatchesImageBuffer(format, image));
    const CFStringRef keys[] = { kCVImageBufferYCbCrMatrixKey, kCVImageBufferColorPrimariesKey,
                                 kCVImageBufferTransferFunctionKey };
    const CFStringRef expected[] = { kCVImageBufferYCbCrMatrix_ITU_R_601_4,
        kCVImageBufferColorPrimaries_ITU_R_709_2, kCVImageBufferTransferFunction_sRGB };
    for (unsigned i=0; i<3; ++i) {
        CVAttachmentMode mode;
        CFTypeRef value = CVBufferCopyAttachment(image, keys[i], &mode);
        assert(value && mode == kCVAttachmentMode_ShouldPropagate && CFEqual(value, expected[i]));
        CFTypeRef tag = CMFormatDescriptionGetExtension(format, keys[i]);
        assert(tag && CFEqual(tag, value));
        CFRelease(value);
    }
}

static CMSampleBufferRef copy_checked(X9Capture27 *s, size_t width, size_t height)
{
    CMSampleBufferRef sample = NULL;
    CMTime expected = CMClockMakeHostTimeFromSystemUnits(hakios_camera_sof_time(&source.head));
    assert(!X9Capture27CopySample(s, &sample) && sample && CMSampleBufferDataIsReady(sample));
    assert(CMSampleBufferGetNumSamples(sample) == 1);
    assert(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sample), expected) == 0);
    check_image(CMSampleBufferGetImageBuffer(sample), width, height);
    check_color(sample);
    return sample;
}

// Open the opt-in pool first, then use the old API to prove the setting
// does not leak. Each retained sample must survive its own session's Stop.
static void check_cpu_output(unsigned width, unsigned height)
{
    memset(&source,0,sizeof(source));
    X9Capture27 *s = NULL;
    const uint32_t cpu = X9Capture27CPUISPOutput;
    assert(X9Capture27StartFormatWithOptions(X9_CAMERA_BACK,width,height,0,cpu|2u,&s) == EINVAL);
    assert(!s && !source.statusOpens && !source.starts);
    source.statusError = EACCES;
    assert(X9Capture27StartFormatWithOptions(X9_CAMERA_BACK,width,height,0,cpu,&s) == EACCES);
    assert(!s && !source.starts && !source.streamOpen);

    struct hakios_camera_frame f = test_frame_header(&modes[0]);
    uint8_t *raw = test_raw10_color(&f);
    CMSampleBufferRef sample[2];
    CVPixelBufferRef image[2];
    for (unsigned i=0; i<2; ++i) {
        memset(&source,0,sizeof(source));
        source.fixture = raw;
        source.fixtureBytes = (size_t)f.stride * f.height;
        if (i == 0)
            assert(!X9Capture27StartFormatWithOptions(X9_CAMERA_BACK,width,height,0,cpu,&s));
        else
            assert(!X9Capture27StartFormat(X9_CAMERA_BACK,width,height,0,&s));
        CFDictionaryRef attrs = CVPixelBufferPoolGetPixelBufferAttributes(s->pool);
        assert(attrs && CFDictionaryContainsKey(attrs,kCVPixelBufferMetalCompatibilityKey) == (i != 0));
        assert(CFDictionaryContainsKey(attrs,kCVPixelBufferIOSurfacePropertiesKey) == (i != 0));
        sample[i] = copy_checked(s,width,height);
        image[i] = CMSampleBufferGetImageBuffer(sample[i]);
        assert((CVPixelBufferGetIOSurface(image[i]) != NULL) == (i != 0));
        if (!i && width == 1280) {
            CMSampleBufferRef a = copy_checked(s,width,height), b = copy_checked(s,width,height);
            CMSampleBufferRef extra = NULL;
            assert(X9Capture27CopySample(s,&extra) == EAGAIN && !extra && source.reads == 3);
            CFRelease(a); CFRelease(b);
        }
        assert(!X9Capture27Stop(&s) && !s && source.stops == 1 && !source.streamOpen);
        assert(!CVPixelBufferLockBaseAddress(image[i],kCVPixelBufferLock_ReadOnly));
    }
    for (size_t plane=0; plane<2; ++plane) {
        size_t rows = height >> plane;
        const uint8_t *base[2];
        size_t stride[2];
        for (unsigned i=0; i<2; ++i) {
            assert(CVPixelBufferGetWidthOfPlane(image[i],plane) == (width >> plane));
            assert(CVPixelBufferGetHeightOfPlane(image[i],plane) == rows);
            base[i] = CVPixelBufferGetBaseAddressOfPlane(image[i],plane);
            stride[i] = CVPixelBufferGetBytesPerRowOfPlane(image[i],plane);
            assert(base[i] && stride[i] >= width);
        }
        for (size_t r=0; r<rows; ++r)
            assert(!memcmp(base[0]+r*stride[0],base[1]+r*stride[1],width));
        if (plane) assert(base[0][0] != 128 && base[0][1] != 128);
        printf("%ux%u plane %zu CPU/default stride %zu/%zu: %zu visible bytes identical\n",
               width,height,plane,stride[0],stride[1],width*rows);
    }
    for (unsigned i=0; i<2; ++i) {
        assert(!CVPixelBufferUnlockBaseAddress(image[i],kCVPixelBufferLock_ReadOnly));
        CFRelease(sample[i]);
    }
    memset(&source,0,sizeof(source));
    free(raw);
}

static void check_observer_use(void)
{
    memset(&source,0,sizeof(source));
    X9Capture27 *s = NULL;
    assert(!X9Capture27Start(X9_CAMERA_BACK,&s));
    unsigned openCount = source.statusOpens;
    assert(!source.statusOpen && source.statusCloses == openCount && source.capacityChecks == 1);
    assert(!X9Capture27SetZoom(s,3.f));
    unsigned switchCount = source.statusOpens - openCount;
    assert(!source.statusOpen && source.statusCloses == source.statusOpens && source.capacityChecks == 3);
    assert(!X9Capture27SetZoom(s,3.1f));
    assert(source.statusOpens == openCount + switchCount && source.starts == 2);
    assert(!X9Capture27Stop(&s) && source.stops == 1 && source.closes == 1);
    assert(openCount == 1 && switchCount == 1);
    printf("read-only status opens: rear start=%u physical switch=%u, capacity checks=%u\n",
           openCount,switchCount,source.capacityChecks);
}

static void check_observer_failure(void)
{
    X9Capture27 *s = NULL;
    for (unsigned i=0; i<2; i++) {
        memset(&source,0,sizeof(source));
        if (i) source.statusCloseError = EINTR;
        else source.failCapacity = 1;
        assert(X9Capture27Start(X9_CAMERA_BACK,&s) == (i ? EINTR : EIO) && !s);
        assert(source.statusOpens == 1 && source.statusCloses == 1 && !source.statusOpen);
        assert(source.starts == 1 && source.stops == 1 && source.closes == 1 && !source.streamOpen);
    }
    for (unsigned i=0; i<3; ++i) {
        memset(&source,0,sizeof(source));
        struct observer o = {0};
        assert(!X9Capture27Start(X9_CAMERA_BACK,&s));
        assert(!X9Capture27Publish(s,observe,&o));
        // Before SENSOR, after SENSOR, or closing the borrowed status handle.
        if (i == 2) source.statusCloseError = EINTR;
        else source.failCapacity = 2+i;
        assert(X9Capture27SetZoom(s,3.f) == (i == 2 ? EINTR : EIO));
        assert(source.starts == (i ? 2u : 1u) && s->failed && o.withdrawals == 1);
        assert(source.statusOpens == 2 && source.statusCloses == 2 && !source.statusOpen);
        check_stop(&s,&o);
    }
}

static void check_single_rear(void)
{
    X9Capture27 *s = NULL;
    for (unsigned fail=0; fail<2; ++fail) {
        memset(&source,0,sizeof(source));
        struct observer o = {0};
        source.dualOnly = true;
        source.failCapacity = fail;
        assert(!X9Capture27Start(X9_CAMERA_BACK,&s));
        assert(source.statusOpens == 1 && source.statusCloses == 1 && !source.statusOpen);
        assert(!X9Capture27Publish(s,observe,&o));
        assert(!o.last.switchesLeft && o.last.sensorMask == (1u << X9_CAMERA_BACK));
        assert(o.last.minimumZoom == 1.f && o.last.maximumZoom == 16.f);
        CFRelease(copy_checked(s,1280,720));
        assert(X9Capture27SetZoom(s,0.6f) == ENOTSUP);
        assert(!X9Capture27SetZoom(s,3.f) && o.last.currentSensor == X9_CAMERA_BACK);
        assert(o.last.zoom == 3.f && !o.last.switchesLeft);
        CFRelease(copy_checked(s,1280,720));
        assert(source.reads == 2 && source.starts == 1 && !source.capacityChecks);
        check_stop(&s,&o);
    }
    // No alternate rear lens does not waive admission or stream validation.
    memset(&source,0,sizeof(source));
    source.dualOnly = true;
    source.statusError = EACCES;
    assert(X9Capture27Start(X9_CAMERA_BACK,&s) == EACCES && !s && !source.starts);
    source.statusError = 0;
    source.advanceOnPeek = true;
    assert(X9Capture27Start(X9_CAMERA_BACK,&s) == ESTALE && !s);
    assert(!source.capacityChecks && !source.reads && source.stops == 1 && source.closes == 1);
    puts("Mac mock single rear: preview + digital zoom without switch query, denied/stale rejected");
}

static void check_first_frame(void)
{
    memset(&source, 0, sizeof(source));
    X9Capture27 *s = NULL;
    struct observer o = {0};
    source.statusError = EACCES;
    assert(X9Capture27Start(X9_CAMERA_BACK, &s) == EACCES && !s);
    assert(!source.starts && !source.streamOpen && !source.peeks && !source.stops);
    source.statusError = 0;
    source.peekTimeouts = 1;
    assert(!X9Capture27Start(X9_CAMERA_BACK, &s) && s);
    assert(source.starts == 1 && source.peeks == 2 && !source.stops && !source.reads);
    assert(!X9Capture27Publish(s, observe, &o));
    CFRelease(copy_checked(s,1280,720));
    // A cached initial curve must never carry an earlier lens's mutable gains.
    s->isp.wb[0] = 1.75f;
    s->isp.digital = 1.25f;
    source.peekTimeouts = 1;
    assert(!X9Capture27SetZoom(s,3.f));
    assert(s->isp.wb[0] == 1.f && s->isp.digital == 1.f);
    assert(source.starts == 2 && source.peeks == 4 && !source.stops);
    assert(o.updates == 2 && o.last.currentSensor == X9_CAMERA_TELEPHOTO);
    CFRelease(copy_checked(s,1280,720));
    check_stop(&s,&o);

    // The default r92 configuration admits just the main and front IDs.
    memset(&source, 0, sizeof(source));
    o = (struct observer){0};
    source.dualOnly = true;
    source.peekTimeouts = 1;
    assert(!X9Capture27Start(X9_CAMERA_FRONT, &s) && s);
    assert(!X9Capture27Publish(s, observe, &o) && o.last.sensorMask == (1u << X9_CAMERA_FRONT));
    assert(source.starts == 1 && source.peeks == 2 && !source.reads);
    CFRelease(copy_checked(s,1280,720));
    check_stop(&s,&o);

    // Limit waiting; no repeated sensor command or automatic reopen.
    memset(&source, 0, sizeof(source));
    source.peekTimeouts = 3;
    assert(X9Capture27Start(X9_CAMERA_FRONT, &s) == EAGAIN && !s);
    assert(source.starts == 1 && source.peeks == 2 && source.stops == 1 && source.closes == 1);

    // A lost generation and hardware faults must never trigger another read.
    memset(&source, 0, sizeof(source));
    source.peekTimeouts = 1;
    source.advanceOnTimeout = true;
    assert(X9Capture27Start(X9_CAMERA_BACK, &s) == ESTALE && !s);
    assert(source.peeks == 1 && source.stops == 1 && source.closes == 1);

    memset(&source, 0, sizeof(source));
    source.peekTimeouts = 1;
    source.advanceOnPeek = true;
    assert(X9Capture27Start(X9_CAMERA_BACK, &s) == ESTALE && !s);
    assert(source.peeks == 2 && source.stops == 1 && source.closes == 1);

    memset(&source, 0, sizeof(source));
    source.peekTimeouts = 1;
    source.faultOnTimeout = true;
    assert(X9Capture27Start(X9_CAMERA_BACK, &s) == EIO && !s);
    assert(source.peeks == 1 && source.stops == 1 && source.closes == 1);

    memset(&source, 0, sizeof(source));
    source.readError = ENXIO;
    assert(X9Capture27Start(X9_CAMERA_BACK, &s) == ENXIO && !s);
    assert(source.peeks == 1 && source.stops == 1 && source.closes == 1);
}

static void check_interrupted_peek(void)
{
    memset(&source,0,sizeof(source));
    X9Capture27 *s = NULL;
    struct observer o = {0};
    source.interruptPeek = 1;
    assert(!X9Capture27Start(X9_CAMERA_BACK,&s));
    assert(source.peeks == 2 && source.starts == 1 && !source.stops);
    assert(!X9Capture27Publish(s,observe,&o));
    CFRelease(copy_checked(s,1280,720));
    source.interruptPeek = source.peeks + 1;
    assert(!X9Capture27SetZoom(s,3.f));
    assert(source.peeks == 4 && source.starts == 2 && !source.stops);
    assert(o.updates == 2 && o.last.currentSensor == X9_CAMERA_TELEPHOTO);
    CFRelease(copy_checked(s,1280,720));
    assert(source.reads == 2 && source.fullAttempts == 2);
    check_stop(&s,&o);

    // EINTR and EAGAIN must not each buy a retry. Refuse another read on a
    // generation change or fault, even if the first error was only a signal.
    const struct {
        unsigned interruptAt, timeouts;
        int readError, result;
        bool advance, fault;
        unsigned attempts;
    } cases[] = {
        {1, 1, 0,     EAGAIN, false, false, 2},
        {2, 1, 0,     EINTR,  false, false, 2},
        {1, 0, EINTR, EINTR,  false, false, 2},
        {1, 0, 0,     ESTALE, true,  false, 1},
        {1, 0, 0,     EIO,    false, true,  1},
    };
    for (size_t i=0; i<sizeof(cases)/sizeof(*cases); ++i) {
        memset(&source,0,sizeof(source));
        source.interruptPeek = cases[i].interruptAt;
        source.peekTimeouts = cases[i].timeouts;
        source.readError = cases[i].readError;
        source.advanceOnTimeout = cases[i].advance;
        source.faultOnTimeout = cases[i].fault;
        assert(X9Capture27Start(X9_CAMERA_FRONT,&s) == cases[i].result && !s);
        assert(source.peeks == cases[i].attempts && !source.fullAttempts);
        assert(source.starts == 1 && source.stops == 1 && source.closes == 1);
    }
    puts("Mac interrupted peek: start + switch recovered, 5 stop paths, no repeated control");
}

static void check_format(uint32_t sensor, uint32_t width, uint32_t height)
{
    memset(&source, 0, sizeof(source));
    X9Capture27 *s = NULL;
    struct observer o = {0};
    assert(!X9Capture27StartFormat(sensor,width,height,0,&s));
    assert(!X9Capture27Publish(s, observe, &o));
    assert(o.last.currentSensor == sensor && o.last.width == width && o.last.height == height);
    CMSampleBufferRef sample = copy_checked(s,width,height);
    check_stop(&s, &o);
    // Consumers retain their samples independently of the session lifetime.
    check_image(CMSampleBufferGetImageBuffer(sample), width, height);
    CFRelease(sample);
}

// Drop demand before blocking, while waiting, and after rendering. The
// renderer does not own the camera, nor can it override a bad RAW packet.
@interface DemandProbe : NSObject
@property(nonatomic) unsigned polls, loseAt, failAfterRead, failOnPoll, queued, untilRead;
@end
@implementation DemandProbe
- (BOOL)isReadyForMoreMediaData { return ++_polls < _loseAt && source.reads < _untilRead; }
- (AVQueuedSampleBufferRenderingStatus)status
{
    return ((_failAfterRead && source.reads >= _failAfterRead) ||
            (_failOnPoll && _polls >= _failOnPoll))
        ? AVQueuedSampleBufferRenderingStatusFailed : AVQueuedSampleBufferRenderingStatusRendering;
}
- (void)enqueueSampleBuffer:(CMSampleBufferRef)sample
{
    assert(sample);
    check_color(sample);
    ++_queued;
}
@end

// A timeout can race retirement. The transport emulates only the read
// result and the status snapshot. No real sensor, DMA or Stop is exercised.
static void check_wait_retirement(void)
{
    const struct {
        int wait, status, result;
        bool change, fault;
    } cases[] = {
        { EAGAIN, 0,      ESTALE, true,  false },
        { EINTR,  0,      ESTALE, true,  false },
        { EAGAIN, 0,      EIO,    false, true  },
        { EAGAIN, EACCES, EACCES, false, false },
        { EINTR,  EAGAIN, EIO,    false, false }
    };
    for (unsigned i=0; i<sizeof(cases)/sizeof(*cases); ++i) {
        memset(&source,0,sizeof(source));
        X9Capture27 *s = NULL;
        struct observer o = {0};
        assert(!X9Capture27Start(X9_CAMERA_BACK,&s));
        assert(!X9Capture27Publish(s,observe,&o));
        CMSampleBufferRef held = copy_checked(s,1280,720);
        assert(!X9Capture27SetZoom(s,3.f) && o.last.currentSensor == X9_CAMERA_TELEPHOTO);
        // A real switch changes the expected generation. Neither a live
        // timeout nor a live interruption should withdraw this new lens.
        unsigned checks = source.streamChecks;
        CMSampleBufferRef other = held;
        source.readError = cases[i].wait;
        assert(X9Capture27CopySample(s,&other) == cases[i].wait && !other);
        assert(!o.withdrawals && source.streamChecks == checks+1 && source.fullAttempts == 2);
        source.readError = 0;
        CFRelease(copy_checked(s,1280,720));
        assert(source.streamChecks == checks+1 && source.fullAttempts == 3);
        assert(s->bytes == sizeof(source.head) + (size_t)source.head.stride*source.head.height);
        assert(s->packet && s->format && s->pool && s->limits);
        source.readError = cases[i].wait;
        source.advanceOnTimeout = cases[i].change;
        source.faultOnTimeout = cases[i].fault;
        source.streamCheckError = cases[i].status;
        assert(X9Capture27CopySample(s,&other) == cases[i].result && !other);
        assert(source.streamChecks == checks+2 && source.fullAttempts == 4);
        assert(o.withdrawals == 1 && source.starts == 2 && !source.stops && !source.closes);
        assert(!s->bytes && !s->packet && !s->format && !s->pool && !s->limits);
        source.streamCheckError = source.readError = 0;
        DemandProbe *sink = [DemandProbe new];
        assert(X9Capture27Enqueue(s,(AVSampleBufferVideoRenderer *)(id)sink) == EIO && !sink.polls);
        assert(X9Capture27CopySample(s,&other) == EIO && !other && source.fullAttempts == 4);
        assert(X9Capture27CapabilitiesForSession(s,&o.last) == EIO && !o.last.sensorMask);
        check_stop(&s,&o);
        other = held;
        assert(X9Capture27CopySample(s,&other) == EINVAL && !other);
        o.last.currentSensor = X9_CAMERA_TELEPHOTO;
        assert(X9Capture27CapabilitiesForSession(s,&o.last) == EINVAL && !o.last.currentSensor);
        check_color(held);
        check_image(CMSampleBufferGetImageBuffer(held),1280,720);
        CFRelease(held);
    }
    puts("Mac mock RAW wait: 5 failure paths, one withdrawal/Stop, held sample survives");
}

static void check_demand(void)
{
    memset(&source, 0, sizeof(source));
    X9Capture27 *s = NULL;
    struct observer o = {0};
    DemandProbe *sink = [DemandProbe new];
    sink.untilRead = UINT32_MAX;
    AVSampleBufferVideoRenderer *renderer = (AVSampleBufferVideoRenderer *)(id)sink;
    assert(!X9Capture27Start(X9_CAMERA_BACK,&s));
    assert(!X9Capture27Publish(s,observe,&o));
    unsigned start = renderCount, checks = source.streamChecks;
    sink.loseAt = 1;
    assert(X9Capture27Enqueue(s,renderer) == EAGAIN && !source.reads);
    for (int i=0; i<4; ++i) {
        sink.polls = 0;
        sink.loseAt = 2;
        CMTime expected = CMClockMakeHostTimeFromSystemUnits(hakios_camera_sof_time(&source.head));
        assert(X9Capture27Enqueue(s,renderer) == EAGAIN);
        assert(!CMTimeCompare(CMClockMakeHostTimeFromSystemUnits(s->sof),expected));
    }
    assert(source.reads == 4 && renderCount == start && !sink.queued);
    sink.failAfterRead = 5;
    sink.polls = 0;
    assert(X9Capture27Enqueue(s,renderer) == EIO && source.reads == 5);
    assert(!s->failed && !o.withdrawals && renderCount == start);
    sink.failAfterRead = 0;
    sink.loseAt = 3;
    sink.polls = 0;
    assert(X9Capture27Enqueue(s,renderer) == EAGAIN && renderCount == start+1 && !sink.queued);
    sink.loseAt = UINT32_MAX;
    assert(!X9Capture27Enqueue(s,renderer) && sink.queued == 1);
    // All three slots must still be usable after late withdrawal and failure.
    CMSampleBufferRef held[3];
    for (int i=0; i<3; i++) held[i] = copy_checked(s,1280,720);
    sink.polls = 0;
    sink.loseAt = 2;
    for (int i=0; i<2; i++) CFRelease(held[i]);
    assert(checks == source.streamChecks);
    source.readError = ESTALE;
    assert(X9Capture27Enqueue(s,renderer) == ESTALE && o.withdrawals == 1);
    check_stop(&s,&o);
    check_image(CMSampleBufferGetImageBuffer(held[2]),1280,720);
    CFRelease(held[2]);
}

// The renderer can fail while answering any capacity query. Its last ready
// bit can be either value, and a failed consumer cannot take another frame.
static void check_renderer_transition(void)
{
    memset(&source, 0, sizeof(source));
    X9Capture27 *s = NULL;
    struct observer o = {0};
    assert(!X9Capture27Start(X9_CAMERA_BACK,&s));
    assert(!X9Capture27Publish(s,observe,&o));
    for (unsigned gate=1; gate<=3; ++gate) {
        for (unsigned ready=0; ready<=1; ++ready) {
            DemandProbe *sink = [DemandProbe new];
            sink.untilRead = UINT32_MAX;
            sink.loseAt = ready ? UINT32_MAX : gate;
            sink.failOnPoll = gate;
            unsigned reads = source.reads, renders = renderCount;
            int result = X9Capture27Enqueue(s,(AVSampleBufferVideoRenderer *)(id)sink);
            assert(result == EIO && sink.polls == gate && !sink.queued);
            assert(source.reads - reads == (gate > 1));
            assert(renderCount - renders == (gate > 2));
            assert(!s->failed && !o.withdrawals);
        }
    }
    // A fresh consumer can still preview, and no failed attempt leaked a slot.
    DemandProbe *fresh = [DemandProbe new];
    fresh.untilRead = fresh.loseAt = UINT32_MAX;
    assert(!X9Capture27Enqueue(s,(AVSampleBufferVideoRenderer *)(id)fresh) && fresh.queued == 1);
    CMSampleBufferRef held[3];
    for (unsigned i=0; i<3; ++i) held[i] = copy_checked(s,1280,720);
    for (unsigned i=0; i<3; ++i) CFRelease(held[i]);
    check_stop(&s,&o);
    puts("Mac mock preview: 6 renderer failure transitions, no stale enqueue, new sink and 3 slots OK");
}

static void check_preview(AVSampleBufferVideoRenderer *renderer)
{
    memset(&source, 0, sizeof(source));
    X9Capture27 *s = NULL;
    struct observer o = {0};
    assert(X9Capture27StartFormat(X9_CAMERA_BACK,1280,720,60,&s) == ENOTSUP && !s);
    assert(!X9Capture27StartFormat(X9_CAMERA_BACK,1280,720,30,&s));
    assert(!X9Capture27Publish(s, observe, &o) && o.updates == 1 && o.last.switchesLeft == 7);
    CMSampleBufferRef held[3], other = NULL;
    source.readError = EAGAIN;
    assert(X9Capture27CopySample(s, &other) == EAGAIN && !other && !o.withdrawals);
    source.readError = 0;
    for (unsigned i=0; i<3; ++i) held[i] = copy_checked(s,1280,720);
    unsigned checks = source.streamChecks;
    assert(X9Capture27CopySample(s, &other) == EAGAIN && !other && source.reads == 3);
    assert(checks == source.streamChecks);
    for (unsigned i=0; i<3; ++i) CFRelease(held[i]);
    assert(!X9Capture27SetZoom(s,3.f) && o.updates == 2 && o.last.currentSensor == X9_CAMERA_TELEPHOTO);
    assert(o.last.switchesLeft == 6 && !o.withdrawals);
    assert(!X9Capture27Enqueue(s, renderer) && source.reads == 4);
    check_stop(&s, &o);
}

int main(void)
{
    @autoreleasepool {
        AVSampleBufferDisplayLayer *layer = [AVSampleBufferDisplayLayer layer];
        layer.frame = CGRectMake(0,0,1280,720);
        AVSampleBufferVideoRenderer *renderer = layer.sampleBufferRenderer;
        assert(renderer && !layer.readyForDisplay);
        dispatch_queue_t q = dispatch_queue_create("x9.test.preview", DISPATCH_QUEUE_SERIAL);
        dispatch_group_t group = dispatch_group_create();
        dispatch_group_async(group,q,^{
            @autoreleasepool {
                check_torch();
                check_observer_use();
                check_observer_failure();
                check_single_rear();
                check_first_frame();
                check_interrupted_peek();
                check_wait_retirement();
                check_demand();
                check_renderer_transition();
                check_failure(ESTALE);
                check_failure(ENXIO);
                check_failure(EBADF);
                check_format(X9_CAMERA_FRONT,1920,1080);
                check_format(X9_CAMERA_ULTRAWIDE,3840,2160);
                check_cpu_output(1280,720);
                check_cpu_output(1920,1080);
                check_cpu_output(3840,2160);
                check_preview(renderer);
            }
        });
        // The live path runs on the host clock. copyDisplayedPixelBuffer
        // requires a paused timebase; use the layer's readiness signal here.
        NSDate *limit = [NSDate dateWithTimeIntervalSinceNow:15];
        while (dispatch_group_wait(group, DISPATCH_TIME_NOW) || !layer.readyForDisplay) {
            assert(renderer.status != AVQueuedSampleBufferRenderingStatusFailed);
            assert(limit.timeIntervalSinceNow > 0);
            [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
        assert(renderer.status == AVQueuedSampleBufferRenderingStatusRendering);
        [renderer flushWithRemovalOfDisplayedImage:YES completionHandler:nil];
        puts("Mac synthetic RAW10 -> Capture27 -> 420f -> AVFoundation readyForDisplay; pool, switch, withdrawal, stop and simulated torch OK");
    }
}

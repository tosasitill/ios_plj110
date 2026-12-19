// SPDX-License-Identifier: MIT
// PLJ110 service-side provider. No legacy CMCapture IMPs or injected constructors.
#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>
#import <AVFoundation/AVFoundation.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <unistd.h>
#include "capture27.h"
#include "camera_first.h"
#include "camera_stop.h"
#include "camera_isp.h"
#include "../torch/driver_io.h"

#include "render27.h"
#include "zoom27.h"
#include "camera_status.h"
enum { PoolLimit = 3 };

struct PLJ110Capture27 {
    int fd;
    uint32_t sensor, width, height, mask, remaining;
    PLJ110Capture27Publisher publish;
    void *context;
    float zoom;
    bool failed;
    uint64_t generation, seq, sof, done;
    struct hakios_camera_frame peek;
    size_t bytes;
    void *packet;
    struct isp isp;
    CVPixelBufferPoolRef pool;
    CFDictionaryRef limits;
    CMVideoFormatDescriptionRef format;
};

static void reset_isp(PLJ110Capture27 *s)
{
    // The initial gamma curve is independent of the sensor. Build once,
    // then give each open/switch its own clean AWB, zoom and gain state.
    static struct isp defaults;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ isp_init(&defaults); });
    s->isp = defaults;
}

static void release_frames(PLJ110Capture27 *s)
{
    if (s->format) CFRelease(s->format);
    if (s->pool) CVPixelBufferPoolRelease(s->pool);
    if (s->limits) CFRelease(s->limits);
    free(s->packet);
    s->format = NULL;
    s->pool = NULL;
    s->limits = NULL;
    s->packet = NULL;
    s->bytes = 0;
}

static void dispose(PLJ110Capture27 *s)
{
    release_frames(s);
    free(s);
}

int PLJ110Capture27Stop(PLJ110Capture27 **session)
{
    if (!session) return EINVAL;
    PLJ110Capture27 *s = *session;
    if (!s) return 0;
    *session = NULL;
    if (s->publish) s->publish(s->context, NULL);
    struct plj110_camera_stop receipt;
    int error = plj110_camera_stop_once(s->fd, &receipt);
    if (close(s->fd) && !error) error = errno;
    dispose(s);
    return error;
}

int PLJ110Capture27Start(uint32_t sensor, PLJ110Capture27 **session)
{
    return PLJ110Capture27StartFormat(sensor, Width, Height, 0, session);
}

static int start_checked(uint32_t sensor, uint32_t width, uint32_t height, int observer,
                         uint32_t options, PLJ110Capture27 **session)
{
    PLJ110Capture27 *s = calloc(1, sizeof(*s));
    if (!s) return ENOMEM;
    s->sensor = sensor;
    s->width = width; s->height = height;
    s->zoom = plj110_zoom27_base(sensor);
    int e = observer < 0 ? plj110_camera_query_mask(&s->mask)
                         : plj110_camera_query_mask_fd(observer, &s->mask);
    if (e || !(s->mask & (1u << sensor))) { dispose(s); return e ? e : ENODEV; }
    // Only the output allocation changes. The CPU ISP writes both pools
    // through the same locked NV12 planes and their individual row strides.
    NSMutableDictionary *attrs = [@{
        (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
        (id)kCVPixelBufferWidthKey: @(width), (id)kCVPixelBufferHeightKey: @(height)
    } mutableCopy];
    if (!(options & PLJ110Capture27CPUISPOutput)) {
        attrs[(id)kCVPixelBufferIOSurfacePropertiesKey] = @{};
        attrs[(id)kCVPixelBufferMetalCompatibilityKey] = @YES;
    }
    s->limits = CFBridgingRetain(@{(id)kCVPixelBufferPoolAllocationThresholdKey: @(PoolLimit)});
    if (CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)attrs, &s->pool)) {
        dispose(s); return ENOMEM;
    }
    reset_isp(s);
    s->fd = open(PLJ110_CAMERA_DEVICE, O_RDWR | O_CLOEXEC);
    if (s->fd < 0) { e = errno; dispose(s); return e; }
    struct plj110_camera_status st = {0};
    e = ioctl(s->fd, PLJ110_CAMERA_GET_STATUS, &st) ? errno : 0;
    if (!e && (st.version != 1 || st.mode != 2 || !(st.flags & PLJ110_CAMERA_READY) ||
               !(st.supported_mask & (1u << sensor)) || st.cold_retained ||
               (st.flags & (PLJ110_CAMERA_FAULT | PLJ110_CAMERA_STREAMING | PLJ110_CAMERA_RETAINED)))) e = ENODEV;
    if (e) { close(s->fd); dispose(s); return e; }
    struct hakios_camera_command cmd = {.command=HAKIOS_CAMERA_SENSOR,.a=sensor,.b=~0u};
    ssize_t n = write(s->fd, &cmd, sizeof(cmd));
    if (n != sizeof(cmd)) {
        e = n < 0 ? errno : EIO;
        close(s->fd); dispose(s); return e;
    }
    struct hakios_camera_frame first;
    e = plj110_camera_first_header_generation(s->fd, sensor, &first, &s->generation);
    if (!e) {
        s->bytes = sizeof(first) + (size_t)first.stride * first.height;
        s->packet = malloc(s->bytes);
        if (!s->packet) e = ENOMEM;
        s->peek = first;
        s->seq = 0;
    }
    // With only BACK + FRONT admitted there is no other rear lens. A
    // switch budget cannot be used by this session; leave it at zero and
    // don't make preview depend on the optional capacity query. Inventory
    // and first-header generation checks above are still mandatory.
    if (!e && sensor != PLJ110_CAMERA_FRONT && s->mask != PLJ110_CAMERA_DUAL_MASK &&
        plj110_camera_switch_remaining_fd(observer, &s->remaining)) e = EIO;
    if (e) { int stop = PLJ110Capture27Stop(&s); return stop ? stop : e; }
    *session = s;
    return 0;
}

int PLJ110Capture27StartFormat(uint32_t sensor, uint32_t width, uint32_t height,
                           uint32_t fps, PLJ110Capture27 **session)
{
    return PLJ110Capture27StartFormatWithOptions(sensor, width, height, fps, 0, session);
}

int PLJ110Capture27StartFormatWithOptions(uint32_t sensor, uint32_t width, uint32_t height,
                                      uint32_t fps, uint32_t options, PLJ110Capture27 **session)
{
    if (options & ~(uint32_t)PLJ110Capture27CPUISPOutput) return EINVAL;
    if (!session || *session || !plj110_camera_sensor_valid(sensor)) return EINVAL;
    if ((fps && fps != 30) ||
        !((width == Width && height == Height) || (width == 1920 && height == 1080) ||
          (width == PLJ110UHDWidth && height == PLJ110UHDHeight && sensor != PLJ110_CAMERA_FRONT)))
        return ENOTSUP;
    // Rear capture reuses the admission descriptor if it needs a switch
    // budget after the first peek. Front has no second query.
    int observer = -1;
    if (sensor != PLJ110_CAMERA_FRONT) {
        observer = open(PLJ110_CAMERA_STATUS_DEVICE, O_RDONLY | O_CLOEXEC);
        if (observer < 0) return errno;
    }
    int error = start_checked(sensor, width, height, observer, options, session);
    if (observer >= 0 && close(observer) && !error) {
        int failure = errno;
        int stop = PLJ110Capture27Stop(session);
        return stop ? stop : failure;
    }
    return error;
}

int PLJ110Capture27CapabilitiesForSession(PLJ110Capture27 *s, PLJ110Capture27Capabilities *out)
{
    if (!out) return EINVAL;
    *out = (PLJ110Capture27Capabilities){0};
    if (!s) return EINVAL;
    if (s->failed) return EIO;
    uint32_t mask = s->remaining ? s->mask & ~(1u << PLJ110_CAMERA_FRONT) : 1u << s->sensor;
    float minimum = s->remaining ? ((mask & (1u << PLJ110_CAMERA_ULTRAWIDE)) ? 0.6f : 1.f)
                                 : plj110_zoom27_base(s->sensor);
    *out = (PLJ110Capture27Capabilities){1,mask,s->sensor,s->width,s->height,s->remaining,
        minimum, !s->remaining && minimum < 1.f ? minimum * 16.f : 16.f,s->zoom,30};
    return 0;
}

static void notify(PLJ110Capture27 *s)
{
    if (!s->publish) return;
    PLJ110Capture27Capabilities snapshot;
    if (PLJ110Capture27CapabilitiesForSession(s, &snapshot)) {
        s->publish(s->context, NULL);
        s->publish = NULL;
    } else s->publish(s->context, &snapshot);
}

int PLJ110Capture27Publish(PLJ110Capture27 *s, PLJ110Capture27Publisher publish, void *context)
{
    if (!s || !publish) return EINVAL;
    if (s->failed) return EIO;
    if (s->publish) return EBUSY;
    s->publish = publish;
    s->context = context;
    notify(s);
    return 0;
}

static int invalidate(PLJ110Capture27 *s, int error)
{
    s->failed = true;
    // No further frame can be produced. Return the RAW allocation and our
    // pool references before withdrawal, even if the host defers Stop. A
    // consumer retains its own sample; only Stop retires and closes the fd.
    release_frames(s);
    notify(s);
    return error;
}

static int switch_checked(PLJ110Capture27 *s, uint32_t target, int observer)
{
    uint32_t mask;
    int e = plj110_camera_query_mask_fd(observer, &mask);
    if (e || mask != s->mask) return e ? e : ENODEV;
    uint32_t remaining;
    if (plj110_camera_switch_remaining_fd(observer, &remaining) || remaining != s->remaining)
        return EIO;
    // SENSOR performs serialized stop/start on the same exclusive fd.
    // Explicit STOP would retire the fd permanently. A change can fail
    // after retirement; never publish stale frames or retry on ambiguity.
    struct hakios_camera_command cmd = {.command=HAKIOS_CAMERA_SENSOR,.a=target,.b=~0u};
    ssize_t n = write(s->fd, &cmd, sizeof(cmd));
    if (n != sizeof(cmd)) return n < 0 ? errno : EIO;
    struct hakios_camera_frame first;
    e = plj110_camera_first_header_generation(s->fd, target, &first, &s->generation);
    if (e) return e;
    if (sizeof(first) + (size_t)first.stride * first.height != s->bytes ||
        hakios_camera_sof_time(&first) <= s->sof || first.time <= s->done) return EPROTO;
    if (plj110_camera_switch_remaining_fd(observer, &s->remaining) || s->remaining != remaining - 1)
        return EIO;
    s->peek = first;
    s->seq = 0;
    s->sensor = target;
    reset_isp(s);
    return 0;
}

int PLJ110Capture27SetZoom(PLJ110Capture27 *s, float factor)
{
    if (!s) return EINVAL;
    if (s->failed) return EIO;
    if (factor == s->zoom) return 0;
    struct plj110_zoom27 plan;
    int e = plj110_zoom27_session(s->mask, s->sensor, s->remaining, factor, &plan);
    if (e) return e;
    if (plan.sensor != s->sensor) {
        int observer = open(PLJ110_CAMERA_STATUS_DEVICE, O_RDONLY | O_CLOEXEC);
        if (observer < 0) return invalidate(s, errno);
        e = switch_checked(s, plan.sensor, observer);
        if (close(observer) && !e) e = errno;
        if (e) return invalidate(s, e);
    }
    s->zoom = factor;
    s->isp.zoom = plan.crop;
    notify(s);
    return 0;
}

static int render(PLJ110Capture27 *s, CVPixelBufferRef image)
{
    const struct hakios_camera_frame *f = s->packet;
    const uint8_t *raw = (const uint8_t *)(f + 1);
    if (CVPixelBufferGetPlaneCount(image) != 2 ||
        CVPixelBufferGetWidth(image) != s->width || CVPixelBufferGetHeight(image) != s->height ||
        CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
        return EPROTO;
    if (CVPixelBufferLockBaseAddress(image, 0)) return EIO;
    uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(image, 0);
    uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(image, 1);
    size_t ys = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
    size_t uvs = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
    bool ok = y && uv && ys >= s->width && uvs >= s->width &&
        CVPixelBufferGetHeightOfPlane(image, 0) >= s->height &&
        CVPixelBufferGetHeightOfPlane(image, 1) >= s->height / 2;
    if (ok) {
        ok = plj110_render27_size(&s->isp, f, raw, y, ys, uv, uvs, s->width, s->height);
    }
    if (CVPixelBufferUnlockBaseAddress(image, 0)) return EIO;
    return ok ? 0 : EPROTO;
}

// Readiness and renderer state are independent, non-atomic observations.
// Recheck status after polling capacity, including before the final enqueue:
// a failed renderer may have returned a stale YES, and NO is not necessarily
// recoverable pressure. Only the owner may reset or replace the renderer.
static int preview_demand(AVSampleBufferVideoRenderer *renderer)
{
    BOOL ready = renderer.readyForMoreMediaData;
    if (renderer.status == AVQueuedSampleBufferRenderingStatusFailed) return EIO;
    return ready ? 0 : EAGAIN;
}

static int copy_sample(PLJ110Capture27 *s, CMSampleBufferRef *sample, AVSampleBufferVideoRenderer *preview)
{
    if (!sample) return EINVAL;
    *sample = NULL;
    if (!s) return EINVAL;
    if (s->failed) return EIO;
    CVPixelBufferRef image = NULL;
    CVReturn r = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(NULL, s->pool, s->limits, &image);
    if (r) return r == kCVReturnWouldExceedAllocationThreshold ? EAGAIN : ENOMEM;
    ssize_t n = read(s->fd, s->packet, s->bytes);
    const struct hakios_camera_frame *f = s->packet;
    int error = n < 0 ? errno : (size_t)n != s->bytes ? EMSGSIZE : 0;
    if (error == EAGAIN || error == EINTR) {
        // cam_read can return a wait error before testing for retirement.
        // Revalidate this lens's peeked generation only on interrupted or
        // timed-out RAW I/O, not pool/renderer pressure or successful reads.
        CVPixelBufferRelease(image);
        int status = plj110_camera_live_generation(s->fd, s->sensor, &s->generation);
        if (!status) return error;
        // EAGAIN is reserved for live backpressure, not an unverified stream.
        return invalidate(s, status == EAGAIN ? EIO : status);
    }
    if (!error && !plj110_camera_valid_packet(f, &s->peek, s->sensor, s->bytes,
        s->seq, s->sof, s->done))
        error = EPROTO;
    if (!error) {
        s->seq = f->sequence; s->sof = hakios_camera_sof_time(f); s->done = f->time;
        // A RAW read can block. Even if a live renderer lost interest
        // meanwhile, preserve continuity and the same AWB trajectory for
        // the next frame. Skip all image writes, strips and sample creation.
        struct isp_stats stats;
        isp_measure(&s->isp, f, (const uint8_t *)(f+1), &stats);
        isp_awb(&s->isp, &stats);
        if (preview) {
            int demand = preview_demand(preview);
            if (demand) {
                CVPixelBufferRelease(image);
                return demand; // renderer state alone does not retire capture
            }
        }
        error = render(s, image);
    }
    if (!error) {
        // nv12_pair uses full-range BT.601 coefficients on sRGB-coded RGB.
        // 420f specifies range, not matrix, transfer or primaries. Reapply
        // on every checkout, before the format description is cached.
        CVBufferSetAttachment(image, kCVImageBufferYCbCrMatrixKey,
            kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(image, kCVImageBufferColorPrimariesKey,
            kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(image, kCVImageBufferTransferFunctionKey,
            kCVImageBufferTransferFunction_sRGB, kCVAttachmentMode_ShouldPropagate);
    }
    if (!error && !s->format && CMVideoFormatDescriptionCreateForImageBuffer(NULL, image, &s->format))
        error = EIO;
    if (!error) {
        CMSampleTimingInfo timing = { kCMTimeInvalid, CMClockMakeHostTimeFromSystemUnits(s->sof), kCMTimeInvalid };
        if (!CMTIME_IS_NUMERIC(timing.presentationTimeStamp) ||
            CMSampleBufferCreateReadyWithImageBuffer(NULL, image, s->format, &timing, sample))
            error = EIO;
    }
    CVPixelBufferRelease(image);
    // All recoverable read and downstream demand cases returned above.
    return error ? invalidate(s, error) : 0;
}

int PLJ110Capture27CopySample(PLJ110Capture27 *s, CMSampleBufferRef *sample)
{
    return copy_sample(s, sample, nil);
}

int PLJ110Torch27GetDeviceStatus(AVCaptureDevice *device, PLJ110Torch27DeviceState *out)
{
    if (!out) return EINVAL;
    *out = (PLJ110Torch27DeviceState){0};
    if (!device) return ENODEV;
    if ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo] != AVAuthorizationStatusAuthorized)
        return EACCES;
    if (!device.isConnected) return ENODEV;
    PLJ110Torch27DeviceState state = { .hasTorch = device.hasTorch };
    if (state.hasTorch) {
        state.available = device.isTorchAvailable;
        state.active = device.isTorchActive;
        state.level = device.torchLevel;
        if (!isfinite(state.level) || state.level < 0 || state.level > 1) return EPROTO;
    }
    if (!device.isConnected) return ENODEV;
    *out = state;
    return 0;
}

int PLJ110Torch27GetStatus(PLJ110Torch27 *session, struct plj110_torch_status *out)
{
    return plj110_torch_status_read(session, out);
}

int PLJ110Torch27Stop(PLJ110Torch27 **session)
{
    if (!session) return EINVAL;
    PLJ110Torch27 *s = *session;
    if (!s) return 0;
    *session = NULL;
    int e = plj110_torch_write_checked(s, 0, NULL);
    if (close(s->fd) && !e) e = errno;
    free(s);
    return e;
}

int PLJ110Torch27Set(PLJ110Torch27 **session, float level)
{
    if (!session || !isfinite(level) || level < 0 || level > 1) return EINVAL;
    uint32_t value = (uint32_t)lroundf(level * 1000);
    if (!value) return PLJ110Torch27Stop(session);
    if (!*session) {
        PLJ110Torch27 *s = calloc(1, sizeof(*s));
        if (!s) return ENOMEM;
        s->fd = open(PLJ110_TORCH_DEVICE, O_WRONLY | O_CLOEXEC);
        if (s->fd < 0) { int e = errno; free(s); return e; }
        *session = s;
    }
    int e = plj110_torch_write_checked(*session, value, NULL);
    if (e) { int stop = PLJ110Torch27Stop(session); return stop ? stop : e; }
    return 0;
}

int PLJ110Capture27Enqueue(PLJ110Capture27 *s, AVSampleBufferVideoRenderer *renderer)
{
    if (!s || !renderer) return EINVAL;
    if (s->failed) return EIO;
    int e = preview_demand(renderer);
    if (e) return e;
    CMSampleBufferRef sample = NULL;
    e = copy_sample(s, &sample, renderer);
    if (e) return e;
    // Live view only. Keep the real SOF in the sample for other consumers.
    CFArrayRef info = CMSampleBufferGetSampleAttachmentsArray(sample, true);
    if (!info || CFArrayGetCount(info) != 1) e = EPROTO;
    else e = preview_demand(renderer);
    if (!e) {
        CFMutableDictionaryRef fields = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(info, 0);
        CFDictionarySetValue(fields, kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
        [renderer enqueueSampleBuffer:sample];
    }
    CFRelease(sample);
    return renderer.status == AVQueuedSampleBufferRenderingStatusFailed ? EIO : e;
}

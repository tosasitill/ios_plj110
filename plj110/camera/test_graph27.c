// SPDX-License-Identifier: MIT
// Host mock for D93 graph *behavior*, NOT the arm64e ABI, loader or iOS.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "test_frame_header.h"
#include "../kernel/src/bsd/dev/plj110_torch.h"
#include "test_camera_transport.h"

static ssize_t graph_write(int fd, const void *buf, size_t n)
{
    if (fd == STDERR_FILENO) return write(fd,buf,n);
    if (fd == Torch) return test_write(fd,buf,n);
    const struct hakios_camera_command *cmd = buf;
    assert(fd == Stream && n == sizeof(*cmd));
    if (cmd->command == HAKIOS_CAMERA_EXPOSURE) {
        source.head.exposure_lines = cmd->a;
        source.head.gain = cmd->b;
        source.head.frame_lines = cmd->c;
        return n;
    }
    return test_write(fd,buf,n);
}

static ssize_t graph_read(int fd, void *buf, size_t n)
{
    // Let the first full read advance, just as an unread frame can be
    // superseded while the consumer allocates. All clocks use host units.
    if (n > sizeof(source.head)) {
        usleep(16000);
        uint64_t now = mach_absolute_time();
        source.head.sequence++;
        source.head.sof_time_lo = (uint32_t)(now - 1);
        source.head.sof_time_hi = (uint32_t)((now - 1) >> 32);
        source.head.time = now;
    }
    return test_read(fd,buf,n);
}

#define PLJ110_D93_GRAPH 1
#define open test_open
#define close test_close
#define ioctl test_ioctl
#define read graph_read
#define write graph_write
#include "camera_status.h"
#define plj110_camera_kernel_say(text) ((void)(text)) // no kernel logging in the fixture
#include "camera_device.c"
#undef plj110_camera_kernel_say
#undef open
#undef close
#undef ioctl
#undef read
#undef write

// No private API lookup. CFData provides owned storage in place of the
// host's derived objects. We call the production finalizers ourselves.
static CMBaseClassID mock_stream(void) { return &stream_vtable; }
static CMBaseClassID mock_device(void) { return &device_vtable; }
static void *mock_storage(CMBaseObjectRef o)
{
    return CFDataGetMutableBytePtr((CFMutableDataRef)o);
}
static OSStatus mock_create(CFAllocatorRef allocator, const void *table,
                            CMBaseClassID kind, CMBaseObjectRef *out)
{
    assert(table == kind);
    CFIndex size = kind == mock_stream() ? sizeof(struct stream) : sizeof(struct device);
    CFMutableDataRef data = CFDataCreateMutable(allocator, size);
    CFDataSetLength(data, size);
    *out = (CMBaseObjectRef)data;
    return 0;
}
static void bind_mock(void)
{
    derived_create = mock_create;
    derived_storage = mock_storage;
    device_class_id = mock_device;
    stream_class_id = mock_stream;
    port_back = CFSTR("PortTypeBack");
    port_front = CFSTR("PortTypeFront");
    flash_off = CFSTR("Off");
    md_attachment = CFSTR("TestMetadata");
    md_key[MD_PORT] = CFSTR("TestPort");
    md_key[MD_PTS] = CFSTR("TestPTS");
    media_functions_usable = true;
}

static CMSampleBufferRef first[2], still;
static unsigned check_formats(CMBaseObjectRef o)
{
    CFArrayRef formats = NULL;
    assert(!stream_copy_property(o,CFSTR("SupportedFormatsArray"),NULL,&formats));
    assert(formats && CFArrayGetCount(formats));
    int maximum = 0;
    for (CFIndex i=0; i<CFArrayGetCount(formats); i++) {
        CFDictionaryRef format = CFArrayGetValueAtIndex(formats,i);
        int width = 0, fps = 0;
        assert(CFNumberGetValue(CFDictionaryGetValue(format,CFSTR("VideoMaxWidth")),kCFNumberIntType,&width));
        assert(CFNumberGetValue(CFDictionaryGetValue(format,CFSTR("VideoMaxFrameRate")),kCFNumberIntType,&fps));
        assert(width > 0 && fps == 30);
        if (width > maximum) maximum=width;
    }
    CFRelease(formats);
    return (unsigned)maximum;
}
/* D421 is selected by a device-only symlink. Exercise the real format builder
 * without requiring the symlink, the system resolver or a working camera. */
static void check_d421_formats(bool front)
{
    const struct camera *camera = &cameras[front ? 1 : 0];
    CMBaseObjectRef o = stream_create(NULL, camera, front ? port_front : port_back);
    assert(o);
    CFArrayRef formats = NULL;
    assert(!stream_copy_property(o, CFSTR("SupportedFormatsArray"), NULL, &formats));
    assert(CFArrayGetCount(formats) == (front ? 7 : 9)); /* +Photo/Video-60 geometry at real 30, +Video-60 VIDEO60, +Video-FES-60 */
    bool photo = false, companion = false, video = false, single = false;
    bool fullsensor30 = false, forbidden_video30 = false;
    int maximum_width = 0, hs60 = 0;
    for (CFIndex i = 0; i < CFArrayGetCount(formats); ++i) {
        CFDictionaryRef f = CFArrayGetValueAtIndex(formats, i);
        int w = dict_number(f, "VideoMaxWidth", 0), h = dict_number(f, "VideoMaxHeight", 0);
        assert(w > 0 && h > 0 && w <= camera->formats[1][0] && h <= camera->formats[1][1]);
        if (w > maximum_width) maximum_width = w;
        int fps = dict_number(f, "VideoMaxFrameRate", 0);
        int sw = dict_number(f, "SensorWidth", 0), sh = dict_number(f, "SensorHeight", 0);
        /* Only the back Video-60 row runs at 60, on the kernel VIDEO60 readout. */
        assert(fps == 30 || (fps == 60 && !front && sw == 4224 && sh == 2384 && ((w == 4096 && h == 2304) || (w == 2304 && h == 1296))));
        hs60 += fps == 60;
        int fw = dict_number(f, "FrontEndScalerOutputWidth", 0);
        int fh = dict_number(f, "FrontEndScalerOutputHeight", 0);
        int cw = dict_number(f, "SensorCropWidth", 0), ch = dict_number(f, "SensorCropHeight", 0);
        if (sw == (front ? 4032 : 4224) && sh == 3024 &&
            dict_number(f, "HighQualitySensorWidth", 0) == 4032 &&
            dict_number(f, "HighQualitySensorHeight", 0) == 3024) {
            photo |= !fw && !fh && w == (front ? 3264 : 4032) && h == (front ? 2448 : 3024);
            companion |= fw == (front ? 2112 : 2464) && fh == (front ? 1584 : 1764);
        }
        if (front && !fw && !fh && sw == 4032 && sh == 3024 && cw == 3088 && ch == 2316 &&
            w == cw && h == ch && CFDictionaryGetValue(f, CFSTR("SIFREnabled")) == kCFBooleanFalse)
            single = true;
        if (sw == (front ? 4032 : 4224) && sh == (front ? 3024 : 3168) &&
            cw == sw && ch == (front ? 2268 : 2376) && fw == (front ? 2112 : 2304) &&
            fh == (front ? 1584 : 1728) && dict_number(f, "CropWidthForFES", 0) == w &&
            dict_number(f, "CropHeightForFES", 0) == h && w == fw && h == (front ? 1188 : 1296))
            video = true;
        if (!fw && !fh && sw == (front ? 4032 : 4224) && sh == (front ? 3024 : 3168) &&
            cw == sw && ch == (front ? 2268 : 2376) &&
            w == (front ? 3264 : 4096) && h == (front ? 1836 : 2304) &&
            CFDictionaryGetValue(f, CFSTR("SIFREnabled")) == kCFBooleanTrue)
            fullsensor30 = true;
        if (front && !fw && !fh && sw == 4032 && sh == 2272 && cw == 4032 && ch == 2268)
            forbidden_video30 = true;
    }
    assert(maximum_width == (front ? 3264 : 4096) && hs60 == (front ? 0 : 2));
    assert(photo && companion && video && fullsensor30 && (!front || (single && !forbidden_video30)));
    CFRelease(formats);
    stream_finalize(o);
    CFRelease(o);
}

static void check_color_rendering(void)
{
    /* One uniform 4x4 RAW10 tile, then verify actual rendered value,
     * not just the negotiated tags or a mock declaration. Test the
     * linear toe and mid-tone of both transfer curves. */
    struct isp preview, photo;
    isp_init(&preview);
    photo = preview;
    isp_fill_bt709_transfer(photo.gamma);
    struct hakios_camera_frame f = {.width=4, .height=4, .stride=5, .black=64};
    const struct { unsigned level, bt709, srgb; } samples[] = {{72,10,23}, {448,160,170}};
    for (unsigned i=0; i<sizeof(samples)/sizeof(samples[0]); ++i) {
        uint8_t raw[20], still_bytes[64], preview_bytes[64];
        for (unsigned y=0; y<4; ++y) {
            memset(raw+y*5,samples[i].level >> 2,4);
            raw[y*5+4]=(samples[i].level & 3)*0x55;
        }
        assert(isp_render_still_bgra(&photo,&f,raw,still_bytes,16,4,4,0,4));
        assert(isp_render_bgra(&preview,&f,raw,preview_bytes,16,4,4,0,4));
        for (unsigned j=0; j<64; ++j) {
            assert(still_bytes[j] == (j % 4 == 3 ? 255 : samples[i].bt709));
            assert(preview_bytes[j] == (j % 4 == 3 ? 255 : samples[i].srgb));
        }
    }
    puts("mock D93 studio color: actual RAW10 still pixels use BT.709; preview stays sRGB");
}

static void check_color_info(CMBaseObjectRef o)
{
    CFDictionaryRef info = NULL;
    CFStringRef prop = CFSTR("VideoOutputsColorInfo");
    assert(!stream_copy_property(o,prop,NULL,&info) && info);
    assert(CFDictionaryGetCount(info) == 3);
    for (unsigned i = 0; i < 3; ++i) {
        CFDictionaryRef row = CFDictionaryGetValue(info,output_key(i));
        assert(row && CFDictionaryGetCount(row) == 3);
        assert(CFEqual(CFDictionaryGetValue(row,kCVImageBufferColorPrimariesKey),
            kCVImageBufferColorPrimaries_ITU_R_709_2));
        assert(CFEqual(CFDictionaryGetValue(row,kCVImageBufferYCbCrMatrixKey),
            kCVImageBufferYCbCrMatrix_ITU_R_601_4));
        assert(CFEqual(CFDictionaryGetValue(row,kCVImageBufferTransferFunctionKey),
            i == 2 ? kCVImageBufferTransferFunction_ITU_R_709_2 : kCVImageBufferTransferFunction_sRGB));
    }
    assert(!stream_set_property(o,prop,info)); // negotiate exact supported properties
    CFMutableDictionaryRef malformed = CFDictionaryCreateMutableCopy(NULL,0,info);
    CFMutableDictionaryRef unsupported = CFDictionaryCreateMutableCopy(NULL,0,
        CFDictionaryGetValue(info,output_key(2)));
    CFDictionarySetValue(unsupported,kCVImageBufferTransferFunctionKey,
        kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ);
    CFDictionarySetValue(malformed,output_key(2),unsupported);
    assert(stream_set_property(o,prop,malformed) == ERR_UNSUPPORTED);
    CFDictionarySetValue(unsupported,kCVImageBufferTransferFunctionKey,
        kCVImageBufferTransferFunction_ITU_R_709_2);
    CFDictionarySetValue(unsupported,kCVImageBufferColorPrimariesKey,kCVImageBufferColorPrimaries_P3_D65);
    assert(stream_set_property(o,prop,malformed) == ERR_UNSUPPORTED);
    assert(stream_set_property(o,prop,kCFBooleanTrue) == ERR_PARAM);
    CFDictionaryRef after = NULL;
    assert(!stream_copy_property(o,prop,NULL,&after) && CFEqual(after,info));
    CFRelease(after);
    /* Some graphs deliver still content through SecondaryScaler.
     * Negotiate its actual transfer without changing ordinary video. */
    CFMutableDictionaryRef secondary = CFDictionaryCreateMutable(NULL, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(secondary,output_key(1),CFDictionaryGetValue(info,output_key(2)));
    struct stream *stream = stream_of(o);
    uint64_t rev = stream->out[1].revision;
    stream->callback_active = true;
    assert(stream_set_property(o,prop,secondary) == ERR_NOT_AVAILABLE && stream->out[1].revision == rev);
    stream->callback_active = false;
    assert(!stream_set_property(o,prop,secondary));
    assert(stream->out[1].bt709 && stream->out[1].revision == rev + 1 && !stream->out[0].bt709);
    assert(!stream_set_property(o,prop,NULL) && !stream->out[1].bt709);
    CFRelease(secondary);
    CFRelease(unsupported);
    CFRelease(malformed);
    CFRelease(info);
}

static dispatch_semaphore_t ready;
static pixel_buffer_handler consumer(CMBaseObjectRef o, CMSampleBufferRef *slot)
{
    return Block_copy(^(CVPixelBufferRef pb, CMTime pts) {
        if (*slot) return;
        assert(CMTIME_IS_NUMERIC(pts) && CVPixelBufferGetWidth(pb) == 1280);
        assert(CFEqual(CVBufferGetAttachment(pb,kCVImageBufferColorPrimariesKey,NULL),
            kCVImageBufferColorPrimaries_ITU_R_709_2));
        assert(CFEqual(CVBufferGetAttachment(pb,kCVImageBufferYCbCrMatrixKey,NULL),
            kCVImageBufferYCbCrMatrix_ITU_R_601_4));
        assert(CFEqual(CVBufferGetAttachment(pb,kCVImageBufferTransferFunctionKey,NULL),
            slot == &still ? kCVImageBufferTransferFunction_ITU_R_709_2 : kCVImageBufferTransferFunction_sRGB));
        CMVideoFormatDescriptionRef format = NULL;
        CMSampleTimingInfo timing = { kCMTimeInvalid, pts, kCMTimeInvalid };
        assert(!CMVideoFormatDescriptionCreateForImageBuffer(NULL,pb,&format));
        assert(!CMSampleBufferCreateReadyWithImageBuffer(NULL,pb,format,&timing,slot));
        CFRelease(format);
        assert(!stream_add_attachments(o,*slot,NULL));
        dispatch_semaphore_signal(ready);
    });
}

static void configure(CMBaseObjectRef o, CMSampleBufferRef *slot)
{
    CFMutableDictionaryRef attrs = (CFMutableDictionaryRef)new_dict();
    put(attrs,"Width",number_i(1280));
    put(attrs,"Height",number_i(720));
    put(attrs,"PixelFormatType",number_i(PF_420F));
    CVPixelBufferPoolRef pool = NULL;
    assert(!CVPixelBufferPoolCreate(NULL,NULL,attrs,&pool));
    CFRelease(attrs);
    CFMutableDictionaryRef config = (CFMutableDictionaryRef)new_dict();
    put(config,"BufferPool",pool);
    CFMutableDictionaryRef configs = (CFMutableDictionaryRef)new_dict();
    CFMutableDictionaryRef handlers = (CFMutableDictionaryRef)new_dict();
    CFMutableDictionaryRef enabled = (CFMutableDictionaryRef)new_dict();
    for (unsigned i=0;i<=2;i+=2) {
        pixel_buffer_handler block = consumer(o,i ? &still : slot);
        block_class[0] = object_getClass((id)block);
        CFMutableDictionaryRef item = (CFMutableDictionaryRef)new_dict();
        CFDictionarySetValue(item,CFSTR("PixelBufferHandler"),block);
        Block_release(block);
        CFDictionarySetValue(handlers,output_key(i),item);
        CFRelease(item);
        CFDictionarySetValue(configs,output_key(i),config);
        CFDictionarySetValue(enabled,output_key(i),kCFBooleanTrue);
    }
    assert(!stream_set_property(o,CFSTR("VideoOutputConfigurations"),configs));
    assert(!stream_set_property(o,CFSTR("VideoOutputHandlers"),handlers));
    assert(!stream_set_property(o,CFSTR("VideoOutputsEnabled"),enabled));
    CFRelease(config);
    CFRelease(configs);
    CFRelease(handlers);
    CFRelease(enabled);
    CFNumberRef fps = number_i(60);
    assert(stream_set_property(o,CFSTR("MaximumFrameRate"),fps) == ERR_UNSUPPORTED);
    CFRelease(fps);
}

static void wait_frame(CMBaseObjectRef o)
{
    assert(!dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC)));
    // The signal came from inside the block. Never race Stop against the
    // deliberately non-reentrant callback or inspect its storage in flight.
    struct stream *s = stream_of(o);
    for (unsigned i=0;i<500;++i) {
        pthread_mutex_lock(&s->lock);
        bool active=s->callback_active;
        pthread_mutex_unlock(&s->lock);
        if (!active) return;
        usleep(1000);
    }
    assert(false);
}

static void withdraw_preview(CMBaseObjectRef o)
{
    struct stream *s = stream_of(o);
    CFMutableDictionaryRef disabled = (CFMutableDictionaryRef)new_dict();
    CFDictionarySetValue(disabled,output_key(0),kCFBooleanFalse);
    assert(!stream_set_property(o,CFSTR("VideoOutputsEnabled"),disabled));
    CFRelease(disabled);
    pthread_mutex_lock(&s->lock);
    assert(!s->out[0].enabled && s->out[0].delivered);
    for (unsigned j=0;j<HELD;j++) assert(!s->out[0].held[j]);
    pthread_mutex_unlock(&s->lock);
}

CMSampleBufferRef test_graph27(void)
{
    ready = dispatch_semaphore_create(0);
    assert(!pthread_once(&media_functions_once,bind_mock));
    source.dualOnly = true;
    /* No graph workers exist while switching this test-only profile. */
    (void)cmcapture_uses_d421();
    cmcapture_profile_d421 = true;
    check_d421_formats(false);
    check_d421_formats(true);
    cmcapture_profile_d421 = false;
    CMBaseObjectRef dev = NULL;
    source.statusError = EACCES;
    assert(plj110_camera_device_create(NULL,NULL,&dev) == ERR_NOT_AVAILABLE && !dev);
    source.statusError = 0;
    assert(!plj110_camera_device_create(NULL,NULL,&dev) && dev);
    CFArrayRef streams = NULL;
    assert(!device_copy_property(dev,CFSTR("StreamArray"),NULL,&streams));
    assert(CFArrayGetCount(streams)==2);
    CMBaseObjectRef back = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams,0);
    CMBaseObjectRef front = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams,1);
    assert(stream_of(back)->camera->sensor == PLJ110_CAMERA_BACK);
    assert(stream_of(front)->camera->sensor == PLJ110_CAMERA_FRONT);
    assert(check_formats(front) == 3264 && check_formats(back) == 4096);
    assert(device_request_streams(dev,streams,NULL) == ERR_UNSUPPORTED);
    for (int i=0;i<2;i++) {
        const void *value = CFArrayGetValueAtIndex(streams,i);
        CFArrayRef one = CFArrayCreate(NULL,&value,1,&kCFTypeArrayCallBacks);
        assert(!device_request_streams(dev,one,NULL));
        CFRelease(one);
    }
    assert(!device_relinquish_streams(dev,streams,NULL));
    /* Prewarm disabled 2026-12-17: device create is boot enumeration and
     * must not cold-start hardware; relinquish is pure bookkeeping. */
    assert(source.starts==0 && source.stops==0 && source.closes==0 && !source.streamOpen);
    check_color_rendering();
    check_color_info(back);
    check_color_info(front);
    configure(back,&first[0]);
    configure(front,&first[1]);
    source.peekTimeouts = 1;
    assert(!stream_start(back));
    wait_frame(back);
    assert(stream_start(front) == ERR_NOT_AVAILABLE);
    assert(!stream_set_property(back,CFSTR("VideoRecordingInProgress"),kCFBooleanTrue));
    assert(!stream_set_property(back,CFSTR("StillImageCaptureNow"),NULL));
    wait_frame(back);
    assert(!stream_set_property(back,CFSTR("VideoRecordingInProgress"),kCFBooleanFalse));
    withdraw_preview(back);
    assert(!stream_stop(back));
    assert(still && CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(still),
                                  CMSampleBufferGetPresentationTimeStamp(first[0]))>0);
    assert(source.starts==1 && source.stops==1 && source.closes==1 && !source.sensor);
    assert(!stream_start(front));
    wait_frame(front);
    withdraw_preview(front);
    assert(!stream_stop(front));
    assert(source.starts==2 && source.stops==2 && source.closes==2 && !source.streamOpen);
    assert(!stream_stop(front) && source.stops==2);
    assert(stream_add_attachments(front,still,NULL)==ERR_NOT_AVAILABLE);
    CFTypeRef torch_val = NULL;
    assert(!stream_copy_property(back,CFSTR("TorchActive"),NULL,&torch_val) && torch_val == kCFBooleanFalse);
    CFRelease(torch_val);
    assert(stream_copy_property(front,CFSTR("TorchActive"),NULL,&torch_val) == ERR_NOT_AVAILABLE);
    CFNumberRef torch_mid = number_f(0.537);
    assert(!stream_set_property(back,CFSTR("TorchLevel"),torch_mid) && lamp.open && lamp.request == 537);
    assert(stream_set_property(front,CFSTR("TorchLevel"),torch_mid) == ERR_UNSUPPORTED);
    CFRelease(torch_mid);
    assert(!stream_copy_property(back,CFSTR("TorchActive"),NULL,&torch_val) && torch_val == kCFBooleanTrue);
    CFRelease(torch_val);
    double torch_level = 0.0;
    assert(!stream_copy_property(back,CFSTR("TorchLevel"),NULL,&torch_val));
    assert(CFNumberGetValue((CFNumberRef)torch_val,kCFNumberDoubleType,&torch_level) && fabs(torch_level - 0.5) < 0.01);
    CFRelease(torch_val);
    CFNumberRef torch_min = number_f(0.0001);
    assert(!stream_set_property(back,CFSTR("TorchLevel"),torch_min) && lamp.open && lamp.request == 1);
    CFRelease(torch_min);
    CFNumberRef torch_off = number_f(0.0);
    assert(!stream_set_property(back,CFSTR("TorchLevel"),torch_off) && !lamp.open && lamp.request == 0);
    CFRelease(torch_off);
    lamp.badOn = true;
    CFNumberRef torch_fail = number_f(0.537);
    assert(stream_set_property(back,CFSTR("TorchLevel"),torch_fail) == ERR_NOT_AVAILABLE && !lamp.open && lamp.request == 0);
    CFRelease(torch_fail);
    lamp.badOn = false;
    assert(!device_invalidate(dev));
    stream_finalize(back);
    stream_finalize(front);
    device_finalize(dev);
    CFRelease(dev);
    CFRelease(streams);
    CFRelease(first[0]);
    CFRelease(first[1]);
    dispatch_release(ready);
    puts("mock D93 graph: two reservations idle, preview / fresh still / stop / front preview / stop OK");
    return still;
}

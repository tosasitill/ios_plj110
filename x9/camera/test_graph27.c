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
#include "../kernel/src/bsd/dev/x9_torch.h"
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

#define X9_D93_GRAPH 1
#define open test_open
#define close test_close
#define ioctl test_ioctl
#define read graph_read
#define write graph_write
#include "camera_status.h"
#define x9_camera_kernel_say(text) ((void)(text)) // no kernel logging in the fixture
#include "camera_device.c"
#undef x9_camera_kernel_say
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
static dispatch_semaphore_t ready;
static pixel_buffer_handler consumer(CMBaseObjectRef o, CMSampleBufferRef *slot)
{
    return Block_copy(^(CVPixelBufferRef pb, CMTime pts) {
        if (*slot) return;
        assert(CMTIME_IS_NUMERIC(pts) && CVPixelBufferGetWidth(pb) == 1280);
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
    CMBaseObjectRef dev = NULL;
    source.statusError = EACCES;
    assert(x9_camera_device_create(NULL,NULL,&dev) == ERR_NOT_AVAILABLE && !dev);
    source.statusError = 0;
    assert(!x9_camera_device_create(NULL,NULL,&dev) && dev);
    CFArrayRef streams = NULL;
    assert(!device_copy_property(dev,CFSTR("StreamArray"),NULL,&streams));
    assert(CFArrayGetCount(streams)==2);
    CMBaseObjectRef back = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams,0);
    CMBaseObjectRef front = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams,1);
    assert(stream_of(back)->camera->sensor == X9_CAMERA_BACK);
    assert(stream_of(front)->camera->sensor == X9_CAMERA_FRONT);
    assert(check_formats(front) == 3264 && check_formats(back) == 4096);
    assert(device_request_streams(dev,streams,NULL) == ERR_UNSUPPORTED);
    for (int i=0;i<2;i++) {
        const void *value = CFArrayGetValueAtIndex(streams,i);
        CFArrayRef one = CFArrayCreate(NULL,&value,1,&kCFTypeArrayCallBacks);
        assert(!device_request_streams(dev,one,NULL));
        CFRelease(one);
    }
    assert(!device_relinquish_streams(dev,streams,NULL));
    assert(!source.starts && !source.reads && !source.streamOpen);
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
    assert(source.stops==1 && source.closes==1 && !source.sensor);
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

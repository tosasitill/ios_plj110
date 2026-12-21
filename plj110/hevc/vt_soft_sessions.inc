/* Software VT decoder sessions (libde265 HEVC / OpenH264 H.264).
 *
 * Included by vt_decoder.c after the hardware session code so both paths
 * share the 20H392 vtable ABI and emit() contract. Registered only when
 * the MT6993 hardware provider is not ready; IsHardwareAccelerated=false
 * and UsingHardware=false are reported truthfully, so players that gate
 * rendition choice on hardware capability see a software decoder and can
 * pick a stream this path can actually play.
 *
 * Every accepted frame token is emitted exactly once: with its picture,
 * or with kVTDecodeInfo_FrameDropped when the caller asked not to output
 * it or the engine never produced it by finish. Tokens travel through the
 * engines' PTS channels, so display-order output is matched to the exact
 * input token even with B-frame reordering.
 */
#include "vt_soft_engine.h"

#define PLJ110_SOFT_IMPLEMENTATION "org.ios-plj110.plj110.soft"
#define PLJ110_SOFT_MAX_PENDING 64
#define PLJ110_SOFT_THREADS 4

struct soft_pending {
    int64_t token;
    void *frame;
    Boolean suppress, deferred;
};
struct soft_state {
    pthread_mutex_t lock;
    Boolean lock_initialized, invalid, emitting;
    enum plj110_soft_codec codec;
    plj110_softdec *engine;
    void *session;
    CFDataRef config_data;      /* hvcC or avcC snapshot */
    uint32_t length_size;
    uint32_t width, height;
    Boolean full_range;
    int64_t next_token;
    unsigned pending_count;
    struct soft_pending pending[PLJ110_SOFT_MAX_PENDING];
    uint64_t frames_emitted;
};

/* Extract codec configuration from a format description. For HEVC the
 * existing bounded hvcC parser supplies geometry/length_size/parameter
 * sets; for H.264 the avcC header is parsed directly. Returns retained
 * config data or NULL. */
static CFDataRef soft_configuration(CMVideoFormatDescriptionRef format,
                                    enum plj110_soft_codec codec,
                                    uint32_t *length_size,
                                    uint32_t *width, uint32_t *height,
                                    Boolean *full_range)
{
    if (!format || CMFormatDescriptionGetMediaType(format) != kCMMediaType_Video)
        return NULL;
    CMVideoCodecType subtype = CMFormatDescriptionGetMediaSubType(format);
    if (codec == PLJ110_SOFT_HEVC && subtype != kCMVideoCodecType_HEVC) return NULL;
    if (codec == PLJ110_SOFT_H264 && subtype != kCMVideoCodecType_H264) return NULL;
    CFTypeRef atoms = CMFormatDescriptionGetExtension(format,
        kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return NULL;
    CFTypeRef data = CFDictionaryGetValue(atoms,
        codec == PLJ110_SOFT_HEVC ? CFSTR("hvcC") : CFSTR("avcC"));
    if (!data || CFGetTypeID(data) != CFDataGetTypeID()) return NULL;
    const uint8_t *bytes = CFDataGetBytePtr(data);
    size_t length = (size_t)CFDataGetLength(data);
    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(format);
    if (dims.width <= 0 || dims.height <= 0 ||
        dims.width > (int32_t)PLJ110_HEVC_MAX_DIM ||
        dims.height > (int32_t)PLJ110_HEVC_MAX_DIM) return NULL;
    *width = (uint32_t)dims.width;
    *height = (uint32_t)dims.height;
    *full_range = false;
    if (codec == PLJ110_SOFT_HEVC) {
        struct plj110_hevc_config config;
        if (plj110_hevc_config_parse(bytes, length, &config)) return NULL;
        /* libde265 10-bit plane layout is not P010; refuse Main10 here
         * rather than deliver mis-scaled pixels. SDR Main is the Douyin
         * feed format; Main10 waits for the hardware provider. */
        if (config.bit_depth != 8) return NULL;
        if (config.width != *width || config.height != *height) return NULL;
        *length_size = config.length_size;
        /* Range: SDR feed streams are limited-range; the format
         * description extension wins when the container declares it. */
        CFTypeRef range = CMFormatDescriptionGetExtension(format,
            kCMFormatDescriptionExtension_FullRangeVideo);
        if (range && CFGetTypeID(range) == CFBooleanGetTypeID())
            *full_range = CFBooleanGetValue(range);
    } else {
        if (length < 7 || bytes[0] != 1) return NULL;
        *length_size = (bytes[4] & 3) + 1;
    }
    if (*length_size < 1 || *length_size > 4) return NULL;
    return CFRetain(data);
}

/* Build Annex-B parameter-set unit from hvcC/avcC. Caller frees. */
static uint8_t *soft_parameter_sets(enum plj110_soft_codec codec,
                                    CFDataRef data, size_t *out_bytes)
{
    const uint8_t *bytes = CFDataGetBytePtr(data);
    size_t length = (size_t)CFDataGetLength(data);
    uint8_t *out = malloc(length + 4 * PLJ110_HEVC_MAX_PARAMETER_SETS + 16);
    if (!out) return NULL;
    size_t used = 0;
    if (codec == PLJ110_SOFT_HEVC) {
        struct plj110_hevc_config config;
        if (plj110_hevc_config_parse(bytes, length, &config)) { free(out); return NULL; }
        for (uint32_t i = 0; i < config.parameter_set_count; i++) {
            const struct plj110_hevc_parameter_set *ps = &config.parameter_sets[i];
            if ((size_t)ps->offset + ps->bytes > length) { free(out); return NULL; }
            out[used++] = 0; out[used++] = 0; out[used++] = 0; out[used++] = 1;
            memcpy(out + used, bytes + ps->offset, ps->bytes);
            used += ps->bytes;
        }
    } else {
        /* avcC: 6-byte header, SPS count/array, PPS count/array. */
        size_t pos = 5;
        for (int array = 0; array < 2; array++) {
            if (pos >= length) { free(out); return NULL; }
            unsigned count = bytes[pos++] & (array == 0 ? 0x1f : 0xff);
            for (unsigned i = 0; i < count; i++) {
                if (pos + 2 > length) { free(out); return NULL; }
                unsigned n = (bytes[pos] << 8) | bytes[pos + 1];
                pos += 2;
                if (pos + n > length) { free(out); return NULL; }
                out[used++] = 0; out[used++] = 0; out[used++] = 0; out[used++] = 1;
                memcpy(out + used, bytes + pos, n);
                used += n;
                pos += n;
            }
        }
    }
    *out_bytes = used;
    return out;
}

/* Length-prefixed sample -> Annex-B. Caller frees. */
static uint8_t *soft_annexb(const uint8_t *input, size_t bytes,
                            uint32_t length_size, size_t *out_bytes)
{
    /* Worst case every NAL grows by (4 - length_size); bound by input. */
    size_t capacity = bytes + bytes / (length_size + 1) * 4 + 16;
    uint8_t *out = malloc(capacity);
    if (!out) return NULL;
    size_t pos = 0, used = 0;
    while (pos + length_size <= bytes) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < length_size; i++)
            n = (n << 8) | input[pos + i];
        pos += length_size;
        if (!n || pos + n > bytes) { free(out); return NULL; }
        out[used++] = 0; out[used++] = 0; out[used++] = 0; out[used++] = 1;
        memcpy(out + used, input + pos, n);
        used += n;
        pos += n;
    }
    if (pos != bytes) { free(out); return NULL; }
    *out_bytes = used;
    return out;
}

static CVPixelBufferRef soft_pixel_buffer(struct soft_state *s,
                                          const struct plj110_soft_frame *frame)
{
    OSType format = s->full_range ?
        kCVPixelFormatType_420YpCbCr8BiPlanarFullRange :
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!empty) return NULL;
    const void *key = kCVPixelBufferIOSurfacePropertiesKey, *value = empty;
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, &key, &value, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(empty);
    if (!attrs) return NULL;
    CVPixelBufferRef pixel = NULL;
    OSStatus e = CVPixelBufferCreate(NULL, frame->width, frame->height,
                                     format, attrs, &pixel);
    CFRelease(attrs);
    if (e || !pixel) return NULL;
    if (CVPixelBufferLockBaseAddress(pixel, 0)) {
        CVPixelBufferRelease(pixel);
        return NULL;
    }
    /* Y plane copy, then interleave U/V into NV12 chroma. */
    uint8_t *dst_y = CVPixelBufferGetBaseAddressOfPlane(pixel, 0);
    size_t dst_y_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, 0);
    for (int32_t y = 0; y < frame->height; y++)
        memcpy(dst_y + y * dst_y_stride,
               frame->plane[0] + y * frame->stride[0], frame->width);
    uint8_t *dst_uv = CVPixelBufferGetBaseAddressOfPlane(pixel, 1);
    size_t dst_uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pixel, 1);
    int32_t chroma_w = frame->width / 2, chroma_h = frame->height / 2;
    for (int32_t y = 0; y < chroma_h; y++) {
        const uint8_t *u = frame->plane[1] + y * frame->stride[1];
        const uint8_t *v = frame->plane[2] + y * frame->stride[2];
        uint8_t *dst = dst_uv + y * dst_uv_stride;
        for (int32_t x = 0; x < chroma_w; x++) {
            dst[2 * x] = u[x];
            dst[2 * x + 1] = v[x];
        }
    }
    /* One-shot frame evidence: centre Y/U/V of the first emitted frames,
     * so a black feed can be split into decoder-black vs downstream. */
    if (s->frames_emitted < 8) {
        int32_t cx = frame->width / 2, cy = frame->height / 2;
        fprintf(stderr, "PLJ110 SOFTDEC: frame %llu %dx%d centre Y=%d U=%d V=%d\n",
                (unsigned long long)s->frames_emitted, frame->width, frame->height,
                frame->plane[0][cy * frame->stride[0] + cx],
                frame->plane[1][(cy / 2) * frame->stride[1] + cx / 2],
                frame->plane[2][(cy / 2) * frame->stride[2] + cx / 2]);
    }
    CVPixelBufferUnlockBaseAddress(pixel, 0);
    return pixel;
}

static OSStatus soft_emit(struct soft_state *s, struct soft_pending *pending,
                          OSStatus error, VTDecodeInfoFlags flags,
                          CVPixelBufferRef pixel)
{
    if (s->invalid || !s->session) return kVTInvalidSessionErr;
    s->emitting = true;
    OSStatus e = emit(s->session, pending->frame, error,
                      flags | (pending->deferred ? kVTDecodeInfo_Asynchronous : 0),
                      pixel);
    s->emitting = false;
    if (!e) s->frames_emitted++;
    return e;
}

/* Drain every picture the engine can currently produce. */
static OSStatus soft_collect(struct soft_state *s)
{
    for (;;) {
        struct plj110_soft_frame frame;
        int result = plj110_softdec_next(s->engine, &frame);
        if (result == 0) return noErr;
        if (result < 0) return kVTVideoDecoderBadDataErr;
        unsigned index = s->pending_count;
        for (unsigned i = 0; i < s->pending_count; i++)
            if (s->pending[i].token == frame.token) { index = i; break; }
        if (index == s->pending_count)
            return kVTVideoDecoderBadDataErr; /* unmatched picture: never guess */
        struct soft_pending pending = s->pending[index];
        s->pending[index] = s->pending[--s->pending_count];
        CVPixelBufferRef pixel = NULL;
        VTDecodeInfoFlags flags = 0;
        OSStatus error = noErr;
        if (pending.suppress) {
            flags = kVTDecodeInfo_FrameDropped;
        } else if (frame.bit_depth != 8 || frame.width != (int32_t)s->width ||
                   frame.height != (int32_t)s->height) {
            error = kVTVideoDecoderBadDataErr;
        } else {
            pixel = soft_pixel_buffer(s, &frame);
            if (!pixel) error = kVTAllocationFailedErr;
        }
        OSStatus emitted = soft_emit(s, &pending, error, flags, pixel);
        if (pixel) CVPixelBufferRelease(pixel);
        if (emitted) return emitted;
        if (s->invalid) return kVTInvalidSessionErr;
    }
}

static void soft_cancel(struct soft_state *s)
{
    s->invalid = true;
    s->session = NULL;
    if (s->engine) { plj110_softdec_destroy(s->engine); s->engine = NULL; }
    if (s->config_data) { CFRelease(s->config_data); s->config_data = NULL; }
    s->pending_count = 0;
}
static OSStatus soft_invalidate(Base object)
{
    struct soft_state *s = storage(object);
    if (!s->lock_initialized) return noErr;
    pthread_mutex_lock(&s->lock);
    soft_cancel(s);
    pthread_mutex_unlock(&s->lock);
    return noErr;
}
static void soft_finalize(Base object)
{
    struct soft_state *s = storage(object);
    (void)soft_invalidate(object);
    if (s->lock_initialized) {
        pthread_mutex_destroy(&s->lock);
        s->lock_initialized = false;
    }
}
static CFStringRef soft_debug(Base object)
{
    (void)object;
    return CFRetain(CFSTR("PLJ110 software decoder (libde265/OpenH264)"));
}
static OSStatus soft_copy_property(Base object, CFStringRef key,
                                   CFAllocatorRef allocator, void *out)
{
    (void)object; (void)allocator;
    if (!key || !out) return kVTParameterErr;
    *(CFTypeRef *)out = NULL;
    if (!CFEqual(key, using_hardware_key)) return kVTPropertyNotSupportedErr;
    *(CFTypeRef *)out = CFRetain(kCFBooleanFalse);
    return noErr;
}
static OSStatus soft_start(Base object, void *session,
                           CMVideoFormatDescriptionRef format)
{
    struct soft_state *s = storage(object);
    uint32_t length_size, width, height;
    Boolean full_range;
    CFDataRef data = soft_configuration(format, s->codec, &length_size,
                                        &width, &height, &full_range);
    if (!session || !data) return kVTVideoDecoderUnsupportedDataFormatErr;
    pthread_mutex_lock(&s->lock);
    OSStatus e = kVTVideoDecoderNotAvailableNowErr;
    if (s->invalid || s->session) { e = kVTInvalidSessionErr; goto done; }
    int32_t formats[] = { kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                          kCVPixelFormatType_420YpCbCr8BiPlanarFullRange };
    CFNumberRef nums[2] = {0};
    for (unsigned i = 0; i < 2; i++)
        nums[i] = CFNumberCreate(NULL, kCFNumberSInt32Type, &formats[i]);
    if (!nums[0] || !nums[1]) {
        for (unsigned i = 0; i < 2; i++) if (nums[i]) CFRelease(nums[i]);
        e = kVTAllocationFailedErr;
        goto done;
    }
    CFArrayRef list = CFArrayCreate(NULL, (const void **)nums, 2,
                                    &kCFTypeArrayCallBacks);
    for (unsigned i = 0; i < 2; i++) CFRelease(nums[i]);
    if (!list) { e = kVTAllocationFailedErr; goto done; }
    const void *key = kCVPixelBufferPixelFormatTypeKey, *value = list;
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, &key, &value, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(list);
    if (!attrs) { e = kVTAllocationFailedErr; goto done; }
    e = attributes(session, attrs);
    CFRelease(attrs);
    if (e) goto done;
    /* OpenH264 threaded decode segfaults with AU feeding (host-verified
     * 2.6.0); single-thread H.264 is ~13x realtime at 720x1280 on the
     * host, so cap it. HEVC uses worker threads. */
    int threads = s->codec == PLJ110_SOFT_HEVC ? PLJ110_SOFT_THREADS : 1;
    s->engine = plj110_softdec_create(s->codec, threads);
    if (!s->engine) { e = kVTAllocationFailedErr; goto done; }
    size_t ps_bytes = 0;
    uint8_t *ps = soft_parameter_sets(s->codec, data, &ps_bytes);
    if (!ps || plj110_softdec_push(s->engine, ps, ps_bytes, -1)) {
        free(ps);
        plj110_softdec_destroy(s->engine);
        s->engine = NULL;
        e = kVTVideoDecoderUnsupportedDataFormatErr;
        goto done;
    }
    free(ps);
    s->config_data = data;
    data = NULL;
    s->session = session;
    s->length_size = length_size;
    s->width = width;
    s->height = height;
    s->full_range = full_range;
    s->next_token = 1;
    s->pending_count = 0;
    fprintf(stderr, "PLJ110 SOFTDEC: session codec=%s %ux%u threads=%d "
            "UsingHardware=false\n",
            s->codec == PLJ110_SOFT_HEVC ? "hvc1" : "avc1",
            width, height, threads);
    e = noErr;
done:
    if (data) CFRelease(data);
    pthread_mutex_unlock(&s->lock);
    return e;
}
static Boolean soft_accept(Base object, CMVideoFormatDescriptionRef format)
{
    struct soft_state *s = storage(object);
    uint32_t length_size, width, height;
    Boolean full_range;
    CFDataRef data = soft_configuration(format, s->codec, &length_size,
                                        &width, &height, &full_range);
    pthread_mutex_lock(&s->lock);
    Boolean yes = !s->invalid && s->engine && s->config_data && data &&
                  CFEqual(data, s->config_data);
    pthread_mutex_unlock(&s->lock);
    if (data) CFRelease(data);
    return yes;
}
static OSStatus soft_decode(Base object, void *frame,
                            CMSampleBufferRef sample,
                            VTDecodeFrameFlags flags, VTDecodeInfoFlags *info)
{
    if (info) *info = 0;
    if (!sample || !frame || CMSampleBufferGetNumSamples(sample) != 1 ||
        !CMSampleBufferDataIsReady(sample))
        return kVTVideoDecoderUnsupportedDataFormatErr;
    CFRetain(object);
    struct soft_state *s = storage(object);
    pthread_mutex_lock(&s->lock);
    OSStatus e = kVTVideoDecoderBadDataErr;
    Boolean accepted = false;
    uint8_t *input = NULL, *annexb = NULL;
    if (s->invalid || !s->engine || !s->config_data) {
        e = kVTInvalidSessionErr;
        goto done;
    }
    if (s->emitting) { e = kVTVideoDecoderNotAvailableNowErr; goto done; }
    if (s->pending_count >= PLJ110_SOFT_MAX_PENDING) {
        e = soft_collect(s);
        if (e) goto done;
        if (s->pending_count >= PLJ110_SOFT_MAX_PENDING) {
            e = kVTVideoDecoderNotAvailableNowErr;
            goto done;
        }
    }
    uint32_t length_size, width, height;
    Boolean full_range;
    CFDataRef data = soft_configuration(
        CMSampleBufferGetFormatDescription(sample), s->codec,
        &length_size, &width, &height, &full_range);
    Boolean same = data && CFEqual(data, s->config_data);
    if (data) CFRelease(data);
    if (!same) { e = kVTVideoDecoderUnsupportedDataFormatErr; goto done; }
    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    size_t bytes = block ? CMBlockBufferGetDataLength(block) : 0;
    if (!bytes || bytes > PLJ110_HEVC_MAX_INPUT) goto done;
    input = malloc(bytes);
    if (!input) { e = kVTAllocationFailedErr; goto done; }
    e = CMBlockBufferCopyDataBytes(block, 0, bytes, input);
    if (e) goto done;
    size_t annexb_bytes = 0;
    annexb = soft_annexb(input, bytes, s->length_size, &annexb_bytes);
    if (!annexb) { e = kVTVideoDecoderBadDataErr; goto done; }
    int64_t token = s->next_token++;
    if (plj110_softdec_push(s->engine, annexb, annexb_bytes, token)) {
        e = kVTVideoDecoderBadDataErr;
        goto done;
    }
    s->pending[s->pending_count++] = (struct soft_pending){
        .token = token, .frame = frame,
        .suppress = !!(flags & kVTDecodeFrame_DoNotOutputFrame) };
    accepted = true;
    e = soft_collect(s);
    for (unsigned i = 0; i < s->pending_count; i++) {
        if (s->pending[i].token == token) {
            s->pending[i].deferred = true;
            if (info) *info |= kVTDecodeInfo_Asynchronous;
        }
    }
done:
    free(input);
    free(annexb);
    pthread_mutex_unlock(&s->lock);
    CFRelease(object);
    return accepted ? noErr : e;
}
static OSStatus soft_finish(Base object)
{
    CFRetain(object);
    struct soft_state *s = storage(object);
    pthread_mutex_lock(&s->lock);
    OSStatus e = noErr;
    if (s->invalid || !s->engine) e = kVTInvalidSessionErr;
    else if (s->emitting) e = kVTVideoDecoderNotAvailableNowErr;
    else {
        if (plj110_softdec_flush(s->engine)) e = kVTVideoDecoderBadDataErr;
        else e = soft_collect(s);
        /* Tokens the engine never produced (concealed/dropped pictures)
         * are retired as dropped, never left for VT to duplicate. */
        while (!e && s->pending_count && !s->invalid) {
            struct soft_pending pending = s->pending[0];
            s->pending[0] = s->pending[--s->pending_count];
            e = soft_emit(s, &pending, noErr, kVTDecodeInfo_FrameDropped, NULL);
        }
        fprintf(stderr, "PLJ110 SOFTDEC: finish codec=%s emitted=%llu\n",
                s->codec == PLJ110_SOFT_HEVC ? "hvc1" : "avc1",
                (unsigned long long)s->frames_emitted);
    }
    pthread_mutex_unlock(&s->lock);
    CFRelease(object);
    return e;
}
static const struct base_class soft_base = {
    .version = 1, .storage_size = sizeof(struct soft_state),
    .invalidate = soft_invalidate, .finalize = soft_finalize,
    .debug = soft_debug, .copy_property = soft_copy_property,
    .set_property = set_property
};
static const struct decoder_class soft_decoder = {
    .version = 2, .start = soft_start, .decode = soft_decode,
    .supported = supported, .accept = soft_accept, .finish = soft_finish
};
static const struct vtable soft_table = {
    .base = &soft_base, .decoder = &soft_decoder
};
static OSStatus soft_factory(void *identifier, CFAllocatorRef allocator,
                             Base *out)
{
    if (!out) return kVTParameterErr;
    *out = NULL;
    /* identifier is "<implementation>.<codec>" per VTRegisterVideoDecoderWithInfo. */
    enum plj110_soft_codec codec = PLJ110_SOFT_HEVC;
    if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID() &&
        CFStringHasSuffix(identifier, CFSTR(".avc1")))
        codec = PLJ110_SOFT_H264;
    OSStatus e = create_object(allocator, &soft_table, class_id(), out);
    if (e) return e;
    struct soft_state *s = storage(*out);
    memset(s, 0, sizeof(*s));
    s->codec = codec;
    pthread_mutexattr_t attr;
    int err = pthread_mutexattr_init(&attr);
    if (!err) {
        err = pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        if (!err) err = pthread_mutex_init(&s->lock, &attr);
        pthread_mutexattr_destroy(&attr);
    }
    if (err) {
        CFRelease(*out);
        *out = NULL;
        return kVTAllocationFailedErr;
    }
    s->lock_initialized = true;
    return noErr;
}

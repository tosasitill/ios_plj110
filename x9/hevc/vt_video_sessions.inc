/* Real VT dispatch -> clone-owned native codec. Firmware keeps references;
 * this file holds only VT frame identities and their metadata descriptions.
 * Temporal processing permits deferred display-order output. Without it we
 * synchronously drain before returning, as VT requires. A drain MUST retain
 * the codec DPB/parameter sets (see session_ops contract), not recreate IDRs.
 * Header-derived POC checks the actual RECEIVE order of ORIGINAL tokens; it
 * never sorts, chooses the next output or supplies software references.
 * No worker or successful ACK-as-frame.
 */
static OSStatus codec_error(int e)
{
    if (e == ENOMEM) return kVTAllocationFailedErr;
    if (e == EINVAL || e == ENOTSUP || e == E2BIG || e == EMSGSIZE)
        return kVTVideoDecoderBadDataErr;
    return kVTVideoDecoderNotAvailableNowErr;
}
static uint64_t video_clock_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static unsigned pending_index(struct state *s, uint64_t token)
{
    unsigned i = 0;
    while (i < s->pending_count && s->pending[i].token != token) i++;
    return i;
}
static OSStatus video_hdr_sources_next(struct state *s,
    const struct plj110_hevc_hdr_sequence *prospective, const struct plj110_hevc_hdr *original,
    struct hdr_source_history *out)
{
    struct hdr_source_history next = prospective->clvs == s->hdr_sequence.clvs ?
        s->hdr_sources : (struct hdr_source_history){0};
    if (original->light_present) {
        if (next.light_seen) {
            if (memcmp(next.light,original->light,4)) next.light_mixed = true;
        } else { memcpy(next.light,original->light,4); next.light_seen = true; }
    }
    /* The exact CM/SEI policy applies to accepted original sources of THIS
     * CLVS, not only frames still pending. Differing CM-only values remain
     * legal until a CLVS-wide SEI actually arrives and conflicts with them. */
    if (prospective->hdr.light_present && (next.light_mixed ||
        (next.light_seen && memcmp(next.light,prospective->hdr.light,4))))
        return kVTVideoDecoderBadDataErr;
    *out = next; return noErr;
}
static OSStatus video_hdr_prepare_pending(struct state *s,
    const struct plj110_hevc_hdr_sequence *prospective, CMVideoFormatDescriptionRef *replacements)
{
    /* Late CLLI is CLVS-wide (D.3.35), unlike arbitrary later picture metadata.
     * Allocate immutable replacements for ORIGINAL tokens in the same CLVS.
     * Preserve each token's non-HDR extensions and agreeing container HDR;
     * never touch another CLVS or any borrowed/emitted pixel. Neither state
     * nor pending changes before SUBMIT. */
    if (prospective->clvs != s->hdr_sequence.clvs || s->hdr_sequence.hdr.light_present ||
        !prospective->hdr.light_present) return noErr;
    for (unsigned i = 0; i < s->pending_count; i++) {
        if (s->pending[i].hdr_clvs != prospective->clvs) continue;
        OSStatus e = plj110_hevc_copy_hdr_description(s->pending[i].description,
            &prospective->hdr,&replacements[i]);
        if (e) return e; /* caller frees the whole unpublished plan */
    }
    return noErr;
}
static struct pending_frame pending_take(struct state *s, unsigned i)
{
    struct pending_frame f = s->pending[i];
    s->pending[i] = s->pending[--s->pending_count];
    memset(&s->pending[s->pending_count], 0, sizeof(s->pending[0]));
    return f;
}
static OSStatus video_emit(struct state *s, const struct pending_frame *f,
                          OSStatus error, VTDecodeInfoFlags flags, CVPixelBufferRef pixel)
{
    if (s->invalid || !s->session) return kVTInvalidSessionErr;
    s->emitting = true;
    OSStatus e = emit(s->session, f->frame, error,
                     flags | (f->deferred ? kVTDecodeInfo_Asynchronous : 0), pixel);
    s->emitting = false;
    return e;
}
static void video_fault(struct state *s, OSStatus error)
{
    /* Once input was accepted, this decoder owns its completion, including
     * errors. Retire each token before emitting, never return an error that
     * would cause VT's duct to emit the same accepted current frame again. */
    if (s->fd >= 0) { close(s->fd); s->fd = -1; }
    s->native_session = 0;
    memset(&s->hdr_sequence,0,sizeof(s->hdr_sequence));
    memset(&s->poc_sequence,0,sizeof(s->poc_sequence));
    s->last_output_clvs = 0; s->last_output_poc = 0;
    memset(&s->hdr_sources,0,sizeof(s->hdr_sources));
    while (s->pending_count && !s->invalid) {
        struct pending_frame f = pending_take(s, 0);
        OSStatus e = video_emit(s, &f, error, 0, NULL);
        CFRelease(f.description);
        if (e) { video_cancel(s); break; }
    }
}
/* PEEK names its ORIGINAL token, even when a later input caused display
 * output. Validate the returned result/order, then ACK host delivery BEFORE
 * mutating VT pending/order state or emitting the immutable CM description. */
static int video_receive(struct state *s, uint32_t wait_ms, OSStatus *error)
{
    size_t bytes = (size_t)s->config.width * s->config.height * 3 /
                   (s->config.bit_depth == 10 ? 1u : 2u);
    uint8_t *raw = malloc(bytes);
    if (!raw) { *error = kVTAllocationFailedErr; return ENOMEM; }
    struct plj110_vdec_output r = { .version = PLJ110_VDEC_VERSION, .deadline_ms = wait_ms,
        .generation = s->generation, .session = s->native_session,
        .output_address = (uint64_t)(uintptr_t)raw, .output_capacity = (uint32_t)bytes };
    if (ioctl(s->fd, PLJ110_VDEC_SESSION_PEEK, &r)) {
        int e = errno; free(raw); *error = codec_error(e); return e;
    }
    unsigned i = pending_index(s, r.token);
    if (!r.token || !r.completion || r.reserved || i == s->pending_count ||
        (r.result_flags & ~PLJ110_VDEC_OUTPUT_DROPPED) || (r.flags & ~PLJ110_VDEC_FULL_RANGE) ||
        (!(r.result_flags & PLJ110_VDEC_OUTPUT_DROPPED) && (r.output_bytes != bytes ||
         r.width != s->config.width || r.height != s->config.height ||
         r.format != (s->config.bit_depth == 10 ? PLJ110_VDEC_P010 : PLJ110_VDEC_NV12)))) {
        free(raw); *error = kVTVideoDecoderBadDataErr; return EIO;
    }
    /* Correlated pixels, not accepted input, offered FB or DROPPED retirement,
     * supply the output-order observation. A derived PicOutputFlag0 (raw
     * output flag0 OR RASL with associated-IRAP NoRaslOutputFlag1) is suppressed
     * only AFTER a real terminal provider output; it never authorizes
     * slice freeing or fabrication of a dropped completion. A caller's
     * DoNotOutputFrame suppresses VT rendering, not this physical observation.
     * Within one CLVS, 8.3.1/C.5.2 require strictly increasing output POC;
     * old-CLVS pixels cannot follow a newer CLVS. No timestamp/PTS guessing. */
    const struct pending_frame *observed = &s->pending[i];
    Boolean ordered = !(r.result_flags & PLJ110_VDEC_OUTPUT_DROPPED) && observed->pic_output_flag;
    if (ordered) {
        if (observed->hdr_clvs < s->last_output_clvs ||
            (observed->hdr_clvs == s->last_output_clvs && observed->poc <= s->last_output_poc)) {
            free(raw); *error = kVTVideoDecoderBadDataErr; return EIO;
        }
    }
    struct plj110_vdec_output_ack ack = { .version = PLJ110_VDEC_VERSION,
        .generation = s->generation, .session = s->native_session,
        .token = r.token, .completion = r.completion };
    if (ioctl(s->fd, PLJ110_VDEC_SESSION_ACK, &ack)) {
        int e = errno; free(raw); *error = codec_error(e); return e;
    }
    /* ACK has no generic output copyout. A failed validation/ACK leaves VT
     * token/order/HDR state unchanged; fault/close owns eventual cancellation.
     * The kernel releases only its already CPU-owned frame, not physical DMA. */
    if (ordered) {
        s->last_output_clvs = observed->hdr_clvs; s->last_output_poc = observed->poc;
    }
    struct pending_frame f = pending_take(s, i);
    CVPixelBufferRef pixel = NULL;
    OSStatus result = noErr;
    VTDecodeInfoFlags flags = 0;
    if ((r.result_flags & PLJ110_VDEC_OUTPUT_DROPPED) || f.suppress || !f.pic_output_flag)
        flags = kVTDecodeInfo_FrameDropped;
    else {
        struct plj110_vdec_picture picture = { .width = r.width, .height = r.height,
            .format = r.format, .flags = r.flags, .output_bytes = r.output_bytes };
        result = pixel_buffer(&picture, raw, f.description, &pixel);
    }
    free(raw);
    OSStatus emitted = video_emit(s, &f, result, flags, pixel);
    if (pixel) CVPixelBufferRelease(pixel);
    CFRelease(f.description);
    *error = emitted;
    return emitted ? EIO : 0;
}
static OSStatus video_collect(struct state *s, Boolean drain)
{
    if (s->invalid || s->fd < 0) return kVTInvalidSessionErr;
    if (drain) {
        struct plj110_vdec_session r = { .version = PLJ110_VDEC_VERSION,
            .generation = s->generation, .session = s->native_session };
        if (ioctl(s->fd, PLJ110_VDEC_SESSION_DRAIN, &r)) return codec_error(errno);
    }
    uint64_t now = video_clock_ms(), deadline = now + 5000;
    if (!now) return kVTVideoDecoderNotAvailableNowErr;
    /* At most max_pending outputs + the final ENODATA. Total RECEIVE wait
     * is bounded to5s, not5s per frame. DRAIN itself has its own5s bound. */
    for (unsigned n = 0; n <= s->max_pending && !s->invalid; n++) {
        uint32_t wait = 0;
        if (drain) {
            now = video_clock_ms();
            if (!now || now >= deadline) return kVTVideoDecoderNotAvailableNowErr;
            wait = (uint32_t)(deadline - now);
        }
        OSStatus error = noErr;
        int e = video_receive(s, wait, &error);
        if (e == ENODATA) return drain && !s->pending_count ? noErr : kVTVideoDecoderBadDataErr;
        if (e == EAGAIN) return drain ? kVTVideoDecoderNotAvailableNowErr : noErr;
        if (e) return error;
    }
    return s->invalid ? kVTInvalidSessionErr : kVTVideoDecoderBadDataErr;
}
static OSStatus decode_frame(Base object, void *frame, CMSampleBufferRef sample,
                            VTDecodeFrameFlags flags, VTDecodeInfoFlags *info)
{
    if (info) *info = 0;
    if (!sample || !frame || CMSampleBufferGetNumSamples(sample) != 1 ||
        !CMSampleBufferDataIsReady(sample)) return kVTVideoDecoderUnsupportedDataFormatErr;
    /* Hold our CM object across synchronous callback invalidation/release. */
    CFRetain(object);
    struct state *s = storage(object);
    pthread_mutex_lock(&s->lock);
    uint8_t *input = NULL;
    CMVideoFormatDescriptionRef snapshot = NULL;
    CMVideoFormatDescriptionRef replacements[PLJ110_VDEC_MAX_PENDING] = {0};
    uint64_t token = 0;
    Boolean accepted = false;
    OSStatus e = kVTVideoDecoderBadDataErr;
    if (s->invalid || s->fd < 0 || !s->hvcc) { e = kVTInvalidSessionErr; goto done; }
    if (s->emitting) {
        e = kVTVideoDecoderNotAvailableNowErr; goto done;
    }
    if (s->pending_count >= s->max_pending) {
        e = video_collect(s, false);
        if (e) { if (!s->invalid) video_fault(s, e); goto done; }
        if (s->invalid) { e = kVTInvalidSessionErr; goto done; }
        if (s->pending_count >= s->max_pending) {
            e = kVTVideoDecoderNotAvailableNowErr; goto done;
        }
    }
    struct plj110_hevc_config c;
    CMVideoFormatDescriptionRef description = CMSampleBufferGetFormatDescription(sample);
    CFDataRef data = configuration(description, &c);
    if (!data || !CFEqual(data, s->hvcc)) { e = kVTVideoDecoderUnsupportedDataFormatErr; goto done; }
    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    size_t bytes = block ? CMBlockBufferGetDataLength(block) : 0;
    if (!bytes || bytes > PLJ110_HEVC_MAX_INPUT) goto done;
    input = malloc(bytes);
    if (!input) { e = kVTAllocationFailedErr; goto done; }
    e = CMBlockBufferCopyDataBytes(block, 0, bytes, input);
    if (e) goto done;
    struct plj110_hevc_au_metadata metadata;
    struct plj110_hevc_hdr_sequence prospective;
    struct plj110_hevc_poc_sequence prospective_poc;
    struct plj110_hevc_poc_picture picture_poc;
    int gate = plj110_hevc_sample_metadata(&s->config,CFDataGetBytePtr(s->hvcc),
        (size_t)CFDataGetLength(s->hvcc),input,bytes,&metadata);
    /* F.14.3.8 alpha persistence/cancel is in OUTPUT order, not this SUBMIT
     * sequence. Until real AUX_ALPHA/primary association and its output
     * consumer exist, refuse resolved alpha before token/native mutation. */
    if (!gate && metadata.alpha.present) gate = ENOTSUP;
    if (!gate) gate = plj110_hevc_hdr_sequence_next(&s->hdr_sequence,&metadata,&prospective);
    /* D.3.40 persistence/cancel follows ORIGINAL picture output order. Consult
     * the actual selected SPS and prospective CLVS SEI147 for mandatory ignore
     * cases; otherwise do not silently drop CCV or commit it as SUBMIT state. */
    if (!gate && metadata.ccv.present) {
        struct plj110_hevc_vui vui;
        uint32_t applicable = 0;
        gate = plj110_hevc_sample_vui(&s->config,CFDataGetBytePtr(s->hvcc),
            (size_t)CFDataGetLength(s->hvcc),input,bytes,&vui);
        if (!gate) gate = plj110_hevc_ccv_applicability(&vui,&prospective.hdr,&applicable);
        if (!gate && applicable) gate = ENOTSUP;
    }
    if (!gate) gate = plj110_hevc_poc_sequence_next(&s->poc_sequence,&metadata,&prospective_poc,&picture_poc);
    if (!gate && picture_poc.clvs != prospective.clvs) gate = EINVAL;
    if (gate) { e = codec_error(gate); goto done; }
    struct plj110_hevc_hdr original_hdr;
    struct hdr_source_history prospective_sources;
    e = plj110_hevc_read_hdr_description(description,&original_hdr);
    if (!e) e = video_hdr_sources_next(s,&prospective,&original_hdr,&prospective_sources);
    if (e) goto done;
    /* Allocation and cross-source conflicts are resolved BEFORE SUBMIT. No
     * accepted token can be lost due to a later metadata allocation failure.
     * Container values stay picture-local; they never become SEI state. */
    e = plj110_hevc_copy_hdr_description(description,&prospective.hdr,&snapshot);
    if (!e) e = video_hdr_prepare_pending(s,&prospective,replacements);
    if (e) goto done;
    if (s->next_token == UINT64_MAX) { e = kVTVideoDecoderNotAvailableNowErr; goto done; }
    token = ++s->next_token;
    struct plj110_vdec_submit r = { .version = PLJ110_VDEC_VERSION, .generation = s->generation,
        .session = s->native_session, .input_address = (uint64_t)(uintptr_t)input,
        .input_bytes = (uint32_t)bytes, .token = token };
    if (ioctl(s->fd, PLJ110_VDEC_SESSION_SUBMIT, &r)) {
        int error = errno;
        e = codec_error(error);
        if (error == EIO || error == ETIMEDOUT || error == ENXIO || error == ESTALE)
            video_fault(s, e);
        goto done; /* kernel/provider did NOT accept this current input */
    }
    s->hdr_sequence = prospective; /* provider accepted; not an ACK-as-frame */
    s->poc_sequence = prospective_poc;
    s->hdr_sources = prospective_sources;
    for (unsigned i = 0; i < s->pending_count; i++) {
        if (!replacements[i]) continue;
        CFRelease(s->pending[i].description); s->pending[i].description = replacements[i];
        replacements[i] = NULL;
    }
    s->pending[s->pending_count++] = (struct pending_frame){ .token = token,
        .hdr_clvs = prospective.clvs, .poc = picture_poc.value,
        .pic_output_flag = picture_poc.pic_output_flag, .frame = frame,
        .description = snapshot,
        .suppress = !!(flags & kVTDecodeFrame_DoNotOutputFrame) };
    snapshot = NULL; /* ownership transferred to this ORIGINAL token */
    accepted = true;
    /* EnableAsync permits, but never requires, background decompression.
     * Only EnableTemporal permits indefinite display-order deferral. */
    e = video_collect(s, !(flags & kVTDecodeFrame_EnableTemporalProcessing));
    if (e && !s->invalid) video_fault(s, e);
    unsigned i = pending_index(s, token);
    if (i < s->pending_count) {
        s->pending[i].deferred = true;
        if (info) *info |= kVTDecodeInfo_Asynchronous;
    }
done:
    if (snapshot) CFRelease(snapshot);
    for (unsigned i = 0; i < PLJ110_VDEC_MAX_PENDING; i++)
        if (replacements[i]) CFRelease(replacements[i]);
    free(input);
    pthread_mutex_unlock(&s->lock);
    CFRelease(object);
    /* Accepted input has been emitted, retained, failed explicitly, or
     * canceled by invalidate. VT must not manufacture a duplicate callback. */
    return accepted ? noErr : e;
}
static OSStatus finish(Base object)
{
    CFRetain(object);
    struct state *s = storage(object);
    pthread_mutex_lock(&s->lock);
    OSStatus e = s->emitting ? kVTVideoDecoderNotAvailableNowErr : video_collect(s, true);
    if (e && !s->invalid && !s->emitting) video_fault(s, e);
    pthread_mutex_unlock(&s->lock);
    CFRelease(object);
    return e;
}

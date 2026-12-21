/* See vt_soft_engine.h. Engine glue only; VT session handling lives in
 * vt_soft_sessions.inc, included by vt_decoder.c. */
#include "vt_soft_engine.h"
#include <stdlib.h>
#include <string.h>
#include "libde265/de265.h"
#include "codec/api/wels/codec_api.h"

struct plj110_softdec {
    enum plj110_soft_codec codec;
    /* HEVC */
    de265_decoder_context *hevc;
    const de265_image *hevc_image;
    int hevc_flushed;
    /* H.264: OpenH264 emits at most one picture per DecodeFrame2 call, so
     * push() decodes immediately and queues the result for next(). */
    ISVCDecoder *h264;
    int h264_have_frame;
    int h264_flushed;
    unsigned char *h264_dst[3];
    SBufferInfo h264_info;
    struct plj110_soft_frame queued;
};

plj110_softdec *plj110_softdec_create(enum plj110_soft_codec codec, int threads)
{
    if (threads < 1) threads = 1;
    if (threads > 8) threads = 8;
    plj110_softdec *dec = (plj110_softdec *)calloc(1, sizeof(*dec));
    if (!dec) return NULL;
    dec->codec = codec;
    if (codec == PLJ110_SOFT_HEVC) {
        dec->hevc = de265_new_decoder();
        if (!dec->hevc) { free(dec); return NULL; }
        /* Worker threads in addition to the calling thread. A failure to
         * start workers degrades to single-threaded decode, not to no
         * decode: correctness first, speed second. */
        if (threads > 1)
            (void)de265_start_worker_threads(dec->hevc, threads - 1);
        /* Faulty pictures are reported, not silently dropped: the VT layer
         * must retire every accepted token exactly once. */
        de265_set_parameter_bool(dec->hevc,
            DE265_DECODER_PARAM_SUPPRESS_FAULTY_PICTURES, 0);
    } else {
        if (WelsCreateDecoder(&dec->h264) || !dec->h264) { free(dec); return NULL; }
        /* Setting a thread count of 1 breaks OpenH264 2.6.0 output
         * (verified on host: zero pictures, PrefetchPic errors); only
         * request threading when actually wanted. */
        if (threads > 1) {
            int32_t thread_count = threads > 3 ? 3 : threads;
            dec->h264->SetOption(DECODER_OPTION_NUM_OF_THREADS, &thread_count);
        }
        SDecodingParam param;
        memset(&param, 0, sizeof(param));
        param.uiTargetDqLayer = 0xff;
        param.eEcActiveIdc = ERROR_CON_SLICE_COPY;
        param.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
        if (dec->h264->Initialize(&param)) {
            WelsDestroyDecoder(dec->h264);
            free(dec);
            return NULL;
        }
    }
    return dec;
}

void plj110_softdec_destroy(plj110_softdec *dec)
{
    if (!dec) return;
    if (dec->hevc) de265_free_decoder(dec->hevc);
    if (dec->h264) {
        dec->h264->Uninitialize();
        WelsDestroyDecoder(dec->h264);
    }
    free(dec);
}

int plj110_softdec_push(plj110_softdec *dec, const uint8_t *annexb,
                        size_t bytes, int64_t token)
{
    if (!dec || !annexb || !bytes) return -1;
    if (dec->codec == PLJ110_SOFT_HEVC) {
        de265_error err = de265_push_data(dec->hevc, annexb, (int)bytes,
                                          (de265_PTS)token, NULL);
        if (err != DE265_OK) return -1;
        de265_push_end_of_frame(dec->hevc);
        return 0;
    }
    /* OpenH264 wants whole access units for threaded decode and carries
     * the timestamp in/out through SBufferInfo. */
    dec->h264_dst[0] = dec->h264_dst[1] = dec->h264_dst[2] = NULL;
    memset(&dec->h264_info, 0, sizeof(dec->h264_info));
    dec->h264_info.uiInBsTimeStamp = (long long)token;
    DECODING_STATE state = dec->h264->DecodeFrame2(
        annexb, (int)bytes, dec->h264_dst, &dec->h264_info);
    if (state != dsErrorFree && state != dsFramePending &&
        !(state & dsDataErrorConcealed) && !(state & dsRefLost))
        return -1;
    if (dec->h264_info.iBufferStatus == 1) {
        const SSysMEMBuffer &sys = dec->h264_info.UsrData.sSystemBuffer;
        dec->queued.token = (int64_t)dec->h264_info.uiOutYuvTimeStamp;
        dec->queued.width = sys.iWidth;
        dec->queued.height = sys.iHeight;
        dec->queued.bit_depth = 8;
        for (int i = 0; i < 3; i++) {
            dec->queued.plane[i] = dec->h264_info.pDst[i] ?
                dec->h264_info.pDst[i] : dec->h264_dst[i];
            dec->queued.stride[i] = sys.iStride[i < 2 ? i : 1];
        }
        dec->h264_have_frame = 1;
    }
    return 0;
}

int plj110_softdec_flush(plj110_softdec *dec)
{
    if (!dec) return -1;
    if (dec->codec == PLJ110_SOFT_HEVC) {
        dec->hevc_flushed = 1;
        return de265_flush_data(dec->hevc) == DE265_OK ? 0 : -1;
    }
    dec->h264_flushed = 1;
    /* OpenH264 only releases the reorder tail after an explicit
     * end-of-stream DecodeFrame2(NULL, 0); FlushFrame alone is a no-op
     * (verified on host: 296/300 pictures without it). */
    dec->h264_dst[0] = dec->h264_dst[1] = dec->h264_dst[2] = NULL;
    memset(&dec->h264_info, 0, sizeof(dec->h264_info));
    dec->h264->DecodeFrame2(NULL, 0, dec->h264_dst, &dec->h264_info);
    if (dec->h264_info.iBufferStatus == 1 && !dec->h264_have_frame) {
        const SSysMEMBuffer &sys = dec->h264_info.UsrData.sSystemBuffer;
        dec->queued.token = (int64_t)dec->h264_info.uiOutYuvTimeStamp;
        dec->queued.width = sys.iWidth;
        dec->queued.height = sys.iHeight;
        dec->queued.bit_depth = 8;
        for (int i = 0; i < 3; i++) {
            dec->queued.plane[i] = dec->h264_info.pDst[i] ?
                dec->h264_info.pDst[i] : dec->h264_dst[i];
            dec->queued.stride[i] = sys.iStride[i < 2 ? i : 1];
        }
        dec->h264_have_frame = 1;
    }
    return 0;
}

int plj110_softdec_next(plj110_softdec *dec, struct plj110_soft_frame *frame)
{
    if (!dec || !frame) return -1;
    if (dec->codec == PLJ110_SOFT_H264) {
        if (dec->h264_have_frame) {
            *frame = dec->queued;
            dec->h264_have_frame = 0;
            return 1;
        }
        if (dec->h264_flushed) {
            /* FlushFrame may need several calls before the first buffered
             * picture appears (verified on host: remaining=3, first call
             * empty). Loop while the decoder says pictures remain. */
            for (int attempt = 0; attempt < 64; attempt++) {
            int remaining = 0;
            dec->h264->GetOption(
                DECODER_OPTION_NUM_OF_FRAMES_REMAINING_IN_BUFFER, &remaining);
            if (remaining <= 0) return 0;
            dec->h264_dst[0] = dec->h264_dst[1] = dec->h264_dst[2] = NULL;
            memset(&dec->h264_info, 0, sizeof(dec->h264_info));
            DECODING_STATE state = dec->h264->FlushFrame(dec->h264_dst,
                                                         &dec->h264_info);
            if (state == dsErrorFree && dec->h264_info.iBufferStatus == 1) {
                const SSysMEMBuffer &sys = dec->h264_info.UsrData.sSystemBuffer;
                frame->token = (int64_t)dec->h264_info.uiOutYuvTimeStamp;
                frame->width = sys.iWidth;
                frame->height = sys.iHeight;
                frame->bit_depth = 8;
                for (int i = 0; i < 3; i++) {
                    frame->plane[i] = dec->h264_info.pDst[i] ?
                        dec->h264_info.pDst[i] : dec->h264_dst[i];
                    frame->stride[i] = sys.iStride[i < 2 ? i : 1];
                }
                return 1;
            }
            }
        }
        return 0;
    }
    /* HEVC: drive the decoder until a picture is available or it asks for
     * more input. The guard bounds pathological more=1 loops. */
    for (int guard = 0; guard < 10000; guard++) {
        const de265_image *image = de265_get_next_picture(dec->hevc);
        if (image) {
            dec->hevc_image = image;
            frame->token = (int64_t)de265_get_image_PTS(image);
            frame->width = de265_get_image_width(image, 0);
            frame->height = de265_get_image_height(image, 0);
            frame->bit_depth = de265_get_bits_per_pixel(image, 0);
            for (int i = 0; i < 3; i++) {
                int stride = 0;
                frame->plane[i] = de265_get_image_plane(image, i, &stride);
                frame->stride[i] = stride;
            }
            if (de265_get_chroma_format(image) != de265_chroma_420 ||
                !frame->plane[0] || !frame->plane[1] || !frame->plane[2])
                return -1;
            return 1;
        }
        int more = 0;
        de265_error err = de265_decode(dec->hevc, &more);
        if (err == DE265_ERROR_WAITING_FOR_INPUT_DATA) return 0;
        /* Warnings (>=1000) are non-fatal; errors below that are not. */
        if (err != DE265_OK && err < 1000) return -1;
        if (!more && !dec->hevc_flushed) return 0;
        if (!more && dec->hevc_flushed) {
            /* One last check after the final decode call. */
            image = de265_get_next_picture(dec->hevc);
            if (!image) return 0;
            dec->hevc_image = image;
            frame->token = (int64_t)de265_get_image_PTS(image);
            frame->width = de265_get_image_width(image, 0);
            frame->height = de265_get_image_height(image, 0);
            frame->bit_depth = de265_get_bits_per_pixel(image, 0);
            for (int i = 0; i < 3; i++) {
                int stride = 0;
                frame->plane[i] = de265_get_image_plane(image, i, &stride);
                frame->stride[i] = stride;
            }
            return 1;
        }
    }
    return -1;
}

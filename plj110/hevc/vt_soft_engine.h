/* Real software video decode engines behind a narrow C interface.
 *
 * HEVC: libde265 1.0.15 (LGPL-3.0-or-later, struktur AG).
 * H.264: OpenH264 2.6.0 (BSD-2-Clause, Cisco).
 * Sources are pinned by URL+SHA256 in build.py and fetched into .local;
 * they are not vendored in git. This wrapper is the only file that knows
 * either engine's API. It performs actual decoding: no stub frames, no
 * synthetic pixels. Output is planar YUV 4:2:0 in display order; the
 * caller's token is carried through each engine's PTS channel so B-frame
 * reordering cannot mislabel a picture.
 */
#ifndef PLJ110_HEVC_VT_SOFT_ENGINE_H
#define PLJ110_HEVC_VT_SOFT_ENGINE_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

enum plj110_soft_codec {
    PLJ110_SOFT_HEVC = 0,
    PLJ110_SOFT_H264 = 1,
};

struct plj110_soft_frame {
    int64_t token;              /* caller token of the picture shown */
    int32_t width, height;
    int32_t bit_depth;          /* 8 or 10 */
    const uint8_t *plane[3];    /* Y, U, V; borrowed until next call */
    int32_t stride[3];          /* bytes per row */
};

typedef struct plj110_softdec plj110_softdec;

/* threads: total decode threads including the calling thread (1..8). */
plj110_softdec *plj110_softdec_create(enum plj110_soft_codec codec, int threads);
void plj110_softdec_destroy(plj110_softdec *dec);

/* Push one access unit in Annex-B form (start codes included). Parameter
 * sets may be included in-band or pushed as their own unit with token -1.
 * Returns 0 on acceptance, -1 on a hard engine error. */
int plj110_softdec_push(plj110_softdec *dec, const uint8_t *annexb,
                        size_t bytes, int64_t token);

/* Signal end of stream; remaining pictures become available via next(). */
int plj110_softdec_flush(plj110_softdec *dec);

/* 1 = frame filled, 0 = need more input, -1 = hard error. Plane pointers
 * stay valid until the next push/flush/next/destroy on this decoder. */
int plj110_softdec_next(plj110_softdec *dec, struct plj110_soft_frame *frame);

#ifdef __cplusplus
}
#endif
#endif

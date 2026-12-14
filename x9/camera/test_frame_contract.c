/* RAW10 v2 header arithmetic only. No device, image payload, or capture. */
#include "camera_frame.h"
#include <assert.h>
#include <stdio.h>

struct mode {
    uint32_t sensor, width, height, bayer, line_ns, min_lines, max_lines, margin, min_exp;
};
/* From sweet_x9_camera.c: sensors[] and x9_camera_deliver(). */
static const struct mode modes[] = {
    {1,4096,3072,3,4415,7546,65532,48,6},
    {2,3264,2448,0,4361,7642,65530,48,16},
    {3,4096,3072,1,5200,6408,65535,24,4},
    {4,4096,3072,1,8538,3888,65532,56,8},
};

static void check(const struct mode *m)
{
    struct hakios_camera_frame peek = {
        .header_bytes=sizeof(peek), .format=1,
        .sensor=m->sensor, .width=m->width, .height=m->height, .bayer=m->bayer,
        .stride=(m->width/4*5+63)&~63u, .black=64, .gain=1024, .gain_unity=1024,
        .gain_max=65536, .exposure_lines=m->min_exp, .line_ns=m->line_ns,
        .frame_lines=m->min_lines, .frame_lines_min=m->min_lines, .frame_lines_max=m->max_lines,
        .margin=m->margin, .focus=HAKIOS_CAMERA_NO_FOCUS, .timing_flags=HAKIOS_CAMERA_TIMING_SOF,
        .sequence=7, .sof_time_lo=100, .time=110,
    };
    memcpy(peek.magic, HAKIOS_CAMERA_MAGIC, sizeof(peek.magic));
    assert(x9_camera_valid_frame(&peek, m->sensor));
    size_t bytes = sizeof(peek) + (size_t)peek.stride * peek.height;
    struct hakios_camera_frame f = peek;
#define ACCEPT(seq, sof, done) x9_camera_valid_packet(&f, &peek, m->sensor, bytes, seq, sof, done)
    /* A non-consuming peek may be read back exactly. After a lens change,
     * sequence numbering restarts but the last output clocks still apply. */
    assert(ACCEPT(0, 0, 0));
    assert(ACCEPT(0, 99, 109));
    assert(!ACCEPT(0, 100, 109));
    assert(!ACCEPT(0, 99, 110));
    assert(!ACCEPT(7, 0, 0));
    assert(!x9_camera_valid_packet(&f, &peek, m->sensor, bytes - 1, 0, 0, 0));
    f.sequence = 6;
    assert(!ACCEPT(0, 0, 0));
    f = peek; f.time++;
    assert(!ACCEPT(0, 0, 0));
    f = peek; f.sof_time_lo++;
    assert(!ACCEPT(0, 0, 0));
    f = peek; f.gain++;
    assert(!ACCEPT(0, 0, 0));
    /* A writer may advance while the reader allocates a buffer. Gaps are
     * legal, but neither SOF nor DONE may repeat or move backwards. */
    f = peek; f.sequence = 10; f.time = 130;
    assert(!ACCEPT(0, 0, 0));
    f.sof_time_lo = 105; f.time = 109;
    assert(!ACCEPT(0, 0, 0));
    f.sof_time_lo = 120; f.time = 130;
    assert(ACCEPT(0, 0, 0));
    assert(ACCEPT(9, 119, 129));
    assert(!ACCEPT(10, 119, 129));
    assert(!ACCEPT(9, 120, 129));
    assert(!ACCEPT(9, 119, 130));
    f.reserved[0] = 1;
    assert(!ACCEPT(0, 0, 0));
#undef ACCEPT
}

int main(void)
{
    for (size_t i=0; i<sizeof(modes)/sizeof(modes[0]); i++) check(&modes[i]);
    puts("RAW10 v2: four profile header, peek and continuity checks passed (host only)");
    return 0;
}

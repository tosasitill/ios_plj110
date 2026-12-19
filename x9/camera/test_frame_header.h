/* Test-only RAW10 v2 profiles. No camera I/O. */
#pragma once
#include "camera_frame.h"

struct mode {
    uint32_t sensor, width, height, bayer, line_ns, min_lines, max_lines, margin, min_exp;
};
/* From plj110_camera.c: sensors[] and plj110_camera_deliver(). */
static const struct mode modes[] = {
    {1,4096,3072,3,4415,7546,65532,48,6},
    {2,3264,2448,0,4361,7642,65530,48,16},
    {3,4096,3072,1,5200,6408,65535,24,4},
    {4,4096,3072,1,8538,3888,65532,56,8},
};

static struct hakios_camera_frame test_frame_header(const struct mode *m)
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
    return peek;
}

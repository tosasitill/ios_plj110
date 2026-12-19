/* PLJ110 RAW10 v2 full-frame contract shared by the media and diagnostic readers. */
#pragma once
#include <stdbool.h>
#include <string.h>
#include <mach/mach_time.h>
#include "hakios.camera.h"
#include "../kernel/src/bsd/dev/plj110_camera.h"

_Static_assert(sizeof(struct hakios_camera_frame) == 120, "PLJ110 RAW10 header size");

static inline bool plj110_camera_valid_frame(const struct hakios_camera_frame *f, uint32_t sensor)
{
    bool tele=sensor==PLJ110_CAMERA_TELEPHOTO,uw=sensor==PLJ110_CAMERA_ULTRAWIDE;
    uint32_t width=sensor==PLJ110_CAMERA_FRONT?3264:4096,height=sensor==PLJ110_CAMERA_FRONT?2448:3072;
    uint32_t margin=uw?24:tele?56:48;
    uint32_t stride=(width/4*5+63)&~63u;
    uint64_t sof_time=hakios_camera_sof_time(f);
    for (unsigned i=0;i<sizeof(f->reserved)/sizeof(f->reserved[0]);i++)
        if (f->reserved[i]) return false;
    return !memcmp(f->magic, HAKIOS_CAMERA_MAGIC, 8) && f->header_bytes == sizeof(*f) &&
        f->sensor == sensor && f->format == 1 && f->bayer == ((tele||uw)?1u:sensor==1?3u:0u) && f->black == 64 &&
        plj110_camera_sensor_valid(sensor) && f->width==width && f->height==height && f->stride==stride &&
        (uint64_t)f->stride * f->height <= PLJ110_CAMERA_MAX_BYTES &&
        f->line_ns==(uw?5200u:tele?8538u:sensor==1?4415u:4361u) && f->gain_unity==1024 &&
        f->gain_max==65536 && f->gain >= f->gain_unity && f->gain <= f->gain_max &&
        f->frame_lines_min==(uw?6408u:tele?3888u:sensor==1?7546u:7642u) &&
        f->frame_lines_max==(uw?65535u:sensor==2?65530u:65532u) && f->margin==margin &&
        f->frame_lines_min > f->margin && f->frame_lines >= f->frame_lines_min &&
        f->frame_lines <= f->frame_lines_max && f->exposure_lines >= (uw?4u:tele?8u:sensor==1?6u:16u) &&
        (sensor!=1 || (!(f->frame_lines%2) && !(f->exposure_lines%2))) &&
        (!tele || (!(f->frame_lines%4) && !(f->exposure_lines%4))) &&
        f->exposure_lines <= f->frame_lines - f->margin && f->time && sof_time &&
        f->timing_flags==HAKIOS_CAMERA_TIMING_SOF && sof_time<=f->time &&
        f->time<=mach_absolute_time() && f->sequence &&
        (f->focus==HAKIOS_CAMERA_NO_FOCUS || f->focus<=1023u);
}

/* Both headers come from cam_read() in the same physical stream. The peek
 * does not consume the frame. A full read may return that exact immutable
 * header, or a later one if the producer advanced during allocation. Keep
 * the previous output clocks across lens changes, but not its sequence. */
static inline bool plj110_camera_valid_packet(const struct hakios_camera_frame *f,
    const struct hakios_camera_frame *peek, uint32_t sensor, size_t bytes,
    uint64_t last_sequence, uint64_t last_sof, uint64_t last_done)
{
    if (!plj110_camera_valid_frame(f, sensor) || peek->sensor != sensor ||
        sizeof(*f) + (size_t)f->stride * f->height != bytes ||
        f->sequence <= last_sequence || hakios_camera_sof_time(f) <= last_sof ||
        f->time <= last_done) return false;
    if (f->sequence == peek->sequence) return !memcmp(f, peek, sizeof(*f));
    return f->sequence > peek->sequence &&
        hakios_camera_sof_time(f) > hakios_camera_sof_time(peek) && f->time > peek->time;
}

/* SPDX-License-Identifier: MIT
 * Wait for a first, non-consuming RAW10 header. cam_read limits each wait to
 * one second; a deadline by itself does not retire a live stream. Never retry
 * a control write, STOP, full read or a failed/ambiguous generation.
 */
#pragma once
#include <errno.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "camera_frame.h"

static inline int plj110_camera_live_generation(int fd, uint32_t sensor, uint64_t *generation)
{
    struct plj110_camera_status st = {0};
    if (ioctl(fd, PLJ110_CAMERA_GET_STATUS, &st)) return errno;
    if (st.version != 1 || st.mode != 2 || st.reserved[0] || st.reserved[1] ||
        !st.generation || !plj110_camera_sensor_valid(sensor)) return EPROTO;
    if (st.sensor != sensor || (*generation && st.generation != *generation)) return ESTALE;
    if (st.cold_retained || (st.flags & (PLJ110_CAMERA_FAULT|PLJ110_CAMERA_RETAINED))) return EIO;
    const uint32_t required = PLJ110_CAMERA_READY|PLJ110_CAMERA_STREAMING;
    if ((st.flags & required) != required || !(st.supported_mask & (1u << sensor))) return ENXIO;
    *generation = st.generation;
    return 0;
}

static inline int plj110_camera_first_header_generation(int fd, uint32_t sensor,
    struct hakios_camera_frame *first, uint64_t *verified_generation)
{
    uint64_t generation = 0;
    int e = plj110_camera_live_generation(fd, sensor, &generation);
    if (e) return e;
    ssize_t n = read(fd, first, sizeof(*first));
    // A signal can interrupt the non-consuming peek before any bytes arrive.
    // Interruption and timeout share a single extra wait, never a new SENSOR
    // command. Verify that the same stream is still live before that wait.
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
        e = plj110_camera_live_generation(fd, sensor, &generation);
        if (e) return e;
        n = read(fd, first, sizeof(*first));
    }
    if (n < 0) return errno;
    if (n != sizeof(*first) || !plj110_camera_valid_frame(first, sensor)) return EPROTO;
    e = plj110_camera_live_generation(fd, sensor, &generation);
    if (!e && verified_generation) *verified_generation = generation;
    return e;
}

static inline int plj110_camera_first_header(int fd, uint32_t sensor, struct hakios_camera_frame *first)
{
    return plj110_camera_first_header_generation(fd, sensor, first, NULL);
}

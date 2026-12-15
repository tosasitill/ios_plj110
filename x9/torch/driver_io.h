// SPDX-License-Identifier: MIT
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "confirmed_level.h"

// One exclusive file description per session. Only pin properties that the
// driver fixes at probe time. device_info == 0 cannot be a valid identity.
struct X9Torch27 {
    int fd;
    uint32_t device_info, channel, max_current_ua, max_seconds;
};

static inline void x9_torch_bind(struct X9Torch27 *writer, const struct x9_torch_status *st)
{
    if (writer->device_info) return;
    writer->device_info = st->device_info;
    writer->channel = st->channel;
    writer->max_current_ua = st->max_current_ua;
    writer->max_seconds = st->max_seconds;
}

// The driver publishes a snapshot, NOT an authorization decision, a fresh
// temperature reading, an optical measurement or an AVFoundation capability.
static inline int x9_torch_status_read(const struct X9Torch27 *writer, struct x9_torch_status *out)
{
    if (!out) return EINVAL;
    *out = (struct x9_torch_status){0};
    if (writer && writer->fd < 0) return EBADF;
    int fd = writer ? writer->fd : open(X9_TORCH_DEVICE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno;
    struct x9_torch_status st = {0};
    int error = ioctl(fd, X9_TORCH_GET_STATUS, &st) ? errno : 0;
    if (!writer && close(fd) && !error) error = errno;
    if (error) return error;
    if (st.version != 1 || st.mode < 1 || st.mode > 3 || st.channel > 2 ||
        st.enable > 0xff || st.fault > 0xffffff || st.level > 1000 ||
        st.device_info > 0xff || (st.device_info & 0xf0) != 0x70 ||
        st.max_current_ua < 25000 || st.max_current_ua > 100000 ||
        st.max_current_ua % 5000 || !st.max_seconds || st.max_seconds > 30 ||
        (st.flags & ~(X9_TORCH_READY | X9_TORCH_LATCHED | X9_TORCH_NEEDS_ZERO |
                      X9_TORCH_OFF_FAILED | X9_TORCH_LEVEL_UNKNOWN))) return EPROTO;
    if (writer && writer->device_info &&
        (st.mode != 3 || st.device_info != writer->device_info || st.channel != writer->channel ||
         st.max_current_ua != writer->max_current_ua || st.max_seconds != writer->max_seconds))
        return ESTALE;
    // In mode 1 the probe may report an inherited multi-channel state
    // above this driver's limit. Never reinterpret that as manual mode.
    if (st.mode == 3 && (st.flags & X9_TORCH_READY) &&
        !(st.flags & (X9_TORCH_OFF_FAILED | X9_TORCH_LEVEL_UNKNOWN))) {
        if (st.current_ua) {
            if (st.current_ua < 25000 || st.current_ua > st.max_current_ua ||
                st.current_ua % 5000 || st.level != st.current_ua * 1000 / st.max_current_ua ||
                (st.enable & 0x1f) != (0x10u | (1u << (2 - st.channel)))) return EIO;
        } else if (st.level || (st.enable & 0x1f)) return EIO;
    }
    *out = st;
    return 0;
}

static inline int x9_torch_write_checked(struct X9Torch27 *writer, uint32_t level,
                                         struct x9_torch_status *result)
{
    if (!writer || writer->fd < 0) return EBADF;
    if (level > 1000) return EINVAL;
    struct x9_torch_status before = {0}, st;
    if (level) {
        int e = x9_torch_status_read(writer, &before);
        if (e) return e;
        if (before.mode != 3 || !(before.flags & X9_TORCH_READY)) return ENXIO;
        if (before.flags & (X9_TORCH_LATCHED | X9_TORCH_NEEDS_ZERO |
                            X9_TORCH_OFF_FAILED | X9_TORCH_LEVEL_UNKNOWN)) return EIO;
        x9_torch_bind(writer, &before);
    }
    // Never gate a requested stop on successful preflight. No retries, no
    // alternate paths. The driver still owns all safety limits and access.
    ssize_t n = write(writer->fd, &level, sizeof(level));
    if (n != sizeof(level)) return n < 0 ? errno : EIO;
    int e = x9_torch_status_read(writer, &st);
    if (e) return e;
    if (!x9_torch_confirmed(&st, level) || (st.flags & X9_TORCH_NEEDS_ZERO)) return EIO;
    x9_torch_bind(writer, &st); // A first explicit stop has no preflight.
    if (result) *result = st;
    return 0;
}

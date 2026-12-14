/* SPDX-License-Identifier: MIT
 * Read the independent status minor, never acquire or close the exclusive
 * control/RAW vnode to check whether an already active vendor is available.
 */
#ifndef X9_CAMERA_STATUS_H
#define X9_CAMERA_STATUS_H
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "../kernel/src/bsd/dev/x9_camera.h"
#include <stdio.h>
#include <string.h>
/* stderr of mediaserverd is not on the serial console; relay the same text
 * through the read-only status minor (kernel prints "X9 CAMERA BRIDGE:"). */
static inline void x9_camera_kernel_say(const char *text)
{
    static int fd = -2;
    if (fd == -2) fd = open(X9_CAMERA_STATUS_DEVICE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    struct x9_camera_say m;
    memset(&m, 0, sizeof(m));
    strlcpy(m.text, text, sizeof(m.text));
    (void)ioctl(fd, X9_CAMERA_SAY, &m);
}
#define x9_dprintf2(...) do { char x9_line_[256]; int x9_n_ = snprintf(x9_line_, sizeof(x9_line_), __VA_ARGS__); \
    if (x9_n_ > 0) { (void)write(2, x9_line_, strnlen(x9_line_, sizeof(x9_line_))); x9_camera_kernel_say(x9_line_); } } while (0)
/* Preserve status-node I/O errors for capture hosts: no permission is not
 * the same as no admitted camera. Legacy mask-only callers still get zero. */
// _fd helpers borrow a read-only status minor, never the control fd.
// Each call still fetches current kernel state. No snapshot spans a switch.
static inline int x9_camera_query_mask_fd(int fd, uint32_t *out)
{
    *out = 0;
    struct x9_camera_status status = {0};
    struct x9_camera_lenses lenses = {0};
    int query = ioctl(fd, X9_CAMERA_GET_STATUS, &status);
    if(!query)query=ioctl(fd,X9_CAMERA_GET_LENSES,&lenses);
    if (query) return errno;
    uint32_t mask=status.supported_mask;
    if(status.version!=1 || status.mode!=2 ||
       !(status.flags&X9_CAMERA_READY) || (status.flags&(X9_CAMERA_FAULT|X9_CAMERA_RETAINED)) ||
       status.cold_retained || lenses.version!=1 || lenses.count!=X9_CAMERA_SENSOR_COUNT ||
       lenses.reserved || lenses.supported_mask!=mask ||
       ((mask&X9_CAMERA_DUAL_MASK)!=X9_CAMERA_DUAL_MASK || (mask&~X9_CAMERA_ALL_MASK)) ||
       status.chip_id[0]!=0x9186 || status.chip_id[1]!=0x0615)return ENODEV;
    const uint32_t expected[X9_CAMERA_SENSOR_COUNT]={0x9186,0x0615,0x38e5,0x8202};
    for(unsigned i=0;i<X9_CAMERA_SENSOR_COUNT;i++) {
        if(lenses.lens[i].sensor!=i+1 || lenses.lens[i].reserved)return ENODEV;
        if((mask&(1u<<(i+1))) &&
           (lenses.lens[i].chip_id!=expected[i] ||
            lenses.lens[i].flags!=(X9_CAMERA_PROBED|X9_CAMERA_READY)))return ENODEV;
        if(!(mask&(1u<<(i+1))) && (lenses.lens[i].flags&X9_CAMERA_READY))return ENODEV;
    }
    *out = mask;
    return 0;
}
static inline int x9_camera_query_mask(uint32_t *out)
{
    *out = 0;
    int fd = open(X9_CAMERA_STATUS_DEVICE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno;
    int error = x9_camera_query_mask_fd(fd, out);
    if (close(fd) && !error) { *out = 0; error = errno; }
    return error;
}
static inline uint32_t x9_camera_backend_mask(void)
{
    uint32_t mask;
    return x9_camera_query_mask(&mask) ? 0 : mask;
}
static inline bool x9_camera_backend_ready(void)
{ return x9_camera_backend_mask()!=0; }

/* Independent status vnode only. Conservatively refuse a new physical lens
 * BEFORE stopping the recording's live stream when pinned histories are full. */
static inline int x9_camera_switch_remaining_fd(int fd, uint32_t *remaining)
{
    struct x9_camera_switch_capacity r = {0};
    int query = ioctl(fd, X9_CAMERA_GET_SWITCH_CAPACITY, &r);
    if (query || r.version != 1 || r.flags != X9_CAMERA_SWITCH_SERIAL || r.limit != 8 ||
        r.retired > r.limit || r.remaining != (r.retired + 1 < r.limit ? r.limit - r.retired - 1 : 0) ||
        r.reserved[0] || r.reserved[1] || r.reserved[2]) return -1;
    *remaining = r.remaining;
    return 0;
}
static inline int x9_camera_switch_remaining(uint32_t *remaining)
{
    int fd = open(X9_CAMERA_STATUS_DEVICE, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    uint32_t current;
    int error = x9_camera_switch_remaining_fd(fd, &current);
    if (close(fd) || error) return -1;
    *remaining = current;
    return 0;
}
#endif

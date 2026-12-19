/* Native camera STOP, one attempt only. Neither ioctl0 nor close0 is a grant. */
#ifndef PLJ110_CAMERA_STOP_HELPER_H
#define PLJ110_CAMERA_STOP_HELPER_H
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <sys/ioctl.h>
#include "../kernel/src/bsd/dev/plj110_camera.h"
_Static_assert(sizeof(struct plj110_camera_stop)==64,"camera stop receipt ABI");

static inline int plj110_camera_stop_once(int fd, struct plj110_camera_stop *receipt)
{
    const uint32_t states=PLJ110_CAMERA_READY|PLJ110_CAMERA_STREAMING|PLJ110_CAMERA_FAULT|
        PLJ110_CAMERA_PROBED|PLJ110_CAMERA_RETAINED;
    const uint32_t owned=PLJ110_CAM_STOP_POWER|PLJ110_CAM_STOP_CAPTURE|PLJ110_CAM_STOP_STREAM;
    struct plj110_camera_status status={0};
    memset(receipt,0,sizeof(*receipt));
    if(ioctl(fd,PLJ110_CAMERA_GET_STATUS,&status)!=0)return errno;
    if(status.version!=1 || status.mode!=2 ||
        !plj110_camera_sensor_valid(status.sensor) ||
        (status.flags&~states) || status.reserved[0] || status.reserved[1])return EPROTO;
    struct plj110_camera_stop r={.version=1,.sensor=status.sensor,
        .generation_before=status.generation};
    /* No retry, including ESTALE/EINTR/EALREADY/copyout failure. A request
     * may have changed hardware before its reply failed; close still once. */
    if(ioctl(fd,PLJ110_CAMERA_STOP,&r)!=0)return errno;
    *receipt=r; /* keep raw evidence even when strict validation rejects it */
    if(r.version!=1 || r.sensor!=status.sensor ||
        r.generation_before!=status.generation || r.state_before!=status.flags ||
        ((r.state_before|r.state_after)&~states) || r.reserved[0] || r.reserved[1] ||
        ((r.owned_before|r.owned_after)&~owned) || (r.owned_after&~r.owned_before) ||
        r.readers_after>r.readers_before || r.last_errno>INT_MAX ||
        ((r.state_before&PLJ110_CAMERA_STREAMING) && !(r.owned_before&PLJ110_CAM_STOP_STREAM)))return EPROTO;
    if(r.last_errno) {
        if(r.flags!=(PLJ110_CAM_STOP_RETAINED|PLJ110_CAM_STOP_LATCHED) ||
            (r.state_after&(PLJ110_CAMERA_FAULT|PLJ110_CAMERA_RETAINED))!=
                (PLJ110_CAMERA_FAULT|PLJ110_CAMERA_RETAINED) ||
            (r.generation_after!=r.generation_before &&
             (r.generation_before==UINT64_MAX || r.generation_after!=r.generation_before+1)))return EPROTO;
        return (int)r.last_errno;
    }
    if(r.flags!=(r.owned_before?PLJ110_CAM_STOP_RETIRED:PLJ110_CAM_STOP_IDLE) ||
        r.generation_before==UINT64_MAX || r.generation_after!=r.generation_before+1 ||
        r.owned_after || r.readers_after ||
        (r.state_after&(PLJ110_CAMERA_STREAMING|PLJ110_CAMERA_RETAINED)) ||
        r.state_after!=(r.state_before&~PLJ110_CAMERA_STREAMING))return EPROTO;
    return 0; /* IDLE means no attempted scope; it does not prove DMA ran. */
}
#endif

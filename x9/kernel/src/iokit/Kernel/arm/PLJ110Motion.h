/* Shared kernel/iOS ABI: real SCP accelerometer, in iOS device axes and g.
 * Android's SCP has already applied gsensor_1 direction=4. Do NOT rotate it
 * a second time. Android measures specific force; iOS uses its negative.
 * No orientation/compass samples are fabricated from absent sensors. */
#ifndef PLJ110_MOTION_H
#define PLJ110_MOTION_H
#include <stdint.h>
#define PLJ110_MOTION_ABI 1u
#define PLJ110_MOTION_MTK_TYPE 1u
#define PLJ110_MOTION_INFO_BYTES 40u
#define PLJ110_MOTION_DATA_BYTES 36u
#define PLJ110_MOTION_MAX_AGE_NS 500000000ULL
struct plj110_motion_sample {
 uint32_t version, bytes;
 uint64_t sequence, host_time, scp_time;
 int32_t raw[3], fixed_g[3];
};
struct plj110_motion_status {
 uint32_t version, bytes, active, configured, desired, enabled;
 uint32_t gain, requested_us, applied_us, pending;
 int32_t error;
 uint32_t reserved;
 uint64_t accepted, rejected;
};
#ifdef __cplusplus
extern "C" {
#endif
int plj110_motion_init(void);
void plj110_motion_shutdown(void);
int plj110_motion_set_interval(uint32_t);
int plj110_motion_copy_sample(struct plj110_motion_sample *);
void plj110_motion_copy_status(struct plj110_motion_status *);
int plj110_motion_native_configure(const void *, unsigned);
void plj110_motion_native_control(uint32_t, uint32_t, int);
void plj110_motion_native_disconnect(int);
int plj110_motion_native_data(const void *, unsigned);
#ifdef __cplusplus
}
#endif
#endif

/* Shared kernel/iOS ABI: real SCP accelerometer, in iOS device axes and g.
 * Android's SCP has already applied gsensor_1 direction=4. Do NOT rotate it
 * a second time. Android measures specific force; iOS uses its negative.
 * No orientation/compass samples are fabricated from absent sensors. */
#ifndef PLJ110_MOTION_H
#define PLJ110_MOTION_H
#include <stdint.h>
#define PLJ110_MOTION_ABI 1u
#define PLJ110_MOTION_MTK_TYPE 1u
#define PLJ110_MAG_MTK_TYPE 2u
#define PLJ110_GYRO_MTK_TYPE 4u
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
/* Gyro fixed[] is 16.16 rad/s, mag fixed[] is 16.16 uT, both in the SCP
 * (Android device) frame as reported; no axis rotation is applied until
 * the mag/gyro direction mapping is qualified on device. */
struct plj110_vector_sample {
 uint32_t version, bytes, type, accuracy;
 uint64_t sequence, host_time, scp_time;
 int32_t raw[3], fixed[3];
};
struct plj110_vector_status {
 uint32_t version, bytes, type, active, configured, desired, enabled;
 uint32_t gain, requested_us, applied_us, pending;
 int32_t error;
 uint32_t reserved;
 uint64_t accepted, rejected;
};
/* Tilt-compensated magnetic heading from fresh accel+mag. heading_mdeg is
 * clockwise from magnetic north (device +y azimuth), 0..359999. valid=0
 * (with errno from copy) when either stream is stale/absent/degenerate;
 * never a fabricated north. Declination (true north) needs location and
 * is locationd's job, not computed here. */
struct plj110_heading {
 uint32_t version, bytes, valid, accuracy;
 uint32_t heading_mdeg;
 int32_t field_ut_fixed; /* 16.16 uT magnitude, calibration evidence */
 uint64_t accel_sequence, mag_sequence, host_time;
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
int plj110_vector_native_configure(uint32_t, const void *, unsigned);
void plj110_vector_native_control(uint32_t, uint32_t, uint32_t, int);
int plj110_vector_native_data(const void *, unsigned);
int plj110_vector_copy_sample(uint32_t, struct plj110_vector_sample *);
void plj110_vector_copy_status(uint32_t, struct plj110_vector_status *);
int plj110_heading_copy(struct plj110_heading *);
#ifdef __cplusplus
}
#endif
#endif

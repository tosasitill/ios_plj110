/* PLJ110 ALS ingress. MTK sensor/2.0 wire formats, not legacy nanohub packets. */
#ifndef PLJ110_ALS_H
#define PLJ110_ALS_H

#include <stdint.h>
#include "../../../bsd/dev/plj110_scp_handoff.h"

#define PLJ110_ALS_MTK_INFO_BYTES 40u
#define PLJ110_ALS_MTK_DATA_BYTES 36u
/* Log 326/327 LIST has no SENSOR_TYPE_LIGHT(5). The front TCS3720 reports
 * through OPLUS SENSOR_TYPE_PWM_RGB (116, "tcs3720 pwm_rgby", gain 1):
 * value[0] is the driver lux (Android dumpsys 427 beside fusion lux 474),
 * value[3..6] are R/G/B/C counts. Android's fusion HAL adds closed panel
 * compensation on top; iOS gets the sensor's own lux. */
#define PLJ110_ALS_MTK_TYPE 116u
#define PLJ110_ALS_MAX_LUX 200000u
/* Receipt-age bound. Native measurement age needs a qualified clock mapper. */
#define PLJ110_ALS_MAX_AGE_NS 5000000000ULL

struct plj110_als_sample {
	uint64_t sequence;
	uint64_t host_time;       /* mach_absolute_time at receipt, NOT SCP ns */
	uint64_t scp_time_ns;     /* legacy name: unconverted wire time; not AP ticks */
	uint32_t lux;             /* HID ALS level is integer lux, not 16.16 */
	uint32_t diagnostic;
};

enum plj110_als_stage {
 PLJ110_ALS_WAITING = 0, PLJ110_ALS_LAYOUT, PLJ110_ALS_REGION, PLJ110_ALS_POWER,
 PLJ110_ALS_CLOCK, PLJ110_ALS_BOOT, PLJ110_ALS_HOST_READY, PLJ110_ALS_SHARED,
 PLJ110_ALS_TIMESYNC, PLJ110_ALS_LIST, PLJ110_ALS_ENABLE, PLJ110_ALS_STREAM,
 PLJ110_ALS_DISABLE, PLJ110_ALS_STOPPED
};
struct plj110_als_status {
 uint32_t stage;
 int32_t error;
 uint32_t layout_valid, power_requested, firmware_ready, sensor_ready;
 uint32_t control_enabled, gain, report_interval_us, worker_running;
 uint64_t packets, rejected, records;
 int64_t last_smc;
};

#ifdef __cplusplus
extern "C" {
#endif
int plj110_als_init(int diagnostic);
void plj110_als_shutdown(void);
int plj110_als_copy_sample(struct plj110_als_sample *sample);
/* mode 3 only: one bounded native SCP startup per boot, never a reset loop.
 * LK/TFA must already have loaded this device's signed SCP firmware. No
 * partition writes, SRAM patching, AP sensor I2C or default sensor/gain. */
int plj110_als_start_transport(void);
/* Shared sensorhub owner for another native HID (e.g. proximity). ALS0 may
 * initialize it, ALS1 may upgrade; ALS2 refuses. Idempotent, one worker per
 * boot. A shared caller pins the owner until reboot; ALS HID stop cannot
 * stop another sensor's transport. Repeated calls never reset/retry faults. */
int plj110_als_start_shared_transport(void);
void plj110_als_copy_status(struct plj110_als_status *status);
uint32_t plj110_als_get_report_interval_us(void);
/* Queue/coalesce desired cadence in native mode. Success is not an ACK;
 * get_report_interval_us returns the cadence applied by the real ACK. */
int plj110_als_set_report_interval_us(uint32_t interval);

/* Called by a SCP transport worker, never from hard IRQ context.
 * Configure from the LIGHT sensor_info returned by the sensor list before
 * passing complete share_mem_data records. gain is the sensor's units/lux.
 * On SCP reset/disconnect invalidate before reconnecting/configuring.
 * Raw ingress is for mode 1. Mode 3 requires native READY/list/ENABLE ACK;
 * external configure cannot bypass that admission. */
int plj110_als_configure_mtk(const void *info, unsigned int length);
int plj110_als_receive_mtk(const void *record, unsigned int length);
void plj110_als_invalidate_mtk(void);
#ifdef __cplusplus
}
#endif
#endif

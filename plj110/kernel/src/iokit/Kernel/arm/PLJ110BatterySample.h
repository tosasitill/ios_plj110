/* Native gauge -> IOPMPowerSource contract. All fields are one coherent sample.
 * Only the kernel gauge worker calls PLJ110BatteryReport; callers serialize reports.
 * current_ma is positive into the battery; temperature is centidegrees Celsius.
 * status: 1 charging, 2 discharging, 3 not charging, 4 full (Linux power_supply).
 * Do not infer external power or full status from SOC/current alone.
 */
#ifndef PLJ110_BATTERY_SAMPLE_H
#define PLJ110_BATTERY_SAMPLE_H
#include <stdint.h>
struct PLJ110BatterySample {
    uint32_t size, version;
    int32_t percent, voltage_mv, current_ma, temperature_centi;
    int32_t present, external, charge_capable, status;
    int32_t remaining_mah, full_mah, cycles;
};
#ifdef __cplusplus
extern "C" {
#endif
int PLJ110BatteryReport(const struct PLJ110BatterySample *, unsigned);
void PLJ110BatteryInvalidate(void);
#ifdef __cplusplus
}
#endif
#endif

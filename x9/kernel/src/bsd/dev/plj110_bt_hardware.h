#ifndef PLJ110_BT_HARDWARE_H
#define PLJ110_BT_HARDWARE_H
#include "plj110_bt_session.h"
void plj110_bt_hardware_ops(struct plj110_bt_session_ops *);
/* Worker owns TX, IRQ owns RX. No function programs CMM's baud or SSPM PLL. */
int plj110_bt_hardware_map(void);
int plj110_bt_hardware_uart(volatile uint32_t **);
int plj110_bt_hardware_check(void);
/* WMT flow byte, not Android UART_FC enum. Called with RX/IRQ lock held. */
int plj110_bt_hardware_config_uart(uint32_t baud, uint8_t flow);
/* Explicit closed/quiesced-transport lifecycle. sleep follows a successful
 * FW-own ACK+physical drain+masked UART IRQ; never releases the PMIC lease.
 * wake uses APB requests first, proves resources before endpoint/AP MMIO and
 * sets host-awake. Caller then restores its IRQ, optionally raw-FF/drains,
 * polls awake, sends driver-own and finally calls ownership_finish. */
int plj110_bt_hardware_sleep(void);
int plj110_bt_hardware_wake(void);
int plj110_bt_hardware_awake(bool *awake, bool *need_ff);
int plj110_bt_hardware_ownership_finish(void);
void plj110_bt_hardware_snapshot(const char *why);
int plj110_bt_hardware_host_awake_set(bool *bt_awake);
int plj110_bt_hardware_bt_awake(void);
/* Failure cleanup is NOT controller function-off. Live FW returns EBUSY
 * and retains its supply/resources; unproven SSPM resources return their
 * readiness error without touching gated UART/pins/PMIC. Caller logs the
 * retained state and must not claim a restored baseline or retry init. */
int plj110_bt_hardware_stop(void);
#endif

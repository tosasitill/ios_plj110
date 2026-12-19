/* MT6993 connv3 common power, shared by the Wi-Fi and BT workers. */
#ifndef PLJ110_CONN_POWER_H
#define PLJ110_CONN_POWER_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum plj110_conn_radio { PLJ110_CONN_WIFI = 1, PLJ110_CONN_BT = 2 };
/* One lease per worker, not a GPIO-level inference of another radio's state.
 * Last release is permitted only after that worker has stopped its hardware. */
int plj110_conn_power_acquire(enum plj110_conn_radio);
int plj110_conn_power_done(enum plj110_conn_radio);
int plj110_conn_power_release(enum plj110_conn_radio);
uint32_t plj110_conn_power_radios(void);
enum plj110_conn_bt_pin_state { PLJ110_CONN_BT_PRE, PLJ110_CONN_BT_TX,
    PLJ110_CONN_BT_RX, PLJ110_CONN_BT_RESET_OFF };
int plj110_conn_bt_pins(enum plj110_conn_bt_pin_state);
#ifdef __cplusplus
}
#endif
#endif

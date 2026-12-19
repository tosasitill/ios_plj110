/* Native iOS H4 byte-stream frontend. UART/power remain board-worker owned. */
#ifndef PLJ110_BT_SERIAL_H
#define PLJ110_BT_SERIAL_H
#include <stdint.h>
#include <stdbool.h>
/* Active btmtk_uart_unify.ko uses a 4-byte (non-H4) MTK SCO header and
 * declares maxlen=255. Keep payload within that declared receive budget;
 * this is NOT a measured firmware limit (the real controller reports244).
 * Also excludes the Android uint8_t length+1/+2 wrap at254/255. */
#define PLJ110_BT_SCO_PAYLOAD_MAX 251u
#ifdef __cplusplus
extern "C" {
#endif
int plj110_bt_serial_init(void);
#if defined(XNU_TARGET_OS_IOS) && defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__) && __ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__ >= 270000
#define PLJ110_BT_UART_SK 1
int plj110_bt_uart_sk_register(void);
void plj110_bt_tx_evidence(const uint8_t *, uint32_t, uint32_t generation);
#endif
/* Only the complete board initializer may report error=0. ROM_READY is NOT
 * enough. A failure clears both FIFOs and wakes all blocked clients. */
void plj110_bt_serial_result(int error, uint32_t hardware_baud);
/* Number of bytes captured by the board IRQ. Only sampled when the
 * serial client opens or flushes input; does not consume the wire ring. */
uint64_t plj110_bt_rx_watermark(void);
/* Whole-frame admission: zero means retain/retry, never a partial enqueue.
 * first_byte is the zero-based IRQ stream position of the H4 type byte.
 * Return length for discarded traffic, including retries from an old open. */
uint32_t plj110_bt_serial_rx(const uint8_t *, uint32_t, uint64_t first_byte);
/* Claim a COMPLETE native H4 frame, retaining it in the queue until the
 * board's physical drain. A close cannot reopen while a claim is on wire.
 * The worker translates SCO to MTK wire framing, but finish counts ORIGINAL
 * native bytes only, after the complete translated packet physically drains.
 * Finish publishes errors atomically with queue progress/waiter wakeup. */
int plj110_bt_serial_tx_claim(uint8_t *, uint32_t capacity, uint32_t *length,
                         uint32_t *generation);
void plj110_bt_serial_tx_finish(uint32_t sent, uint32_t generation, int error);
bool plj110_bt_serial_active(void);
/* Delayed worker diagnostics must still belong to the same live client. */
bool plj110_bt_serial_current(uint32_t generation);
/* Reserve a CLOSED, empty transport for an explicit power transition.
 * Admission/open/claim share one lock; active daemon sleep is unsupported.
 * Worker calls serial_result only after the authoritative own transition. */
int plj110_bt_serial_power_begin(bool sleep);
#ifdef __cplusplus
}
#endif
#endif

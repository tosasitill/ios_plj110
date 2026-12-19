/* PLJ110 MT6653 bootstrap transport ABI. This is NOT the AppleBT user-client ABI. */
#ifndef PLJ110_BLUETOOTH_H
#define PLJ110_BLUETOOTH_H
#include <stdint.h>
#include <stdbool.h>
#define PLJ110_BT_ABI_VERSION 1u
#define PLJ110_BT_FRAME_MAX 4096u
#define PLJ110_BT_SECTION_MAX 32u
enum plj110_bt_state {
    PLJ110_BT_DISABLED, PLJ110_BT_PASSIVE, PLJ110_BT_WAIT_POWER, PLJ110_BT_ROM_QUERY,
    PLJ110_BT_ROM_READY, PLJ110_BT_FAILED, PLJ110_BT_INITIALIZING, PLJ110_BT_READY,
    PLJ110_BT_ASLEEP, PLJ110_BT_TRANSITION
};
enum plj110_bt_selector {
    PLJ110_BT_GET_STATUS, PLJ110_BT_GET_SECTION, PLJ110_BT_SEND_H4, PLJ110_BT_RECV_H4
};
struct plj110_bt_status {
    uint32_t version, state, error, chip_id;
    uint32_t baud, firmware_bytes, firmware_sections, firmware_ready;
    uint64_t tx_bytes, rx_bytes, rx_frames, rx_dropped;
    uint64_t bad_frames, uart_errors, timeouts, tx_frames;
};
struct plj110_bt_section {
    uint32_t type, offset, bytes, address, download_bytes, bin_type, mode;
};
#ifdef __cplusplus
extern "C" {
#endif
void plj110_bluetooth_start(void);
void plj110_bluetooth_firmware_ready_publish(int ready);
bool plj110_bluetooth_irq_filter(uint32_t intid);
void plj110_bluetooth_status(struct plj110_bt_status *status);
int plj110_bluetooth_section(uint32_t index, struct plj110_bt_section *section);
int plj110_bluetooth_send(const void *packet, uint32_t length);
int plj110_bluetooth_receive(void *packet, uint32_t *length);
#ifdef __cplusplus
}
#endif
#endif

/* Android MT6653 pre-open/download/post-open protocol. Hardware is explicit. */
#ifndef PLJ110_BT_SESSION_H
#define PLJ110_BT_SESSION_H
#include "plj110_bt_download.h"
#include <stdbool.h>
enum plj110_bt_session_stage {
    PLJ110_BT_SESSION_INPUT, PLJ110_BT_SESSION_PRE_ON, PLJ110_BT_SESSION_POWER,
    PLJ110_BT_SESSION_32K, PLJ110_BT_SESSION_ROM, PLJ110_BT_SESSION_BAUD,
    PLJ110_BT_SESSION_XO, PLJ110_BT_SESSION_DOWNLOAD, PLJ110_BT_SESSION_FEATURES,
    PLJ110_BT_SESSION_ROUTING, PLJ110_BT_SESSION_OWN, PLJ110_BT_SESSION_FUNCTION,
    PLJ110_BT_SESSION_CONTROLLER_CONFIG, PLJ110_BT_SESSION_DONE
};
struct plj110_bt_session_ops {
    struct plj110_bt_download_ops io;
    /* Ordinary HCI completions use a 16-bit HCI opcode, NOT the one-byte
     * WMT opcode in event E4. This transport has the same sole worker owner. */
    int (*hci_exchange)(void *, const uint8_t *, size_t, uint8_t *, size_t *, uint32_t);
    /* pre_on: real SSPM default-config + RX/TX request + hub-ready + BT
     * pinctrl; power_on: serialized connv3 first/second-radio operation.
     * No callback may return success merely because a PMIC GPIO is high. */
    int (*pre_on)(void *);
    int (*power_on)(void *);
    int (*rx_and_32k)(void *);
    int (*host_uart)(void *, uint32_t baud, uint8_t flow_control);
    /* Read actual hub sleep mechanism/inband support, never compile flags. */
    int (*hub_features)(void *, bool *hardware_sleep, bool *inband);
    int (*post_download)(void *, bool inband);
    /* btmtk_uart_open_done: connv3 power-on done, SET_HOST_AWAKE (Android
     * logs FAIL/CANCEL but never fails), report DEV0/STA0 BT_AWAKE so the
     * session can send Android's no-event 0xFF, then assert_bit_ctrl(0). */
    int (*verify_ownership)(void *, bool *bt_awake);
};
struct plj110_bt_session_board {
    uint8_t xo[25]; /* CONNXO record bytes 2..26, without its LE length. */
    uint32_t platform_config;
    uint8_t flow_control; /* 0x00 none, 0x40 HW, 0x80 MTK SW. */
    bool calibration_present, wakeup_callback;
};
struct plj110_bt_session_result {
    enum plj110_bt_session_stage stage;
    uint32_t chip_id, baud, max_baud;
    uint8_t firmware_flags, ap_flags;
    bool driver_owned, function_powered, hardware_sleep;
    uint32_t vendor_completed, vendor_constructor;
    uint16_t vendor_opcode;
    uint8_t vendor_status; /* 0xff until a valid controller status exists. */
    struct plj110_bt_download_result download;
};
int plj110_bt_session_run(const struct plj110_bt_session_ops *,
                     const struct plj110_bt_session_board *, struct plj110_bt_session_result *);
int plj110_bt_session_connfem(const struct plj110_bt_download_ops *);
/* Sole-worker lifecycle commands, not board power/reset operations. The
 * caller quiesces the native transport before fw-own, then drains/masks its
 * UART IRQ before releasing hub requests. EBUSY is a complete sleep refusal
 * and preserves driver_owned. Any other failure leaves ownership unknown
 * (driver_owned=false); do not retry or publish READY. Resume requires the
 * caller to request resources/restore IRQ/wake/poll BT_AWAKE before this ACK. */
int plj110_bt_session_fw_own(const struct plj110_bt_session_ops *, struct plj110_bt_session_result *);
int plj110_bt_session_driver_own(const struct plj110_bt_session_ops *, struct plj110_bt_session_result *);
/* One actual selected Android vendor command, with its original H4 bytes.
 * Does not select/default a configuration, retry TX, or fabricate replies.
 * status=0xff means no valid status was received. Success requires Complete,
 * never merely Command Status (accepted). No payload is logged. */
int plj110_bt_session_vendor_command(const struct plj110_bt_session_ops *,
                                 const uint8_t *, size_t, uint8_t *status);
#endif

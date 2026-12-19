/* MT6653 connac3 download executor. No MMIO, power or implicit radio-ready. */
#ifndef PLJ110_BT_DOWNLOAD_H
#define PLJ110_BT_DOWNLOAD_H
#include <stdint.h>
#include <stddef.h>
struct plj110_bt_download_ops {
    void *context;
    /* One command submission, never retry after an ambiguous TX failure.
     * exchange must retain unrelated HCI events and return one complete WMT
     * event, including H4. raw_write reports actual bytes accepted. */
    int (*exchange)(void *, const uint8_t *, size_t, uint8_t *, size_t *, uint32_t);
    int (*raw_write)(void *, const uint8_t *, size_t, size_t *);
    int (*drain)(void *, uint32_t);
    void (*sleep_ms)(void *, uint32_t);
    uint64_t (*now_ms)(void *);
    /* Exact board SKU WMT command, required after type3. No default FEM. */
    int (*connfem)(void *);
};
struct plj110_bt_download_result {
    uint32_t selected, downloaded, already_ready, last_type, last_index;
    uint64_t bytes;
};
int plj110_bt_download_mt6653(const struct plj110_bt_download_ops *, const uint8_t *,
                          size_t, struct plj110_bt_download_result *);
/* connac3 FE01 dynamic request: reload one built-in section by bin index,
 * forced to WMT framing like Android's DOWNLOAD_BY_INDEX while WORKING. */
int plj110_bt_download_dynamic(const struct plj110_bt_download_ops *, unsigned,
                           struct plj110_bt_download_result *);
int plj110_bt_download_builtin(const struct plj110_bt_download_ops *, struct plj110_bt_download_result *);
/* Board initializer calls this before pin/power/clock mutations. */
int plj110_bt_download_preflight_builtin(void);
#endif

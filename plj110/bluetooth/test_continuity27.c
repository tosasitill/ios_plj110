#include <assert.h>
#include <string.h>
#include "../kernel/src/bsd/dev/plj110_bt_continuity.h"

int main(void)
{
    struct plj110_bt_continuity s = {.generation = 7};
    struct plj110_bt_cont_event e;

    /* RPA: MSB top bits 01. Address bytes themselves are never stored. */
    uint8_t rpa[] = {1, 0x05, 0x20, 6, 1, 2, 3, 4, 5, 0x5a};
    e = plj110_cont_tx(&s, rpa, sizeof(rpa), 7);
    assert(e.kind == PLJ110_CONT_RANDOM_ADDR && e.a == 1);
    assert(s.random_addr_sets == 1 && s.rpa_sets == 1);
    uint8_t nrpa[] = {1, 0x05, 0x20, 6, 1, 2, 3, 4, 5, 0x1a};
    e = plj110_cont_tx(&s, nrpa, sizeof(nrpa), 7);
    assert(e.kind == PLJ110_CONT_RANDOM_ADDR && e.a == 0 && s.rpa_sets == 1);

    /* Adv params: non-connectable (3), own type random (1). */
    uint8_t params[19] = {1, 0x06, 0x20, 15, 0x40, 0x06, 0x40, 0x06, 3, 1};
    e = plj110_cont_tx(&s, params, sizeof(params), 7);
    assert(e.kind == PLJ110_CONT_ADV_PARAMS && e.a == 3 && e.b == 1);

    /* Adv data: flags + Apple manufacturer NearbyInfo(0x10)+AirDrop(0x05). */
    uint8_t data[] = {1, 0x08, 0x20, 21, 20,
                      2, 1, 6,
                      16, 0xff, 0x4c, 0x00,
                      0x10, 5, 1, 2, 3, 4, 5,
                      0x05, 4, 9, 9, 9, 9};
    e = plj110_cont_tx(&s, data, sizeof(data), 7);
    assert(e.kind == PLJ110_CONT_ADV_DATA && !e.a);
    assert(e.types == ((1u << 0x10) | (1u << 0x05)));
    assert(s.apple_data == 1);

    /* Non-Apple manufacturer data is not Continuity. */
    uint8_t other[] = {1, 0x08, 0x20, 8, 7, 6, 0xff, 0x75, 0x00, 1, 2, 3};
    e = plj110_cont_tx(&s, other, sizeof(other), 7);
    assert(e.kind == PLJ110_CONT_ADV_DATA && !e.types && s.apple_data == 1);

    uint8_t enable[] = {1, 0x0a, 0x20, 1, 1};
    e = plj110_cont_tx(&s, enable, sizeof(enable), 7);
    assert(e.kind == PLJ110_CONT_ADV_ENABLE && e.a == 1 && s.adv_on == 1);

    /* Resolving list + address resolution enable (peer RPA resolution). */
    uint8_t add[43] = {1, 0x27, 0x20, 39, 1};
    e = plj110_cont_tx(&s, add, sizeof(add), 7);
    assert(e.kind == PLJ110_CONT_RESOLVING && s.resolving_adds == 1);
    uint8_t res[] = {1, 0x2d, 0x20, 1, 1};
    e = plj110_cont_tx(&s, res, sizeof(res), 7);
    assert(e.kind == PLJ110_CONT_RESOLVING && s.resolution_on == 1);

    /* Command Complete status for adv enable; unrelated opcodes ignored. */
    uint8_t done[] = {4, 0x0e, 4, 1, 0x0a, 0x20, 0x0c};
    e = plj110_cont_rx(&s, done, sizeof(done));
    assert(e.kind == PLJ110_CONT_CMD_COMPLETE && e.opcode == 0x200a && e.status == 0x0c);
    uint8_t scan_done[] = {4, 0x0e, 4, 1, 0x0c, 0x20, 0};
    assert(!plj110_cont_rx(&s, scan_done, sizeof(scan_done)).kind);

    /* Legacy RX report carrying NearbyInfo from a peer. */
    uint8_t report[] = {4, 0x3e, 24, 0x02, 1,
                        3, 1, 9, 9, 9, 9, 9, 0x4a, 12,
                        11, 0xff, 0x4c, 0x00, 0x10, 5, 1, 2, 3, 4, 5, 0,
                        0xc0};
    e = plj110_cont_rx(&s, report, sizeof(report));
    assert(e.kind == PLJ110_CONT_RX_REPORT && e.a == 1);
    assert(e.types == (1u << 0x10) && s.rx_apple_reports == 1);

    /* Truncated / malformed frames are ignored, never over-read. */
    uint8_t bad[] = {4, 0x3e, 8, 0x02, 1, 3, 1, 9, 9, 30, 0xff};
    assert(!plj110_cont_rx(&s, bad, sizeof(bad)).kind);
    uint8_t badtx[] = {1, 0x08, 0x20, 4, 31, 30, 0xff, 0x4c};
    e = plj110_cont_tx(&s, badtx, sizeof(badtx), 7);
    assert(!e.kind);

    /* Generation change (new bluetoothd claim) resets counters. */
    e = plj110_cont_tx(&s, rpa, sizeof(rpa), 8);
    assert(s.generation == 8 && s.random_addr_sets == 1 && !s.adv_on);
    return 0;
}

#include <assert.h>
#include <string.h>
#include "../kernel/src/bsd/dev/plj110_bt_hci_meta.h"

/* Host contract for the default-on ACL/A2DP/HFP milestone probe:
 * link/sync issue+completion are milestones, media is counted by the
 * caller, scan/report traffic stays behind plj110_bt_evidence. */
int main(void)
{
    struct plj110_bt_hci_meta m;

    /* Create Connection TX (header-only view, as the worker passes). */
    uint8_t create[5] = {1, 0x05, 0x04, 13, 0};
    m = plj110_bt_hci_meta(create, 17, true);
    assert(m.kind && !strcmp(m.kind, "tx-command") && m.code == 0x0405);
    assert(plj110_bt_hci_milestone(m));

    /* Enhanced Setup Synchronous Connection TX (HFP SCO). */
    uint8_t esco[5] = {1, 0x3d, 0x04, 63, 0};
    m = plj110_bt_hci_meta(esco, 67, true);
    assert(m.code == 0x043d && plj110_bt_hci_milestone(m));

    /* Non-link command stays verbose-only. */
    uint8_t inquiry[5] = {1, 0x01, 0x04, 5, 0};
    m = plj110_bt_hci_meta(inquiry, 9, true);
    assert(m.code == 0x0401 && !plj110_bt_hci_milestone(m));

    /* Command Status for Create Connection, status 0x0c (disallowed). */
    uint8_t status[] = {4, 0x0f, 4, 0x0c, 1, 0x05, 0x04};
    m = plj110_bt_hci_meta(status, sizeof(status), false);
    assert(!strcmp(m.kind, "command-status") && m.code == 0x0405 &&
           m.status == 0x0c && plj110_bt_hci_milestone(m));

    /* Generic Command Complete: Auth Requested, status 0x05. */
    uint8_t complete[] = {4, 0x0e, 4, 1, 0x11, 0x04, 0x05};
    m = plj110_bt_hci_meta(complete, sizeof(complete), false);
    assert(!strcmp(m.kind, "command-complete") && m.code == 0x0411 &&
           m.status == 0x05 && plj110_bt_hci_milestone(m));

    /* Reset complete keeps its dedicated kind. */
    uint8_t reset[] = {4, 0x0e, 4, 1, 0x03, 0x0c, 0};
    m = plj110_bt_hci_meta(reset, sizeof(reset), false);
    assert(!strcmp(m.kind, "reset-complete") && plj110_bt_hci_milestone(m));

    /* Connection Complete (classic ACL up), status 0. */
    uint8_t conn[14] = {4, 0x03, 11, 0, 0,0,0,0,0,0, 0x40,0, 1, 0}; /* link type ACL */
    m = plj110_bt_hci_meta(conn, sizeof(conn), false);
    assert(!strcmp(m.kind, "classic-link") && m.status == 0 &&
           plj110_bt_hci_milestone(m));

    /* Synchronous Connection Complete (SCO up), status 0. */
    uint8_t sync[20] = {4, 0x2c, 17, 0};
    m = plj110_bt_hci_meta(sync, sizeof(sync), false);
    assert(!strcmp(m.kind, "sync-link") && plj110_bt_hci_milestone(m));

    /* Disconnection Complete, reason 0x13 in last byte, status at [3]. */
    uint8_t disc[] = {4, 0x05, 4, 0, 0x40, 0, 0x13};
    m = plj110_bt_hci_meta(disc, sizeof(disc), false);
    assert(!strcmp(m.kind, "disconnect") && plj110_bt_hci_milestone(m));

    /* ACL data (A2DP media) and SCO data (HFP voice): counted, not
     * milestones, either direction. */
    uint8_t acl[5] = {2, 0x40, 0x20, 0xbc, 0x02}; /* 700-byte payload */
    m = plj110_bt_hci_meta(acl, 705, true);
    assert(!strcmp(m.kind, "tx-data") && m.code == 2 &&
           !plj110_bt_hci_milestone(m));
    m = plj110_bt_hci_meta(acl, 705, false);
    assert(!strcmp(m.kind, "rx-data") && m.code == 2);
    uint8_t sco[4] = {3, 0x41, 0x00, 60};
    m = plj110_bt_hci_meta(sco, 64, true);
    assert(!strcmp(m.kind, "tx-data") && m.code == 3 &&
           !plj110_bt_hci_milestone(m));
    m = plj110_bt_hci_meta(sco, 64, false);
    assert(!strcmp(m.kind, "rx-data") && m.code == 3);

    /* Malformed / truncated frames classify as nothing. */
    uint8_t bad[] = {4, 0x03, 11, 0};
    m = plj110_bt_hci_meta(bad, sizeof(bad), false);
    assert(!m.kind && !plj110_bt_hci_milestone(m));
    m = plj110_bt_hci_meta(NULL, 0, false);
    assert(!m.kind);

    return 0;
}

// SPDX-License-Identifier: BSD-2-Clause
// Host-only lifecycle test. Replace decoding with abstract observations: no
// protocol frames, device, network stack, sockets or actual command dispatch.
#include <cassert>
#include <cstdint>
#include <cstdio>
#define COACHZ_BB_DATA_H
#define CBD_WDS_BIND_MUX_DATA_PORT 0x7fffu
static struct {
    uint8_t view[5], value[2];
    uint16_t kind, txn;
    uint32_t error, handle;
} event;
static bool cbd_sdu_ok(const uint8_t *p, uint32_t) { return p == event.view; }
static uint16_t cbd_rd16(const uint8_t *p) {
    assert(p == event.view + 1 || p == event.view + 3);
    return p == event.view + 1 ? event.txn : event.kind;
}
static uint32_t cbd_error(const uint8_t *, uint32_t) { return event.error; }
static uint32_t cbd_u32(const uint8_t *, uint32_t, uint32_t) { return event.handle; }
static const uint8_t *cbd_find(const uint8_t *, uint32_t, uint32_t, uint32_t *len) {
    *len = event.view[0] == 4 ? 2 : 1;
    return event.value;
}
#include "qcom/baseband/coachz_bb_pdp.h"

enum { Intent = 0, Completion = 2, Change = 4 };
static int observe(cbp_client &c, uint8_t type, uint16_t kind, uint16_t txn,
                   uint8_t value = 0, uint32_t error = 0, uint32_t handle = 0xffffffffu) {
    event = {};
    event.view[0] = type;
    event.kind = kind; event.txn = txn; event.value[0] = value;
    event.error = error; event.handle = handle;
    return cbp_observe(&c, event.view, sizeof event.view);
}
static cbp_client session(unsigned family) {
    cbp_client c{};
    c.mux = 1; c.family = family; c.active = 1; c.settings = cbp_family_bit(family); c.handle = 81;
    return c;
}
int main() {
    for (unsigned old = 4; old <= 6; old += 2) {
        const unsigned requested = 10 - old;
        const unsigned mask = cbp_family_bit(old);
        auto c = session(old);
        assert(observe(c, Intent, CBP_START, 11, requested));
        const unsigned pending = cbp_active_families(&c, 1, 1);
        assert(observe(c, Completion, CBP_START, 11, 0, 1));
        const unsigned failed = cbp_active_families(&c, 1, 1);
        if (pending != mask || failed != mask) {
            std::fprintf(stderr, "FAIL: old=%u, initial mask=%u pending=%u failed=%u\n", old, mask, pending, failed);
            return 1;
        }
        assert(c.active && c.handle == 81 && c.settings == mask && !c.start_pending);
        assert(observe(c, Intent, CBP_START, 12, requested));
        assert(!observe(c, Completion, CBP_START, 11, 0, 0, 82)); // stale
        assert(c.family == old && c.handle == 81 && c.start_pending);
        assert(observe(c, Completion, CBP_START, 12)); // absent handle
        assert(c.family == old && c.handle == 81 && !c.start_pending);
        assert(observe(c, Intent, CBP_START, 13, requested));
        assert(observe(c, Completion, CBP_START, 13, 0, 0, 83));
        assert(c.active && c.family == requested && c.handle == 83 && !c.settings);
        assert(cbp_active_families(&c, 1, 1) == cbp_family_bit(requested));
        assert(!observe(c, Completion, CBP_START, 13, 0, 0, 84)); // duplicate
        assert(c.handle == 83 && c.family == requested);
        assert(observe(c, Intent, CBP_START, 14, old));
        assert(observe(c, Intent, CBP_START, 15)); // replacement inherits current family
        assert(!observe(c, Completion, CBP_START, 14, 0, 0, 85));
        assert(observe(c, Completion, CBP_START, 15, 0, 0, 86));
        assert(c.active && c.family == requested && c.handle == 86);
        cbp_client first{};
        first.family = old;
        first.mux = 1;
        assert(observe(first, Intent, CBP_START, 19, requested));
        assert(observe(first, Completion, CBP_STATUS, 20, 1)); // still down
        assert(!first.active && first.start_pending);
        assert(observe(first, Change, CBP_STATUS, 0, 3)); // transitional, not a disconnect
        assert(!first.active && first.start_pending);
        assert(observe(first, Change, CBP_STATUS, 0, 2));
        assert(!cbp_active_families(&first, 1, 1)); // no stale default until confirmed
        assert(observe(first, Completion, CBP_START, 19, 0, 0, 87));
        assert(cbp_active_families(&first, 1, 1) == cbp_family_bit(requested));
        for (unsigned cancel = 0; cancel < 4; ++cancel) {
            cbp_client pair[] = {session(old), session(requested)};
            assert(observe(pair[0], Intent, CBP_START, 15, requested));
            assert(cbp_active_families(pair, 2, 1) == 3);
            if (cancel == 0) {
                assert(observe(pair[0], Intent, CBP_STOP, 16));
                assert(observe(pair[0], Completion, CBP_STOP, 16));
            } else if (cancel == 1) {
                assert(observe(pair[0], Change, CBP_STATUS, 0, 1));
            } else if (cancel == 2) {
                assert(observe(pair[0], Completion, CBP_STATUS, 16, 1));
            } else {
                assert(observe(pair[0], Intent, CBD_WDS_BIND_MUX_DATA_PORT, 17, 2));
                assert(observe(pair[0], Completion, CBD_WDS_BIND_MUX_DATA_PORT, 17));
            }
            assert(!observe(pair[0], Completion, CBP_START, 15, 0, 0, 84));
            assert(!pair[0].active && !pair[0].handle && !pair[0].start_pending);
            assert(cbp_active_families(pair, 2, 1) == cbp_family_bit(requested));
            assert(!cbp_active_families(pair, 2, 2));
        }
    }
    std::puts("PASS: IPv4/IPv6 live route preserved pending/failed, stale rejected, successful replacement, stop/disconnect/rebind");
}

#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Consecutive-register run detection for sensor table burst writes
 * (host-testable, no hardware access).
 *
 * Vendor table loads use adaptor_i2c_wr_seq_p8/p16: one I2C message with
 * the 16-bit start register followed by consecutive payload, and the
 * sensor auto-increments its register address. Loading the same tables
 * one register per message costs ~350 us per pair on the AP FIFO path
 * (guard + control batches + wire time at 378 kHz); the ultra-wide init
 * table alone is 2600 word pairs, ~1.1 s of every switch to it (r2194).
 *
 * A run is a maximal sequence of pairs whose registers advance by `step`
 * (1 for byte tables, 2 for word tables), capped at `cap` pairs so the
 * message fits the 16-byte AP FIFO (2 address bytes + payload). A
 * `special` register (stream/group/page controls) is always written
 * alone and also terminates a run before it, so burst payload can never
 * flow into a control register the single-write path would have gated. */
/* AP FIFO message cap: 2 address bytes + payload. Kept here because the
 * table loaders are included before CAM_I2C_FIFO_BYTES is defined; the
 * session layer static-asserts the two agree. */
#define PLJ110_CAM_BURST_MSG_BYTES 16u
typedef bool (*plj110_cam_burst_special)(uint16_t reg);

static inline unsigned plj110_cam_burst_run(const uint16_t *pairs,
    uint32_t n_pairs, uint32_t start, uint16_t step, unsigned cap,
    plj110_cam_burst_special special)
{
    unsigned count = 1;
    if (!pairs || start >= n_pairs || !cap) return 0;
    if (special && special(pairs[start * 2])) return 1;
    while (count < cap && start + count < n_pairs) {
        uint16_t prev = pairs[(start + count - 1) * 2];
        uint16_t next = pairs[(start + count) * 2];
        if (next != (uint16_t)(prev + step)) break;
        if (special && special(next)) break;
        count++;
    }
    return count;
}

/* SPDX-License-Identifier: MIT */
/* Host check of objc/plj110nm_record.h (contract section 1): init, pushes with 8-byte aligned arena
 * offsets and copied pass_id, push_inline with a tail, use/range tables, growth, sticky error,
 * reset and free. Built with cc -std=c99 -Wall -Werror by tools/run_host_checks.sh. */
#include <stdio.h>
#include <string.h>
#include "plj110nm_record.h"

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

int main(void) {
    PLJ110NmRecorder r;
    PLJ110NmBarrierPayload bar = { 8u, 2u };
    PLJ110NmBindPayload bind;
    const uint32_t words[3] = { 1u, 2u, 3u };
    const uint8_t tail[5] = { 9, 8, 7, 6, 5 };
    PLJ110NmResourceToken tok;
    PLJ110NmPhysRange rng;
    uint8_t *p1, *p2, *p3;
    uint32_t i;

    plj110nm_rec_init(&r);
    CHECK(r.cmd_count == 0 && r.payload_bytes == 0 && r.error == PLJ110NM_OK && r.payload == NULL);

    /* 8-byte record at arena offset 0. */
    p1 = plj110nm_rec_push(&r, PLJ110NM_OPCODE_BARRIER, &bar, sizeof bar);
    CHECK(p1 != NULL && r.error == PLJ110NM_OK);
    CHECK(p1 == r.payload);
    CHECK(memcmp(p1, &bar, sizeof bar) == 0);

    /* 12-byte record with pass id 2: starts at 8, the next record is padded to 24. */
    r.pass_id = 2;
    p2 = plj110nm_rec_push(&r, PLJ110NM_OPCODE_NOP, words, sizeof words);
    CHECK(p2 != NULL && r.error == PLJ110NM_OK);
    CHECK(p2 == r.payload + 8);
    CHECK(memcmp(p2, words, sizeof words) == 0);

    /* Payload record followed by a 5-byte tail, both in one command. */
    memset(&bind, 0, sizeof bind);
    bind.tail_bytes = (uint32_t)sizeof tail;
    p3 = plj110nm_rec_push_inline(&r, PLJ110NM_OPCODE_SET_BINDINGS, &bind, sizeof bind, tail, (uint32_t)sizeof tail);
    CHECK(p3 != NULL && r.error == PLJ110NM_OK);
    CHECK(p3 == r.payload + 24);
    CHECK(memcmp(p3 + sizeof bind, tail, sizeof tail) == 0);

    CHECK(r.cmd_count == 3);
    CHECK(r.cmds[0].payload_offset == 0 && r.cmds[0].payload_bytes == 8);
    CHECK(r.cmds[1].payload_offset == 8 && r.cmds[1].payload_bytes == 12);
    CHECK(r.cmds[2].payload_offset == 24 && r.cmds[2].payload_bytes == (uint32_t)(sizeof bind + sizeof tail));
    for (i = 0; i < r.cmd_count; ++i) CHECK(r.cmds[i].payload_offset % 8 == 0);
    CHECK(r.cmds[0].pass_id == 0 && r.cmds[1].pass_id == 2 && r.cmds[2].pass_id == 2);
    CHECK(r.payload_bytes == (uint32_t)(24 + sizeof bind + sizeof tail));

    /* Resource tokens and ranges. */
    memset(&tok, 0, sizeof tok);
    tok.id = 7;
    tok.generation = 1;
    plj110nm_rec_use(&r, tok);
    CHECK(r.resource_count == 1 && r.resources[0].id == 7 && r.error == PLJ110NM_OK);
    memset(&rng, 0, sizeof rng);
    rng.bo_handle = 1;
    rng.bytes = 64;
    plj110nm_rec_range(&r, rng);
    CHECK(r.range_count == 1 && r.ranges[0].bytes == 64 && r.error == PLJ110NM_OK);

    /* Growth past the first capacity keeps every offset valid. */
    for (i = 0; i < 40; ++i) {
        CHECK(plj110nm_rec_push(&r, PLJ110NM_OPCODE_NOP, &i, sizeof i) != NULL);
    }
    CHECK(r.cmd_count == 43 && r.error == PLJ110NM_OK);
    for (i = 0; i < r.cmd_count; ++i) CHECK(r.cmds[i].payload_offset % 8 == 0);
    {
        uint32_t last;
        memcpy(&last, r.payload + r.cmds[42].payload_offset, sizeof last);
        CHECK(last == 39u);
    }

    /* Empty payload: NULL without an error. */
    CHECK(plj110nm_rec_push(&r, PLJ110NM_OPCODE_NOP, NULL, 0) == NULL && r.error == PLJ110NM_OK);
    CHECK(r.cmds[r.cmd_count - 1].payload_offset == 0 && r.cmds[r.cmd_count - 1].payload_bytes == 0);

    /* Invalid argument makes the error sticky: later pushes are refused. */
    CHECK(plj110nm_rec_push(&r, PLJ110NM_OPCODE_NOP, NULL, 4) == NULL);
    CHECK(r.error == PLJ110NM_ERR_INVALID_ARG);
    CHECK(plj110nm_rec_push(&r, PLJ110NM_OPCODE_NOP, &i, sizeof i) == NULL && r.cmd_count == 44);

    /* Reset starts a new batch and keeps the capacities. */
    plj110nm_rec_reset(&r);
    CHECK(r.error == PLJ110NM_OK && r.cmd_count == 0 && r.payload_bytes == 0 && r.range_count == 0);
    CHECK(r.cmd_cap >= 44 && r.payload_cap > 0);
    CHECK(plj110nm_rec_push(&r, PLJ110NM_OPCODE_NOP, words, sizeof words) != NULL && r.cmds[0].payload_offset == 0);

    plj110nm_rec_free(&r);
    CHECK(r.cmds == NULL && r.cmd_cap == 0 && r.payload == NULL && r.resources == NULL && r.ranges == NULL);

    if (failures) {
        fprintf(stderr, "record header: %d failures\n", failures);
        return 1;
    }
    puts("record header ok");
    return 0;
}

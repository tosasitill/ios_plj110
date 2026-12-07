/* SPDX-License-Identifier: MIT */
/* x9nm_record.h: header-only recorder of the command_batch wire format (contract section 1).
 * Encoders append commands, payloads, resource tokens and cache ranges here without any FFI call;
 * x9nm_batch_commit_recorded() (objc/x9nm.h) serializes the arena once at commit.
 * Plain C99, usable from C, C++ and ObjC++. Owner: R.
 *
 * Payload arena: each non-empty payload starts on an 8-byte boundary; X9nmCommand.payload_offset is
 * relative to the arena start and payload_bytes includes any inline tail. Pointers returned by the
 * push functions are valid until the next push on the same recorder (the arena may move). */
#ifndef X9NM_RECORD_H
#define X9NM_RECORD_H
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../schema/include/x9nm/resource_contract.h"
#include "../schema/include/x9nm/fence_contract.h"
#include "../schema/include/x9nm/command_batch.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Status codes of the x9nm_* ABI (returned by FFI calls, kept sticky in X9nmRecorder.error). */
enum {
    X9NM_OK = 0,
    X9NM_ERR_INVALID_ARG = -1,
    X9NM_ERR_BACKEND = -2,
    X9NM_ERR_PLAN = -3,
    X9NM_ERR_UNSUPPORTED = -5,
    X9NM_ERR_FAULT = -6,
    X9NM_ERR_NO_MEMORY = -7,
    X9NM_ERR_TIMEOUT = -10,
    X9NM_ERR_LOST = -11,
    X9NM_ERR_PANIC = -99,
};

typedef struct X9nmRecorder { /* fields public for inlining; the Rust side mirrors this layout (72 bytes) */
    X9nmCommand *cmds; uint32_t cmd_count, cmd_cap;
    uint8_t *payload; uint32_t payload_bytes, payload_cap;
    X9nmResourceToken *resources; uint32_t resource_count, resource_cap;  /* every resource the batch names */
    X9nmPhysRange *ranges; uint32_t range_count, range_cap;
    uint32_t pass_id; int32_t error;    /* sticky X9NM_ERR_NO_MEMORY / X9NM_ERR_INVALID_ARG */
} X9nmRecorder;

static inline void x9nm_rec_init(X9nmRecorder *r) { memset(r, 0, sizeof *r); }

static inline void x9nm_rec_free(X9nmRecorder *r) {
    free(r->cmds);
    free(r->payload);
    free(r->resources);
    free(r->ranges);
    x9nm_rec_init(r);
}

/* Starts a new batch: counts, pass id and the sticky error are cleared; capacities are kept. */
static inline void x9nm_rec_reset(X9nmRecorder *r) {
    r->cmd_count = 0;
    r->payload_bytes = 0;
    r->resource_count = 0;
    r->range_count = 0;
    r->pass_id = 0;
    r->error = X9NM_OK;
}

/* Capacity that holds `need` entries (doubling, clamped to `max`); 0 when need exceeds max. */
static inline uint32_t x9nm_rec_next_cap(uint32_t cap, uint32_t need, uint32_t max) {
    uint64_t c;
    if (need <= cap) return cap;
    if (need > max) return 0;
    c = cap ? (uint64_t)cap * 2u : 16u;
    if (c < need) c = need;
    if (c > max) c = max;
    return (uint32_t)c;
}

static inline void *x9nm_rec_fail(X9nmRecorder *r, int32_t code) {
    if (r->error == X9NM_OK) r->error = code;
    return NULL;
}

static inline void *x9nm_rec_push_impl(X9nmRecorder *r, uint16_t opcode, const void *payload, uint32_t bytes,
                                       const void *tail, uint32_t tail_bytes) {
    uint64_t total = (uint64_t)bytes + tail_bytes;
    uint32_t at, cap;
    X9nmCommand *cmd;
    uint8_t *arena;
    if (r->error != X9NM_OK) return NULL;
    if ((bytes && !payload) || (tail_bytes && !tail)) return x9nm_rec_fail(r, X9NM_ERR_INVALID_ARG);
    if (r->cmd_count >= X9NM_BATCH_MAX_COMMANDS) return x9nm_rec_fail(r, X9NM_ERR_NO_MEMORY);
    at = (r->payload_bytes + 7u) & ~7u;
    if ((uint64_t)at + total > X9NM_BATCH_MAX_BYTES / 2) return x9nm_rec_fail(r, X9NM_ERR_NO_MEMORY);

    cap = x9nm_rec_next_cap(r->cmd_cap, r->cmd_count + 1u, X9NM_BATCH_MAX_COMMANDS);
    if (!cap) return x9nm_rec_fail(r, X9NM_ERR_NO_MEMORY);
    if (cap != r->cmd_cap) {
        cmd = (X9nmCommand *)realloc(r->cmds, (size_t)cap * sizeof *cmd);
        if (!cmd) return x9nm_rec_fail(r, X9NM_ERR_NO_MEMORY);
        r->cmds = cmd;
        r->cmd_cap = cap;
    }
    if (total) {
        cap = x9nm_rec_next_cap(r->payload_cap, (uint32_t)(at + total), X9NM_BATCH_MAX_BYTES / 2);
        if (!cap) return x9nm_rec_fail(r, X9NM_ERR_NO_MEMORY);
        if (cap != r->payload_cap) {
            arena = (uint8_t *)realloc(r->payload, cap);
            if (!arena) return x9nm_rec_fail(r, X9NM_ERR_NO_MEMORY);
            r->payload = arena;
            r->payload_cap = cap;
        }
        if (at > r->payload_bytes) memset(r->payload + r->payload_bytes, 0, at - r->payload_bytes);
        if (bytes) memcpy(r->payload + at, payload, bytes);
        if (tail_bytes) memcpy(r->payload + at + bytes, tail, tail_bytes);
        r->payload_bytes = (uint32_t)(at + total);
    }
    cmd = &r->cmds[r->cmd_count++];
    cmd->opcode = opcode;
    cmd->flags = 0;
    cmd->payload_offset = total ? at : 0;
    cmd->payload_bytes = (uint32_t)total;
    cmd->pass_id = r->pass_id;
    return total ? r->payload + at : NULL;
}

/* Appends one command with a copied payload. Returns the copy, or NULL: NULL with r->error == X9NM_OK
 * means an empty payload; otherwise the recorder failed (sticky). */
static inline void *x9nm_rec_push(X9nmRecorder *r, uint16_t opcode, const void *payload, uint32_t bytes) {
    return x9nm_rec_push_impl(r, opcode, payload, bytes, NULL, 0);
}

/* As x9nm_rec_push, with `tail_bytes` of data copied directly after the payload (BYTES bindings). */
static inline void *x9nm_rec_push_inline(X9nmRecorder *r, uint16_t opcode, const void *payload, uint32_t bytes,
                                         const void *tail, uint32_t tail_bytes) {
    return x9nm_rec_push_impl(r, opcode, payload, bytes, tail, tail_bytes);
}

/* Names a resource of the batch. No dedup here: the planner merges repeated tokens. */
static inline void x9nm_rec_use(X9nmRecorder *r, X9nmResourceToken t) {
    uint32_t cap;
    X9nmResourceToken *p;
    if (r->error != X9NM_OK) return;
    cap = x9nm_rec_next_cap(r->resource_cap, r->resource_count + 1u, X9NM_BATCH_MAX_RESOURCES);
    if (!cap) { x9nm_rec_fail(r, X9NM_ERR_NO_MEMORY); return; }
    if (cap != r->resource_cap) {
        p = (X9nmResourceToken *)realloc(r->resources, (size_t)cap * sizeof *p);
        if (!p) { x9nm_rec_fail(r, X9NM_ERR_NO_MEMORY); return; }
        r->resources = p;
        r->resource_cap = cap;
    }
    r->resources[r->resource_count++] = t;
}

/* Records a physical range for cache maintenance (merged by the planner). */
static inline void x9nm_rec_range(X9nmRecorder *r, X9nmPhysRange pr) {
    uint32_t cap;
    X9nmPhysRange *p;
    if (r->error != X9NM_OK) return;
    cap = x9nm_rec_next_cap(r->range_cap, r->range_count + 1u, X9NM_BATCH_MAX_RANGES);
    if (!cap) { x9nm_rec_fail(r, X9NM_ERR_NO_MEMORY); return; }
    if (cap != r->range_cap) {
        p = (X9nmPhysRange *)realloc(r->ranges, (size_t)cap * sizeof *p);
        if (!p) { x9nm_rec_fail(r, X9NM_ERR_NO_MEMORY); return; }
        r->ranges = p;
        r->range_cap = cap;
    }
    r->ranges[r->range_count++] = pr;
}

#ifdef __cplusplus
}
#endif
#endif

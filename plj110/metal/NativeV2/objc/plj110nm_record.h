/* SPDX-License-Identifier: MIT */
/* plj110nm_record.h: header-only recorder of the command_batch wire format (contract section 1).
 * Encoders append commands, payloads, resource tokens and cache ranges here without any FFI call;
 * plj110nm_batch_commit_recorded() (objc/plj110nm.h) serializes the arena once at commit.
 * Plain C99, usable from C, C++ and ObjC++. Owner: R.
 *
 * Payload arena: each non-empty payload starts on an 8-byte boundary; PLJ110NmCommand.payload_offset is
 * relative to the arena start and payload_bytes includes any inline tail. Pointers returned by the
 * push functions are valid until the next push on the same recorder (the arena may move). */
#ifndef PLJ110NM_RECORD_H
#define PLJ110NM_RECORD_H
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../schema/include/plj110nm/resource_contract.h"
#include "../schema/include/plj110nm/fence_contract.h"
#include "../schema/include/plj110nm/command_batch.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Status codes of the plj110nm_* ABI (returned by FFI calls, kept sticky in PLJ110NmRecorder.error). */
enum {
    PLJ110NM_OK = 0,
    PLJ110NM_ERR_INVALID_ARG = -1,
    PLJ110NM_ERR_BACKEND = -2,
    PLJ110NM_ERR_PLAN = -3,
    PLJ110NM_ERR_UNSUPPORTED = -5,
    PLJ110NM_ERR_FAULT = -6,
    PLJ110NM_ERR_NO_MEMORY = -7,
    PLJ110NM_ERR_TIMEOUT = -10,
    PLJ110NM_ERR_LOST = -11,
    PLJ110NM_ERR_PANIC = -99,
};

typedef struct PLJ110NmRecorder { /* fields public for inlining; the Rust side mirrors this layout (72 bytes) */
    PLJ110NmCommand *cmds; uint32_t cmd_count, cmd_cap;
    uint8_t *payload; uint32_t payload_bytes, payload_cap;
    PLJ110NmResourceToken *resources; uint32_t resource_count, resource_cap;  /* every resource the batch names */
    PLJ110NmPhysRange *ranges; uint32_t range_count, range_cap;
    uint32_t pass_id; int32_t error;    /* sticky PLJ110NM_ERR_NO_MEMORY / PLJ110NM_ERR_INVALID_ARG */
} PLJ110NmRecorder;

static inline void plj110nm_rec_init(PLJ110NmRecorder *r) { memset(r, 0, sizeof *r); }

static inline void plj110nm_rec_free(PLJ110NmRecorder *r) {
    free(r->cmds);
    free(r->payload);
    free(r->resources);
    free(r->ranges);
    plj110nm_rec_init(r);
}

/* Starts a new batch: counts, pass id and the sticky error are cleared; capacities are kept. */
static inline void plj110nm_rec_reset(PLJ110NmRecorder *r) {
    r->cmd_count = 0;
    r->payload_bytes = 0;
    r->resource_count = 0;
    r->range_count = 0;
    r->pass_id = 0;
    r->error = PLJ110NM_OK;
}

/* Capacity that holds `need` entries (doubling, clamped to `max`); 0 when need exceeds max. */
static inline uint32_t plj110nm_rec_next_cap(uint32_t cap, uint32_t need, uint32_t max) {
    uint64_t c;
    if (need <= cap) return cap;
    if (need > max) return 0;
    c = cap ? (uint64_t)cap * 2u : 16u;
    if (c < need) c = need;
    if (c > max) c = max;
    return (uint32_t)c;
}

static inline void *plj110nm_rec_fail(PLJ110NmRecorder *r, int32_t code) {
    if (r->error == PLJ110NM_OK) r->error = code;
    return NULL;
}

static inline void *plj110nm_rec_push_impl(PLJ110NmRecorder *r, uint16_t opcode, const void *payload, uint32_t bytes,
                                       const void *tail, uint32_t tail_bytes) {
    uint64_t total = (uint64_t)bytes + tail_bytes;
    uint32_t at, cap;
    PLJ110NmCommand *cmd;
    uint8_t *arena;
    if (r->error != PLJ110NM_OK) return NULL;
    if ((bytes && !payload) || (tail_bytes && !tail)) return plj110nm_rec_fail(r, PLJ110NM_ERR_INVALID_ARG);
    if (r->cmd_count >= PLJ110NM_BATCH_MAX_COMMANDS) return plj110nm_rec_fail(r, PLJ110NM_ERR_NO_MEMORY);
    at = (r->payload_bytes + 7u) & ~7u;
    if ((uint64_t)at + total > PLJ110NM_BATCH_MAX_BYTES / 2) return plj110nm_rec_fail(r, PLJ110NM_ERR_NO_MEMORY);

    cap = plj110nm_rec_next_cap(r->cmd_cap, r->cmd_count + 1u, PLJ110NM_BATCH_MAX_COMMANDS);
    if (!cap) return plj110nm_rec_fail(r, PLJ110NM_ERR_NO_MEMORY);
    if (cap != r->cmd_cap) {
        cmd = (PLJ110NmCommand *)realloc(r->cmds, (size_t)cap * sizeof *cmd);
        if (!cmd) return plj110nm_rec_fail(r, PLJ110NM_ERR_NO_MEMORY);
        r->cmds = cmd;
        r->cmd_cap = cap;
    }
    if (total) {
        cap = plj110nm_rec_next_cap(r->payload_cap, (uint32_t)(at + total), PLJ110NM_BATCH_MAX_BYTES / 2);
        if (!cap) return plj110nm_rec_fail(r, PLJ110NM_ERR_NO_MEMORY);
        if (cap != r->payload_cap) {
            arena = (uint8_t *)realloc(r->payload, cap);
            if (!arena) return plj110nm_rec_fail(r, PLJ110NM_ERR_NO_MEMORY);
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

/* Appends one command with a copied payload. Returns the copy, or NULL: NULL with r->error == PLJ110NM_OK
 * means an empty payload; otherwise the recorder failed (sticky). */
static inline void *plj110nm_rec_push(PLJ110NmRecorder *r, uint16_t opcode, const void *payload, uint32_t bytes) {
    return plj110nm_rec_push_impl(r, opcode, payload, bytes, NULL, 0);
}

/* As plj110nm_rec_push, with `tail_bytes` of data copied directly after the payload (BYTES bindings). */
static inline void *plj110nm_rec_push_inline(PLJ110NmRecorder *r, uint16_t opcode, const void *payload, uint32_t bytes,
                                         const void *tail, uint32_t tail_bytes) {
    return plj110nm_rec_push_impl(r, opcode, payload, bytes, tail, tail_bytes);
}

/* Names a resource of the batch. No dedup here: the planner merges repeated tokens. */
static inline void plj110nm_rec_use(PLJ110NmRecorder *r, PLJ110NmResourceToken t) {
    uint32_t cap;
    PLJ110NmResourceToken *p;
    if (r->error != PLJ110NM_OK) return;
    cap = plj110nm_rec_next_cap(r->resource_cap, r->resource_count + 1u, PLJ110NM_BATCH_MAX_RESOURCES);
    if (!cap) { plj110nm_rec_fail(r, PLJ110NM_ERR_NO_MEMORY); return; }
    if (cap != r->resource_cap) {
        p = (PLJ110NmResourceToken *)realloc(r->resources, (size_t)cap * sizeof *p);
        if (!p) { plj110nm_rec_fail(r, PLJ110NM_ERR_NO_MEMORY); return; }
        r->resources = p;
        r->resource_cap = cap;
    }
    r->resources[r->resource_count++] = t;
}

/* Records a physical range for cache maintenance (merged by the planner). */
static inline void plj110nm_rec_range(PLJ110NmRecorder *r, PLJ110NmPhysRange pr) {
    uint32_t cap;
    PLJ110NmPhysRange *p;
    if (r->error != PLJ110NM_OK) return;
    cap = plj110nm_rec_next_cap(r->range_cap, r->range_count + 1u, PLJ110NM_BATCH_MAX_RANGES);
    if (!cap) { plj110nm_rec_fail(r, PLJ110NM_ERR_NO_MEMORY); return; }
    if (cap != r->range_cap) {
        p = (PLJ110NmPhysRange *)realloc(r->ranges, (size_t)cap * sizeof *p);
        if (!p) { plj110nm_rec_fail(r, PLJ110NM_ERR_NO_MEMORY); return; }
        r->ranges = p;
        r->range_cap = cap;
    }
    r->ranges[r->range_count++] = pr;
}

#ifdef __cplusplus
}
#endif
#endif

// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2: indirect command buffer (ICB) fragment core.
// Plain C++ (no Objective-C, no Metal headers) so the host can test it:
// tools/tests/test_icb_host.cpp. Used by PLJ110NMV2Indirect.mm.
//
// Model: each indirect command is materialized once, at ICB encode time, into an
// ICBFragment -- a self-contained slice of the command_batch wire format (the same
// PLJ110NmCommand / payload arena / resource tokens a direct encoder records into
// PLJ110NmRecorder, objc/plj110nm_record.h). Executing an ICB splices the fragments
// of the requested range into the executing encoder's recorder, in slot order, so
// the planner sees exactly the command stream direct encoding would have produced.
// The CPU saving is the encode work paid once instead of per frame; execute is a
// memcpy-class splice (per command, or one bulk append for an optimized range).
// GPU-encoded ICBs (a kernel writing commands through an argument buffer, or an
// execution range read from GPU memory) are not claimed here and refuse honestly
// in PLJ110NMV2Indirect.mm / PLJ110NMV2ArgumentEncoder.mm.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <vector>

namespace plj110nmv2 {

// Wire mirrors of PLJ110NmCommand / PLJ110NmResourceToken (schema command_batch.h);
// PLJ110NMV2Indirect.mm static_asserts the layouts match.
struct ICBCmd {
    uint16_t opcode, flags;
    uint32_t payload_offset, payload_bytes, pass_id;
};
struct ICBToken {
    uint64_t id;
    uint32_t generation;
    uint16_t kind, flags;
};

// One materialized indirect command (or, after icb_build_blob, a merged range).
// Payload offsets are fragment-relative, each payload 8-byte aligned, exactly as
// PLJ110NmRecorder lays them out. The masks name the encoder state the fragment
// overwrites when spliced into a pass, so the executing encoder can restore its
// own bindings afterwards (Metal: executeCommandsInBuffer: does not change the
// encoder's state).
struct ICBFragment {
    std::vector<ICBCmd> cmds;
    std::vector<uint8_t> payload;
    std::vector<ICBToken> tokens;
    uint32_t vertex_mask = 0;    // vertex buffer indices bound (bit i = index i)
    uint32_t fragment_mask = 0;  // fragment buffer indices bound
    uint32_t kernel_mask = 0;    // kernel buffer indices bound
    uint32_t tgmem_mask = 0;     // threadgroup memory indices set
    bool pipeline_bound = false; // fragment binds a pipeline state
    bool empty() const { return cmds.empty(); }
};

// Internal consistency: every payload lies inside the arena, 8-byte aligned.
static inline bool icb_fragment_valid(const ICBFragment &f) {
    for (const ICBCmd &c : f.cmds) {
        if (c.payload_bytes) {
            if (c.payload_offset & 7u) return false;
            if ((uint64_t)c.payload_offset + c.payload_bytes > f.payload.size()) return false;
        }
    }
    return true;
}

// Merges fragments (NULL / empty entries are skipped: reset slots are no-ops) into
// one blob fragment whose payload arena is the concatenation of the inputs', each
// re-aligned to 8 bytes, with command payload offsets fixed up. This is what
// optimizeIndirectCommandBuffer:withRange: caches, so a repeated execute of the
// same range is one bulk append instead of a per-command splice. False on an
// invalid fragment or size overflow; `out` is then untouched.
static inline bool icb_build_blob(const ICBFragment *const *frags, size_t count, ICBFragment &out) {
    ICBFragment blob;
    uint64_t payload_total = 0;
    size_t cmd_total = 0, token_total = 0;
    for (size_t i = 0; i < count; ++i) {
        const ICBFragment *f = frags[i];
        if (!f || f->empty()) continue;
        if (!icb_fragment_valid(*f)) return false;
        payload_total += (f->payload.size() + 7u) & ~(uint64_t)7u;
        cmd_total += f->cmds.size();
        token_total += f->tokens.size();
        if (payload_total > 0xffffffffull || cmd_total > 0xffffffffu) return false;
    }
    blob.cmds.reserve(cmd_total);
    blob.payload.reserve((size_t)payload_total);
    blob.tokens.reserve(token_total);
    for (size_t i = 0; i < count; ++i) {
        const ICBFragment *f = frags[i];
        if (!f || f->empty()) continue;
        while (blob.payload.size() & 7u) blob.payload.push_back(0);
        uint32_t base = (uint32_t)blob.payload.size();
        blob.payload.insert(blob.payload.end(), f->payload.begin(), f->payload.end());
        for (ICBCmd c : f->cmds) {
            if (c.payload_bytes) c.payload_offset += base;
            blob.cmds.push_back(c);
        }
        blob.tokens.insert(blob.tokens.end(), f->tokens.begin(), f->tokens.end());
        blob.vertex_mask |= f->vertex_mask;
        blob.fragment_mask |= f->fragment_mask;
        blob.kernel_mask |= f->kernel_mask;
        blob.tgmem_mask |= f->tgmem_mask;
        blob.pipeline_bound = blob.pipeline_bound || f->pipeline_bound;
    }
    // One token per resource in the blob, however many commands name it: execute
    // then pays rec_use once per resource, not once per command.
    std::sort(blob.tokens.begin(), blob.tokens.end(), [](const ICBToken &a, const ICBToken &b) {
        if (a.id != b.id) return a.id < b.id;
        if (a.kind != b.kind) return a.kind < b.kind;
        return a.generation < b.generation;
    });
    blob.tokens.erase(std::unique(blob.tokens.begin(), blob.tokens.end(), [](const ICBToken &a, const ICBToken &b) {
        return a.id == b.id && a.kind == b.kind && a.generation == b.generation;
    }), blob.tokens.end());
    out = std::move(blob);
    return true;
}

// Splices one fragment into a recorder through its push/use callbacks
// (plj110nm_rec_push / plj110nm_rec_use). Rec is PLJ110NmRecorder or a test double
// with the same fields. Returns the number of commands appended, or -1 when the
// fragment is invalid or the recorder failed (its sticky error is then set; the
// caller refuses the command buffer, nothing is silently dropped).
template <class Rec, class Push, class Use>
static inline int icb_splice(Rec *dst, const ICBFragment &f, Push push, Use use) {
    if (!dst || dst->error || !icb_fragment_valid(f)) return -1;
    for (const ICBCmd &c : f.cmds) {
        void *p = push(dst, c.opcode, c.payload_bytes ? f.payload.data() + c.payload_offset : nullptr, c.payload_bytes);
        if (!p && c.payload_bytes) return -1;
        if (dst->error || !dst->cmd_count) return -1;
        dst->cmds[dst->cmd_count - 1].flags = c.flags;
    }
    for (const ICBToken &t : f.tokens) {
        use(dst, t);  // ICBToken is the wire layout; the callback converts if needed
        if (dst->error) return -1;
    }
    return (int)f.cmds.size();
}

// Bulk-appends a blob fragment directly into the recorder's arrays: capacity is
// grown once (doubling, as plj110nm_rec_push does), the payload arena is one
// memcpy, and command offsets are fixed up in a tight loop. This is the execute
// fast path for an optimized range. Caps mirror the recorder's own limits
// (PLJ110NM_BATCH_MAX_COMMANDS / PLJ110NM_BATCH_MAX_BYTES/2); exceeding them, an
// invalid blob, or a recorder already in error returns -1 with `dst` unchanged
// (all checks run before any mutation), so the caller can refuse cleanly.
template <class Rec, class Use>
static inline int icb_append_blob(Rec *dst, const ICBFragment &blob, uint32_t max_cmds, uint32_t max_payload, Use use) {
    if (!dst || dst->error || !icb_fragment_valid(blob)) return -1;
    uint64_t need_cmds = (uint64_t)dst->cmd_count + blob.cmds.size();
    uint32_t aligned = (dst->payload_bytes + 7u) & ~7u;
    uint64_t need_payload = (uint64_t)aligned + blob.payload.size();
    if (need_cmds > max_cmds || need_payload > max_payload) return -1;
    if (blob.cmds.empty()) return 0;
    if (need_cmds > dst->cmd_cap) {
        uint64_t cap = dst->cmd_cap ? (uint64_t)dst->cmd_cap * 2u : 16u;
        if (cap < need_cmds) cap = need_cmds;
        if (cap > max_cmds) cap = max_cmds;
        auto *cmds = (decltype(dst->cmds))realloc(dst->cmds, (size_t)cap * sizeof *dst->cmds);
        if (!cmds) return -1;
        dst->cmds = cmds;
        dst->cmd_cap = (uint32_t)cap;
    }
    if (need_payload > dst->payload_cap) {
        uint64_t cap = dst->payload_cap ? (uint64_t)dst->payload_cap * 2u : 16u;
        if (cap < need_payload) cap = need_payload;
        if (cap > max_payload) cap = max_payload;
        uint8_t *arena = (uint8_t *)realloc(dst->payload, (size_t)cap);
        if (!arena) return -1;
        dst->payload = arena;
        dst->payload_cap = (uint32_t)cap;
    }
    if (aligned > dst->payload_bytes) memset(dst->payload + dst->payload_bytes, 0, aligned - dst->payload_bytes);
    if (!blob.payload.empty()) memcpy(dst->payload + aligned, blob.payload.data(), blob.payload.size());
    dst->payload_bytes = (uint32_t)need_payload;
    for (const ICBCmd &c : blob.cmds) {
        auto &d = dst->cmds[dst->cmd_count++];
        d.opcode = c.opcode;
        d.flags = c.flags;
        d.payload_offset = c.payload_bytes ? aligned + c.payload_offset : 0;
        d.payload_bytes = c.payload_bytes;
        d.pass_id = dst->pass_id;
    }
    for (const ICBToken &t : blob.tokens) {
        use(dst, t);
        if (dst->error) return -1;
    }
    return (int)blob.cmds.size();
}

}  // namespace plj110nmv2

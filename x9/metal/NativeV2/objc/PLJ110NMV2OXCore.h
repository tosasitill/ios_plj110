// SPDX-License-Identifier: MIT
// PLJ110 NativeMetal V2 (owner OX): Tier-2 argument buffer layout and render pass splicing.
// Plain C++ (no Objective-C, no Metal headers) so the host can test it:
// tools/tests/test_ox_host.cpp. Used by PLJ110NMV2ArgumentEncoder.mm and PLJ110NMV2ParallelDeferred.mm.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <algorithm>
#include <vector>

namespace plj110nmv2 {

// ---------------------------------------------------------------------------------------------
// Argument buffers (docs/binding-model.md, Tier 2): the shader reads the argument buffer as plain
// memory through its GPU address. Buffers are 64-bit GPU addresses; textures and samplers are the
// 64-bit MTLResourceID of the device's Mali descriptor heap (plj110nm_texture_view_resource_id /
// plj110nm_sampler_resource_id); visible function tables are the GPU address of their entry array;
// pipeline states are the plj110nm pipeline handle. Constants are stored inline.

enum ArgKind : uint32_t {
    ARG_CONSTANT = 0,
    ARG_BUFFER = 1,
    ARG_TEXTURE = 2,
    ARG_SAMPLER = 3,
    ARG_FUNCTION_TABLE = 4,
    ARG_RENDER_PIPELINE = 5,
    ARG_COMPUTE_PIPELINE = 6,
    ARG_INDIRECT_COMMAND_BUFFER = 7,
    ARG_UNSUPPORTED = 8,   // acceleration structures, intersection function tables: honest refusal
    ARG_STRUCT = 9,        // reflection only: an inline struct member (its members are slots)
};

struct ArgType {
    uint32_t kind;
    uint32_t size;    // bytes of one element
    uint32_t align;   // natural alignment of one element
};

// MSL vector/matrix layout: 3-component vectors take the space of 4.
static inline ArgType arg_vector(uint32_t scalar, uint32_t rows, uint32_t cols) {
    uint32_t v = scalar * (rows == 3 ? 4 : rows);
    return ArgType{ARG_CONSTANT, v * cols, v};
}
static inline ArgType arg_handle(uint32_t kind) { return ArgType{kind, 8, 8}; }

struct ArgDecl {
    uint32_t index;                     // MTLArgumentDescriptor.index ([[id(n)]])
    ArgType type;
    uint32_t array_length;              // 0 = not an array
    uint32_t constant_block_alignment;  // 0 = none
};

struct ArgSlot {
    uint32_t index;   // argument index of this element (array element k: index + k)
    uint32_t kind;
    uint32_t offset;  // byte offset in the encoded struct
    uint32_t size;
    int32_t nested;   // layout index of the struct a pointer member points to, -1 = none
};

struct ArgLayout {
    uint32_t encoded_length = 0;
    uint32_t alignment = 1;
    std::vector<ArgSlot> slots;  // sorted by index, unique
};

struct ArgTable {
    std::vector<ArgLayout> layouts;  // [0] = root; nested encoders share the table
};

static inline bool arg_pow2(uint64_t a) { return a && !(a & (a - 1)); }

// Layout of -[MTLDevice newArgumentEncoderWithArguments:]: arguments in ascending index order, each
// at its natural alignment; a constant with constantBlockAlignment starts a block at that alignment
// (it starts a new block); arrays are contiguous; the encoded length is
// rounded up to the largest alignment. Fails on duplicate indices, bad alignments or overflow.
static inline bool layout_from_decls(std::vector<ArgDecl> decls, ArgLayout &out) {
    out = ArgLayout{};
    if (decls.empty()) return false;
    std::stable_sort(decls.begin(), decls.end(), [](const ArgDecl &a, const ArgDecl &b) { return a.index < b.index; });
    uint64_t cursor = 0, max_align = 1;
    uint64_t last_end_index = 0;
    bool first = true;
    for (const ArgDecl &d : decls) {
        if (!d.type.size || !arg_pow2(d.type.align) || d.type.kind == ARG_STRUCT) return false;
        uint64_t count = d.array_length ? d.array_length : 1;
        if (!first && d.index < last_end_index) return false;  // overlaps the previous argument's indices
        if ((uint64_t)d.index + count > 0xffffffffull) return false;
        uint64_t align = d.type.align;
        if (d.type.kind == ARG_CONSTANT && d.constant_block_alignment) {
            if (!arg_pow2(d.constant_block_alignment)) return false;
            align = std::max<uint64_t>(align, d.constant_block_alignment);
        }
        uint64_t offset = (cursor + align - 1) & ~(align - 1);
        uint64_t end = offset + count * (uint64_t)d.type.size;
        if (end > 0xffffffffull) return false;
        for (uint64_t k = 0; k < count; ++k)
            out.slots.push_back(ArgSlot{(uint32_t)(d.index + k), d.type.kind, (uint32_t)(offset + k * d.type.size), d.type.size, -1});
        cursor = end;
        max_align = std::max<uint64_t>(max_align, align);
        last_end_index = d.index + count;
        first = false;
    }
    uint64_t len = (cursor + max_align - 1) & ~(max_align - 1);
    if (len > 0xffffffffull) return false;
    out.encoded_length = (uint32_t)len;
    out.alignment = (uint32_t)max_align;
    return true;
}

// Layout given by reflection (explicit member offsets from the compiler): sorts the slots, then
// checks unique indices, bounds and non-overlap. encoded_length 0 = derive from the slots.
static inline bool layout_finalize_explicit(ArgLayout &l, uint32_t encoded_length, uint32_t alignment) {
    if (l.slots.empty()) return false;
    std::stable_sort(l.slots.begin(), l.slots.end(), [](const ArgSlot &a, const ArgSlot &b) { return a.index < b.index; });
    uint64_t end = 0;
    for (size_t i = 0; i < l.slots.size(); ++i) {
        const ArgSlot &s = l.slots[i];
        if (i && s.index == l.slots[i - 1].index) return false;
        if (!s.size) return false;
        end = std::max<uint64_t>(end, (uint64_t)s.offset + s.size);
    }
    std::vector<ArgSlot> by_offset = l.slots;
    std::sort(by_offset.begin(), by_offset.end(), [](const ArgSlot &a, const ArgSlot &b) { return a.offset < b.offset; });
    for (size_t i = 1; i < by_offset.size(); ++i)
        if ((uint64_t)by_offset[i - 1].offset + by_offset[i - 1].size > by_offset[i].offset) return false;
    if (!alignment) alignment = 1;
    if (!arg_pow2(alignment)) return false;
    if (!encoded_length) encoded_length = (uint32_t)((end + alignment - 1) & ~(uint64_t)(alignment - 1));
    if (end > encoded_length) return false;
    l.encoded_length = encoded_length;
    l.alignment = alignment;
    return true;
}

static inline const ArgSlot *find_slot(const ArgLayout &l, uint32_t index) {
    auto it = std::lower_bound(l.slots.begin(), l.slots.end(), index, [](const ArgSlot &s, uint32_t i) { return s.index < i; });
    return it != l.slots.end() && it->index == index ? &*it : nullptr;
}

// Where one 8-byte handle of kind `kind` goes for argument `index`; false when the slot does
// not exist, has another kind, or would not fit the bound window.
static inline bool handle_slot(const ArgLayout &l, uint32_t index, uint32_t kind, uint64_t window, uint32_t *offset) {
    const ArgSlot *s = find_slot(l, index);
    if (!s || s->kind != kind || s->size != 8) return false;
    if ((uint64_t)s->offset + 8 > window) return false;
    *offset = s->offset;
    return true;
}

// Byte offset of array element `element` of an encoded struct starting at `start`; false on overflow.
static inline bool element_offset(uint64_t start, uint64_t element, uint64_t encoded_length, uint64_t *out) {
    if (encoded_length && element > (UINT64_MAX - start) / encoded_length) return false;
    *out = start + element * encoded_length;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Parallel render encoders: each sub-encoder records a complete pass (BEGIN ... END) into its own
// recorder; the parallel encoder opens the real pass once and splices every sub-encoder's body
// (without its BEGIN/END) into it, in creation order. Rec is the contract's PLJ110NmRecorder (or a test
// double with the same fields); Push/Use/Range are plj110nm_rec_push / plj110nm_rec_use / plj110nm_rec_range.
// Returns the number of commands spliced, or -1 when the source is not exactly one balanced pass
// (a malformed sub-encoder recording is refused, never partially replayed).

template <class Rec, class Push, class Use, class Range>
static inline int splice_pass_body(Rec *dst, const Rec *src, uint16_t begin_op, uint16_t end_op, Push push, Use use, Range range) {
    if (!dst || !src || src->error) return -1;
    uint32_t begin = UINT32_MAX, end = UINT32_MAX;
    for (uint32_t i = 0; i < src->cmd_count; ++i) {
        uint16_t op = src->cmds[i].opcode;
        if (op == begin_op) {
            if (begin != UINT32_MAX) return -1;
            begin = i;
        } else if (op == end_op) {
            if (begin == UINT32_MAX || end != UINT32_MAX) return -1;
            end = i;
        } else if (begin == UINT32_MAX || end != UINT32_MAX) {
            return -1;  // work outside the sub-encoder's pass
        }
    }
    if (begin == UINT32_MAX || end == UINT32_MAX) return -1;
    int n = 0;
    for (uint32_t i = begin + 1; i < end; ++i) {
        const auto &c = src->cmds[i];
        if ((uint64_t)c.payload_offset + c.payload_bytes > src->payload_bytes) return -1;
        void *p = push(dst, c.opcode, c.payload_bytes ? src->payload + c.payload_offset : nullptr, c.payload_bytes);
        if (!p && c.payload_bytes) return -1;
        if (dst->error || !dst->cmd_count) return -1;
        dst->cmds[dst->cmd_count - 1].flags = c.flags;
        ++n;
    }
    for (uint32_t i = 0; i < src->resource_count; ++i) use(dst, src->resources[i]);
    for (uint32_t i = 0; i < src->range_count; ++i) range(dst, src->ranges[i]);
    return dst->error ? -1 : n;
}

}  // namespace plj110nmv2

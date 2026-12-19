// SPDX-License-Identifier: MIT
// Host test of the OX plain-C++ cores (objc/PLJ110NMV2OXCore.h): argument buffer layout and
// parallel render pass splicing. Run by tools/run_host_checks.sh.
#include "../../objc/PLJ110NMV2OXCore.h"
#include <stdio.h>
#include <stdlib.h>

using namespace plj110nmv2;
static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// Test double with the contract's PLJ110NmRecorder fields (objc/plj110nm_record.h).
struct Cmd { uint16_t opcode, flags; uint32_t payload_offset, payload_bytes, pass_id; };
struct Tok { uint64_t id; uint32_t generation; uint16_t kind, flags; };
struct Rng { uint32_t bo_handle, op; uint64_t offset, bytes; };
struct Rec {
    Cmd *cmds = nullptr; uint32_t cmd_count = 0, cmd_cap = 0;
    uint8_t *payload = nullptr; uint32_t payload_bytes = 0, payload_cap = 0;
    Tok *resources = nullptr; uint32_t resource_count = 0, resource_cap = 0;
    Rng *ranges = nullptr; uint32_t range_count = 0, range_cap = 0;
    uint32_t pass_id = 0; int32_t error = 0;
    std::vector<Cmd> c; std::vector<uint8_t> p; std::vector<Tok> r; std::vector<Rng> g;
    void sync() { cmds = c.data(); cmd_count = (uint32_t)c.size(); payload = p.data(); payload_bytes = (uint32_t)p.size();
                  resources = r.data(); resource_count = (uint32_t)r.size(); ranges = g.data(); range_count = (uint32_t)g.size(); }
};
static void *push(Rec *r, uint16_t op, const void *data, uint32_t bytes) {
    while (r->p.size() % 8) r->p.push_back(0);
    uint32_t off = (uint32_t)r->p.size();
    r->p.insert(r->p.end(), (const uint8_t *)data, (const uint8_t *)data + bytes);
    r->c.push_back(Cmd{op, 0, off, bytes, r->pass_id});
    r->sync();
    return bytes ? r->payload + off : r->payload;
}
static void use(Rec *r, Tok t) { r->r.push_back(t); r->sync(); }
static void range(Rec *r, Rng g) { r->g.push_back(g); r->sync(); }

static void test_decls() {
    // float4 (16/16), texture[3] (8/8), sampler (8/8), float3 (16/16), char (1/1)
    std::vector<ArgDecl> d = {
        {4, arg_handle(ARG_SAMPLER), 0, 0},
        {0, arg_vector(4, 4, 1), 0, 0},
        {1, arg_handle(ARG_TEXTURE), 3, 0},
        {5, arg_vector(4, 3, 1), 0, 0},
        {6, arg_vector(1, 1, 1), 0, 0},
    };
    ArgLayout l;
    CHECK(layout_from_decls(d, l));
    CHECK(l.slots.size() == 7);
    CHECK(find_slot(l, 0)->offset == 0 && find_slot(l, 0)->size == 16);
    CHECK(find_slot(l, 1)->offset == 16 && find_slot(l, 2)->offset == 24 && find_slot(l, 3)->offset == 32);
    CHECK(find_slot(l, 4)->offset == 40 && find_slot(l, 4)->kind == ARG_SAMPLER);
    CHECK(find_slot(l, 5)->offset == 48 && find_slot(l, 5)->size == 16);
    CHECK(find_slot(l, 6)->offset == 64 && find_slot(l, 6)->size == 1);
    CHECK(l.alignment == 16 && l.encoded_length == 80);
    CHECK(!find_slot(l, 7));
    uint32_t off = 0;
    CHECK(handle_slot(l, 2, ARG_TEXTURE, l.encoded_length, &off) && off == 24);
    CHECK(!handle_slot(l, 2, ARG_BUFFER, l.encoded_length, &off));
    CHECK(!handle_slot(l, 0, ARG_CONSTANT, l.encoded_length, &off));  // constants are not handles
    CHECK(!handle_slot(l, 4, ARG_SAMPLER, 44, &off));                  // window too small
    // matrices: float3x3 = 3 columns of 16 bytes; half2 = 4 bytes
    CHECK(arg_vector(4, 3, 3).size == 48 && arg_vector(4, 3, 3).align == 16);
    CHECK(arg_vector(2, 2, 1).size == 4 && arg_vector(2, 2, 1).align == 4);
    // constant block alignment starts a new block
    std::vector<ArgDecl> b = {{0, arg_vector(4, 1, 1), 0, 0}, {1, arg_vector(4, 1, 1), 0, 256}, {2, arg_vector(4, 1, 1), 0, 0}};
    CHECK(layout_from_decls(b, l));
    CHECK(find_slot(l, 1)->offset == 256 && find_slot(l, 2)->offset == 260 && l.alignment == 256 && l.encoded_length == 512);
    // duplicate / overlapping indices, bad alignment, empty
    std::vector<ArgDecl> dup = {{0, arg_handle(ARG_BUFFER), 2, 0}, {1, arg_handle(ARG_BUFFER), 0, 0}};
    CHECK(!layout_from_decls(dup, l));
    std::vector<ArgDecl> bad = {{0, arg_vector(4, 1, 1), 0, 3}};
    CHECK(!layout_from_decls(bad, l));
    CHECK(!layout_from_decls({}, l));
    // overflow
    std::vector<ArgDecl> big = {{0, arg_vector(4, 4, 4), 0x7fffffff, 0}};
    CHECK(!layout_from_decls(big, l));
}

static void test_explicit() {
    ArgLayout l;
    l.slots = {{3, ARG_TEXTURE, 8, 8, -1}, {0, ARG_BUFFER, 0, 8, 1}, {7, ARG_CONSTANT, 16, 12, -1}};
    CHECK(layout_finalize_explicit(l, 0, 16));
    CHECK(l.encoded_length == 32 && l.slots[0].index == 0 && l.slots[0].nested == 1);
    ArgLayout o;
    o.slots = {{0, ARG_BUFFER, 0, 8, -1}, {1, ARG_BUFFER, 4, 8, -1}};
    CHECK(!layout_finalize_explicit(o, 0, 8));  // overlap
    ArgLayout s;
    s.slots = {{0, ARG_BUFFER, 0, 8, -1}};
    CHECK(!layout_finalize_explicit(s, 4, 8));   // does not fit the given length
    uint64_t e = 0;
    CHECK(element_offset(64, 3, 80, &e) && e == 304);
    CHECK(!element_offset(1, UINT64_MAX / 2, 80, &e));
}

static void test_splice() {
    Rec sub, dst;
    uint32_t pass[4] = {1, 2, 3, 4}, draw[6] = {3, 0, 3, 1, 0, 0}, bind[2] = {7, 7};
    push(&sub, 1, pass, sizeof(pass));      // BEGIN_RENDER_PASS (dropped)
    push(&sub, 42, bind, sizeof(bind));     // BIND_RENDER_PIPELINE
    sub.c.back().flags = 5; sub.sync();
    push(&sub, 40, draw, sizeof(draw));     // DRAW
    push(&sub, 2, nullptr, 0);              // END_RENDER_PASS (dropped)
    use(&sub, Tok{9, 1, 1, 0});
    range(&sub, Rng{3, 1, 0, 256});
    dst.pass_id = 6;
    push(&dst, 1, pass, sizeof(pass));      // the real pass, opened by the parallel encoder
    int n = splice_pass_body(&dst, &sub, 1, 2, push, use, range);
    CHECK(n == 2);
    CHECK(dst.cmd_count == 3 && dst.cmds[1].opcode == 42 && dst.cmds[1].flags == 5 && dst.cmds[2].opcode == 40);
    CHECK(dst.cmds[2].pass_id == 6);
    CHECK(!memcmp(dst.payload + dst.cmds[2].payload_offset, draw, sizeof(draw)));
    CHECK(dst.cmds[2].payload_offset % 8 == 0);
    CHECK(dst.resource_count == 1 && dst.resources[0].id == 9 && dst.range_count == 1 && dst.ranges[0].bytes == 256);
    // malformed: no END, work outside the pass, nested BEGIN, sticky error
    Rec a; push(&a, 1, pass, 16); push(&a, 40, draw, 24);
    CHECK(splice_pass_body(&dst, &a, 1, 2, push, use, range) == -1);
    Rec b; push(&b, 30, draw, 8); push(&b, 1, pass, 16); push(&b, 2, nullptr, 0);
    CHECK(splice_pass_body(&dst, &b, 1, 2, push, use, range) == -1);
    Rec c; push(&c, 1, pass, 16); push(&c, 1, pass, 16); push(&c, 2, nullptr, 0);
    CHECK(splice_pass_body(&dst, &c, 1, 2, push, use, range) == -1);
    Rec e; push(&e, 1, pass, 16); push(&e, 2, nullptr, 0); e.error = -3;
    CHECK(splice_pass_body(&dst, &e, 1, 2, push, use, range) == -1);
    // an empty sub-encoder splices nothing
    Rec z; push(&z, 1, pass, 16); push(&z, 2, nullptr, 0);
    CHECK(splice_pass_body(&dst, &z, 1, 2, push, use, range) == 0);
}

int main() {
    test_decls();
    test_explicit();
    test_splice();
    if (failures) { fprintf(stderr, "test_ox_host: %d failure(s)\n", failures); return 1; }
    printf("test_ox_host: argument layout + pass splicing ok\n");
    return 0;
}

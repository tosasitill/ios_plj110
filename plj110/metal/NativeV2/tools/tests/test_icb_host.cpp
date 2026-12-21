// SPDX-License-Identifier: MIT
// Host test + CPU bench of the ICB fragment core (objc/PLJ110NMV2IndirectCore.h)
// against the real recorder (objc/plj110nm_record.h) and wire payloads.
//   test_icb_host           correctness checks
//   test_icb_host --bench   encode-once/execute-many CPU quantification:
//                           direct re-encode vs fragment splice vs optimized blob,
//                           per frame of N indirect commands (pipeline bind + two
//                           buffer binds + draw each). The direct path here is the
//                           recorder-level cost only; a real encoder also pays ObjC
//                           dispatch and keep-alive bookkeeping per setter/draw, so
//                           the measured saving understates the on-device one.
//                           Planner/commit cost is identical on all paths and excluded.
#include "../../objc/PLJ110NMV2IndirectCore.h"
#include "../../objc/plj110nm_record.h"
#include <chrono>
#include <math.h>
#include <stdio.h>
#include <string.h>

using namespace plj110nmv2;
static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static_assert(sizeof(ICBCmd) == sizeof(PLJ110NmCommand), "ICBCmd layout");
static_assert(sizeof(ICBToken) == sizeof(PLJ110NmResourceToken), "ICBToken layout");

static void use_token(PLJ110NmRecorder *r, const ICBToken &t) {
    PLJ110NmResourceToken tok;
    memcpy(&tok, &t, sizeof tok);
    plj110nm_rec_use(r, tok);
}
static void *push_cmd(PLJ110NmRecorder *r, uint16_t op, const void *p, uint32_t n) {
    return plj110nm_rec_push(r, op, p, n);
}

// One typical indirect render command, recorded the way PLJ110NMV2Indirect.mm
// materializes it (and the way the direct render encoder records the same work).
static void record_command(PLJ110NmRecorder *r, uint32_t i) {
    PLJ110NmBindPipelinePayload pipe = {0x1000 + i};
    plj110nm_rec_push(r, PLJ110NM_OPCODE_BIND_RENDER_PIPELINE, &pipe, sizeof pipe);
    for (uint32_t stage = 0; stage < 2; ++stage) {
        PLJ110NmBindPayload b;
        memset(&b, 0, sizeof b);
        b.stage = stage ? PLJ110NM_BIND_STAGE_FRAGMENT : PLJ110NM_BIND_STAGE_VERTEX;
        b.kind = PLJ110NM_BIND_KIND_BUFFER;
        b.index = stage;
        b.resource.id = stage ? 0x3000 + i : 0x2000;  // vertex buffer shared, fragment buffer per command
        b.resource.kind = PLJ110NM_RESOURCE_KIND_BUFFER;
        b.offset = 256ull * i;
        b.length = 4096;
        b.lod_min = NAN;
        b.lod_max = NAN;
        plj110nm_rec_use(r, b.resource);
        plj110nm_rec_push(r, PLJ110NM_OPCODE_SET_BINDINGS, &b, sizeof b);
    }
    PLJ110NmDrawPayload d;
    memset(&d, 0, sizeof d);
    d.primitive = 3;  // MTLPrimitiveTypeTriangle
    d.vertex_count = 36;
    d.instance_count = 1;
    plj110nm_rec_push(r, PLJ110NM_OPCODE_DRAW, &d, sizeof d);
}

static ICBFragment make_fragment(uint32_t i) {
    PLJ110NmRecorder r;
    plj110nm_rec_init(&r);
    record_command(&r, i);
    ICBFragment f;
    f.cmds.assign((const ICBCmd *)r.cmds, (const ICBCmd *)r.cmds + r.cmd_count);
    f.payload.assign(r.payload, r.payload + r.payload_bytes);
    f.tokens.assign((const ICBToken *)r.resources, (const ICBToken *)r.resources + r.resource_count);
    f.vertex_mask = 1u << 0;
    f.fragment_mask = 1u << 1;
    f.pipeline_bound = true;
    plj110nm_rec_free(&r);
    return f;
}

static bool recorders_equal(const PLJ110NmRecorder &a, const PLJ110NmRecorder &b) {
    if (a.cmd_count != b.cmd_count || a.payload_bytes != b.payload_bytes || a.resource_count != b.resource_count) return false;
    for (uint32_t i = 0; i < a.cmd_count; ++i) {
        const PLJ110NmCommand &x = a.cmds[i], &y = b.cmds[i];
        if (x.opcode != y.opcode || x.flags != y.flags || x.payload_offset != y.payload_offset ||
            x.payload_bytes != y.payload_bytes || x.pass_id != y.pass_id) return false;
    }
    if (a.payload_bytes && memcmp(a.payload, b.payload, a.payload_bytes)) return false;
    if (a.resource_count && memcmp(a.resources, b.resources, a.resource_count * sizeof(PLJ110NmResourceToken))) return false;
    return true;
}

static void test_splice_and_blob() {
    const uint32_t n = 64;
    std::vector<ICBFragment> frags;
    for (uint32_t i = 0; i < n; ++i) frags.push_back(make_fragment(i));
    for (const ICBFragment &f : frags) CHECK(icb_fragment_valid(f));

    // Direct recording of the same work, inside a pass (pass_id stamped by recorder).
    PLJ110NmRecorder direct, spliced, blobbed;
    plj110nm_rec_init(&direct);
    plj110nm_rec_init(&spliced);
    plj110nm_rec_init(&blobbed);
    direct.pass_id = spliced.pass_id = blobbed.pass_id = 7;
    for (uint32_t i = 0; i < n; ++i) record_command(&direct, i);
    int total = 0;
    for (const ICBFragment &f : frags) {
        int k = icb_splice(&spliced, f, push_cmd, use_token);
        CHECK(k == 4);
        total += k;
    }
    CHECK(total == (int)direct.cmd_count);
    CHECK(recorders_equal(direct, spliced));

    // Optimized blob: same stream, one bulk append. Empty (reset) slots are skipped.
    std::vector<const ICBFragment *> ptrs;
    ICBFragment empty;
    for (uint32_t i = 0; i < n; ++i) ptrs.push_back(i % 5 == 4 ? &empty : &frags[i]);
    ICBFragment blob;
    CHECK(icb_build_blob(ptrs.data(), ptrs.size(), blob));
    CHECK(blob.pipeline_bound && blob.vertex_mask == 1 && blob.fragment_mask == 2);
    int appended = icb_append_blob(&blobbed, blob, PLJ110NM_BATCH_MAX_COMMANDS, PLJ110NM_BATCH_MAX_BYTES / 2, use_token);
    CHECK(appended == (int)blob.cmds.size());
    // Reference: splice only the non-empty fragments.
    PLJ110NmRecorder ref;
    plj110nm_rec_init(&ref);
    ref.pass_id = 7;
    for (const ICBFragment *p : ptrs) if (p && !p->empty()) icb_splice(&ref, *p, push_cmd, use_token);
    // Commands and payload identical; the blob names each resource once, the
    // per-fragment splice names it per command (the planner merges either way).
    CHECK(ref.cmd_count == blobbed.cmd_count && ref.payload_bytes == blobbed.payload_bytes &&
          !memcmp(ref.payload, blobbed.payload, ref.payload_bytes));
    for (uint32_t i = 0; i < ref.cmd_count; ++i)
        CHECK(ref.cmds[i].opcode == blobbed.cmds[i].opcode &&
              ref.cmds[i].payload_offset == blobbed.cmds[i].payload_offset &&
              ref.cmds[i].payload_bytes == blobbed.cmds[i].payload_bytes);
    CHECK(blobbed.resource_count < ref.resource_count);
    plj110nm_rec_free(&direct);
    plj110nm_rec_free(&spliced);
    plj110nm_rec_free(&blobbed);
    plj110nm_rec_free(&ref);
}

static void test_rejects() {
    ICBFragment bad = make_fragment(0);
    bad.cmds[0].payload_offset = 4;  // unaligned
    CHECK(!icb_fragment_valid(bad));
    bad = make_fragment(0);
    bad.cmds[0].payload_bytes = 1u << 20;  // past the arena
    CHECK(!icb_fragment_valid(bad));
    const ICBFragment *ptrs[1] = {&bad};
    ICBFragment blob;
    CHECK(!icb_build_blob(ptrs, 1, blob));

    PLJ110NmRecorder r;
    plj110nm_rec_init(&r);
    CHECK(icb_splice(&r, bad, push_cmd, use_token) == -1);
    CHECK(r.cmd_count == 0);
    ICBFragment good = make_fragment(1);
    // Caps: bulk append refuses before mutating when the batch would overflow.
    CHECK(icb_append_blob(&r, good, 2, PLJ110NM_BATCH_MAX_BYTES / 2, use_token) == -1);
    CHECK(r.cmd_count == 0 && r.payload_bytes == 0);
    CHECK(icb_append_blob(&r, good, PLJ110NM_BATCH_MAX_COMMANDS, 16, use_token) == -1);
    CHECK(r.cmd_count == 0 && r.payload_bytes == 0);
    CHECK(icb_append_blob(&r, good, PLJ110NM_BATCH_MAX_COMMANDS, PLJ110NM_BATCH_MAX_BYTES / 2, use_token) == 4);
    plj110nm_rec_free(&r);
}

static double bench_one(const char *name, uint32_t commands, uint32_t frames, int mode,
                        const std::vector<ICBFragment> &frags, const ICBFragment &blob) {
    PLJ110NmRecorder r;
    plj110nm_rec_init(&r);
    r.pass_id = 1;
    // Warm-up frame (capacity growth is not part of steady-state encode cost).
    auto run_frame = [&]() {
        plj110nm_rec_reset(&r);
        r.pass_id = 1;
        if (mode == 0) {
            for (uint32_t i = 0; i < commands; ++i) record_command(&r, i);
        } else if (mode == 1) {
            for (const ICBFragment &f : frags) icb_splice(&r, f, push_cmd, use_token);
        } else {
            icb_append_blob(&r, blob, PLJ110NM_BATCH_MAX_COMMANDS, PLJ110NM_BATCH_MAX_BYTES / 2, use_token);
        }
    };
    run_frame();
    uint32_t expect_cmds = commands * 4;
    if (r.cmd_count != expect_cmds || r.error) {
        fprintf(stderr, "bench %s: cmds=%u error=%d\n", name, r.cmd_count, r.error);
        ++failures;
    }
    auto t0 = std::chrono::steady_clock::now();
    for (uint32_t f = 0; f < frames; ++f) run_frame();
    auto t1 = std::chrono::steady_clock::now();
    double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
    plj110nm_rec_free(&r);
    return ns / ((double)frames * commands);
}

static int bench() {
    for (uint32_t commands : {100u, 1000u, 4000u}) {
        std::vector<ICBFragment> frags;
        frags.reserve(commands);
        for (uint32_t i = 0; i < commands; ++i) frags.push_back(make_fragment(i));
        std::vector<const ICBFragment *> ptrs;
        for (const ICBFragment &f : frags) ptrs.push_back(&f);
        ICBFragment blob;
        if (!icb_build_blob(ptrs.data(), ptrs.size(), blob)) { fprintf(stderr, "blob build failed\n"); return 1; }
        uint32_t frames = commands >= 4000 ? 500 : commands >= 1000 ? 2000 : 20000;
        double direct = bench_one("direct", commands, frames, 0, frags, blob);
        double splice = bench_one("splice", commands, frames, 1, frags, blob);
        double blobbed = bench_one("blob", commands, frames, 2, frags, blob);
        {
            auto b0 = std::chrono::steady_clock::now();
            uint32_t builds = frames / 10 + 1;
            for (uint32_t i = 0; i < builds; ++i) { ICBFragment tmp; icb_build_blob(ptrs.data(), ptrs.size(), tmp); }
            auto b1 = std::chrono::steady_clock::now();
            printf("commands/frame=%u  blob build (once, amortized) %.1f ns/cmd\n", commands,
                   std::chrono::duration<double, std::nano>(b1 - b0).count() / ((double)builds * commands));
        }
        printf("commands/frame=%u  direct re-encode %.1f ns/cmd | ICB splice %.1f ns/cmd (%.2fx) | "
               "ICB optimized blob %.1f ns/cmd (%.2fx) | saved %.1f-%.1f ns/cmd/frame\n",
               commands, direct, splice, direct / splice, blobbed, direct / blobbed,
               direct - splice, direct - blobbed);
    }
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--bench")) return bench();
    test_splice_and_blob();
    test_rejects();
    if (failures) { fprintf(stderr, "test_icb_host: %d failure(s)\n", failures); return 1; }
    printf("test_icb_host: fragment splice + blob ok\n");
    return 0;
}

// SPDX-License-Identifier: MIT
// Host fixture for SweetX9RenderV2.inc (ABI v2 operations): the real include, compiled into a
// stand-in user client with stubbed IOKit types, render engine, resource table and IOSurface
// mapping table. Exercises record-size checks, the caller-task rule of IMPORT_IOSURFACE_ROOT,
// handle validation of RESIDENCY_COMMIT (chunked copyin), FENCE_TIMELINE and QUERY_CAPS2.
// Does not exercise XNU locking, wiring or the real ImportHost path.
//   c++ -std=c++17 -Wall -Wextra -Werror -I x9/kernel/src/iokit/Kernel/arm x9/tools/tests/x9_render_v2_host.cpp
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#define CHECK(...) do { if (!(__VA_ARGS__)) { fprintf(stderr, "FAIL line %d\n", __LINE__); return 1; } } while (0)

typedef int IOReturn;
typedef void *task_t;
#define kIOReturnSuccess 0
#define kIOReturnBadArgument ((IOReturn)0xe00002c2)
#define kIOReturnUnsupported ((IOReturn)0xe00002c7)
#define kIOReturnNotReady ((IOReturn)0xe00002d8)
#include <strings.h>
struct IOExternalMethodArguments {
    const void *structureInput; uint32_t structureInputSize;
    void *structureOutput; uint32_t structureOutputSize;
};
#include "X9RenderABI.h"
#include "X9RenderABIv2.h"
#define X9_RENDER_KERNEL_MAPPINGS 8192u
struct X9RenderContext { task_t owner; uint64_t completed_submission; };
struct X9RenderResource { uint32_t handle; };
struct Engine { IOReturn (*timestamp)(uint64_t *); IOReturn (*cache_defer)(X9RenderContext *, const X9RenderCacheRequest *); };
static IOReturn ts(uint64_t *t) { *t = 777; return 0; }
static std::vector<X9RenderCacheRequest> deferred;
static IOReturn defer(X9RenderContext *, const X9RenderCacheRequest *q) {
    if ((q->offset | q->bytes) & 255) return kIOReturnBadArgument;
    deferred.push_back(*q); return kIOReturnSuccess;
}
static Engine engine = {ts, defer};
static Engine *render_engine = &engine;
static bool caps_ready = true;
static bool render_caps_ready(X9RenderCaps *c) { bzero(c, sizeof(*c)); c->tiler_features = 0x809; c->afbc_features = 3; return caps_ready; }
static task_t mapped_task; static uint32_t mapped_id; static uint64_t mapped_base, mapped_len;
static bool sweet_surface_task_mapping(task_t t, uint32_t id, uint64_t *b, uint64_t *l) {
    if (t != mapped_task || id != mapped_id) return false;
    *b = mapped_base; *l = mapped_len; return true;
}
static bool sweet_surface_gpu_needs_clean(uint32_t, uint32_t *seed) { *seed = 41; return true; }
static uint32_t sweet_x9_render_group_mode(void) { return 1; }
static uint64_t sweet_x9_render_tiler_heap_limit(void) { return 256ull << 20; }
static int render_v2_copyin(uint64_t uaddr, void *k, size_t n) { if (!uaddr) return 14; memcpy(k, (const void *)uaddr, n); return 0; }

struct Client {
    X9RenderContext *context;
    std::vector<uint32_t> handles;
    X9RenderAllocation last_import{};
    X9RenderResource res{};
    X9RenderResource *resource(uint32_t h) { for (auto x : handles) if (x == h) { res.handle = h; return &res; } return nullptr; }
    IOReturn operation(uint32_t selector, IOExternalMethodArguments *a) {
        assert(selector == X9RenderImportHost);
        assert(a->structureInputSize == sizeof(X9RenderAllocation) && a->structureOutputSize == sizeof(X9RenderBuffer));
        memcpy(&last_import, a->structureInput, sizeof(last_import));
        X9RenderBuffer b = {X9_RENDER_ABI, 99, 99, last_import.flags, last_import.bytes};
        memcpy(a->structureOutput, &b, sizeof(b));
        return kIOReturnSuccess;
    }
#include "SweetX9RenderV2.inc"
};

template <class I, class O> static IOReturn call(Client &c, uint32_t sel, const I *in, O *out) {
    IOExternalMethodArguments a = {in, in ? (uint32_t)sizeof(I) : 0u, out, out ? (uint32_t)sizeof(O) : 0u};
    return c.operation_v2(sel, &a);
}

int main() {
    int me = 0, other = 0;
    X9RenderContext ctx = {&me, 12};
    Client c{&ctx, {5, 6, 7}};
    // QUERY_CAPS2
    X9RenderCaps2 caps2;
    CHECK(call<int, X9RenderCaps2>(c, X9_RENDER_OPERATION_V2_QUERY_CAPS2, nullptr, &caps2) == kIOReturnSuccess);
    CHECK(caps2.abi == 2 && caps2.bytes == 64 && caps2.tiler_features == 0x809 && caps2.group_mode == 1 && caps2.tiler_heap_global_limit == (256ull << 20) && caps2.max_ranges == 4096 && caps2.max_dependencies == 0);
    caps_ready = false;
    CHECK(call<int, X9RenderCaps2>(c, X9_RENDER_OPERATION_V2_QUERY_CAPS2, nullptr, &caps2) == kIOReturnNotReady);
    caps_ready = true;
    // IMPORT_IOSURFACE_ROOT: only the caller task's mapping
    X9RenderIOSurfaceRootRequest q = {2, 33, 0, 0};
    X9RenderIOSurfaceRoot root;
    mapped_task = &other; mapped_id = 33; mapped_base = 0x100000000ull; mapped_len = 65536;
    CHECK(call(c, X9_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT, &q, &root) == kIOReturnUnsupported);
    mapped_task = &me;
    CHECK(call(c, X9_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT, &q, &root) == kIOReturnSuccess);
    CHECK(root.handle == 99 && root.seed == 41 && root.bytes == 65536);
    CHECK(c.last_import.host_address == 0x100000000ull && c.last_import.bytes == 65536 && c.last_import.abi == 1);
    mapped_len = 65536 + 4096;
    CHECK(call(c, X9_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT, &q, &root) == kIOReturnUnsupported); // not whole 16 KiB pages
    X9RenderIOSurfaceRootRequest bad = {1, 33, 0, 0};
    CHECK(call(c, X9_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT, &bad, &root) == kIOReturnBadArgument);
    // RESIDENCY_COMMIT: chunked handle validation
    std::vector<uint32_t> add(150, 6), rem = {5};
    X9RenderResidencyCommit rc = {2, 1, (uint32_t)add.size(), 1, (uint64_t)(uintptr_t)add.data(), (uint64_t)(uintptr_t)rem.data(), 3};
    CHECK(call<X9RenderResidencyCommit, int>(c, X9_RENDER_OPERATION_V2_RESIDENCY_COMMIT, &rc, nullptr) == kIOReturnSuccess);
    add[149] = 8;
    CHECK(call<X9RenderResidencyCommit, int>(c, X9_RENDER_OPERATION_V2_RESIDENCY_COMMIT, &rc, nullptr) == kIOReturnBadArgument);
    rc.add_handles = 0;
    CHECK(call<X9RenderResidencyCommit, int>(c, X9_RENDER_OPERATION_V2_RESIDENCY_COMMIT, &rc, nullptr) == kIOReturnBadArgument);
    // FENCE_TIMELINE
    X9RenderTimelineRequest tq = {2, X9_RENDER_TIMELINE_OP_QUERY, 0, 0, 0};
    X9RenderTimelineReply tr;
    CHECK(call(c, X9_RENDER_OPERATION_V2_FENCE_TIMELINE, &tq, &tr) == kIOReturnSuccess);
    CHECK(tr.completed_value == 12 && tr.gpu_timestamp == 777);
    tq.op = X9_RENDER_TIMELINE_OP_WAIT;
    CHECK(call(c, X9_RENDER_OPERATION_V2_FENCE_TIMELINE, &tq, &tr) == kIOReturnUnsupported);
    // SUBMIT_PLAN: ranges -> deferred cleans, streams -> v1 submission
    struct R { uint32_t handle, op; uint64_t offset, bytes; } ranges[3] = {{5, 1, 0, 512}, {6, 2, 256, 256}, {7, 3, 4096, 256}};
    X9RenderSubmitPlan plan{};
    plan.abi = 2; plan.group = 1; plan.stream_count = 2; plan.submission_id = 13;
    plan.streams[0] = {0, 0, 0x10000, 64}; plan.streams[1] = {1, 0, 0x20000, 128};
    plan.range_table = (uint64_t)(uintptr_t)ranges; plan.range_count = 3; plan.timeline_value = 13;
    X9RenderCompletion done;
    X9RenderSubmission sub;
    IOExternalMethodArguments pa = {&plan, sizeof(plan), &done, sizeof(done)};
    CHECK(c.submit_plan_prepare(&pa, &sub) == kIOReturnSuccess);
    CHECK(deferred.size() == 2 && deferred[0].handle == 5 && deferred[0].operation == (X9RenderClean | X9RenderDefer) && deferred[1].handle == 7 && deferred[1].offset == 4096);
    CHECK(sub.abi == 1 && sub.group == 1 && sub.stream_count == 2 && sub.submission_id == 13 && sub.streams[1].index == 1 && sub.streams[1].gpu_address == 0x20000 && sub.streams[1].bytes == 128);
    X9RenderSubmitPlan bp = plan; bp.dependency_count = 1;
    IOExternalMethodArguments ba = {&bp, sizeof(bp), &done, sizeof(done)};
    CHECK(c.submit_plan_prepare(&ba, &sub) == kIOReturnBadArgument);
    bp = plan; bp.timeline_value = 12; CHECK(c.submit_plan_prepare(&ba, &sub) == kIOReturnBadArgument);
    bp = plan; bp.range_table = 0; CHECK(c.submit_plan_prepare(&ba, &sub) == kIOReturnBadArgument);
    ranges[0].offset = 8; CHECK(c.submit_plan_prepare(&pa, &sub) == kIOReturnBadArgument);   // misaligned clean
    ranges[0].offset = 0; ranges[1].op = 4; CHECK(c.submit_plan_prepare(&pa, &sub) == kIOReturnBadArgument);
    ranges[1].op = 2;
    IOExternalMethodArguments na = {&plan, sizeof(plan), nullptr, 0};
    CHECK(c.submit_plan_prepare(&na, &sub) == kIOReturnBadArgument);   // output is the v1 completion
    CHECK(call<X9RenderSubmitPlan, int>(c, X9_RENDER_OPERATION_V2_SUBMIT_PLAN, &plan, nullptr) == kIOReturnUnsupported);   // never through the locked op path
    // wrong record sizes
    IOExternalMethodArguments a = {&q, 8, &root, sizeof(root)};
    CHECK(c.operation_v2(X9_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT, &a) == kIOReturnBadArgument);
    puts("x9_render_v2_host ok");
    return 0;
}

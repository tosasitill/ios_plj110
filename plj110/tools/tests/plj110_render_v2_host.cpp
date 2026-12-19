// SPDX-License-Identifier: MIT
// Host fixture for PLJ110RenderV2.inc (ABI v2 operations): the real include, compiled into a
// stand-in user client with stubbed IOKit types, render engine, resource table and IOSurface
// mapping table. Exercises record-size checks, the caller-task rule of IMPORT_IOSURFACE_ROOT,
// handle validation of RESIDENCY_COMMIT (chunked copyin), FENCE_TIMELINE and QUERY_CAPS2.
// Phase 5: ALLOC_SCANOUT / PRESENT_SCANOUT / RELEASE_SCANOUT / display timeline / caps2 ext, run
// against the REAL plj110_display scan-out pool and flip queue of PLJ110DisplayBackend.inc (the fixture's
// plj110_scanout_* mirror the PLJ110Framebuffer.cpp wrappers without the IOLock and LK MMIO).
// Does not exercise XNU locking, wiring or the real ImportHost path.
//   c++ -std=c++17 -Wall -Wextra -Werror -I plj110/kernel/src/iokit/Kernel/arm plj110/tools/tests/plj110_render_v2_host.cpp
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
#define kIOReturnBusy ((IOReturn)0xe00002d5)
#define kIOReturnNoMemory ((IOReturn)0xe00002bd)
#define kIOReturnNoResources ((IOReturn)0xe00002be)
#define kIOReturnNotPermitted ((IOReturn)0xe00002e2)
#define kIOReturnInternalError ((IOReturn)0xe00002bc)
static int PE_parse_boot_argn(const char *, void *, int) { return 0; }
#include "PLJ110DisplayBackend.inc"
#include "PLJ110ScanoutPool.h"
#include <strings.h>
struct IOExternalMethodArguments {
    const void *structureInput; uint32_t structureInputSize;
    void *structureOutput; uint32_t structureOutputSize;
};
#include "PLJ110RenderABI.h"
#include "PLJ110RenderABIv2.h"
#define PLJ110_RENDER_KERNEL_MAPPINGS 8192u
struct PLJ110RenderContext { task_t owner; uint64_t completed_submission; uint64_t next_submission; uint32_t next_handle; bool disabled, exposed; };
struct PLJ110RenderResource { uint32_t handle; bool scanout; };
struct Engine { IOReturn (*timestamp)(uint64_t *); IOReturn (*cache_defer)(PLJ110RenderContext *, const PLJ110RenderCacheRequest *); };
static IOReturn ts(uint64_t *t) { *t = 777; return 0; }
static std::vector<PLJ110RenderCacheRequest> deferred;
static IOReturn defer(PLJ110RenderContext *, const PLJ110RenderCacheRequest *q) {
    if ((q->offset | q->bytes) & 255) return kIOReturnBadArgument;
    deferred.push_back(*q); return kIOReturnSuccess;
}
static Engine engine = {ts, defer};
static Engine *render_engine = &engine;
static bool caps_ready = true;
static bool render_caps_ready(PLJ110RenderCaps *c) { bzero(c, sizeof(*c)); c->tiler_features = 0x809; c->afbc_features = 3; return caps_ready; }
static task_t mapped_task; static uint32_t mapped_id; static uint64_t mapped_base, mapped_len;
static bool plj110_surface_task_mapping(task_t t, uint32_t id, uint64_t *b, uint64_t *l) {
    if (t != mapped_task || id != mapped_id) return false;
    *b = mapped_base; *l = mapped_len; return true;
}
static bool plj110_surface_gpu_needs_clean(uint32_t, uint32_t *seed) { *seed = 41; return true; }
static uint32_t plj110_render_group_mode(void) { return 1; }
static uint64_t plj110_render_tiler_heap_limit(void) { return 256ull << 20; }
// ---- Phase 5 scan-out seam: same bodies as PLJ110Framebuffer.cpp minus IOLock / LK MMIO ----
static plj110_display::ScanoutPool pool;
static bool scanout_on = true;
static uint64_t slot_pa(unsigned s) { return (s == 2 || s == 3) ? 0xfc910000ull + s * 5120ull * 2784ull : 0; }
bool plj110_scanout_geometry(PLJ110ScanoutGeometry *o) {
    bzero(o, sizeof(*o)); if (!scanout_on) return false;
    *o = {2, 1256, 2760, 5120, 80, 120, 5120ull * 2784ull}; return true;
}
int plj110_scanout_add(uintptr_t owner, uint32_t handle, PLJ110ScanoutGrant *out) {
    PLJ110ScanoutGeometry g; if (!plj110_scanout_geometry(&g)) return kIOReturnUnsupported;
    if (pool.lease && pool.lease != owner) return kIOReturnBusy;
    for (unsigned s : {3u, 2u}) {
        if (plj110_display::pool_slot_used(pool, s)) continue;
        plj110_display::ScanoutEntry e = {slot_pa(s), g.bytes, owner, handle, s, g.stride, g.width, g.height, g.format};
        plj110_display::Scanout w; plj110_display::Reject rj;
        if (!plj110_display::validate_entry(e, true, 1256, 2760, &w, &rj)) return kIOReturnUnsupported;
        if (plj110_display::pool_add(&pool, e) < 0) return kIOReturnNoResources;
        *out = {e.phys, e.bytes, s, e.stride, e.width, e.height}; return kIOReturnSuccess;
    }
    return kIOReturnNoResources;
}
bool plj110_scanout_remove(uintptr_t owner, uint32_t handle) { return plj110_display::pool_remove(&pool, owner, handle); }
void plj110_scanout_owner_gone(uintptr_t owner) { plj110_display::pool_owner_gone(&pool, owner); }
static uint64_t fake_now = 1000;
int plj110_scanout_present(uintptr_t owner, uint32_t handle, uint64_t sub, uint64_t pid, uint64_t target, uint64_t, uint64_t *fence, PLJ110ScanoutCounters *n) {
    bool ok = plj110_display::pool_queue(&pool, owner, handle, sub, pid, target, fake_now + 30000, fence);
    const auto &s = pool.stats;
    *n = {s.queued, s.flipped, s.dropped_failed + s.dropped_timeout + s.dropped_owner + s.refused, s.superseded, pool.shown_entry >= 0 ? pool.entry[pool.shown_entry].handle : 0u, 0};
    return ok ? kIOReturnSuccess : pool.lease == owner ? kIOReturnNoResources : kIOReturnNotPermitted;
}
void plj110_scanout_timeline(uint64_t *f, uint64_t *t) { *f = pool.shown_fence; *t = pool.shown_timestamp; }
bool plj110_render_context_state(uintptr_t owner, uint64_t *completed, bool *failed) {
    auto *c = (const PLJ110RenderContext *)owner; *completed = c->completed_submission; *failed = c->disabled; return true;
}
int plj110_render_gpu_timestamp(uint64_t *t) { *t = 5555; return 0; }
// plj110_scanout_tick without the LK two-phase start: flip at once.
static int tick() {
    uint64_t fence = 0;
    int e = plj110_display::pool_service(&pool, fake_now, plj110_render_context_state, &fence);
    if (e >= 0) { uint64_t ts; plj110_render_gpu_timestamp(&ts); plj110_display::pool_shown(&pool, e, fence, ts); }
    return e;
}
static int render_v2_copyin(uint64_t uaddr, void *k, size_t n) { if (!uaddr) return 14; memcpy(k, (const void *)uaddr, n); return 0; }

struct Client {
    PLJ110RenderContext *context;
    std::vector<uint32_t> handles;
    PLJ110RenderAllocation last_import{};
    PLJ110RenderResource res{};
    std::vector<uint32_t> scanouts{}, mapped{};
    PLJ110RenderResource scan_res{};
    PLJ110RenderResource *resource(uint32_t h) {
        for (auto x : scanouts) if (x == h) { scan_res = {h, true}; return &scan_res; }
        for (auto x : handles) if (x == h) { res.handle = h; res.scanout = false; return &res; }
        return nullptr;
    }
    bool mapping_exists(PLJ110RenderResource *r) { for (auto m : mapped) if (m == r->handle) return true; return false; }
    bool adopt_fail = false;
    IOReturn scanout_adopt(const PLJ110ScanoutGrant &g, uint32_t handle) {
        if (adopt_fail || handle != context->next_handle + 1 || g.bytes != 5120ull * 2784ull) return kIOReturnNoMemory;
        context->next_handle = handle; scanouts.push_back(handle); return kIOReturnSuccess;
    }
    void scanout_drop(PLJ110RenderResource *r) { for (auto &x : scanouts) if (x == r->handle) x = 0; }
    IOReturn operation(uint32_t selector, IOExternalMethodArguments *a) {
        assert(selector == PLJ110RenderImportHost);
        assert(a->structureInputSize == sizeof(PLJ110RenderAllocation) && a->structureOutputSize == sizeof(PLJ110RenderBuffer));
        memcpy(&last_import, a->structureInput, sizeof(last_import));
        PLJ110RenderBuffer b = {PLJ110_RENDER_ABI, 99, 99, last_import.flags, last_import.bytes};
        memcpy(a->structureOutput, &b, sizeof(b));
        return kIOReturnSuccess;
    }
#include "PLJ110RenderV2.inc"
};

template <class I, class O> static IOReturn call(Client &c, uint32_t sel, const I *in, O *out) {
    IOExternalMethodArguments a = {in, in ? (uint32_t)sizeof(I) : 0u, out, out ? (uint32_t)sizeof(O) : 0u};
    return c.operation_v2(sel, &a);
}

static int phase5(Client &c, PLJ110RenderContext &ctx) {
    // caps2: legacy 64-byte reply unchanged, 96-byte extension carries the scan-out geometry
    PLJ110RenderCaps2Ext ext;
    CHECK(call<int, PLJ110RenderCaps2Ext>(c, PLJ110_RENDER_OPERATION_V2_QUERY_CAPS2, nullptr, &ext) == kIOReturnSuccess);
    CHECK(ext.base.bytes == 96 && ext.base.afbc_scanout == 0 && ext.scanout_count == 2 && ext.scanout_width == 1256 && ext.scanout_height == 2760 &&
          ext.scanout_stride == 5120 && ext.scanout_bytes == 5120ull * 2784ull && ext.scanout_format == 80 && ext.display_hz == 120);
    // display backend: the LK slot geometry validates, a short stride does not
    plj110_display::ScanoutEntry e = {slot_pa(3), 5120ull * 2784ull, 1, 1, 3, 5120, 1256, 2760, 80};
    plj110_display::Scanout w; plj110_display::Reject rj;
    CHECK(plj110_display::validate_entry(e, true, 1256, 2760, &w, &rj) && w.phys == slot_pa(3) && w.stride == 5120 && rj == plj110_display::RejectNone);
    e.stride = 4096; CHECK(!plj110_display::validate_entry(e, true, 1256, 2760, &w, &rj));
    e.stride = 5120; e.phys = slot_pa(3) + 4; CHECK(!plj110_display::validate_entry(e, true, 1256, 2760, &w, &rj) && rj == plj110_display::RejectAlignment);
    // ALLOC_SCANOUT
    PLJ110RenderScanoutRequest sq = {2, 80, 1256, 2760, 0, 0};
    PLJ110RenderScanout so;
    PLJ110RenderScanoutRequest bad = sq; bad.pixel_format = 70;   // RGBA8: resolve in the frontend
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_ALLOC_SCANOUT, &bad, &so) == kIOReturnUnsupported);
    bad = sq; bad.width = 1242; CHECK(call(c, PLJ110_RENDER_OPERATION_V2_ALLOC_SCANOUT, &bad, &so) == kIOReturnUnsupported);
    bad = sq; bad.layout = 3; CHECK(call(c, PLJ110_RENDER_OPERATION_V2_ALLOC_SCANOUT, &bad, &so) == kIOReturnUnsupported);   // AFBC not proven
    bad = sq; bad.flags = 1; CHECK(call(c, PLJ110_RENDER_OPERATION_V2_ALLOC_SCANOUT, &bad, &so) == kIOReturnBadArgument);
    c.adopt_fail = true;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_ALLOC_SCANOUT, &sq, &so) == kIOReturnNoMemory);
    CHECK(plj110_display::pool_count(pool, 0) == 0 && pool.lease == 0);                  // rolled back
    c.adopt_fail = false;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_ALLOC_SCANOUT, &sq, &so) == kIOReturnSuccess);
    const uint32_t a = so.handle;
    CHECK(a == 8 && so.slot == 3 && so.stride_bytes == 5120 && so.bytes == 5120ull * 2784ull && so.layout == 0);
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_ALLOC_SCANOUT, &sq, &so) == kIOReturnSuccess);
    const uint32_t b = so.handle;
    CHECK(b == 9 && so.slot == 2);
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_ALLOC_SCANOUT, &sq, &so) == kIOReturnNoResources);
    int other = 0; PLJ110RenderContext ctx2 = {&other, 0, 0, 0, false, false};
    Client c2{&ctx2, {}};
    CHECK(call(c2, PLJ110_RENDER_OPERATION_V2_ALLOC_SCANOUT, &sq, &so) == kIOReturnBusy);    // one display lease
    // PRESENT_SCANOUT: fence published at queue time, flip only after the bound submission
    PLJ110RenderPresentRequest pq{}; pq.abi = 2; pq.scanout = a; pq.present_id = 1;
    PLJ110RenderPresentReply pr;
    ctx.next_submission = 20; ctx.completed_submission = 18;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT, &pq, &pr) == kIOReturnSuccess);
    CHECK(pr.display_fence == 1 && pr.bound_submission == 20 && pr.queued == 1 && pr.flipped == 0);
    CHECK(tick() < 0 && pool.shown_fence == 0);                                          // GPU not done: no flip
    PLJ110RenderPresentRequest bq = pq; bq.submission_id = 21;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT, &bq, &pr) == kIOReturnBadArgument);   // not queued yet
    bq = pq; bq.scanout = 5; CHECK(call(c, PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT, &bq, &pr) == kIOReturnBadArgument);  // not a scan-out
    ctx.completed_submission = 20;
    CHECK(tick() == 0 && pool.shown_fence == 1 && pool.shown_timestamp == 5555 && pool.stats.flipped == 1);
    // two frames ready at one tick: the newest flips, the older is superseded
    pq.scanout = b; pq.submission_id = 0; ctx.next_submission = 21;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT, &pq, &pr) == kIOReturnSuccess && pr.display_fence == 2);
    pq.scanout = a; ctx.next_submission = 22;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT, &pq, &pr) == kIOReturnSuccess && pr.display_fence == 3);
    ctx.completed_submission = 22;
    CHECK(tick() == 0 && pool.shown_fence == 3 && pool.stats.superseded == 1 && pool.stats.flipped == 2);
    // display timeline
    PLJ110RenderTimelineRequest tq = {2, PLJ110_RENDER_TIMELINE_OP_QUERY, PLJ110_RENDER_DISPLAY_TIMELINE, 0, 0};
    PLJ110RenderTimelineReply tr;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_FENCE_TIMELINE, &tq, &tr) == kIOReturnSuccess && tr.timeline_id == 1 && tr.completed_value == 3 && tr.gpu_timestamp == 5555);
    tq.timeline_id = 2; CHECK(call(c, PLJ110_RENDER_OPERATION_V2_FENCE_TIMELINE, &tq, &tr) == kIOReturnUnsupported);
    // failed / uncertain submission: never flips, dropped and counted
    pq.scanout = b; ctx.next_submission = 23;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT, &pq, &pr) == kIOReturnSuccess && pr.display_fence == 4);
    ctx.disabled = true;
    CHECK(tick() < 0 && pool.shown_fence == 3 && pool.stats.dropped_failed == 1);
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT, &pq, &pr) == kIOReturnNotReady);   // disabled context refuses at once
    ctx.disabled = false;
    // deadline: a submission that never completes drops after the 30 s window
    ctx.next_submission = 24;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT, &pq, &pr) == kIOReturnSuccess);
    fake_now += 30001;
    CHECK(tick() < 0 && pool.stats.dropped_timeout == 1);
    // target time: waits until not_before
    pq.target_time_ns = fake_now + 50; ctx.completed_submission = 24;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT, &pq, &pr) == kIOReturnSuccess);
    CHECK(tick() < 0); fake_now += 50; CHECK(tick() == 1 && pool.shown_entry == 1);
    pq.target_time_ns = 0;
    // queue full refuses (counted), never overwrites
    ctx.next_submission = 30;
    for (unsigned i = 0; i < plj110_display::kFlipQueue; i++) CHECK(call(c, PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT, &pq, &pr) == kIOReturnSuccess);
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT, &pq, &pr) == kIOReturnNoResources && pool.stats.refused == 1);
    ctx.completed_submission = 30;
    CHECK(tick() == 1 && pool.stats.superseded == 1 + plj110_display::kFlipQueue - 1);
    // RELEASE_SCANOUT: mapped -> busy; the shown buffer stays while another one exists; v1-sized record refused
    PLJ110RenderScanoutRelease rq = {2, b};
    c.mapped.push_back(b);
    CHECK(call<PLJ110RenderScanoutRelease, int>(c, PLJ110_RENDER_OPERATION_V2_RELEASE_SCANOUT, &rq, nullptr) == kIOReturnBusy);
    c.mapped.clear();
    CHECK(call<PLJ110RenderScanoutRelease, int>(c, PLJ110_RENDER_OPERATION_V2_RELEASE_SCANOUT, &rq, nullptr) == kIOReturnBusy);   // on the panel
    rq.handle = a;
    CHECK(call<PLJ110RenderScanoutRelease, int>(c, PLJ110_RENDER_OPERATION_V2_RELEASE_SCANOUT, &rq, nullptr) == kIOReturnSuccess);
    rq.handle = 5; CHECK(call<PLJ110RenderScanoutRelease, int>(c, PLJ110_RENDER_OPERATION_V2_RELEASE_SCANOUT, &rq, nullptr) == kIOReturnBadArgument);
    // client death: pending flips drop, lease returns, another client may take the display
    pq.scanout = b; ctx.next_submission = 31;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_PRESENT_SCANOUT, &pq, &pr) == kIOReturnSuccess);
    const uint64_t owner_drops = pool.stats.dropped_owner;
    plj110_scanout_owner_gone((uintptr_t)&ctx);
    CHECK(pool.lease == 0 && pool.stats.dropped_owner == owner_drops + 1 && pool.shown_entry == -1 && tick() < 0);
    CHECK(call(c2, PLJ110_RENDER_OPERATION_V2_ALLOC_SCANOUT, &sq, &so) == kIOReturnSuccess && so.handle == 1 && so.slot == 3);
    plj110_scanout_owner_gone((uintptr_t)&ctx2);
    scanout_on = false;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_ALLOC_SCANOUT, &sq, &so) == kIOReturnUnsupported);   // plj110_present_cpu_copy=1 / legacy line
    CHECK(call<int, PLJ110RenderCaps2Ext>(c, PLJ110_RENDER_OPERATION_V2_QUERY_CAPS2, nullptr, &ext) == kIOReturnSuccess && ext.scanout_count == 0);
    return 0;
}

int main() {
    plj110_display::pool_init(&pool);
    int me = 0, other = 0;
    PLJ110RenderContext ctx = {&me, 12, 12, 7, false, false};
    Client c{&ctx, {5, 6, 7}};
    // QUERY_CAPS2
    PLJ110RenderCaps2 caps2;
    CHECK(call<int, PLJ110RenderCaps2>(c, PLJ110_RENDER_OPERATION_V2_QUERY_CAPS2, nullptr, &caps2) == kIOReturnSuccess);
    CHECK(caps2.abi == 2 && caps2.bytes == 64 && caps2.tiler_features == 0x809 && caps2.group_mode == 1 && caps2.tiler_heap_global_limit == (256ull << 20) && caps2.max_ranges == 4096 && caps2.max_dependencies == 0);
    caps_ready = false;
    CHECK(call<int, PLJ110RenderCaps2>(c, PLJ110_RENDER_OPERATION_V2_QUERY_CAPS2, nullptr, &caps2) == kIOReturnNotReady);
    caps_ready = true;
    // IMPORT_IOSURFACE_ROOT: only the caller task's mapping
    PLJ110RenderIOSurfaceRootRequest q = {2, 33, 0, 0};
    PLJ110RenderIOSurfaceRoot root;
    mapped_task = &other; mapped_id = 33; mapped_base = 0x100000000ull; mapped_len = 65536;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT, &q, &root) == kIOReturnUnsupported);
    mapped_task = &me;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT, &q, &root) == kIOReturnSuccess);
    CHECK(root.handle == 99 && root.seed == 41 && root.bytes == 65536);
    CHECK(c.last_import.host_address == 0x100000000ull && c.last_import.bytes == 65536 && c.last_import.abi == 1);
    mapped_len = 65536 + 4096;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT, &q, &root) == kIOReturnUnsupported); // not whole 16 KiB pages
    PLJ110RenderIOSurfaceRootRequest bad = {1, 33, 0, 0};
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT, &bad, &root) == kIOReturnBadArgument);
    // RESIDENCY_COMMIT: chunked handle validation
    std::vector<uint32_t> add(150, 6), rem = {5};
    PLJ110RenderResidencyCommit rc = {2, 1, (uint32_t)add.size(), 1, (uint64_t)(uintptr_t)add.data(), (uint64_t)(uintptr_t)rem.data(), 3};
    CHECK(call<PLJ110RenderResidencyCommit, int>(c, PLJ110_RENDER_OPERATION_V2_RESIDENCY_COMMIT, &rc, nullptr) == kIOReturnSuccess);
    add[149] = 8;
    CHECK(call<PLJ110RenderResidencyCommit, int>(c, PLJ110_RENDER_OPERATION_V2_RESIDENCY_COMMIT, &rc, nullptr) == kIOReturnBadArgument);
    rc.add_handles = 0;
    CHECK(call<PLJ110RenderResidencyCommit, int>(c, PLJ110_RENDER_OPERATION_V2_RESIDENCY_COMMIT, &rc, nullptr) == kIOReturnBadArgument);
    // FENCE_TIMELINE
    PLJ110RenderTimelineRequest tq = {2, PLJ110_RENDER_TIMELINE_OP_QUERY, 0, 0, 0};
    PLJ110RenderTimelineReply tr;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_FENCE_TIMELINE, &tq, &tr) == kIOReturnSuccess);
    CHECK(tr.completed_value == 12 && tr.gpu_timestamp == 777);
    tq.op = PLJ110_RENDER_TIMELINE_OP_WAIT;
    CHECK(call(c, PLJ110_RENDER_OPERATION_V2_FENCE_TIMELINE, &tq, &tr) == kIOReturnUnsupported);
    // SUBMIT_PLAN: ranges -> deferred cleans, streams -> v1 submission
    struct R { uint32_t handle, op; uint64_t offset, bytes; } ranges[3] = {{5, 1, 0, 512}, {6, 2, 256, 256}, {7, 3, 4096, 256}};
    PLJ110RenderSubmitPlan plan{};
    plan.abi = 2; plan.group = 1; plan.stream_count = 2; plan.submission_id = 13;
    plan.streams[0] = {0, 0, 0x10000, 64}; plan.streams[1] = {1, 0, 0x20000, 128};
    plan.range_table = (uint64_t)(uintptr_t)ranges; plan.range_count = 3; plan.timeline_value = 13;
    PLJ110RenderCompletion done;
    PLJ110RenderSubmission sub;
    IOExternalMethodArguments pa = {&plan, sizeof(plan), &done, sizeof(done)};
    CHECK(c.submit_plan_prepare(&pa, &sub) == kIOReturnSuccess);
    CHECK(deferred.size() == 2 && deferred[0].handle == 5 && deferred[0].operation == (PLJ110RenderClean | PLJ110RenderDefer) && deferred[1].handle == 7 && deferred[1].offset == 4096);
    CHECK(sub.abi == 1 && sub.group == 1 && sub.stream_count == 2 && sub.submission_id == 13 && sub.streams[1].index == 1 && sub.streams[1].gpu_address == 0x20000 && sub.streams[1].bytes == 128);
    PLJ110RenderSubmitPlan bp = plan; bp.dependency_count = 1;
    IOExternalMethodArguments ba = {&bp, sizeof(bp), &done, sizeof(done)};
    CHECK(c.submit_plan_prepare(&ba, &sub) == kIOReturnBadArgument);
    bp = plan; bp.timeline_value = 12; CHECK(c.submit_plan_prepare(&ba, &sub) == kIOReturnBadArgument);
    bp = plan; bp.range_table = 0; CHECK(c.submit_plan_prepare(&ba, &sub) == kIOReturnBadArgument);
    ranges[0].offset = 8; CHECK(c.submit_plan_prepare(&pa, &sub) == kIOReturnBadArgument);   // misaligned clean
    ranges[0].offset = 0; ranges[1].op = 4; CHECK(c.submit_plan_prepare(&pa, &sub) == kIOReturnBadArgument);
    ranges[1].op = 2;
    IOExternalMethodArguments na = {&plan, sizeof(plan), nullptr, 0};
    CHECK(c.submit_plan_prepare(&na, &sub) == kIOReturnBadArgument);   // output is the v1 completion
    CHECK(call<PLJ110RenderSubmitPlan, int>(c, PLJ110_RENDER_OPERATION_V2_SUBMIT_PLAN, &plan, nullptr) == kIOReturnUnsupported);   // never through the locked op path
    // wrong record sizes
    IOExternalMethodArguments a = {&q, 8, &root, sizeof(root)};
    CHECK(c.operation_v2(PLJ110_RENDER_OPERATION_V2_IMPORT_IOSURFACE_ROOT, &a) == kIOReturnBadArgument);
    if (int r = phase5(c, ctx)) return r;
    puts("plj110_render_v2_host ok");
    return 0;
}

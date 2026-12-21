/* HEVC/HEIF hard-decode assembly, route 1 unified cold owner.
 * Late integrator kernel thread (never root publication): sleep past the
 * early HWCCF wedge window -> boot_init_late -> boot_create (epoch retained)
 * -> boot_halt -> dual grant (160/176/177 abort template, cfg=8) ->
 * smmu_start (adopt, lease a0/b0, install arenas, MMUP/VCP READY) ->
 * INIT/cap0/cap1 probe -> provider attach. Codec proof and dual are
 * mutually exclusive per boot (plj110_vdec_proof=1 selects proof;
 * plj110_vdec_dual=0 opts out). Failure quarantines, never retries.
 * ready stays 0 until cap1 parse plus per-profile pixel-qualified
 * decode (memcmp) are proven; no software decode is registered
 * here and no ready bit is fabricated. Included at the end of
 * plj110_vdec.c (after dma/memory/smmu/shared/control/provider). */
#include <kern/thread.h>
#include "plj110_vcp_cold_owner.h"
extern void IOSleep(unsigned int);
extern kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);

static bool vdec_integrate_done;
static struct plj110_vdec_smmu *vdec_dual_smmu;
static struct plj110_vdec_shared *vdec_dual_shared;
/* cap1 = GET_PARAM_VDEC_CAP_FRAME_SIZES: mtk_codec_framesizes[128],
 * 40B/entry (fourcc, profile, level, reserved, stepwise min/max/step
 * w/h), table at SHM auxiliary[1] offset 0x34550, 0x1400 bytes.
 * Source: mtk-vcodec vdec_ipi_msg.h/vcodec_ipi_msg.h in .local refs;
 * 0x800 cap0 + 0x1400 cap1 matches plj110_vcp_wire auxiliary spans. */
#define VDEC_CAP1_ENTRIES 128u
#define VDEC_CAP1_WORDS_PER 10u
static uint32_t vdec_cap1_words[VDEC_CAP1_ENTRIES * VDEC_CAP1_WORDS_PER];
static uint32_t vdec_cap1_valid;
static uint32_t vdec_cap_profiles, vdec_cap_max_w, vdec_cap_max_h;

/* Derive HEVC profiles/max from cap1. profile is a V4L2 HEVC bitmask
 * (Main=bit0, MainStill=bit1, Main10=bit2; encoder side consumes it as
 * mask, same struct/firmware). Fail closed on any malformed HEVC entry.
 * max clamped to PLJ110_HEVC_MAX_DIM subset advertisement. */
static int vdec_cap1_parse(void)
{
    uint32_t profiles = 0, max_w = 0, max_h = 0, hevc = 0;
    for (unsigned i = 0; i < VDEC_CAP1_ENTRIES; i++) {
        const uint32_t *w = &vdec_cap1_words[i * VDEC_CAP1_WORDS_PER];
        if (!w[0]) continue;
        if (w[0] != PLJ110_VCP_FOURCC_HEVC) continue;
        hevc++;
        if (!w[1] || (w[1] & ~7u) || !(w[1] & 1u) || w[2] > 12u ||
            !w[4] || !w[6] || !w[7] || !w[9] ||
            w[4] > w[5] || w[7] > w[8]) return EINVAL;
        if (w[1] & 1u) profiles |= PLJ110_VDEC_MAIN;
        if (w[1] & 4u) profiles |= PLJ110_VDEC_MAIN10;
        if (w[5] > max_w) max_w = w[5];
        if (w[8] > max_h) max_h = w[8];
    }
    if (!hevc || !(profiles & PLJ110_VDEC_MAIN) || !max_w || !max_h)
        return ENOTSUP;
    if (max_w > 4096u) max_w = 4096u;
    if (max_h > 4096u) max_h = 4096u;
    vdec_cap_profiles = profiles;
    vdec_cap_max_w = max_w;
    vdec_cap_max_h = max_h;
    printf("PLJ110 VDEC CAP1 PARSED: hevc_entries=%u profiles=%x "
           "max=%ux%u\n", hevc, profiles, max_w, max_h);
    return 0;
}
static uint64_t vdec_e000_seen;

static int vdec_integrate_gate(const char *step, int e)
{
    printf("PLJ110 VDEC INTEGRATE: stop at %s errno=%d; ready=0, no job sent\n", step, e);
    return e;
}

static int vdec_codec_proof(void)
{
    /* Codec-only SMMU proof (SID176): cold window -> adopt -> lease ->
     * install arena -> retire -> close. Proves the SMMU-v3 provider
     * assembly on hardware; does NOT boot core0, register a provider or
     * set ready. Full decode route replaces this block later. */
    struct plj110_mm_smmu_owner *owner = NULL;
    struct plj110_mm_smmu_regs regs;
    uint64_t epoch = 0, parent = 0;
    int e = plj110_mm_vdec_open(&owner, &regs, &epoch, &parent);
    if (e) return vdec_integrate_gate("mm_vdec_open", e);
    struct plj110_vdec_smmu *smmu = NULL;
    e = plj110_vdec_smmu_bringup(owner, &regs, epoch, parent,
                                 0 /* codec-only, no HFRP */,
                                 16u * 1024u * 1024u, 1000, &smmu);
    if (e) {
        /* Allocation can fail before a lease exists. Close only if owner
         * state is clean and unwind released every outstanding mapping. */
        int cleanup = plj110_mm_vdec_close(owner);
        if (cleanup) vdec_integrate_gate("codec_window_retained", cleanup);
        return vdec_integrate_gate("codec_smmu_bringup", e);
    }
    printf("PLJ110 VDEC INTEGRATE: SID176 arena installed, retiring\n");
    e = plj110_vdec_smmu_teardown(&smmu, 1000);
    if (e) return vdec_integrate_gate("codec_smmu_teardown", e);
    e = plj110_mm_vdec_close(owner);
    if (e) return vdec_integrate_gate("mm_vdec_close", e);
    printf("PLJ110 VDEC INTEGRATE: codec-only SMMU proof complete "
           "(install+retire+close), ready=0 no job sent\n");
    return 0;
}

/* ---- hardware.clock: LOCK_CORE/LOCK_LAT lease registers ----
 * LOCK_CORE payload!=0 is the AO clock-only lease on 0x3602f000 bit0;
 * LOCK_LAT is 0x3600f000. Counted leases, readback logged once. */
static vm_offset_t vdec_clock_map[2];
static uint32_t vdec_clock_refs[2];
static int vdec_hw_clock(void *cookie, uint64_t epoch, uint64_t deadline_ns,
    const struct plj110_vcp_clock_request *q)
{
    (void)cookie; (void)deadline_ns;
    if (epoch != plj110_vcp_boot_epoch() || q->hardware_id > 1) return EINVAL;
    unsigned id = q->hardware_id;
    static const uint32_t pa[2] = { 0x3602f000u, 0x3600f000u };
    if (!vdec_clock_map[id]) vdec_clock_map[id] = ml_io_map(pa[id], 0x1000);
    if (!vdec_clock_map[id]) return ENOMEM;
    volatile uint32_t *reg = (volatile uint32_t *)vdec_clock_map[id];
    uint32_t before = *reg;
    if (q->acquire) {
        if (!vdec_clock_refs[id]) *reg = before | 1u;
        vdec_clock_refs[id]++;
    } else {
        if (!vdec_clock_refs[id]) return ESTALE;
        if (--vdec_clock_refs[id] == 0) *reg = before & ~1u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t after = *reg;
    printf("PLJ110 VDEC CLOCK: id=%u acquire=%u clock_only=%u payload=%llx "
           "data=%x reg=%x->%x refs=%u\n", id, q->acquire, q->clock_only,
        (unsigned long long)q->payload, q->data, before, after,
        vdec_clock_refs[id]);
    if (q->acquire && !(after & 1u)) return EIO;
    return 0;
}
/* ---- hardware.wait: bounded e000/ring poll, never fabricate IRQ ---- */
static int vdec_hw_wait(void *cookie, uint64_t epoch, uint64_t deadline_ns,
    const struct plj110_vcp_wait_request *q, enum plj110_vcp_wait_outcome *out)
{
    (void)cookie;
    if (epoch != plj110_vcp_boot_epoch() || !out) return EINVAL;
    uint64_t seen = __atomic_load_n(&vdec_e000_seen, __ATOMIC_ACQUIRE);
    uint64_t end;
    clock_interval_to_deadline(PLJ110_VCP_WAITISR_TIMEOUT_MS, 1000000, &end);
    if (deadline_ns) {
        uint64_t dl;
        nanoseconds_to_absolutetime(deadline_ns, &dl);
        /* deadline_ns is an absolute ns timestamp in control callbacks. */
        uint64_t now_ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
        if (deadline_ns > now_ns &&
            deadline_ns - now_ns < (uint64_t)PLJ110_VCP_WAITISR_TIMEOUT_MS * 1000000ull)
            clock_interval_to_deadline(
                (uint32_t)((deadline_ns - now_ns) / 1000000ull), 1000000, &end);
    }
    while (mach_absolute_time() < end) {
        if (__atomic_load_n(&vdec_e000_seen, __ATOMIC_ACQUIRE) != seen) {
            *out = PLJ110_VCP_WAIT_IRQ_RECEIVED;
            printf("PLJ110 VDEC WAITISR: hw=%u e000/ring event observed\n",
                q->hardware_id);
            return 0;
        }
        delay(1000);
    }
    *out = PLJ110_VCP_WAIT_TIMED_OUT;
    printf("PLJ110 VDEC WAITISR: hw=%u payload=%llx id=%x data=%x timeout "
           "(no IRQ fabricated)\n", q->hardware_id,
        (unsigned long long)q->payload, q->id, q->data);
    return 0;
}
/* ---- hardware.qualify_start: log layout facts, reject non-mode2 ---- */
static uint32_t vdec_layout_mode_seen, vdec_layout_fourcc_seen;
static int vdec_hw_qualify(void *cookie, uint64_t epoch, uint64_t deadline_ns,
    const struct plj110_vcp_init *init,
    const struct plj110_vcp_init_result *result,
    const struct plj110_vcp_start *start,
    const struct plj110_vdec_control_start_resources *res,
    const struct plj110_vcp_decode_snapshot *snap)
{
    (void)cookie; (void)deadline_ns; (void)init; (void)result; (void)start;
    if (epoch != plj110_vcp_boot_epoch()) return ESTALE;
    vdec_layout_mode_seen = res->picture.layout_mode;
    vdec_layout_fourcc_seen = res->picture.fourcc;
    printf("PLJ110 VDEC QUALIFY_START: mode=%u bitdepth=%u planes=%u "
           "layout_mode=%u fourcc=%x pic=%ux%u buf=%ux%u fb_bytes=%u/%u "
           "capacity_checked=%u\n", snap->input_driven, snap->bitdepth,
        snap->plane_count, res->picture.layout_mode, res->picture.fourcc,
        res->picture.pic_w, res->picture.pic_h, res->picture.buf_w,
        res->picture.buf_h, res->picture.fb_bytes[0],
        res->picture.fb_bytes[1], res->picture_capacity_checked);
    if (snap->input_driven != 2) return ENOTSUP;
    /* Linear whitelist: only NV12/P010S fourcc may be delivered as
     * linear planes. HYFBC/MM21/MT21 block-tile fourccs and any
     * unknown fourcc fail closed; pixel memcmp in provider_qualify
     * is the final proof before ready. */
    if (res->picture.fourcc != 0x3231564eu /* NV12 */ &&
        res->picture.fourcc != 0x53313050u /* P010S */) {
        printf("PLJ110 VDEC QUALIFY_START: non-linear fourcc=%x "
               "layout_mode=%u refused\n", res->picture.fourcc,
            res->picture.layout_mode);
        return ENOTSUP;
    }
    return 0;
}
/* ---- layout: linear NV12/P010 only; non-linear firmware layout keeps
 * prerequisites without LINEAR and registration is refused. ---- */
static int vdec_layout(void *cookie, const struct plj110_hevc_config *config,
    uint32_t *plane_count, uint32_t plane_bytes[2])
{
    (void)cookie;
    if (!config || !plane_count || !plane_bytes) return EINVAL;
    uint32_t bpp = config->bit_depth == 10 ? 2 : 1;
    uint32_t stride = ((config->coded_width + 63u) & ~63u) * bpp;
    plane_bytes[0] = stride * config->coded_height;
    plane_bytes[1] = stride * (config->coded_height / 2);
    *plane_count = 2;
    printf("PLJ110 VDEC LAYOUT: linear %ux%u stride=%u planes=%u/%u "
           "layout_mode_seen=%u\n", config->coded_width,
        config->coded_height, stride, plane_bytes[0], plane_bytes[1],
        vdec_layout_mode_seen);
    return 0;
}
/* ---- completion: DISPLAY_FB ring in order, timestamp<->token, cache
 * sync before delivery, read_idx advances only in finish_poll.
 * FREE_BS is never touched here (DPB/input retirement is separate). ---- */
struct vdec_frame_cookie { uint64_t buffer, timestamp; };
LCK_MTX_DECLARE(vdec_poll_lock, &vdec_group);
static int vdec_completion_poll(void *cookie, struct plj110_vdec_control *c,
    uint32_t deadline_ms, struct plj110_vdec_frame *frame,
    uint64_t *timestamp, uint32_t *result_flags, uint64_t *buffer_token)
{
    (void)cookie; (void)deadline_ms;
    if (!c || !frame || !timestamp || !result_flags || !buffer_token)
        return EINVAL;
    lck_mtx_lock(&vdec_poll_lock); /* producer exclusion until finish */
    lck_mtx_lock(&c->lock);
    const struct plj110_vcp_ring_snapshot *r =
        &c->status.rings[PLJ110_VCP_RING_DISPLAY_FB];
    int e = EAGAIN;
    if ((c->status.ring_valid_bitmap & (1u << PLJ110_VCP_RING_DISPLAY_FB)) &&
        r->entry_present && r->buffer_token && r->timestamp) {
        __atomic_fetch_add(&vdec_e000_seen, 1, __ATOMIC_ACQ_REL);
        for (unsigned n = 0; n < c->status.output_records; n++) {
            const struct plj110_vdec_control_output_journal *j =
                &c->outputs[n].journal;
            if (!j->prepared || !j->notified || j->last_errno ||
                j->resources.buffer_token != r->buffer_token) continue;
            struct plj110_vdec_dma *codec = c->shared->codec;
            uint32_t bpp = c->status.picture.bitdepth == 10 ? 2 : 1;
            memset(frame, 0, sizeof(*frame));
            for (unsigned p = 0; p < 2; p++) {
                uint64_t iova = j->resources.plane[p].iova;
                uint64_t off = iova - codec->request.iova;
                if (iova < codec->request.iova ||
                    off >= codec->raw_bytes) { e = ESTALE; break; }
                /* Cache sync: flush/invalidate whole CPU pages to PoC. */
                for (uint64_t o = off & ~(uint64_t)(VDMA_CPU_BYTES - 1);
                     o < off + j->resources.plane[p].bytes &&
                     o < codec->raw_bytes; o += VDMA_CPU_BYTES)
                    flush_dcache64(codec->raw_pa[o / VDMA_CPU_BYTES],
                                   VDMA_CPU_BYTES, TRUE);
                frame->plane[p].data = (const uint8_t *)(codec->raw + off);
                frame->plane[p].bytes = j->resources.plane[p].bytes;
                frame->plane[p].stride =
                    ((c->status.picture.buf_w + 63u) & ~63u) * bpp;
            }
            if (e == ESTALE) break;
            frame->coded_width = c->status.picture.buf_w;
            frame->coded_height = c->status.picture.buf_h;
            frame->width = c->status.picture.pic_w;
            frame->height = c->status.picture.pic_h;
            frame->crop_x = c->status.picture.crop_left > 0 ?
                (uint32_t)c->status.picture.crop_left : 0;
            frame->crop_y = c->status.picture.crop_top > 0 ?
                (uint32_t)c->status.picture.crop_top : 0;
            frame->format = bpp == 2 ? PLJ110_VDEC_P010 : PLJ110_VDEC_NV12;
            frame->completion = r->timestamp;
            struct vdec_frame_cookie *fc =
                kalloc_type(struct vdec_frame_cookie, Z_WAITOK | Z_ZERO);
            if (!fc) { e = ENOMEM; break; }
            fc->buffer = r->buffer_token; fc->timestamp = r->timestamp;
            frame->cookie = fc;
            *timestamp = r->timestamp;
            *buffer_token = r->buffer_token;
            *result_flags = 0;
            printf("PLJ110 VDEC DISPLAY_FB: read=%u write=%u count=%u "
                   "buffer=%llx ts=%llx pic=%ux%u buf=%ux%u\n",
                r->read_index, r->write_index, r->count,
                (unsigned long long)r->buffer_token,
                (unsigned long long)r->timestamp, frame->width,
                frame->height, frame->coded_width, frame->coded_height);
            e = 0;
            break;
        }
    }
    lck_mtx_unlock(&c->lock);
    if (e) lck_mtx_unlock(&vdec_poll_lock);
    return e;
}
static void vdec_completion_finish(void *cookie, struct plj110_vdec_control *c)
{
    (void)cookie;
    /* Only now advance DISPLAY_FB read_idx (consume), then drop exclusion.
     * Buffer/timestamp were matched in poll and rechecked by provider. */
    lck_mtx_lock(&c->lock);
    const struct plj110_vcp_ring_snapshot *r =
        &c->status.rings[PLJ110_VCP_RING_DISPLAY_FB];
    if (r->entry_present) {
        int e = vcontrol_consume_display(c, r->buffer_token, r->timestamp);
        printf("PLJ110 VDEC DISPLAY_FB finish: consume errno=%d read_idx "
               "advanced=%d (FREE_BS untouched)\n", e, !e);
    }
    lck_mtx_unlock(&c->lock);
    lck_mtx_unlock(&vdec_poll_lock);
}
static int vdec_completion_drain(void *cookie, struct plj110_vdec_control *c,
    uint32_t deadline_ms)
{
    (void)cookie;
    struct plj110_vcp_bus_call_log call;
    uint32_t budget = deadline_ms ? deadline_ms : 1000;
    if (budget > 3000) budget = 3000;
    int e = plj110_vdec_control_service(c, budget, &call);
    printf("PLJ110 VDEC DRAIN: service errno=%d notifications=%llu\n", e,
        (unsigned long long)c->status.notifications);
    return e == EBUSY ? 0 : e;
}
static void vdec_completion_release(void *cookie, struct plj110_vdec_frame *frame)
{
    (void)cookie;
    if (frame && frame->cookie) {
        kfree_type(struct vdec_frame_cookie, frame->cookie);
        frame->cookie = NULL;
    }
}

/* INIT + cap0 + cap1 probe session. Retained (discard would need stopped
 * bus + retired domains); burns one instance slot, logs cap1 raw words so
 * profiles/max_w/h get a real source next round. */
static int vdec_cap_probe(struct plj110_vdec_shared *shared,
    struct plj110_vdec_dma *hfrp, struct plj110_vdec_dma *codec)
{
    struct plj110_vdec_memory *memory = NULL;
    struct plj110_vdec_control *control = NULL;
    struct plj110_vcp_init init;
    struct plj110_vdec_control_hardware hw = {
        .cookie = NULL, .clock = vdec_hw_clock, .wait = vdec_hw_wait,
        .qualify_start = vdec_hw_qualify,
    };
    int e = plj110_vdec_memory_create(hfrp, codec, 0x7601, &memory, &init);
    if (!e) e = plj110_vdec_control_create(plj110_vcp_boot_bus(), shared,
                                           memory, &hw, &control);
    struct plj110_vcp_init_result ir;
    struct plj110_vcp_bus_call_log call;
    if (!e) e = plj110_vdec_control_init(control, 3000, &ir, &call);
    printf("PLJ110 VDEC CAP PROBE: INIT errno=%d fw_status=%d vsi=%x\n", e,
        e ? 0 : ir.firmware_status, e ? 0 : ir.firmware_vsi_address);
    for (uint32_t cap = 0; !e && cap <= 1; cap++) {
        struct plj110_vcp_query q = {
            .service_id = init.service_id, .context_id = init.context_id,
            .instance_token = init.instance_token,
            .data_token = 0x76010000ull + cap, .capability_id = cap,
        };
        struct plj110_vcp_query_result reply;
        e = plj110_vdec_control_query(control, &q, 3000, &reply, &call);
        printf("PLJ110 VDEC QUERY_CAP cap%u: errno=%d fw_status=%d "
               "data_addr=%x ack=%d\n", cap, e, e ? 0 : reply.firmware_status,
            e ? 0 : reply.firmware_data_address, call.ack_matched);
        if (!e && cap == 1 && !reply.firmware_status) {
            /* Resolve SHM alias like cap0 and dump raw words. */
            uint64_t iova = shared->service.vdec.iova;
            uint64_t alias = UINT64_C(0x30000000) + iova -
                UINT64_C(0x140000000);
            /* Exact auxiliary[1] landing, full 0x1400 table, stable
             * double sample, then parse. Any mismatch fail-closed. */
            if (reply.firmware_data_address == alias + 0x34550u) {
                uint32_t off = PLJ110_VCP_GLOBAL_VDEC_OFFSET + 0x34550u;
                static uint32_t again[VDEC_CAP1_ENTRIES *
                                      VDEC_CAP1_WORDS_PER];
                lck_mtx_lock(&shared->lock);
                int oe = vshared_observe(shared, off,
                    (uint8_t *)vdec_cap1_words, sizeof(vdec_cap1_words));
                if (!oe) oe = vshared_observe(shared, off,
                    (uint8_t *)again, sizeof(again));
                lck_mtx_unlock(&shared->lock);
                if (!oe && memcmp(vdec_cap1_words, again,
                                  sizeof(vdec_cap1_words))) oe = ESTALE;
                if (!oe) oe = vdec_cap1_parse();
                if (!oe) vdec_cap1_valid = 1;
                else printf("PLJ110 VDEC CAP1 observe/parse errno=%d "
                            "off=%x\n", oe, off);
            } else printf("PLJ110 VDEC CAP1 addr mismatch data=%x "
                          "want=%llx\n", reply.firmware_data_address,
                          (unsigned long long)(alias + 0x34550u));
        }
    }
    return e;
}

static void vdec_integrate_worker(void *arg, wait_result_t result)
{
    (void)arg; (void)result;
    IOSleep(6000); /* past early wedge window + root publication */
    if (plj110_arg("plj110_vdec_proof", 0) == 1) {
        printf("PLJ110 VDEC INTEGRATE: proof mode owns this boot, dual skipped\n");
        return;
    }
    if (plj110_arg("plj110_vdec_dual", 1) == 0) {
        printf("PLJ110 VDEC INTEGRATE: dual opted out, ready=0\n");
        return;
    }
    lck_mtx_lock(&vdec_lock);
    if (vdec_integrate_done || vdec_proving || platform.version ||
        vprovider_attached) {
        lck_mtx_unlock(&vdec_lock);
        printf("PLJ110 VDEC INTEGRATE: already claimed, dual skipped\n");
        return;
    }
    vdec_integrate_done = true; /* mutual exclusion with codec proof */
    lck_mtx_unlock(&vdec_lock);

    plj110_vcp_boot_init_late();
    int e = plj110_vcp_boot_create();
    if (e) { vdec_integrate_gate("boot_create", e); return; }
    uint64_t epoch = plj110_vcp_boot_epoch();
    uint64_t token = plj110_vcp_boot_power_token();
    printf("PLJ110 VDEC INTEGRATE: bus reserved epoch=%llu token=%s\n",
        (unsigned long long)epoch, token ? "present" : "MISSING");
    if (!epoch || !token) { vdec_integrate_gate("epoch_token", ESTALE); return; }
    e = plj110_vcp_boot_halt();
    if (e) { vdec_integrate_gate("boot_halt", e); return; }
    struct plj110_mm_smmu_owner_adoption adoption;
    struct plj110_mm_smmu_regs regs;
    e = plj110_mm_vdec_dual_grant(epoch, token, &adoption, &regs);
    if (e) { vdec_integrate_gate("dual_grant", e); return; }
    e = plj110_vdec_smmu_start(&adoption, &regs,
        64u * 1024u * 1024u, 320u * 1024u * 1024u, &vdec_dual_smmu);
    if (e) { vdec_integrate_gate("smmu_start", e); return; }
    struct plj110_vcp_shm_region global, logger;
    vdec_dual_shared = plj110_vdec_smmu_shared(vdec_dual_smmu, &global, &logger);
    struct plj110_vdec_dma *hfrp = plj110_vdec_smmu_arena(vdec_dual_smmu, 0);
    struct plj110_vdec_dma *codec = plj110_vdec_smmu_arena(vdec_dual_smmu, 1);
    printf("PLJ110 VDEC INTEGRATE: installed a0=%p b0=%p shared=%p "
           "MMUP/VCP READY (boot_start ok) hw_ready=0\n",
        hfrp, codec, vdec_dual_shared);
    if (!vdec_dual_shared || !hfrp || !codec) {
        vdec_integrate_gate("shared_arena", ENXIO); return;
    }
    e = vdec_cap_probe(vdec_dual_shared, hfrp, codec);
    if (e) printf("PLJ110 VDEC INTEGRATE: cap probe errno=%d (attach still "
                  "wired, ready=0)\n", e);
    struct plj110_vdec_provider_context ctx = {
        .bus = plj110_vcp_boot_bus(), .shared = vdec_dual_shared,
        .hfrp = hfrp, .codec = codec,
        .hardware = { .cookie = NULL, .clock = vdec_hw_clock,
                      .wait = vdec_hw_wait,
                      .qualify_start = vdec_hw_qualify },
        .completion = { .cookie = NULL, .poll = vdec_completion_poll,
                        .finish_poll = vdec_completion_finish,
                        .drain = vdec_completion_drain,
                        .release_frame = vdec_completion_release },
        .layout_cookie = NULL, .layout = vdec_layout,
        /* cap1 parsed profiles/max; LINEAR|HW_COMPLETION asserted
         * only as qualify-gated claims: register still refuses until
         * every advertised profile passes provider_qualify pixel
         * memcmp (verified subset), so tile/HYFBC output can never
         * reach ready. cap1 invalid -> profiles 0 -> register and
         * qualify both refuse. */
        .prerequisites = PLJ110_VDEC_REQUIRED,
        .profiles = vdec_cap1_valid ? vdec_cap_profiles : 0,
        .max_width = vdec_cap1_valid ? vdec_cap_max_w : 0,
        .max_height = vdec_cap1_valid ? vdec_cap_max_h : 0,
        .max_pending = 8,
    };
    e = plj110_vdec_provider_attach(&ctx);
    printf("PLJ110 VDEC INTEGRATE: provider attach errno=%d cap1_valid=%u "
           "prereq=%x profiles=%x max=%ux%u ready=0 hw_ready=0 "
           "(register gated on per-profile pixel qualify; "
           "videocodecd must exec after hw_ready=1)\n", e, vdec_cap1_valid,
        ctx.prerequisites, ctx.profiles, ctx.max_width, ctx.max_height);
    if (!e) {
        int re = plj110_vdec_provider_register();
        printf("PLJ110 VDEC INTEGRATE: provider register errno=%d "
               "(expected refusal until qualify) ready=%u\n", re, status.ready);
    }
}

static void vdec_integrate_start(void)
{
    thread_t t;
    if (kernel_thread_start(vdec_integrate_worker, NULL, &t) == KERN_SUCCESS)
        thread_deallocate(t);
    else printf("PLJ110 VDEC INTEGRATE: worker thread failed, ready=0\n");
}

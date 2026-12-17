/* HEVC/HEIF hard-decode assembly: the single integrator that walks the
 * five lanes in order and stops fail-closed at the first gate whose real
 * evidence supplier does not exist yet. Included at the end of
 * sweet_x9_vdec.c (after dma/memory/smmu/shared/control/provider).
 *
 * Order (docs/media/hevc-ios-bridge.md §5-§7):
 *   1. x9_vcp_boot_create()          reserve bus + epoch (lane 1)
 *   2. x9_mm_smmu_owner_adopt()      needs an authority supplier: real
 *      installed strtab/cmdq/evtq regions + enter/guard/leave proving NS
 *      delegation. No such supplier exists in-tree yet (cold NS authority
 *      unproven, §6 B1/B2/B3 undecided) -> gate, do not manufacture one.
 *   3. x9_vdec_smmu_bringup()        lease a0/b0, install both arenas (lane 3)
 *   4. x9_vdec_shared_create/publish global shared + logger extents
 *   5. x9_vcp_boot_start()           RESET_SET both cores, READY handshake
 *   6. x9_vdec_provider_attach()     needs real hardware clock/wait/
 *      qualify_start, layout and completion (display-ring) callbacks;
 *      none are evidence-backed yet -> gate (lane 4).
 *   7. x9_vdec_provider_register()   only after QUERY_CAP + one real
 *      completed hardware decode prove prerequisites/profiles; never
 *      asserted from boot flags.
 * Injection (lane 5) is already default-on and capability-gated on
 * x9_vdec_autoload_available(), so ready stays 0 until step 7 succeeds.
 * Default on, no boot argument. Called once from the late-init list after
 * sweet_x9_vcp_boot_init(); thread context (allocations may wait). */
#include "x9_vcp_cold_owner.h"

#define X9_VDEC_INTEGRATE_HFRP_BYTES  (64u * 1024u * 1024u)
#define X9_VDEC_INTEGRATE_CODEC_BYTES (256u * 1024u * 1024u)
#define X9_VDEC_INTEGRATE_DEADLINE_MS 5000u

static bool vdec_integrate_done;

static void vdec_integrate_gate(const char *step, int e)
{
    printf("X9 VDEC INTEGRATE: stop at %s errno=%d; ready=0, no job sent "
           "(fail-closed, see docs/media/hevc-ios-bridge.md)\n", step, e);
}

void sweet_x9_vdec_bringup(void)
{
    if (vdec_integrate_done) return;
    vdec_integrate_done = true;
    if (!sweet_early_is_x9() || status.mode != 2) return;

    /* Lane 1: reserve the bus/epoch. Residency was classified by
     * sweet_x9_vcp_boot_init(); firmware presence is proven only by the
     * READY handshake in boot_start, which we do not reach until the
     * SMMU/shared extents exist. */
    int e = x9_vcp_boot_create();
    if (e) { vdec_integrate_gate("boot_create", e); return; }
    uint64_t epoch = x9_vcp_boot_epoch();
    uint64_t power_token = x9_vcp_boot_power_token();
    printf("X9 VDEC INTEGRATE: bus reserved epoch=%llu\n",
           (unsigned long long)epoch);

    /* Lane 3 prerequisite: adopt the MM SMMU controller. The adoption
     * contract requires real installed storage regions and an authority
     * whose enter/guard prove current NS delegation and writer exclusion.
     * Nothing in-tree supplies that yet (camera uses its own legacy
     * sole-producer path and does not export an owner), and a stub
     * authority returning success would manufacture the grant. Stop here
     * until the §6 authority route is proven on device. */
    struct x9_mm_smmu_owner *owner = NULL;
    const struct x9_mm_smmu_owner_adoption *adoption = NULL;
    if (!adoption) {
        vdec_integrate_gate("smmu_owner_adopt(no authority supplier)",
                            ENOTSUP);
        return;
    }
    e = x9_mm_smmu_owner_adopt(adoption, &owner);
    if (e) { vdec_integrate_gate("smmu_owner_adopt", e); return; }

    /* Lane 3: lease HFRP/codec SIDs and install both DMA arenas. The
     * regs snapshot must come from the same adopted controller. */
    struct x9_mm_smmu_regs regs;
    memset(&regs, 0, sizeof(regs));
    struct x9_vdec_smmu *smmu = NULL;
    e = x9_vdec_smmu_bringup(owner, &regs, epoch, power_token,
                             X9_VDEC_INTEGRATE_HFRP_BYTES,
                             X9_VDEC_INTEGRATE_CODEC_BYTES,
                             X9_VDEC_INTEGRATE_DEADLINE_MS, &smmu);
    if (e) { vdec_integrate_gate("smmu_bringup", e); return; }
    printf("X9 VDEC INTEGRATE: SMMU arenas installed\n");

    /* Global shared + logger extents in the installed arenas, published
     * for bus_bind inside boot_start. */
    struct x9_vdec_shared *shared = NULL;
    e = x9_vdec_shared_create(x9_vdec_smmu_arena(smmu, 0),
                              x9_vdec_smmu_arena(smmu, 1), &shared);
    if (e) { vdec_integrate_gate("shared_create", e); return; }
    struct x9_vcp_shm_region shared_region, logger_region;
    e = x9_vdec_shared_publish(shared, &shared_region, &logger_region);
    if (e) { vdec_integrate_gate("shared_publish", e); return; }

    /* Lane 1+2: cold-start both cores; READY proves LK-loaded firmware,
     * c005/c006 reverse IPI (lane 2) services firmware allocations. */
    e = x9_vcp_boot_start(&shared_region, &logger_region,
                          X9_VDEC_INTEGRATE_DEADLINE_MS);
    if (e) { vdec_integrate_gate("boot_start", e); return; }
    printf("X9 VDEC INTEGRATE: VCP transport RUNNING\n");

    /* Lane 4: provider attach needs evidence-backed hardware/layout/
     * completion callbacks. Display-ring consumption and per-buffer
     * retirement are not established protocols yet, and qualify_start
     * must qualify the real firmware ABI/layout/clock route. Without
     * them attach would half-work, so stop with the transport up but
     * ready=0; QUERY_CAP + one real decode then gate registration. */
    struct x9_vdec_provider_context ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.bus = x9_vcp_boot_bus();
    ctx.shared = shared;
    ctx.hfrp = x9_vdec_smmu_arena(smmu, 0);
    ctx.codec = x9_vdec_smmu_arena(smmu, 1);
    ctx.max_pending = X9_VDEC_MAX_PENDING;
    if (!ctx.hardware.clock || !ctx.hardware.wait ||
        !ctx.hardware.qualify_start || !ctx.completion.poll ||
        !ctx.completion.drain || !ctx.completion.release_frame ||
        !ctx.layout) {
        vdec_integrate_gate("provider_attach(no completion/layout/hardware "
                            "evidence)", ENOTSUP);
        return;
    }
    e = x9_vdec_provider_attach(&ctx);
    if (e) { vdec_integrate_gate("provider_attach", e); return; }
    e = x9_vdec_provider_register();
    if (e) { vdec_integrate_gate("provider_register", e); return; }
    printf("X9 VDEC INTEGRATE: provider registered, chain complete\n");
}

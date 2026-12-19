/* HEVC/HEIF hard-decode assembly: the single integrator that walks the
 * five lanes in order and stops fail-closed at the first gate whose real
 * evidence supplier does not exist yet. Included at the end of
 * plj110_vdec.c (after dma/memory/smmu/shared/control/provider).
 *
 * Order (docs/media/hevc-ios-bridge.md §5-§7):
 *   1. plj110_vcp_boot_create()          reserve bus + epoch (lane 1)
 *   2. plj110_mm_smmu_owner_adopt()      needs an authority supplier: real
 *      installed strtab/cmdq/evtq regions + enter/guard/leave proving NS
 *      delegation. No such supplier exists in-tree yet (cold NS authority
 *      unproven, §6 B1/B2/B3 undecided) -> gate, do not manufacture one.
 *   3. plj110_vdec_smmu_bringup()        lease a0/b0, install both arenas (lane 3)
 *   4. plj110_vdec_shared_create/publish global shared + logger extents
 *   5. plj110_vcp_boot_start()           RESET_SET both cores, READY handshake
 *   6. plj110_vdec_provider_attach()     needs real hardware clock/wait/
 *      qualify_start, layout and completion (display-ring) callbacks;
 *      none are evidence-backed yet -> gate (lane 4).
 *   7. plj110_vdec_provider_register()   only after QUERY_CAP + one real
 *      completed hardware decode prove prerequisites/profiles; never
 *      asserted from boot flags.
 * Injection (lane 5) is already default-on and capability-gated on
 * plj110_vdec_autoload_available(), so ready stays 0 until step 7 succeeds.
 * Default on, no boot argument. Called once from the late-init list after
 * plj110_vcp_boot_init(); thread context (allocations may wait). */
#include "plj110_vcp_cold_owner.h"

#define PLJ110_VDEC_INTEGRATE_HFRP_BYTES  (64u * 1024u * 1024u)
#define PLJ110_VDEC_INTEGRATE_CODEC_BYTES (256u * 1024u * 1024u)
#define PLJ110_VDEC_INTEGRATE_DEADLINE_MS 5000u

static bool vdec_integrate_done;

static void vdec_integrate_gate(const char *step, int e)
{
    printf("PLJ110 VDEC INTEGRATE: stop at %s errno=%d; ready=0, no job sent "
           "(fail-closed, see docs/media/hevc-ios-bridge.md)\n", step, e);
}

void plj110_vdec_bringup(void)
{
    if (vdec_integrate_done) return;
    vdec_integrate_done = true;
    if (!plj110_early_is() || status.mode != 2) return;

    /* Lane 1: reserve the bus/epoch. Residency was classified by
     * plj110_vcp_boot_init(); firmware presence is proven only by the
     * READY handshake in boot_start, which we do not reach until the
     * SMMU/shared extents exist. */
    int e = plj110_vcp_boot_create();
    if (e) { vdec_integrate_gate("boot_create", e); return; }
    uint64_t epoch = plj110_vcp_boot_epoch();
    uint64_t power_token = plj110_vcp_boot_power_token();
    printf("PLJ110 VDEC INTEGRATE: bus reserved epoch=%llu\n",
           (unsigned long long)epoch);

    /* Lane 3 prerequisite: adopt the MM SMMU controller. The adoption
     * contract requires real installed storage regions and an authority
     * whose enter/guard prove current NS delegation and writer exclusion.
     * Nothing in-tree supplies that yet (camera uses its own legacy
     * sole-producer path and does not export an owner), and a stub
     * authority returning success would manufacture the grant. Stop here
     * until the §6 authority route is proven on device. */
    struct plj110_mm_smmu_owner *owner = NULL;
    const struct plj110_mm_smmu_owner_adoption *adoption = NULL;
    if (!adoption) {
        vdec_integrate_gate("smmu_owner_adopt(no authority supplier)",
                            ENOTSUP);
        return;
    }
    e = plj110_mm_smmu_owner_adopt(adoption, &owner);
    if (e) { vdec_integrate_gate("smmu_owner_adopt", e); return; }

    /* Lane 3: lease HFRP/codec SIDs and install both DMA arenas. The
     * regs snapshot must come from the same adopted controller. */
    struct plj110_mm_smmu_regs regs;
    memset(&regs, 0, sizeof(regs));
    struct plj110_vdec_smmu *smmu = NULL;
    e = plj110_vdec_smmu_bringup(owner, &regs, epoch, power_token,
                             PLJ110_VDEC_INTEGRATE_HFRP_BYTES,
                             PLJ110_VDEC_INTEGRATE_CODEC_BYTES,
                             PLJ110_VDEC_INTEGRATE_DEADLINE_MS, &smmu);
    if (e) { vdec_integrate_gate("smmu_bringup", e); return; }
    printf("PLJ110 VDEC INTEGRATE: SMMU arenas installed\n");

    /* Global shared + logger extents in the installed arenas, published
     * for bus_bind inside boot_start. */
    struct plj110_vdec_shared *shared = NULL;
    e = plj110_vdec_shared_create(plj110_vdec_smmu_arena(smmu, 0),
                              plj110_vdec_smmu_arena(smmu, 1), &shared);
    if (e) { vdec_integrate_gate("shared_create", e); return; }
    struct plj110_vcp_shm_region shared_region, logger_region;
    e = plj110_vdec_shared_publish(shared, &shared_region, &logger_region);
    if (e) { vdec_integrate_gate("shared_publish", e); return; }

    /* Lane 1+2: cold-start both cores; READY proves LK-loaded firmware,
     * c005/c006 reverse IPI (lane 2) services firmware allocations. */
    e = plj110_vcp_boot_start(&shared_region, &logger_region,
                          PLJ110_VDEC_INTEGRATE_DEADLINE_MS);
    if (e) { vdec_integrate_gate("boot_start", e); return; }
    printf("PLJ110 VDEC INTEGRATE: VCP transport RUNNING\n");

    /* Lane 4: provider attach needs evidence-backed hardware/layout/
     * completion callbacks. Display-ring consumption and per-buffer
     * retirement are not established protocols yet, and qualify_start
     * must qualify the real firmware ABI/layout/clock route. Without
     * them attach would half-work, so stop with the transport up but
     * ready=0; QUERY_CAP + one real decode then gate registration. */
    struct plj110_vdec_provider_context ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.bus = plj110_vcp_boot_bus();
    ctx.shared = shared;
    ctx.hfrp = plj110_vdec_smmu_arena(smmu, 0);
    ctx.codec = plj110_vdec_smmu_arena(smmu, 1);
    ctx.max_pending = PLJ110_VDEC_MAX_PENDING;
    if (!ctx.hardware.clock || !ctx.hardware.wait ||
        !ctx.hardware.qualify_start || !ctx.completion.poll ||
        !ctx.completion.drain || !ctx.completion.release_frame ||
        !ctx.layout) {
        vdec_integrate_gate("provider_attach(no completion/layout/hardware "
                            "evidence)", ENOTSUP);
        return;
    }
    e = plj110_vdec_provider_attach(&ctx);
    if (e) { vdec_integrate_gate("provider_attach", e); return; }
    e = plj110_vdec_provider_register();
    if (e) { vdec_integrate_gate("provider_register", e); return; }
    printf("PLJ110 VDEC INTEGRATE: provider registered, chain complete\n");
}

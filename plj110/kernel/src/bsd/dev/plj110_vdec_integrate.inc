/* HEVC/HEIF hard-decode assembly. Current step: codec-only (SID176)
 * SMMU-v3 provider assembly proof -- cold window -> adopt -> lease ->
 * install arena -> retire -> close -- proving the TCU/owner/DMA assembly
 * on hardware. It does NOT boot core0, register a provider or set ready;
 * VideoToolbox stays on software decode. The full route (HFRP+codec
 * arenas, shared extents, boot_start, provider attach/register gated on
 * QUERY_CAP + one real completed decode) replaces the proof block below
 * and keeps the window open instead of closing it. Included at the end of
 * plj110_vdec.c (after dma/memory/smmu/shared/control/provider).
 * Opt-in (plj110_vdec_proof=1), off by default. Called once from the late-init list after
 * plj110_vcp_boot_init(); thread context (allocations may wait). */
#include "plj110_vcp_cold_owner.h"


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
    /* r2192 (2026-12-20): this runs inside the UFS root initialize(), on
     * the thread that must go on to publish the root IOMedia. The proof
     * boots MMUP at ~0.3 s and never returned after the SID176 SMMU probe,
     * so the root was never mounted. Opt-in only until it has a bounded
     * exit off the root path: plj110_vdec_proof=1. */
    if (plj110_arg("plj110_vdec_proof", 0) != 1) {
        printf("PLJ110 VDEC INTEGRATE: SID176 proof off (plj110_vdec_proof=1 opts in); ready=0\n");
        return;
    }

    /* Codec-only SMMU proof (SID176): cold window -> adopt -> lease ->
     * install arena -> retire -> close. Proves the SMMU-v3 provider
     * assembly on hardware; does NOT boot core0, register a provider or
     * set ready. Full decode route replaces this block later. */
    struct plj110_mm_smmu_owner *owner = NULL;
    struct plj110_mm_smmu_regs regs;
    uint64_t epoch = 0, parent = 0;
    int e = plj110_mm_vdec_open(&owner, &regs, &epoch, &parent);
    if (e) { vdec_integrate_gate("mm_vdec_open", e); return; }
    struct plj110_vdec_smmu *smmu = NULL;
    e = plj110_vdec_smmu_bringup(owner, &regs, epoch, parent,
                                 0 /* codec-only, no HFRP */,
                                 16u * 1024u * 1024u, 1000, &smmu);
    if (e) { vdec_integrate_gate("codec_smmu_bringup", e); return; }
    printf("PLJ110 VDEC INTEGRATE: SID176 arena installed, retiring\n");
    e = plj110_vdec_smmu_teardown(&smmu, 1000);
    if (e) { vdec_integrate_gate("codec_smmu_teardown", e); return; }
    e = plj110_mm_vdec_close(owner);
    if (e) { vdec_integrate_gate("mm_vdec_close", e); return; }
    printf("PLJ110 VDEC INTEGRATE: codec-only SMMU proof complete "
           "(install+retire+close), ready=0 no job sent\n");
}

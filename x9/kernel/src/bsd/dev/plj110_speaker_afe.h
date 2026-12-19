/* MT6993 DL24 / DL_24CH -> OUT4 engine. No fabricated audio backend. */
#ifndef PLJ110_SPEAKER_AFE_H
#define PLJ110_SPEAKER_AFE_H
#include <stdbool.h>
#include <stdint.h>
/* Cached diagnostic ABI; reading it never touches an off-domain register. */
#define PLJ110_SPEAKER_AFE_STATUS_VERSION 6u
enum { PLJ110AFEGuardNone, PLJ110AFEGuardPrepare, PLJ110AFEGuardStart, PLJ110AFEGuardCopy,
       PLJ110AFEGuardPoll, PLJ110AFEGuardDisable, PLJ110AFEGuardRestore };
struct plj110_speaker_afe_status {
    uint32_t version, prepared, running, error, restore_error;
    uint32_t cursor, dl24, out4; /* dl24 slot = selected memif CON0 in v5 */
    uint64_t played, submitted, anchor;
    uint32_t registered, leased, dirty_mask, uncertain_mask;
    uint32_t poisoned, copy_pending, mute_error, disable_error, quiesce_error;
    uint32_t memif; /* v5: explicit C enum10 or14; formerly reserved */
    uint64_t low_water_stops, late_polls;
    uint32_t lease_error, config_error, guard_stage, guard_reg;
    uint32_t guard_expected, guard_actual;
    uint64_t lease_checks, config_checks;
    /* First guard failure, if journal-related; values under its field mask. A valid
     * prior is meaningful only for an uncertain last write, never a lease
     * proof or permission to replay a hardware action. */
    uint32_t guard_prior, guard_saved, guard_index, guard_prior_valid;
    uint64_t prior_observations, no_write_reconciliations;
    uint32_t producer, generation; /* cached v6; submitted=committed output in DSP mode */
};
#if defined(KERNEL)
#ifdef __cplusplus
extern "C" {
#endif
/* The platform must coordinate with mic/ADSP: acquire owns AUDIO domain,
 * APLL2 VLP/48k clock path (captured etdm-vlp[4]=1), ETDM4 pads and selected memif/OUT4 route registers.
 * It must establish safe PA mute before returning; never an empty callback.
 * DMA bus mapping/cache attributes are verified independently of a CPU VA.
 * Private platform v6: explicit memif10/14 (no default); held is a cached boot-lifetime ownership predicate,
 * not a fresh MMIO read. acquire may partially fail; held MUST stay true
 * until mute/quiesce/restore/release authoritatively finish. acquire never
 * enables DMA. release returning zero must also leave held false. The engine
 * owns a shared AP transition ticket until physical cleanup finishes.
 * validate must recheck the SAME physical lease, using AO-safe power/clock
 * checks before any domain MMIO, and the original pad/route and DMA/cache
 * binding. It does not acquire/reset/reparent, mutate readiness or return 0
 * from a cached held flag alone. It validates ownership/accessibility, not
 * an idle-only register image: engine-owned OUT4/selected memif may be running. Return
 * a positive errno on failure (EAGAIN is fatal here, not a cursor retry).
 * Failure leaves mappings/resources pinned.
 * DMA VA/bus/cache bindings cannot change or be unmapped during the lease.
 * All callbacks are bounded, serialized and must not reenter this engine.
 * mute/quiesce independently qualify their own hardware paths; even after
 * validate fails they may be called for safe cleanup, or must fail without
 * accessing an off-domain/unowned CSR. No engine AFE access follows failure. */
#define PLJ110_SPEAKER_AFE_PLATFORM_VERSION 6u
enum { PLJ110AFEProducerCPU=1, PLJ110AFEProducerDSP=2 };
struct plj110_speaker_afe_platform {
    uint32_t version, verified, dma_bytes, memif;
    volatile uint32_t *afe;
    void *dma, *context;
    uint64_t dma_bus;
    int (*acquire)(void *);
    int (*release)(void *);
    int (*mute)(void *); /* both physical PAs, on every stop/fault */
    int (*quiesce)(void *); /* authoritative no-outstanding-SELECTED memif DMA, bounded */
    int (*sync_device)(void *,uint32_t offset,uint32_t bytes);
    bool (*held)(void *);
    int (*validate)(void *);
    /* Required for a borrowed/combined ticket. After SELECTED memif drain and before
     * ANY journal/clock/mapping restoration, halt the real DSP producer and
     * discard its queue while retaining its parents. Independently qualify
     * that hardware path; no cached Off/STOP-message success substitute.
     * It must not reenter AFE. validate also accepts a physically halted DSP
     * with the same power/memory lease. NULL is only for a CPU-only producer. */
    int (*halt_producer)(void *);
    uint32_t producer, generation; /* CPU: generation0; DSP: real READY generation */
    /* Mandatory only for DSP producer. Independently prove the CURRENT
     * firmware output's immutable committed prefix, starting at dma_bus+0
     * for this generation, in stereo S16 frames, with DSP->AFE visibility.
     * This is NOT input consumed, DLCOPY/START ACK, host time, a bare write
     * pointer, or AP cached progress. Validate actual firmware output record
     * publication/ownership; no writing/zeroing/cleaning DSP output, no AFE
     * re-entry. Return a monotonic total ONLY after that proof. Zero frames
     * is a valid not-yet-prefilled result; validation failure is fatal.
     * Producer never overwrites unplayed frames or the retained 32-frame
     * margin. A missing authority is not supplied by this engine. */
    int (*output_committed)(void *,uint32_t generation,uint32_t memif,
                            uint64_t dma_bus,uint32_t dma_bytes,uint64_t *frames);
};
#define PLJ110_SPEAKER_AFE_RESOURCES 15u /* power/VLP clock + pads/route + DMA/cache + dual PA mute */
int plj110_speaker_afe_register(const struct plj110_speaker_afe_platform *);
/* Replace a DSP binding only after old AFE lease/journal/dirty/uncertain and
 * physical held predicate fully retire, with a strictly NEW generation.
 * No new watchdog thread, no unmap, no discard of a faulted live object.
 * Allows a new shared map VA instead of assuming remap returns the old VA. */
int plj110_speaker_afe_rebind_dsp(const struct plj110_speaker_afe_platform *);
int plj110_speaker_afe_prepare(void); /* configure with selected memif/OUT4 disabled */
/* Borrow the combined backend's live Speaker ticket; no recursive claim and
 * no release of that ticket by this engine, including fault/watchdog cleanup.
 * Context must already describe the same immutable lease. After AFE stop,
 * coordinator still owns DSP/power/memory teardown and final ticket release. */
int plj110_speaker_afe_prepare_on_ticket(uint64_t ticket);
int plj110_speaker_afe_start(const int16_t *stereo,uint32_t frames,uint64_t *anchor);
/* DSP mode only, borrowed ticket only. No AP DMA memory access, zero or copy.
 * Waits for >=960 actual committed output frames; EAGAIN before enable is
 * just insufficient prefill. Poll/watchdog refresh the real output frontier.
 * Anchor is the hardware-enable command time, not proof of audible output. */
int plj110_speaker_afe_start_dsp(uint64_t *anchor);
int plj110_speaker_afe_submit(const int16_t *stereo,uint32_t frames);
int plj110_speaker_afe_position(uint64_t *played);
/* Two-phase combined teardown: mute/disable/drain/halt producer, retaining
 * the journal, mapping and ticket. stop then restores/releases AFE; DSP
 * release and final AP ticket release remain the coordinator's responsibility. */
int plj110_speaker_afe_quiesce(void);
int plj110_speaker_afe_stop(void); /* mute -> disable -> restore -> release */
int plj110_speaker_afe_status(struct plj110_speaker_afe_status *);
#ifdef __cplusplus
}
#endif
#endif
#endif

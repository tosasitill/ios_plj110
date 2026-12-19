/* Cold diagnostics and live combined AUDIO/APLL sublease. Neither is Ready. */
#ifndef PLJ110_SPEAKER_MT6993_H
#define PLJ110_SPEAKER_MT6993_H
#include <stdint.h>
#define PLJ110_AUDIO_CLOCK_STATUS_VERSION 1u
enum { PLJ110ClockAttempted=1u, PLJ110ClockAOCaptured=2u, PLJ110ClockAFECaptured=4u,
    PLJ110ClockConfigured=8u, PLJ110ClockRestored=16u, PLJ110ClockHeld=32u,
    PLJ110ClockPoisoned=64u, PLJ110ClockInitIssued=128u, PLJ110ClockSidebandsIssued=256u,
    PLJ110ClockAPLLCaptured=512u };
enum { PLJ110ClockNone, PLJ110ClockMap, PLJ110ClockCold, PLJ110ClockInit, PLJ110ClockDomains,
    PLJ110ClockMux, PLJ110ClockIdle, PLJ110ClockGates, PLJ110ClockSidebands, PLJ110ClockI2S,
    PLJ110ClockRecheck, PLJ110ClockRestore, PLJ110ClockDone };
typedef struct {
    uint32_t version, flags, stage, error, restore_error, last_register, last_value, owned_vote;
    uint32_t borrowed_vote, parked_vote, dirty_mask, uncertain_mask;
    uint32_t ap_before, ap_after, all_before, all_after, ack_before, ack_after;
    uint32_t done, foreign_before, foreign_after;
    uint32_t vlp_before, vlp_after, fenc_before, fenc_after;
    uint32_t top_before, top_configured, top_after;
    uint32_t out_before[4], out_configured[4], out_after[4];
    /* CON0/CON1/CON3/FENC/TUNER/PCW0/PCW1: AO snapshot only, never written.
     * FENC bit4 is not a PLL lock/rate/ownership certificate. */
    uint32_t apll[7], reserved;
    uint64_t smc_result[2], ticket;
} PLJ110AudioClockStatus; /* 216 bytes, cached selector 12 */
#if defined(KERNEL)
#ifdef __cplusplus
extern "C" {
#endif
/* Explicit mode2 only; once per boot AFTER AP lease admission. No DMA, engine
 * enable, pad/route, PA writes or APLL retuning. Failures preserve journals.
 * AO erratum floor, if added, remains parked just as in ADSP stop; it is not
 * an active playback lease. This cycle does NOT register an AFE/backend. */
int plj110_speaker_mt6993_clock_probe(void);
int plj110_speaker_mt6993_clock_status(PLJ110AudioClockStatus *);
int plj110_speaker_mt6993_pll_probe(void);
struct plj110_speaker_clock_policy {
    uint32_t version,generation;
    uint64_t ticket;
    void *context;
    /* Mandatory physical no-outstanding-DL24 access proof before clock
     * teardown. Independently qualify hardware; not a cached enable bit,
     * empty callback or plj110_speaker_afe_status. Never re-enter this module. */
    int (*validate_drained)(void *,uint64_t ticket,uint64_t afe_bus,uint32_t bytes);
};
#define PLJ110_SPEAKER_CLOCK_POLICY_VERSION 1u
/* Production sublease: starts AFTER real ADSP boot/READY on the same ticket.
 * Owns AUDIO AP vote, VLP clocks, preconfigured APLL2 and AFE tuner/ENGEN2;
 * preserves board-owned TOP/INFRA/AO. No OUT4/route/pad/PA/DMA enable writes.
 * Backend serializes calls. Failed acquisition retains Held until explicit
 * release after real producer halt/drain; it does not release AP ticket.
 * A new attempt requires full cleanup and a new real READY generation.
 * validate/afe prove physical accessibility, NOT permission for a new stream:
 * same-generation transport quarantine or a historical stream error alone
 * does not prevent AFE disable/drain. They still require fresh board/HWV,
 * mappings and owned clock images; unknown requests/journals stay retained.
 * Caller must independently gate start/submit on its live DSP/PCM session.
 * Lock order: AFE -> clock -> board or transport -> board -> AP leaf.
 * No provider callback may call back into this module or the AFE engine. */
int plj110_speaker_mt6993_clock_acquire(const struct plj110_speaker_clock_policy *);
int plj110_speaker_mt6993_clock_validate(uint64_t ticket);
int plj110_speaker_mt6993_clock_release(uint64_t ticket);
int plj110_speaker_mt6993_clock_afe(uint64_t ticket,volatile uint32_t **);
int plj110_speaker_mt6993_clock_held(uint64_t ticket); /* cached only */
/* One native pad subchild, monotonically minted (never a readiness bit).
 * Hold requires fresh Online/no-error. Validate permits physical cleanup
 * after a same-generation transport fault. Drop requires real board halt.
 * An outstanding pad child makes clock_release return EBUSY BEFORE any
 * clock mutation or flow poisoning. Pads -> clock -> board lock order. */
int plj110_speaker_mt6993_clock_pad_hold(uint64_t ticket,uint64_t *lease);
int plj110_speaker_mt6993_clock_pad_validate(uint64_t ticket,uint64_t lease);
int plj110_speaker_mt6993_clock_pad_drop(uint64_t ticket,uint64_t lease);
/* Independent PA reset/power child; may coexist with I2S4 pads. Same
 * Online/no-error admission, physical cleanup and halt-before-drop rules.
 * Neither child may be outstanding when clock_release starts restoring. */
int plj110_speaker_mt6993_clock_pa_hold(uint64_t ticket,uint64_t *lease);
int plj110_speaker_mt6993_clock_pa_validate(uint64_t ticket,uint64_t lease);
int plj110_speaker_mt6993_clock_pa_drop(uint64_t ticket,uint64_t lease);
/* Independent LEFT rail parent, acquired BEFORE PA reset, dropped AFTER
 * the PA/I2C6 children. Quiesced proof takes no PA lock (power callback
 * may enter the rail mutex while holding PA reset lock). No rail writes. */
int plj110_speaker_mt6993_clock_rail_hold(uint64_t ticket,uint64_t *lease);
int plj110_speaker_mt6993_clock_rail_validate(uint64_t ticket,uint64_t lease);
int plj110_speaker_mt6993_clock_rail_quiesced_validate(uint64_t ticket,uint64_t lease);
int plj110_speaker_mt6993_clock_rail_drop(uint64_t ticket,uint64_t lease);
#ifdef __cplusplus
}
#endif
#endif
#endif

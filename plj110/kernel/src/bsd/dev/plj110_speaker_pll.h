/* Cached, reference-relative clock measurements. Never speaker readiness. */
#ifndef PLJ110_SPEAKER_PLL_H
#define PLJ110_SPEAKER_PLL_H
#include <stdint.h>
#define PLJ110_AUDIO_PLL_STATUS_VERSION 1u
enum { PLJ110PLLAttempted=1u, PLJ110PLLBaseline=2u, PLJ110PLLCaptured=4u,
    PLJ110PLLPowered=8u, PLJ110PLLMeasured=16u, PLJ110PLLRestored=32u,
    PLJ110PLLHeld=64u, PLJ110PLLPoisoned=128u, PLJ110PLLMeterCaptured=256u,
    PLJ110PLLReference=512u };
enum { PLJ110PLLNone, PLJ110PLLCold, PLJ110PLLMeter, PLJ110PLLReferenceStage,
    PLJ110PLLPower, PLJ110PLLMux, PLJ110PLLMeasure, PLJ110PLLRestore, PLJ110PLLDone };
typedef struct {
    uint32_t version, flags, error, restore_error, stage, last_register, last_value;
    uint32_t dirty_mask, uncertain_mask, mux_owned, meter_hw, reserved0;
    uint32_t pll_before[7], pll_active[7], pll_after[7];
    uint32_t consumers[6]; /* VLP CFG7/FENC0, TOP CFG9/FENC1, MM CFG3/FENC0 */
    uint32_t meter_before[4], meter_after[4]; /* selector, CON0/1/2 */
    /* 33/34 at 26M, then three 30/34 pairs at 49.152M/196.608M.
     * Hz computed against nominal 26MHz reference; no acoustic assertion. */
    uint32_t counts[8], hz[8], reserved1;
    uint64_t ticket;
} PLJ110AudioPLLStatus; /* 264 bytes */
#if defined(KERNEL)
#ifdef __cplusplus
extern "C" {
#endif
int plj110_speaker_mt6993_pll_status(PLJ110AudioPLLStatus *);
#ifdef __cplusplus
}
#endif
#endif
#endif

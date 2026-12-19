/* PLJ110 read-only PA identity diagnostic. Separate from TFA write lease. */
#ifndef PLJ110_TFA_PLJ110_H
#define PLJ110_TFA_PLJ110_H
#include <stdint.h>
#define PLJ110_TFA_BOARD_STATUS_VERSION 1u
enum { PLJ110PAProbeAttempted=1u, PLJ110PAPMICCaptured=2u, PLJ110PABusCaptured=4u,
    PLJ110PAPMICStable=8u, PLJ110PAProbeComplete=16u, PLJ110PAJournalHeld=32u,
    PLJ110PAPoisoned=64u, PLJ110PAResetInput=128u, PLJ110PASupplyHWVote=256u,
    PLJ110PAClockUngated=512u, PLJ110PAClockRegated=1024u, PLJ110PAMaskCleared=2048u };
enum { PLJ110PAStageMap=1, PLJ110PAStagePMIC, PLJ110PAStageClock, PLJ110PAStageIdle,
    PLJ110PAStageTiming, PLJ110PAStageLeft, PLJ110PAStageRight, PLJ110PAStageRecheck,
    PLJ110PAStageRestore, PLJ110PAStageDone };
/* All values are CACHED observations, never voltage/rail ownership claims.
 * reset[]: SID3 DIR/DO/DI/MODE/AD_SW_SWITCH/AD_SWITCH raw bytes.
 * supply[]: SID5 selector/EN/DA/HW_OP_EN0 raw bytes, LEFT supply only.
 * DA is not reduced to regulator.c's ambiguous da_en_mask/da_lp_mask.
 * No fresh-reset, calibration, bus-write capability or Ready authorization. */
typedef struct {
    uint32_t version, flags, stage, error, restore_error, dirty_mask;
    uint32_t revision[2], revision_read, known_family;
    uint32_t reset[6], supply[4], reset_after[6], supply_after[4];
    uint32_t pmif_status, gate, dma_gate, dma_enable, pin[2];
    uint32_t parent, pll_con1, nominal_parent_hz, timing_hz;
    uint32_t dma_parent, dma_pll_con1;
    uint32_t bank_start[2], bank_mask[2], bank_status[2], bank_fifo[2];
    uint32_t last_slave, request_status, request_start, request_fifo;
} PLJ110AudioAmpStatus;
#if defined(KERNEL)
#ifdef __cplusplus
extern "C" {
#endif
/* Internal controller mutex also excludes the native I2C6 lease. Status is
 * cached only; neither call registers a provider or automatically probes. */
int plj110_tfa_plj110_probe(void);
int plj110_tfa_plj110_status(PLJ110AudioAmpStatus *);
/* Bring-up session: probe admission, then reg8/value16 BE to 0x34/0x35. */
int plj110_tfa_plj110_session_open(void);
int plj110_tfa_plj110_read16(unsigned slave,uint8_t reg,uint16_t *);
int plj110_tfa_plj110_write16(unsigned slave,uint8_t reg,uint16_t);
int plj110_tfa_plj110_session_close(void);
#ifdef __cplusplus
}
#endif
#endif
#endif

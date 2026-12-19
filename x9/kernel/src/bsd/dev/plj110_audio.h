/* PLJ110 output-only audio ABI. No Apple firmware or board calibration data. */
#ifndef PLJ110_AUDIO_H
#define PLJ110_AUDIO_H
#include <stdint.h>
#define PLJ110_AUDIO_CLASS "PLJ110Audio"
#define PLJ110_AUDIO_MAGIC 0x58394155u
#define PLJ110_AUDIO_VERSION 1u
/* Private kernel callback contract, independent of the unchanged PCM ABI. */
#define PLJ110_AUDIO_BACKEND_VERSION 2u
#define PLJ110_AUDIO_PREFILL_MIN (PLJ110_AUDIO_PERIOD * 2u)
#define PLJ110_AUDIO_PREFILL_MAX (PLJ110_AUDIO_PERIOD * 8u)
#define PLJ110_AUDIO_RATE 48000u
#define PLJ110_AUDIO_CHANNELS 2u
#define PLJ110_AUDIO_PERIOD 480u
#define PLJ110_AUDIO_RING 65536u
#define PLJ110_AUDIO_RING_BYTES (PLJ110_AUDIO_RING * PLJ110_AUDIO_CHANNELS * 2u)
enum { PLJ110AudioStatus, PLJ110AudioStart, PLJ110AudioStop, PLJ110AudioDSPStatusSelector,
       PLJ110AudioBoardStatusSelector, PLJ110AudioDSPBootSelector, PLJ110AudioDSPStopSelector,
       PLJ110AudioAFEStatusSelector, PLJ110AudioStreamStatusSelector,
       PLJ110AudioAmpStatusSelector, PLJ110AudioAmpProbeSelector,
       PLJ110AudioResourceStatusSelector, PLJ110AudioClockStatusSelector,
       PLJ110AudioClockProbeSelector, PLJ110AudioPLLStatusSelector,
       PLJ110AudioPLLProbeSelector, PLJ110AudioPathStatusSelector,
       PLJ110AudioPathProbeSelector, PLJ110AudioI2C6StatusSelector,
       PLJ110AudioLeftVDDStatusSelector, PLJ110AudioStatusNowaitSelector,
       PLJ110AudioSetHostClockSelector, PLJ110AudioHalLogSelector };
/* Selector22 (any opener, incl. the type0 probe): structure input = one
 * printable diagnostic line from the HAL plug-in (<=240 bytes), printed as
 * `PLJ110 HAL: ...`; the kernel caps it at 800 lines per boot. */
/* Selector21 (writer type 1 only): scalar[0] = the caller's address of
 * CoreAudio's 24 MHz host clock constant (0 if not found), scalar[1] = the
 * two decoded instruction words for the log. The kernel rewrites that
 * shared-cache double to the real timer frequency (UniXNU-sheng). */
/* Selector20: same 112B PCM control snapshot as selector0, but returns
 * kIOReturnBusy without waiting for the service's physical lifecycle lock.
 * No fallback to selector0 in the passive HAL observer; no MMIO/callback,
 * writer acquisition, mapping, START/STOP or readiness mutation. */
enum { PLJ110AudioControlMemory, PLJ110AudioProducerMemory, PLJ110AudioOutputMemory };
enum { PLJ110AudioReady = 1u, PLJ110AudioRunning = 2u, PLJ110AudioFault = 4u, PLJ110AudioGuardedAP = 8u };
enum {
    PLJ110AudioNeedPower = 1u, PLJ110AudioNeedFirmware = 2u,
    PLJ110AudioNeedMailbox = 4u, PLJ110AudioNeedMemory = 8u,
    PLJ110AudioNeedAFE = 16u, PLJ110AudioNeedAmplifier = 32u,
    PLJ110AudioNeedRoute = 64u, PLJ110AudioNeedBackend = 128u
};
#define PLJ110_AUDIO_REQUIRED 255u
/* Memory 0 is read-only in the client. seq brackets kernel updates; an odd
 * seq must not be spun on by a realtime thread: return NotRunning and retry.
 * out_frames is the hardware play cursor, NOT an elapsed-time estimate.
 * out_queued is the first frame not yet copied to the physical backend. */
typedef struct {
    uint32_t magic, version, rate, channels, period_frames, ring_frames;
    uint32_t lead_frames, state, blockers, error, seq, generation;
    uint64_t ticks_per_frame_q32, out_anchor_host, out_frames, out_queued;
    uint64_t underruns, bad_producer, starts, stops;
} PLJ110AudioControl;
/* Memory 1 is writable. Release-store written after PCM writes. It is the
 * end sample time on the current timeline, NOT a byte count or DMA address.
 * Every kernel read is range checked. Memory 2 holds LE interleaved S16. */
typedef struct { uint64_t written; } PLJ110AudioProducer;
/* Separate read-only diagnostic ABI, selector 3 + one scalar core (0/1).
 * DSP Online only means a fresh mailbox READY was observed; it must NEVER
 * set speaker Ready. Not configured/offline is the default without a board. */
enum { PLJ110DSPUnconfigured, PLJ110DSPOffline, PLJ110DSPBooting, PLJ110DSPOnline, PLJ110DSPQuarantined };
#define PLJ110_AUDIO_DSP_STATUS_VERSION 2u
enum { PLJ110DSPGuardNone, PLJ110DSPGuardBoot, PLJ110DSPGuardPoll, PLJ110DSPGuardSend,
       PLJ110DSPGuardWait, PLJ110DSPGuardCleanup, PLJ110DSPGuardStop };
typedef struct {
    uint32_t version, core, state, error, generation, event_pending;
    uint32_t last_ipi, last_message;
    uint64_t sent, received, matched_acks, stray_acks, malformed;
    uint64_t timeouts, wake_errors, ready_count, event_overflows;
    uint32_t primary_error, cleanup_error, lease_error, guard_stage;
    uint64_t lease_checks;
} PLJ110AudioDSPStatus;
/* selector 4 is a cached board snapshot; 5/6 require admin open type 2.
 * Version separate from PCM ABI. Raw SMC returns and DPSW ack are diagnostics,
 * NOT a firmware revision, physical voltage reading, or speaker-ready bit. */
enum { PLJ110BoardRegistered=1, PLJ110BoardExclusive=2, PLJ110BoardPowered=4,
       PLJ110BoardStarted=8, PLJ110BoardWake=16, PLJ110BoardRegistersValid=32 };
#define PLJ110_AUDIO_BOARD_STATUS_VERSION 3u
enum { PLJ110BoardGuardLease, PLJ110BoardGuardHWV, PLJ110BoardGuardCFG };
typedef struct {
    uint32_t version, flags, error, restore_error;
    uint32_t owned_vote, ap_vote, all_vote, pd_done, pd_busy;
    uint32_t pending, sleep, dpsw_req, dpsw_ack, vlogic_ack, sram_ack, smc_op;
    uint64_t smc_result[4], smc_calls, resets, timeouts;
    uint32_t rollback_error, reserved;
    uint32_t lease_error, guard_space, guard_reg, guard_expected, guard_actual, guard_reserved;
    uint64_t lease_checks;
} PLJ110AudioBoardStatus;
/* selector 8 v2 preserves PCM ABI v1 while exposing physical prefill/cursor.
 * A cleared Running flag is not proof that stop released physical DMA/PA. */
#define PLJ110_AUDIO_STREAM_STATUS_VERSION 2u
typedef struct {
    uint32_t version, backend_held, stop_error, prefill_frames;
    uint64_t physical_played, physical_queued, physical_anchor;
    uint32_t prefill_committed, position_retries;
} PLJ110AudioStreamStatus;
#if defined(KERNEL)
#ifdef __cplusplus
extern "C" {
#endif
/* GuardedAP is a separate, lazy CPU producer. It can accept a Start
 * request but makes no firmware/mailbox or calibrated DSP readiness claim.
 * The only accepted implementation is the board-owned descriptor below.
 * A DSP driver registers only after owning clocks, firmware/mailboxes,
 * EMI/cache policy, AFE, actual PA model+calibration and speaker routing.
 * All callbacks are serialized by the service. submit must copy a complete
 * period before returning 0; submit EAGAIN consumes nothing. position returns
 * the raw physical cursor INCLUDING the hidden prefill, never subtracting it,
 * and an absolute underrun count (reset to 0 at each start). A transient
 * position EAGAIN is tolerated only for a bounded cursor-observation window.
 * start must copy/sync ALL private prefill before enabling DMA, and return
 * the physical prefill-frame-0 host anchor. It may not retain the PCM pointer.
 * The service subtracts the prefill from raw played and offsets the logical
 * sample-0 anchor. Producer and out_queued still start at 0, preserving PCM
 * ABI v1; no user VA/PA reaches these callbacks.
 * stop MUST mute/quiesce DMA even when returning an error. Registration is
 * boot-lifetime; there is intentionally no untested/null backend. */
struct plj110_audio_backend {
    uint32_t version, verified, lead_frames;
    void *context;
    int (*start)(void *, const int16_t *prefill, uint32_t frames, uint64_t *physical_anchor);
    int (*stop)(void *);
    int (*submit)(void *, const int16_t *, uint32_t frames);
    int (*position)(void *, uint64_t *frames, uint64_t *underruns);
};
extern const struct plj110_audio_backend plj110_speaker_guarded_ap;
int plj110_audio_register_backend(const struct plj110_audio_backend *);
#ifdef __cplusplus
}
#endif
#endif
#endif

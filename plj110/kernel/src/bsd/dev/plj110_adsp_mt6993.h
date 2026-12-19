/* MT6993 ADSP-v3 AP board owner; no speaker-ready or firmware upload ABI. */
#ifndef PLJ110_ADSP_MT6993_H
#define PLJ110_ADSP_MT6993_H
#include "plj110_audio.h"
#include "plj110_adsp_handoff.h"
#if defined(KERNEL)
#ifdef __cplusplus
extern "C" {
#endif
int plj110_adsp_mt6993_init(void); /* maps/registers only, NO MMIO/SMC */
int plj110_adsp_mt6993_control(uint32_t operation); /* 0 boot, 1 stop; mode 2 only */
void plj110_adsp_mt6993_inherited_report(const char *when); /* read-only, mode 2 */
void plj110_adsp_voice_report(void); /* qualified metadata and cached transport state */
void plj110_audio_handoff_report(void); /* read-only boot report of /chosen audio slots */
/* Cold exclusive takeover (TOP+INFRA freshly globally OFF) has never issued
 * RELOAD/START: reset qualifies pending-idle then SYS_CLEAR without an invalid
 * STOP of secure configured state. Once RELOAD or START was attempted, even
 * on error, reset MUST successfully CORE_STOP before SYS_CLEAR or retirement.
 * No cached started=false shortcut, ignored monitor error or READY claim. */
/* Kernel-only combined owner; does not claim/release the supplied Speaker
 * ticket. operation: 0 first boot, 1 explicit halt/recovery keeping parents,
 * 2 release parents after AFE/pad/clock teardown. Caller owns one immutable
 * ticket across all components and releases it LAST. Admin control is blocked
 * until op2 succeeds, even when a failed boot unwound without physical votes.
 * Boot must precede AFE parent acquisition; neither op1 nor op2 may be issued
 * while DSP-output DMA is active. These calls never grant speaker Ready. */
int plj110_adsp_mt6993_speaker_control(uint32_t operation,uint64_t ticket);
/* operation 3: AP-only hold (adopt/vote the chain, exclusive, borrowed
 * ticket; never SYS_CLEAR/RELOAD/CORE_START). 4: release that hold after
 * AFE/pad/clock teardown. 1/2 refuse an AP-only hold; 4 refuses a DSP boot. */
/* Same-ticket board validation plus liveness: the AP-only generation when
 * held that way, else transport Online with this generation. */
int plj110_adsp_mt6993_speaker_online(uint64_t ticket,uint32_t generation);
int plj110_adsp_mt6993_speaker_ap_only(void);
uint32_t plj110_adsp_mt6993_speaker_generation(uint64_t ticket); /* 0 unless AP-only */
/* Fresh same-ticket board validation, not READY or an EMI grant. */
int plj110_adsp_mt6993_speaker_validate(uint64_t ticket);
int plj110_adsp_mt6993_speaker_halted_validate(uint64_t ticket);
/* One physical shared-RAM child pins board parents before map. Reset/halt is
 * allowed; restart/parent release is not. Drop only after qualified halt and
 * actual unmap, while caller still owns the same ticket. No power acquisition. */
int plj110_adsp_mt6993_shared_hold(uint64_t ticket,uint64_t *lease);
int plj110_adsp_mt6993_shared_drop(uint64_t ticket,uint64_t lease);
/* Independent IPI_DMA RAM child, not AUDIO_COMMON. Same halt/unmap/drop
 * requirement; coexistence with PCM must not reuse its single child token. */
int plj110_adsp_mt6993_ipi_hold(uint64_t ticket,uint64_t *lease);
int plj110_adsp_mt6993_ipi_drop(uint64_t ticket,uint64_t lease);
/* Independent AUDIO/APLL child, alongside the shared-RAM child. Holds the
 * same board parents but never claims another AP ticket. */
int plj110_adsp_mt6993_clock_hold(uint64_t ticket,uint64_t *lease);
int plj110_adsp_mt6993_clock_drop(uint64_t ticket,uint64_t lease);
/* MT6993 v3 SEMA_AUDIO: CFG+0x64, AP way bit 4*3+2. Thread context,
 * nonrecursive. lease is a monotonically minted per-acquisition token,
 * including an uncertain toggle: retain it on error for explicit release.
 * No reset/start/power-off is allowed while held or uncertain. A failed
 * qualification performs no further domain access. An explicit halt may
 * requalify but returns EBUSY without resetting an outstanding semaphore;
 * the caller must then resolve release before attempting halt again. */
/* IRQ module only: pins board through real masked/drained threaded delivery.
 * quiesce permits halt but keeps parents pinned; drop requires real halt.
 * ACK is thread-context and requires this exact child, not an IPI event. */
int plj110_adsp_mt6993_audio_irq_hold(uint64_t ticket,uint64_t *lease);
int plj110_adsp_mt6993_audio_irq_quiesce(uint64_t ticket,uint64_t lease);
int plj110_adsp_mt6993_audio_irq_drop(uint64_t ticket,uint64_t lease);
int plj110_adsp_mt6993_audio_irq_ack(uint64_t ticket,uint64_t lease);
int plj110_adsp_mt6993_audio_sem_acquire(uint64_t ticket,uint64_t *lease);
int plj110_adsp_mt6993_audio_sem_validate(uint64_t ticket,uint64_t lease);
int plj110_adsp_mt6993_audio_sem_release(uint64_t ticket,uint64_t lease);
/* Boot-lifetime copy, validated against /chosen/plj110-ram-map. Does not map or
 * touch the pool. Caller must prove EMI/cache and the same combined lease
 * before memory operations; no captured-address fallback on missing handoff. */
int plj110_adsp_mt6993_copy_handoff(struct plj110_adsp_handoff *);
int plj110_adsp_mt6993_status(PLJ110AudioBoardStatus *);
#ifdef __cplusplus
}
#endif
#endif
#endif

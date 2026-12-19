/* AP audio transition arbiter; software ownership is NOT hardware readiness. */
#ifndef PLJ110_AUDIO_RESOURCES_H
#define PLJ110_AUDIO_RESOURCES_H
#include <stdint.h>
#define PLJ110_AUDIO_RESOURCE_STATUS_VERSION 1u
enum { PLJ110AudioResourceNone, PLJ110AudioResourceADSP, PLJ110AudioResourceMic,
       PLJ110AudioResourceSpeaker };
typedef struct {
    uint32_t version, owner, last_owner, held_error;
    uint32_t last_error, release_error, refusals, reserved;
    uint64_t ticket, claims, releases, rejected_releases;
} PLJ110AudioResourceStatus;
#if defined(KERNEL)
#ifdef __cplusplus
extern "C" {
#endif
/* Nonrecursive, fail-fast claim. Keep the ticket across physical callbacks,
 * including failed rollback. Release ONLY after authoritative cleanup.
 * Lock order: consumer lock -> this short leaf lock. No MMIO/callback/wait
 * runs under the leaf lock; status acquires no consumer locks.
 * Present independent owners are mutually exclusive. A future combined
 * DSP+AFE backend must coordinate one lease, not nest independent claims.
 * This excludes local AP owners only; HWV/foreign-XPU/clock/pad/DMA admission
 * and readback remain mandatory. No user-controlled claim/release API. */
int plj110_audio_resources_claim(uint32_t owner, uint64_t *ticket);
int plj110_audio_resources_release(uint32_t owner, uint64_t ticket);
void plj110_audio_resources_fault(uint32_t owner, uint64_t ticket, int error);
int plj110_audio_resources_status(PLJ110AudioResourceStatus *);
/* MTK_AUDIO_SMC_OP_INIT is a probe-time secure call (OPPO
 * mt6993_afe_pcm_dev_probe, once per boot) shared by EVERY AFE user. begin()
 * returns 0: the caller issues it and must call end(error); EALREADY: it
 * already succeeded this boot, skip it; EIO: an earlier attempt failed;
 * EBUSY: another caller is issuing it. Never replay it per stream. */
int plj110_audio_afe_init_begin(void);
void plj110_audio_afe_init_end(int error);
#ifdef __cplusplus
}
#endif
#endif
#endif

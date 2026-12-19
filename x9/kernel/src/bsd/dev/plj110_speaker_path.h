/* Cached disabled DL24 -> OUT4 configuration cycle. Never Ready or DMA proof. */
#ifndef PLJ110_SPEAKER_PATH_H
#define PLJ110_SPEAKER_PATH_H
#include <stdint.h>
#define PLJ110_AUDIO_PATH_STATUS_VERSION 1u
enum { PLJ110PathAttempted=1u, PLJ110PathCaptured=2u, PLJ110PathConfigured=4u,
    PLJ110PathRestored=8u, PLJ110PathHeld=16u, PLJ110PathPoisoned=32u };
enum { PLJ110PathNone, PLJ110PathAdmission, PLJ110PathConfigure, PLJ110PathVerify,
    PLJ110PathRestore, PLJ110PathDone };
typedef struct {
    uint32_t version, flags, error, restore_error, stage, last_register, last_value;
    uint32_t dirty_mask, uncertain_mask, reserved[3];
    uint32_t before[4], configured[4], after[4]; /* cowork, DL24 CON0, routes */
    uint32_t routes_before[14], routes_after[14]; /* 116/117, words0/1/2/4/5/6/7 */
    uint32_t dma_before[4], dma_after[4]; /* BASE_MSB/BASE/END_MSB/END, never written */
    uint32_t control_before[3], control_after[3]; /* MEM_UP_MSB/MEM_UP/PAD_TOP, read only */
    uint64_t ticket;
} PLJ110AudioPathStatus; /* v1 / 272B */
#if defined(KERNEL)
#ifdef __cplusplus
extern "C" {
#endif
int plj110_speaker_mt6993_path_status(PLJ110AudioPathStatus *);
int plj110_speaker_mt6993_path_probe(void);
#ifdef __cplusplus
}
#endif
#endif
#endif

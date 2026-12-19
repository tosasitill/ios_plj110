/* One-shot speaker bring-up (plj110_dsp_boot test path, mode2). */
#ifndef PLJ110_SPEAKER_BRINGUP_H
#define PLJ110_SPEAKER_BRINGUP_H
#if defined(KERNEL)
#ifdef __cplusplus
extern "C" {
#endif
int plj110_speaker_bringup_run(void);
/* Backend mode (plj110_spk_backend, default 1): call WITHOUT the PLJ110Audio lock. */
int plj110_speaker_backend_register(void);
/* audio43: the mic asks an IDLE speaker backend to hand back the shared
 * audio lease (full teardown, re-taken on the next start). 0 = released. */
int plj110_speaker_backend_yield(void);
/* audio46: take (and keep) the speaker AFE base so the mic can borrow it;
 * base_held reports whether that base is currently held. */
int plj110_speaker_backend_hold_for_mic(void);
int plj110_speaker_backend_base_held(void);
#ifdef __cplusplus
}
#endif
#endif
#endif

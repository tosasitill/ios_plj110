/* PLJ110 haptic ABI. Fixed-width, no pointers, no Apple/private structures. */
#ifndef PLJ110_HAPTIC_H
#define PLJ110_HAPTIC_H
#include <stdint.h>
#include <sys/ioccom.h>
#define PLJ110_HAPTIC_VERSION 1u
#define PLJ110_HAPTIC_INPUT_RATE 48000u
#define PLJ110_HAPTIC_RTP_RATE 12000u
#define PLJ110_HAPTIC_MAX_FRAMES 1024u
#define PLJ110_HAPTIC_RING 4096u
#define PLJ110_HAPTIC_READY 1u
#define PLJ110_HAPTIC_RUNNING 2u
#define PLJ110_HAPTIC_FAULT 4u
#define PLJ110_HAPTIC_THROTTLED 8u
#define PLJ110_HAPTIC_OFF_FAILED 16u
#define PLJ110_HAPTIC_RAW 0u
#define PLJ110_HAPTIC_RETUNE 1u
/* Scene IDs are OUR ABI, not undocumented Apple SystemSoundIDs. The native
 * Actuator route uses PCM instead, preserving Apple's own timing/patterns. */
enum plj110_haptic_scene {
    PLJ110_HAPTIC_SELECTION=1, PLJ110_HAPTIC_LIGHT, PLJ110_HAPTIC_MEDIUM,
    PLJ110_HAPTIC_HEAVY, PLJ110_HAPTIC_SOFT, PLJ110_HAPTIC_RIGID,
    PLJ110_HAPTIC_SUCCESS, PLJ110_HAPTIC_WARNING, PLJ110_HAPTIC_ERROR,
    PLJ110_HAPTIC_KEYBOARD, PLJ110_HAPTIC_HOME, PLJ110_HAPTIC_LONG_PRESS,
    PLJ110_HAPTIC_NOTIFICATION, PLJ110_HAPTIC_RINGTONE, PLJ110_HAPTIC_ALARM,
    PLJ110_HAPTIC_ACCESSIBILITY, PLJ110_HAPTIC_GAME_TRANSIENT,
    PLJ110_HAPTIC_GAME_CONTINUOUS, PLJ110_HAPTIC_SCENE_COUNT
};
struct plj110_haptic_status {
    uint32_t version, mode, flags, chip_id;
    uint32_t input_rate, rtp_rate, f0_millihz, gain;
    uint32_t queued_frames, last_errno, hw_state, hw_fault;
    uint64_t generation, accepted_frames, submitted_frames;
    uint64_t completed_streams, underruns, rejected_frames;
    uint64_t last_write_ns, last_stop_ns;
    uint64_t throttled_rtp_frames; /* duty-limit conversion, not rendered PCM */
};
struct plj110_haptic_start {
    uint32_t version, conversion, intensity, sharpness;
    uint64_t generation; /* output; every subsequent PCM packet must match */
};
struct plj110_haptic_packet {
    uint32_t version, frames;
    uint64_t generation, sequence; /* exactly increasing, first packet = 0 */
    int16_t samples[PLJ110_HAPTIC_MAX_FRAMES]; /* 48kHz mono signed LE */
};
struct plj110_haptic_effect {
    uint32_t version, scene, intensity, sharpness, duration_ms, reserved;
};
#define PLJ110_HAPTIC_GET_STATUS _IOR('H',0,struct plj110_haptic_status)
#define PLJ110_HAPTIC_START _IOWR('H',1,struct plj110_haptic_start)
#define PLJ110_HAPTIC_STOP _IO('H',2)
#define PLJ110_HAPTIC_EFFECT _IOW('H',3,struct plj110_haptic_effect)
#define PLJ110_HAPTIC_DRAIN _IO('H',4)
#define PLJ110_HAPTIC_GET_STATUS_NOWAIT _IOR('H',5,struct plj110_haptic_status)
#ifdef KERNEL
void plj110_haptic_init(void);
int plj110_haptic_mode(void);
#endif
#endif

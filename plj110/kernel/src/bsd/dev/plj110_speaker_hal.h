/* Complete own-code signed HAL resources. No hardware/readiness authority.
 * Definitions are generated only by the speaker builder after codesign. */
#ifndef PLJ110_SPEAKER_HAL_H
#define PLJ110_SPEAKER_HAL_H
#include <stdint.h>
#define PLJ110_SPEAKER_HAL_FILES 4u
#define PLJ110_SPEAKER_HAL_MAX_BYTES (512u * 1024u)
#define PLJ110_SPEAKER_HAL_SOURCE_CAP 128u
#define PLJ110_SPEAKER_HAL_POINT "/System/Library/Audio/Plug-Ins/HAL"
#define PLJ110_SPEAKER_HAL_PREFIX "/private/var/plj110/speaker/"
struct plj110_speaker_hal_file {
    const char *name;
    uint32_t bytes;
    const uint8_t *data;
    uint8_t sha[32];
};
#if defined(KERNEL)
#ifdef __cplusplus
extern "C" {
#endif
extern const char plj110_speaker_hal_source[PLJ110_SPEAKER_HAL_SOURCE_CAP];
extern const struct plj110_speaker_hal_file plj110_speaker_hal_files[PLJ110_SPEAKER_HAL_FILES];
#ifdef __cplusplus
}
#endif
#endif
#endif

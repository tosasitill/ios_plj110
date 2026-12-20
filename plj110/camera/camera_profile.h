/* SPDX-License-Identifier: MIT */
#ifndef PLJ110_CAMERA_PROFILE_H
#define PLJ110_CAMERA_PROFILE_H
#include <stdbool.h>
#include <stdint.h>

/* Every selectable lens can realize this range within its actual 16-bit
 * frame-length limit. Wide/front cannot implement a fixed 2fps mode. */
#define PLJ110_CAMERA_MIN_FRAME_RATE 4
#define PLJ110_CAMERA_MAX_FRAME_RATE 30
/* Only formats backed by the kernel's back-camera HAKIOS_CAMERA_MODE_VIDEO60
 * (vendor hs_video, 4096x2304, 3772-line frames) advertise or admit this. */
#define PLJ110_CAMERA_MAX_FRAME_RATE_HS 60

/* Registration is not an encoding/recording result. No compression probe is run. */
bool plj110_camera_software_hevc_ready(void);
bool plj110_camera_video_profile_ready(void);
void plj110_camera_install_profile(uintptr_t slide);
#endif

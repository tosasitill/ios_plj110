/* Only calibration provenance. No MMIO address, DMA or ownership grant. */
#ifndef PLJ110_CAMERA_CALIBRATION_H
#define PLJ110_CAMERA_CALIBRATION_H
#include <stdint.h>
#define PLJ110_CAM_CALIBRATION_BYTES 32u
#define PLJ110_CAM_CALIBRATION_LK_DATA 1u
struct plj110_camera_calibration {
    uint32_t version, flags, word_count, port_mask;
    uint32_t front, main, telephoto, ultrawide; /* version2, ports0/3/1/2 */
};
#endif

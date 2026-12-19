#pragma once
#include <CoreMedia/CoreMedia.h>
#include <stdint.h>
#include "../kernel/src/bsd/dev/plj110_torch.h"

// Called serially by the camera service on its capture queue, never on the UI
// thread. Caller owns the consent/session lifetime and releases each sample.
typedef struct PLJ110Capture27 PLJ110Capture27;
typedef struct PLJ110Torch27 PLJ110Torch27;
int PLJ110Capture27Start(uint32_t sensor, PLJ110Capture27 **session);
// Output dimensions, not a guarantee of capture cadence. The current
// preview driver has no high-speed mode. fps=0 selects native timing.
int PLJ110Capture27StartFormat(uint32_t sensor, uint32_t width, uint32_t height,
                           uint32_t fps, PLJ110Capture27 **session);
// Per session, opt into CPU-readable ISP output without requiring IOSurface
// or Metal compatibility. Both pools use the same CPU Bayer conversion.
// Start / StartFormat pass zero. Unknown bits are rejected, not ignored.
enum { PLJ110Capture27CPUISPOutput = 1u << 0 };
int PLJ110Capture27StartFormatWithOptions(uint32_t sensor, uint32_t width, uint32_t height,
                                      uint32_t fps, uint32_t options, PLJ110Capture27 **session);
int PLJ110Capture27SetZoom(PLJ110Capture27 *session, float factor);
typedef struct {
    uint32_t version, sensorMask, currentSensor, width, height, switchesLeft;
    float minimumZoom, maximumZoom, zoom;
    uint32_t nominalSensorFps;
} PLJ110Capture27Capabilities;
// Output-only parameters are cleared on failure, including a NULL session
// after Stop. Release each successful CopySample independently of Stop.
int PLJ110Capture27CapabilitiesForSession(PLJ110Capture27 *session, PLJ110Capture27Capabilities *out);
int PLJ110Capture27CopySample(PLJ110Capture27 *session, CMSampleBufferRef *sample);
int PLJ110Capture27Stop(PLJ110Capture27 **session);
// Separate, explicit torch session. No default activation or permission changes.
// Query on the same serialized queue. NULL session uses only O_RDONLY.
// Snapshot flags describe the driver, not permission or system availability.
// The caller must check the return value: out is cleared on failure.
// A changed device ID, channel or safety limit within a writer's lifetime
// returns ESTALE. Stop still uses the original fd once and consumes the
// session on error; an error is NOT confirmation that the lamp is off.
int PLJ110Torch27GetStatus(PLJ110Torch27 *session, struct plj110_torch_status *out);
int PLJ110Torch27Set(PLJ110Torch27 **session, float level);
int PLJ110Torch27Stop(PLJ110Torch27 **session);

#ifdef __OBJC__
@class AVCaptureDevice, AVSampleBufferVideoRenderer;
// Separate from /dev: read only the already-authorized host's existing
// AVFoundation device. No discovery, permission prompt or configuration.
typedef struct {
    uint32_t hasTorch, available, active;
    float level;
} PLJ110Torch27DeviceState;
int PLJ110Torch27GetDeviceStatus(AVCaptureDevice *device, PLJ110Torch27DeviceState *out);

// One call per downstream demand, e.g. from the video renderer's serial
// requestMediaDataWhenReadyOnQueue block. Do not spin on EAGAIN.
int PLJ110Capture27Enqueue(PLJ110Capture27 *session, AVSampleBufferVideoRenderer *renderer);
#endif

// Serialized, non-reentrant host callback. A NULL snapshot withdraws the
// stream. Snapshot and context are borrowed. Keep context alive until Stop.
// After an error withdrawal, frame storage is released but the host must
// still call Stop to retire and close the control fd.
typedef void (*PLJ110Capture27Publisher)(void *context, const PLJ110Capture27Capabilities *snapshot);
int PLJ110Capture27Publish(PLJ110Capture27 *session, PLJ110Capture27Publisher publish, void *context);

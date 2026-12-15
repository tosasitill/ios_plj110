#pragma once
#include <CoreMedia/CoreMedia.h>
#include <stdint.h>
#include "../kernel/src/bsd/dev/x9_torch.h"

// Called serially by the camera service on its capture queue, never on the UI
// thread. Caller owns the consent/session lifetime and releases each sample.
typedef struct X9Capture27 X9Capture27;
typedef struct X9Torch27 X9Torch27;
int X9Capture27Start(uint32_t sensor, X9Capture27 **session);
// Output dimensions, not a guarantee of capture cadence. The current
// preview driver has no high-speed mode. fps=0 selects native timing.
int X9Capture27StartFormat(uint32_t sensor, uint32_t width, uint32_t height,
                           uint32_t fps, X9Capture27 **session);
// Per session, opt into CPU-readable ISP output without requiring IOSurface
// or Metal compatibility. Both pools use the same CPU Bayer conversion.
// Start / StartFormat pass zero. Unknown bits are rejected, not ignored.
enum { X9Capture27CPUISPOutput = 1u << 0 };
int X9Capture27StartFormatWithOptions(uint32_t sensor, uint32_t width, uint32_t height,
                                      uint32_t fps, uint32_t options, X9Capture27 **session);
int X9Capture27SetZoom(X9Capture27 *session, float factor);
typedef struct {
    uint32_t version, sensorMask, currentSensor, width, height, switchesLeft;
    float minimumZoom, maximumZoom, zoom;
    uint32_t nominalSensorFps;
} X9Capture27Capabilities;
// Output-only parameters are cleared on failure, including a NULL session
// after Stop. Release each successful CopySample independently of Stop.
int X9Capture27CapabilitiesForSession(X9Capture27 *session, X9Capture27Capabilities *out);
int X9Capture27CopySample(X9Capture27 *session, CMSampleBufferRef *sample);
int X9Capture27Stop(X9Capture27 **session);
// Separate, explicit torch session. No default activation or permission changes.
// Query on the same serialized queue. NULL session uses only O_RDONLY.
// Snapshot flags describe the driver, not permission or system availability.
// The caller must check the return value: out is cleared on failure.
// A changed device ID, channel or safety limit within a writer's lifetime
// returns ESTALE. Stop still uses the original fd once and consumes the
// session on error; an error is NOT confirmation that the lamp is off.
int X9Torch27GetStatus(X9Torch27 *session, struct x9_torch_status *out);
int X9Torch27Set(X9Torch27 **session, float level);
int X9Torch27Stop(X9Torch27 **session);

#ifdef __OBJC__
@class AVCaptureDevice, AVSampleBufferVideoRenderer;
// Separate from /dev: read only the already-authorized host's existing
// AVFoundation device. No discovery, permission prompt or configuration.
typedef struct {
    uint32_t hasTorch, available, active;
    float level;
} X9Torch27DeviceState;
int X9Torch27GetDeviceStatus(AVCaptureDevice *device, X9Torch27DeviceState *out);

// One call per downstream demand, e.g. from the video renderer's serial
// requestMediaDataWhenReadyOnQueue block. Do not spin on EAGAIN.
int X9Capture27Enqueue(X9Capture27 *session, AVSampleBufferVideoRenderer *renderer);
#endif

// Serialized, non-reentrant host callback. A NULL snapshot withdraws the
// stream. Snapshot and context are borrowed. Keep context alive until Stop.
// After an error withdrawal, frame storage is released but the host must
// still call Stop to retire and close the control fd.
typedef void (*X9Capture27Publisher)(void *context, const X9Capture27Capabilities *snapshot);
int X9Capture27Publish(X9Capture27 *session, X9Capture27Publisher publish, void *context);

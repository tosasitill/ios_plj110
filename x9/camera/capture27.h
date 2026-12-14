#pragma once
#include <CoreMedia/CoreMedia.h>
#include <stdint.h>

// Called serially by the camera service on its capture queue, never on the UI
// thread. Caller owns the consent/session lifetime and releases each sample.
typedef struct X9Capture27 X9Capture27;
typedef struct X9Torch27 X9Torch27;
int X9Capture27Start(uint32_t sensor, X9Capture27 **session);
// Output dimensions, not a guarantee of capture cadence. The current
// preview driver has no high-speed mode. fps=0 selects native timing.
int X9Capture27StartFormat(uint32_t sensor, uint32_t width, uint32_t height,
                           uint32_t fps, X9Capture27 **session);
int X9Capture27SetZoom(X9Capture27 *session, float factor);
typedef struct {
    uint32_t version, sensorMask, currentSensor, width, height, switchesLeft;
    float minimumZoom, maximumZoom, zoom;
    uint32_t nominalSensorFps;
} X9Capture27Capabilities;
int X9Capture27CapabilitiesForSession(X9Capture27 *session, X9Capture27Capabilities *out);
int X9Capture27CopySample(X9Capture27 *session, CMSampleBufferRef *sample);
int X9Capture27Stop(X9Capture27 **session);
// Separate, explicit torch session. No default activation or permission changes.
int X9Torch27Set(X9Torch27 **session, float level);
int X9Torch27Stop(X9Torch27 **session);

#ifdef __OBJC__
@class AVSampleBufferVideoRenderer;
// One call per downstream demand, e.g. from the video renderer's serial
// requestMediaDataWhenReadyOnQueue block. Do not spin on EAGAIN.
int X9Capture27Enqueue(X9Capture27 *session, AVSampleBufferVideoRenderer *renderer);
#endif

// Serialized, non-reentrant host callback. A NULL snapshot withdraws the
// stream. Snapshot and context are borrowed. Keep context alive until Stop.
typedef void (*X9Capture27Publisher)(void *context, const X9Capture27Capabilities *snapshot);
int X9Capture27Publish(X9Capture27 *session, X9Capture27Publisher publish, void *context);

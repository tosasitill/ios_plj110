#pragma once
/* AudioServerPlugIn.h exposes AudioHardwareBase only. Use the wire
 * selectors from AudioHardware.h without importing macOS client APIs. */
enum {
    X9FrameSize = 'fsiz',       /* kAudioDevicePropertyBufferFrameSize */
    X9FrameRange = 'fsz#',      /* kAudioDevicePropertyBufferFrameSizeRange */
    X9MinFrames = 64, X9MaxFrames = 4096, X9DefaultFrames = 512
};

static inline Boolean x9_frame_address(const AudioObjectPropertyAddress *a)
{
    return a->mScope == kAudioObjectPropertyScopeGlobal && !a->mElement;
}

static inline OSStatus x9_set_frames_bounded(UInt32 *state, UInt32 size, const void *data, UInt32 maximum)
{
    UInt32 frames;
    if (size != sizeof(frames)) return kAudioHardwareBadPropertySizeError;
    __builtin_memcpy(&frames, data, sizeof(frames));
    if (frames < X9MinFrames || frames > maximum) return '!dat';
    __atomic_store_n(state, frames, __ATOMIC_RELEASE);
    return 0;
}

static inline OSStatus x9_set_frames(UInt32 *state, UInt32 size, const void *data)
{
    return x9_set_frames_bounded(state, size, data, X9MaxFrames);
}

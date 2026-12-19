#pragma once
/* AudioServerPlugIn.h exposes AudioHardwareBase only. Use the wire
 * selectors from AudioHardware.h without importing macOS client APIs. */
enum {
    PLJ110FrameSize = 'fsiz',       /* kAudioDevicePropertyBufferFrameSize */
    PLJ110FrameRange = 'fsz#',      /* kAudioDevicePropertyBufferFrameSizeRange */
    PLJ110MinFrames = 64, PLJ110MaxFrames = 4096, PLJ110DefaultFrames = 512
};

static inline Boolean plj110_frame_address(const AudioObjectPropertyAddress *a)
{
    return a->mScope == kAudioObjectPropertyScopeGlobal && !a->mElement;
}

static inline OSStatus plj110_set_frames_bounded(UInt32 *state, UInt32 size, const void *data, UInt32 maximum)
{
    UInt32 frames;
    if (size != sizeof(frames)) return kAudioHardwareBadPropertySizeError;
    __builtin_memcpy(&frames, data, sizeof(frames));
    if (frames < PLJ110MinFrames || frames > maximum) return '!dat';
    __atomic_store_n(state, frames, __ATOMIC_RELEASE);
    return 0;
}

static inline OSStatus plj110_set_frames(UInt32 *state, UInt32 size, const void *data)
{
    return plj110_set_frames_bounded(state, size, data, PLJ110MaxFrames);
}

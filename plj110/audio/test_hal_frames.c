/* Host-only: use the real property callbacks. Never Initialize, StartIO or
 * access a device. Processing an IO cycle or routing is not tested here. */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreAudio/AudioHardware.h>
#include <assert.h>
#include "hal_frames.h"
#include "../kernel/src/bsd/dev/plj110_haptic.h"

extern void *PLJ110Audio_Create(CFAllocatorRef, CFUUIDRef);
extern void *PLJ110Microphone_Create(CFAllocatorRef, CFUUIDRef);
extern void *PLJ110Haptic_Create(CFAllocatorRef, CFUUIDRef);

static UInt32 read_word(AudioServerPlugInDriverRef d, AudioObjectID o,
                        AudioObjectPropertySelector key)
{
    AudioObjectPropertyAddress a = {key, kAudioObjectPropertyScopeGlobal, 0};
    UInt32 value = 0, n = 0;
    assert((*d)->GetPropertyData(d, o, 0, &a, 0, NULL, sizeof(value), &n, &value) == 0);
    assert(n == sizeof(value));
    return value;
}

static void check(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 initial, UInt32 max)
{
    AudioObjectPropertyAddress a = {kAudioDevicePropertyBufferFrameSizeRange,
                                    kAudioObjectPropertyScopeGlobal, 0};
    AudioValueRange range;
    UInt32 n = 0;
    Boolean writable = true;
    assert(d && *d);
    assert((*d)->HasProperty(d, o, 0, &a));
    assert((*d)->IsPropertySettable(d, o, 0, &a, &writable) == 0 && !writable);
    assert((*d)->GetPropertyDataSize(d, o, 0, &a, 0, NULL, &n) == 0 && n == sizeof(range));
    assert((*d)->GetPropertyData(d, o, 0, &a, 0, NULL, sizeof(range), &n, &range) == 0);
    assert(n == sizeof(range) && range.mMinimum == 64 && range.mMaximum == max);
    assert((*d)->SetPropertyData(d, o, 0, &a, 0, NULL, sizeof(range), &range) != 0);

    a.mSelector = kAudioDevicePropertyBufferFrameSize;
    assert((*d)->IsPropertySettable(d, o, 0, &a, &writable) == 0 && writable);
    assert(read_word(d, o, a.mSelector) == initial);
    UInt32 values[] = {64, max, 256, 63, max + 1, UINT32_MAX};
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        OSStatus e = (*d)->SetPropertyData(d, o, 0, &a, 0, NULL, sizeof(UInt32), &values[i]);
        assert((e == 0) == (i < 3));
        assert(read_word(d, o, a.mSelector) == (i < 3 ? values[i] : 256));
    }
    assert((*d)->SetPropertyData(d, o, 0, &a, 0, NULL, 3, values) != 0);
    assert(!(*d)->HasProperty(d, 3, 0, &a)); /* stream, not a device */
    a.mElement = 1;
    assert(!(*d)->HasProperty(d, o, 0, &a));
    a.mElement = 0;
    a.mScope = kAudioObjectPropertyScopeOutput;
    assert(!(*d)->HasProperty(d, o, 0, &a));
    assert((*d)->SetPropertyData(d, o, 0, &a, 0, NULL, 4, values) != 0);
    assert(read_word(d, o, a.mSelector) == 256);
    assert(read_word(d, o, kAudioDevicePropertyClockDomain) == 1);
}

static void check_stream_config(AudioServerPlugInDriverRef d, AudioObjectID o,
                                AudioObjectPropertyScope scope, UInt32 buffers, UInt32 channels)
{
    AudioObjectPropertyAddress a = {kAudioDevicePropertyStreamConfiguration, scope, 0};
    AudioBufferList list;
    UInt32 n = 0;
    assert((*d)->HasProperty(d, o, 0, &a));
    assert((*d)->GetPropertyDataSize(d, o, 0, &a, 0, NULL, &n) == 0 && n == sizeof(list));
    assert((*d)->GetPropertyData(d, o, 0, &a, 0, NULL, sizeof(list), &n, &list) == 0);
    assert(n == sizeof(list) && list.mNumberBuffers == buffers);
    if (buffers)
        assert(list.mBuffers[0].mNumberChannels == channels && !list.mBuffers[0].mData);
}

int main(void)
{
    AudioServerPlugInDriverRef audio = PLJ110Audio_Create(NULL, kAudioServerPlugInTypeUUID);
    check(audio, 2, 512, 4096);
    check(audio, 6, 512, 4096); /* Hawking must not inherit Speaker's new size. */
    assert(read_word(audio, 2, kAudioDevicePropertyZeroTimeStampPeriod) == 16384);
    assert(read_word(audio, 6, kAudioDevicePropertyZeroTimeStampPeriod) == 65536);
    /* Channel counts HAL/VirtualAudio route on: without these the Codec
     * mic had 0 input channels and CMCapture tore down the camera graph
     * after the first displayed frame (2026-12-17). */
    check_stream_config(audio, 2, kAudioObjectPropertyScopeInput, 1, 2);
    check_stream_config(audio, 2, kAudioObjectPropertyScopeOutput, 1, 2);
    check_stream_config(audio, 6, kAudioObjectPropertyScopeInput, 1, 1);
    check_stream_config(audio, 6, kAudioObjectPropertyScopeOutput, 0, 0);
    AudioServerPlugInDriverRef mic = PLJ110Microphone_Create(NULL, kAudioServerPlugInTypeUUID);
    check(mic, 2, 512, 4096);
    check_stream_config(mic, 2, kAudioObjectPropertyScopeInput, 1, 4);
    check_stream_config(mic, 2, kAudioObjectPropertyScopeOutput, 0, 0);
    check(PLJ110Haptic_Create(NULL, kAudioServerPlugInTypeUUID), 2, 192, PLJ110_HAPTIC_MAX_FRAMES);
    return 0;
}

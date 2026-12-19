#pragma once
#include <CoreAudio/AudioServerPlugIn.h>
#include <stdbool.h>

/* Owned solely by the serial status timer. This keeps failed notices off
 * the real-time path. Never cache a readiness value: the recipient queries
 * the current property, even if an older edge is still outstanding. */
typedef struct { unsigned pending, remaining; } PLJ110SpeakerNotices;

static inline void plj110_speaker_notify(PLJ110SpeakerNotices *notices, AudioServerPlugInHostRef host,
                                     bool changed, AudioObjectID pluginID, AudioObjectID deviceID,
                                     AudioObjectID streamID)
{
    enum { List = 1, Device = 2, Stream = 4 };
    if (!host || !host->PropertiesChanged) return;
    if (changed) {
        notices->pending = List | Device | Stream;
        notices->remaining = 4; /* initial attempt + three 500 ms timer ticks */
    }
    if (!notices->pending || !notices->remaining) return;
    --notices->remaining;
    /* Notify only from the non-realtime control queue, outside HAL lock.
     * Publish the containing list before the device/stream properties. */
    const AudioObjectPropertyAddress plugin[] = {
        {kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}};
    const AudioObjectPropertyAddress device[] = {
        {kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioDevicePropertyClockIsStable, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioDevicePropertyDeviceCanBeDefaultDevice, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain},
        {kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain},
        {kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain},
        {kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain}};
    AudioObjectPropertyAddress stream = {kAudioStreamPropertyIsActive, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    if ((notices->pending & List) && !host->PropertiesChanged(host, pluginID, 2, plugin))
        notices->pending &= ~List;
    if ((notices->pending & Device) && !host->PropertiesChanged(host, deviceID, 7, device))
        notices->pending &= ~Device;
    if ((notices->pending & Stream) && !host->PropertiesChanged(host, streamID, 1, &stream))
        notices->pending &= ~Stream;
    if (!notices->remaining) notices->pending = 0;
}

#pragma once
#include "../kernel/src/bsd/dev/plj110_audio.h"
#include <stdbool.h>

/* The control page counts PCM after the private DMA prefill. CoreAudio
 * needs a timestamp for a frame that has already played. Make DMA frame
 * zero the HAL origin, without exposing prefill as writable PCM. */
/* AudioServerPlugIn.h: kAudioDevicePropertyZeroTimeStampPeriod must
 * be at least 10923 frames. Select the smallest whole-ring divisor
 * above that bound; neither the PCM ring nor the DMA period changes. */
enum { PLJ110SpeakerZeroPeriod = PLJ110_AUDIO_RING / 4u };
_Static_assert(PLJ110SpeakerZeroPeriod >= 10923, "HAL zero timestamp period too short");
_Static_assert(PLJ110SpeakerZeroPeriod > PLJ110_AUDIO_PREFILL_MAX, "first timestamp must precede prefill end");
_Static_assert(PLJ110_AUDIO_RING % PLJ110SpeakerZeroPeriod == 0, "whole timestamp periods per ring");

static inline bool plj110_speaker_timestamp(const PLJ110AudioControl *s, uint64_t *sample, uint64_t *host)
{
    const uint64_t lead = s->lead_frames;
    if (!s->ticks_per_frame_q32 || lead < PLJ110_AUDIO_PREFILL_MIN || lead > PLJ110_AUDIO_PREFILL_MAX ||
        lead % PLJ110_AUDIO_PERIOD || s->out_frames > 9007199254740991ULL - lead) return false;
    const uint64_t advance = (uint64_t)(((__uint128_t)lead * s->ticks_per_frame_q32) >> 32);
    if (s->out_anchor_host <= advance) return false;
    const uint64_t origin = s->out_anchor_host - advance;
    /* While out_frames is clamped at zero we cannot measure prefill
     * progress. The period is longer than the entire prefill, so the
     * only completed boundary in this interval is physical frame zero. */
    const uint64_t frame = (lead + s->out_frames) / PLJ110SpeakerZeroPeriod * PLJ110SpeakerZeroPeriod;
    const __uint128_t ticks = ((__uint128_t)frame * s->ticks_per_frame_q32) >> 32;
    if (ticks > UINT64_MAX - origin) return false;
    *host = origin + (uint64_t)ticks;
    *sample = frame;
    return true;
}

static inline bool plj110_speaker_pcm_start(uint64_t sample, uint32_t lead, uint64_t *start)
{
    if (sample < lead) return false;
    *start = sample - lead;
    return true;
}

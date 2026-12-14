/* Offline arithmetic checks only. No audio device or kernel required. */
#include "speaker_timeline.h"
#include <assert.h>

int main(void)
{
    /* r87 HALS_IOClock initial ZTS and upper limit, in 1 GHz ticks. */
    const uint64_t bounds[][2] = {
        {118230149631,118152445760}, {139480522495,139402915008},
        {142765569535,142688075072}, {151581284607,151503621440}
    };
    X9AudioControl s = {0};
    s.ticks_per_frame_q32 = (1000000000ULL << 32) / X9_AUDIO_RATE;
    s.lead_frames = 3840;
    uint64_t frame, stamp, pcm;
    for (unsigned i = 0; i < sizeof(bounds)/sizeof(bounds[0]); ++i) {
        s.out_anchor_host = bounds[i][0];
        assert(s.out_anchor_host > bounds[i][1]);
        assert(x9_speaker_timestamp(&s, &frame, &stamp));
        assert(frame == 0 && stamp == s.out_anchor_host - 79999999);
        assert(stamp < bounds[i][1]);
    }
    for (unsigned lead = X9_AUDIO_PREFILL_MIN; lead <= X9_AUDIO_PREFILL_MAX; lead += X9_AUDIO_PERIOD) {
        s.lead_frames = lead;
        assert(!x9_speaker_pcm_start(lead - 1, lead, &pcm));
        assert(x9_speaker_pcm_start(lead, lead, &pcm) && pcm == 0);
        assert(x9_speaker_pcm_start(lead + 960, lead, &pcm) && pcm == 960);
        uint64_t prev = 0;
        for (s.out_frames = 0; s.out_frames <= 2 * X9_AUDIO_RING; ++s.out_frames) {
            assert(x9_speaker_timestamp(&s, &frame, &stamp));
            assert(stamp >= prev);
            prev = stamp;
            assert(frame % X9SpeakerZeroPeriod == 0);
            assert(frame <= lead + s.out_frames && lead + s.out_frames - frame < X9SpeakerZeroPeriod);
            if (frame) {
                assert(x9_speaker_pcm_start(frame, lead, &pcm));
                assert(pcm <= s.out_frames);
            }
        }
    }
    s.out_frames = UINT64_MAX;
    assert(!x9_speaker_timestamp(&s, &frame, &stamp));
    s.out_frames = 0;
    s.out_anchor_host = 1;
    assert(!x9_speaker_timestamp(&s, &frame, &stamp));
    s.out_anchor_host = UINT64_MAX;
    s.out_frames = X9_AUDIO_RING;
    assert(!x9_speaker_timestamp(&s, &frame, &stamp));
    return 0;
}

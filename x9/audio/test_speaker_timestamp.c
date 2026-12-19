/* Check the exact HAL selector and callback against a synthetic cursor on
 * the real 65,536-frame shared ring. No Initialize, StartIO or physical IO. */
#include "PLJ110AudioPlugIn.c"
#include <assert.h>

static UInt32 word(AudioServerPlugInDriverRef d, AudioObjectPropertySelector key,
                   AudioObjectPropertyScope scope)
{
    const AudioObjectPropertyAddress a = {key, scope, 0};
    UInt32 value=0, n=0;
    assert((*d)->GetPropertyData(d,kDevice,0,&a,0,NULL,sizeof(value),&n,&value)==0);
    assert(n==sizeof(value));
    return value;
}

int main(void)
{
    AudioServerPlugInDriverRef d=PLJ110Audio_Create(NULL,kAudioServerPlugInTypeUUID);
    assert(d && *d);
    const UInt32 period=word(d,kAudioDevicePropertyZeroTimeStampPeriod,kAudioObjectPropertyScopeGlobal);
    assert(period>=10923 && period==16384 && PLJ110_AUDIO_RING==65536);
    assert(PLJ110_AUDIO_RING_BYTES==262144 && PLJ110_AUDIO_PERIOD==480 && PLJ110_AUDIO_RATE==48000);
    const uint64_t origin=UINT64_C(9000000000);
    PLJ110AudioControl page={
        .magic=PLJ110_AUDIO_MAGIC, .version=PLJ110_AUDIO_VERSION, .rate=PLJ110_AUDIO_RATE,
        .channels=PLJ110_AUDIO_CHANNELS, .period_frames=PLJ110_AUDIO_PERIOD, .ring_frames=PLJ110_AUDIO_RING,
        .ticks_per_frame_q32=(1000000000ULL<<32)/PLJ110_AUDIO_RATE,
        .state=PLJ110AudioReady|PLJ110AudioRunning, .generation=11,
    };
    gControl=&page; gIoUsers=1; gGeneration=page.generation;
    gClients[0].id=5; gClients[0].used=gClients[0].running=true;
    gActiveTicks=page.ticks_per_frame_q32;
    for(UInt32 lead=PLJ110_AUDIO_PREFILL_MIN;lead<=PLJ110_AUDIO_PREFILL_MAX;lead+=PLJ110_AUDIO_PERIOD){
        page.lead_frames=lead;
        page.out_anchor_host=gActiveAnchor=origin+(uint64_t)(((__uint128_t)lead*gActiveTicks)>>32);
        assert(word(d,kAudioDevicePropertyLatency,kAudioObjectPropertyScopeOutput)==lead);
        assert(word(d,kAudioDevicePropertySafetyOffset,kAudioObjectPropertyScopeOutput)==lead+960);
        Float64 sample=0;
        UInt64 host=0,seed=0;
        unsigned changes=0;
        for(uint64_t f=0;f<=2*PLJ110_AUDIO_RING;f++){
            page.out_frames=page.out_queued=f;
            assert((*d)->GetZeroTimeStamp(d,kDevice,5,&sample,&host,&seed)==0);
            if(sample!=changes*period)++changes;
            assert(sample==changes*period && changes*period==(f+lead)/period*period);
            assert(host==origin+(((__uint128_t)changes*period*gActiveTicks)>>32));
            assert(seed==11 && !gIOFault);
        }
        assert(changes==8);
        assert((*d)->GetZeroTimeStamp(d,kDevice,6,&sample,&host,&seed)!=0);
    }
    gControl=NULL;
    return 0;
}

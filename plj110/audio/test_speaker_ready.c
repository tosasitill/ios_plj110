/* Synthetic control page and a re-entering HAL host. No Initialize, StartIO,
 * matching service, physical clock, default-route selection or audio IO. */
#include "PLJ110AudioPlugIn.c"
#include <assert.h>

static unsigned notices, expected;
static AudioServerPlugInDriverRef driver;

static UInt32 get(AudioObjectID object, AudioObjectPropertySelector key, AudioObjectPropertyScope scope)
{
    const AudioObjectPropertyAddress addr = {key,scope,kAudioObjectPropertyElementMain};
    UInt32 n = 0, result = ~0u;
    assert((*driver)->GetPropertyData(driver,object,0,&addr,0,NULL,sizeof(result),&n,&result)==0);
    assert(n == sizeof(result));
    return result;
}

static void check_hawking_input(void)
{
    const AudioObjectPropertyScope global = kAudioObjectPropertyScopeGlobal;
    const AudioObjectPropertyScope input = kAudioObjectPropertyScopeInput;
    AudioObjectPropertyAddress a = {kAudioStreamPropertyPhysicalFormat,global,0};
    AudioStreamBasicDescription format;
    UInt32 n = 0;
    assert(!(*driver)->GetPropertyData(driver,kHawkingIn,0,&a,0,NULL,sizeof(format),&n,&format));
    assert(n==sizeof(format) && format.mChannelsPerFrame==1);
    a=(AudioObjectPropertyAddress){kAudioDevicePropertyPreferredChannelsForStereo,input,0};
    UInt32 pair[2]={0};
    assert(!(*driver)->GetPropertyData(driver,kHawking,0,&a,0,NULL,sizeof(pair),&n,pair));
    assert(n==sizeof(pair) && pair[0]==1 && pair[1]==1);
    a.mScope=kAudioObjectPropertyScopeOutput;
    assert(!(*driver)->HasProperty(driver,kHawking,0,&a));
    /* The real stereo Speaker output is independent of the mono companion. */
    assert(!(*driver)->GetPropertyData(driver,kDevice,0,&a,0,NULL,sizeof(pair),&n,pair));
    assert(n==sizeof(pair) && pair[0]==1 && pair[1]==2);
    a=(AudioObjectPropertyAddress){kAudioDevicePropertyPreferredChannelLayout,input,0};
    const UInt32 bytes=offsetof(AudioChannelLayout,mChannelDescriptions);
    AudioChannelLayout layout={0};
    assert(!(*driver)->GetPropertyDataSize(driver,kHawking,0,&a,0,NULL,&n) && n==bytes);
    assert((*driver)->GetPropertyData(driver,kHawking,0,&a,0,NULL,bytes-1,&n,&layout)==
           kAudioHardwareBadPropertySizeError);
    assert(!(*driver)->GetPropertyData(driver,kHawking,0,&a,0,NULL,bytes,&n,&layout));
    assert(n==bytes && layout.mChannelLayoutTag==kAudioChannelLayoutTag_Mono &&
           !layout.mChannelBitmap && !layout.mNumberChannelDescriptions);
    a.mScope=kAudioObjectPropertyScopeOutput;
    assert(!(*driver)->HasProperty(driver,kHawking,0,&a));
    assert(get(kHawking,kAudioDevicePropertyClockAlgorithm,global)==kAudioDeviceClockAlgorithmRaw);
    assert(get(kHawking,kAudioDevicePropertyClockIsStable,global)==1);
}

/* Device readiness is not evidence of measured speaker protection. The
 * current control page provides no such measurement. Do not advertise it. */
static void check_no_unverified_protection(void)
{
    const AudioObjectPropertyScope scopes[] = {
        kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyScopeOutput,
        kAudioObjectPropertyScopeInput, 2
    };
    for (size_t i=0; i<sizeof(scopes)/sizeof(scopes[0]); ++i) {
        for (UInt32 element=0; element<=1; ++element) {
            const AudioObjectPropertyAddress a = {0x73706163, scopes[i], element};
            UInt32 bytes = 0, value = ~0u;
            assert(!(*driver)->HasProperty(driver,kDevice,0,&a));
            assert((*driver)->GetPropertyDataSize(driver,kDevice,0,&a,0,NULL,&bytes)
                   ==kAudioHardwareUnknownPropertyError);
            assert((*driver)->GetPropertyData(driver,kDevice,0,&a,0,NULL,
                   sizeof(value),&bytes,&value)==kAudioHardwareUnknownPropertyError);
            assert(value==~0u);
        }
    }
}

static void check(void)
{
    const AudioObjectPropertyScope global = kAudioObjectPropertyScopeGlobal;
    const AudioObjectPropertyScope out = kAudioObjectPropertyScopeOutput;
    const AudioObjectPropertyScope in = kAudioObjectPropertyScopeInput;
    assert(get(kDevice,kAudioDevicePropertyDeviceIsAlive,global)==expected);
    assert(get(kDevice,kAudioDevicePropertyDeviceCanBeDefaultDevice,out)==expected);
    assert(get(kDevice,kAudioDevicePropertyDeviceCanBeDefaultSystemDevice,out)==expected);
    assert(get(kDevice,kAudioDevicePropertyDeviceCanBeDefaultDevice,in)==0);
    assert(get(kDevice,kAudioDevicePropertyDeviceCanBeDefaultSystemDevice,in)==0);
    assert(get(kDevice,kAudioDevicePropertyDeviceIsRunning,global)==0);
    assert(get(kHawking,kAudioDevicePropertyDeviceIsAlive,global)==1);
    assert(get(kHawking,kAudioDevicePropertyDeviceCanBeDefaultDevice,in)==0);
    const AudioObjectPropertyAddress addr = {kAudioPlugInPropertyDeviceList,global,0};
    AudioObjectID ids[2]; UInt32 n = 0;
    assert((*driver)->GetPropertyData(driver,kPlugIn,0,&addr,0,NULL,sizeof(ids),&n,ids)==0);
    assert(n == sizeof(ids) && ids[0]==kDevice && ids[1]==kHawking);
}

static OSStatus changed(AudioServerPlugInHostRef host, AudioObjectID object, UInt32 count,
                        const AudioObjectPropertyAddress *addresses)
{
    assert(host == gHost);
    if (object != kDevice) return 0;
    unsigned keys = 0;
    for (UInt32 i=0; i<count; ++i) {
        if (addresses[i].mSelector==kAudioDevicePropertyDeviceIsAlive) keys |= 1;
        if (addresses[i].mSelector==kAudioDevicePropertyDeviceCanBeDefaultDevice) keys |= 2;
        if (addresses[i].mSelector==kAudioDevicePropertyDeviceCanBeDefaultSystemDevice) keys |= 4;
    }
    assert(keys==7);
    assert(!pthread_mutex_trylock(&gLock));
    pthread_mutex_unlock(&gLock);
    check(); ++notices;
    return 0;
}

static void tick(unsigned ready, unsigned count)
{
    assert(gControl && !gConnect);
    /* Drop synthetic log lines before the timer's diagnostic flush. */
    gDiagCount = gTraceUsed = 0;
    expected = ready;
    refreshControlState(NULL);
    assert(notices == count); check();
    if (ready && gControl->state == PLJ110AudioGuardedAP) return;
    check_no_unverified_protection();
}

static void check_speaker_mix(PLJ110AudioControl *page)
{
    static int16_t output[PLJ110_AUDIO_RING * PLJ110_AUDIO_CHANNELS];
    PLJ110AudioProducer producer = {0};
    const AudioObjectPropertyAddress db = {kAudioLevelControlPropertyDecibelValue,
        kAudioObjectPropertyScopeGlobal, 0};
    Float32 unity = 0;
    assert(!setProperty(kVolume, &db, sizeof(unity), &unity));
    assert(gain() == 1.0f);
    page->state = PLJ110AudioGuardedAP | PLJ110AudioRunning;
    page->lead_frames = 3840;
    gActiveTicks = page->ticks_per_frame_q32;
    gActiveAnchor = page->out_anchor_host = 15000000000ULL;
    gGeneration = page->generation = 1;
    gClients[0].used = gClients[0].running = true;
    gClients[0].id = 143;
    gIoUsers = 1; gControl = page; gProducer = &producer; gOut = output;
    AudioServerPlugInIOCycleInfo cycle = {0};
    cycle.mOutputTime.mFlags = kAudioTimeStampSampleTimeValid;
    cycle.mOutputTime.mSampleTime = page->lead_frames + 2 * PLJ110_AUDIO_PERIOD;
    Float32 stereo[512] = {0.5f, -0.5f};
    assert(!DoIOOperation(driver,kDevice,kOutStream,143,kAudioServerPlugInIOOperationWriteMix,
                          256,&cycle,stereo,NULL));
    assert(producer.written == 1216 && output[1920] == 16383 && output[1921] == -16383);
    assert(DoIOOperation(driver,kDevice,kOutStream,143,kAudioServerPlugInIOOperationWriteMix,
                         256,&cycle,stereo,NULL) == kAudioHardwareIllegalOperationError);
    /* r2193: fractional IO-cycle sample times are floored, not refused. */
    cycle.mOutputTime.mSampleTime = page->lead_frames + 1216 + 0.6;
    assert(!DoIOOperation(driver,kDevice,kOutStream,143,kAudioServerPlugInIOOperationWriteMix,
                          256,&cycle,stereo,NULL));
    assert(producer.written == 1472);
    /* One frame of clock drift backwards: the written frame is kept. */
    cycle.mOutputTime.mSampleTime = page->lead_frames + 1471;
    assert(!DoIOOperation(driver,kDevice,kOutStream,143,kAudioServerPlugInIOOperationWriteMix,
                          256,&cycle,stereo,NULL));
    assert(producer.written == 1727);
    /* Late cycle: the kernel already sent silence up to out_queued; keep the tail. */
    page->out_queued = 2000;
    cycle.mOutputTime.mSampleTime = page->lead_frames + 1900;
    assert(!DoIOOperation(driver,kDevice,kOutStream,143,kAudioServerPlugInIOOperationWriteMix,
                          256,&cycle,stereo,NULL));
    assert(producer.written == 2156 && gLateFrames == 100);
    /* Entirely late: refused. */
    page->out_queued = 4000;
    cycle.mOutputTime.mSampleTime = page->lead_frames + 3000;
    assert(DoIOOperation(driver,kDevice,kOutStream,143,kAudioServerPlugInIOOperationWriteMix,
                         256,&cycle,stereo,NULL) == kAudioHardwareIllegalOperationError);
    page->out_queued = 0;
    gControl = NULL; gProducer = NULL; gOut = NULL; gIoUsers = 0;
}

int main(void)
{
    PLJ110AudioControl page = {
        .magic=PLJ110_AUDIO_MAGIC, .version=PLJ110_AUDIO_VERSION,
        .rate=PLJ110_AUDIO_RATE, .channels=PLJ110_AUDIO_CHANNELS,
        .period_frames=PLJ110_AUDIO_PERIOD, .ring_frames=PLJ110_AUDIO_RING,
        .ticks_per_frame_q32=(1000000000ULL<<32)/PLJ110_AUDIO_RATE,
        .lead_frames=PLJ110_AUDIO_PREFILL_MIN,
    };
    const AudioServerPlugInHostInterface host = {.PropertiesChanged=changed};
    driver = PLJ110Audio_Create(NULL,kAudioServerPlugInTypeUUID);
    assert(driver && *driver);
    check_hawking_input();
    check_no_unverified_protection();
    gHost = &host; gControl = &page;
    tick(0,0); /* r93 initial ready=0, lead=960 */
    page.state=PLJ110AudioReady; tick(1,1); /* r93 ready=1, io=0 */
    tick(1,1);
    page.seq=1; page.state=PLJ110AudioFault; tick(1,1); /* busy writer */
    page.seq=2; tick(0,2);
    page.state=PLJ110AudioReady; page.blockers=PLJ110AudioNeedRoute; tick(0,2);
    page.blockers=0; tick(1,3);
    page.error=1; tick(0,4);
    page.error=0; gStopFailed=1; tick(0,4);
    gStopFailed=0; page.state=PLJ110AudioGuardedAP; tick(1,5);
    assert(get(kDevice,'spac',2)==1);
    page.state|=PLJ110AudioReady; tick(0,6);
    check_no_unverified_protection();
    gControl=NULL; gHost=NULL;
    check_speaker_mix(&page);
    return 0;
}

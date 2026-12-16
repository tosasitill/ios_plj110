/* Synthetic control page and a re-entering HAL host. No Initialize, StartIO,
 * matching service, physical clock, default-route selection or audio IO. */
#include "X9AudioPlugIn.c"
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
    check_no_unverified_protection();
}

int main(void)
{
    X9AudioControl page = {
        .magic=X9_AUDIO_MAGIC, .version=X9_AUDIO_VERSION,
        .rate=X9_AUDIO_RATE, .channels=X9_AUDIO_CHANNELS,
        .period_frames=X9_AUDIO_PERIOD, .ring_frames=X9_AUDIO_RING,
        .ticks_per_frame_q32=(1000000000ULL<<32)/X9_AUDIO_RATE,
        .lead_frames=X9_AUDIO_PREFILL_MIN,
    };
    const AudioServerPlugInHostInterface host = {.PropertiesChanged=changed};
    driver = X9Audio_Create(NULL,kAudioServerPlugInTypeUUID);
    assert(driver && *driver);
    check_hawking_input();
    check_no_unverified_protection();
    gHost = &host; gControl = &page;
    tick(0,0); /* r93 initial ready=0, lead=960 */
    page.state=X9AudioReady; tick(1,1); /* r93 ready=1, io=0 */
    tick(1,1);
    page.seq=1; page.state=X9AudioFault; tick(1,1); /* busy writer */
    page.seq=2; tick(0,2);
    page.state=X9AudioReady; page.blockers=X9AudioNeedRoute; tick(0,2);
    page.blockers=0; tick(1,3);
    page.error=1; tick(0,4);
    page.error=0; gStopFailed=1; tick(0,4);
    gControl=NULL; gHost=NULL;
    return 0;
}

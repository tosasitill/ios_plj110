/* PLJ110Microphone.driver: input-only iOS AudioServerPlugIn.
 * HakiOS (MIT, LICENSE.hakios) supplies the HAL ABI and Codec/imic routing
 * precedent. No Speaker/Hawking/Actuator stand-ins, no successful StartIO
 * when hardware is absent. The Apple VirtualAudio route is not yet verified
 * on PLJ110/20H392; exposing Codec is not proof of successful AVAudioSession. */
#include <CoreAudio/AudioServerPlugIn.h>
#include "hal_frames.h"
#include <CoreFoundation/CFPlugInCOM.h>
#include <stdbool.h>
#include "../kernel/src/bsd/dev/plj110_microphone.h"
#include <errno.h>
#include <fcntl.h>
#include <dispatch/dispatch.h>
#include <math.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <limits.h>
_Static_assert(sizeof(struct plj110_mic_status)==104,"PCM status ABI size");

enum {PLUGIN=1,CODEC=2,INPUT=3,SOURCE=4};
#define MIC_SOURCE 'imic'
enum { PLJ110StreamConfiguration = 'slay' }; /* kAudioDevicePropertyStreamConfiguration */
static UInt32 codec_frames=PLJ110DefaultFrames;
_Static_assert(PLJ110MaxFrames <= PLJ110_MIC_MAX_READ_FRAMES, "HAL reads must fit one mic transfer");
/* The host clock cadence is independent of the requested IO buffer.
 * AudioServerPlugIn.h requires at least 10923 frames per zero stamp. */
enum { PLJ110MicZeroPeriod = PLJ110_MIC_RING_FRAMES / 2u };
_Static_assert(PLJ110MicZeroPeriod >= 10923 && !(PLJ110_MIC_RING_FRAMES % PLJ110MicZeroPeriod),
               "HAL microphone period must cover an integral part of the ring");
#define MAX_IO_FRAMES PLJ110_MIC_MAX_READ_FRAMES
#define MAX_CLIENTS 64u
struct client {UInt32 id;bool used,running;};
static struct client clients[MAX_CLIENTS];
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static AudioServerPlugInHostRef host;
static unsigned running;
static int mic=-1;
static bool ready,io_fault,stop_failed;
/* lock protects the last observed state as well as publication. The host
 * may call back synchronously while accepting a device-list change. */
enum { NoticeNone, NoticeList, NoticeRunning };
static struct {
    bool listed,active,sending;
    unsigned pending,attempts;
} notices;
/* Like the static driver/vtable, retained for the audio-server process.
 * All observer work is on this private control queue, never the IO thread. */
static dispatch_source_t control_timer;
static void refresh_control_state(void *);
static UInt64 capture_generation,start_host;
static UInt64 anchor,seed=1,received,underrun;
static unsigned peak;
static bool clock_valid;
static int16_t cycle_pcm[MAX_IO_FRAMES];
static Float64 cycle_sample;
static UInt64 cycle_seed;
static UInt32 cycle_frames;
static bool cycle_valid;
static Float64 ticks_per_frame;
static OSStatus bad_object= '!obj', unavailable= 'nope';
/* Called with HAL lock held. Only control callbacks perform blocking STOP;
 * the IO path revokes cached PCM/clock state and returns an explicit error. */
static OSStatus stream_fault(void)
{
    if(!io_fault)++seed;
    io_fault=true;ready=false;cycle_valid=clock_valid=false;
    memset(cycle_pcm,0,sizeof(cycle_pcm));return unavailable;
}
static OSStatus stream_status(struct plj110_mic_status *s)
{
    memset(s,0,sizeof(*s));
    if(mic<0 || !running || !ready || io_fault || stop_failed)return unavailable;
    if(ioctl(mic,PLJ110_MIC_GET_STATUS_NOWAIT,s)<0) {
        /* Never fall back to a blocking GET or a stale cached snapshot.
         * A busy PCM lock is transient, not a permanent hardware fault. */
        return errno==EAGAIN?unavailable:stream_fault();
    }
    UInt64 now=mach_absolute_time();
    if(s->version!=1 || s->mode!=2 ||
       (s->flags&(PLJ110_MIC_RUNNING|PLJ110_MIC_READY|PLJ110_MIC_FAULT))!=(PLJ110_MIC_RUNNING|PLJ110_MIC_READY) ||
       s->generation!=capture_generation || s->source!=PLJ110_MIC_SOURCE_INTERNAL ||
       !(s->supported_sources&PLJ110_MIC_SOURCE_INTERNAL) || s->rate!=PLJ110_MIC_RATE ||
       s->channels!=1 || s->sample_bits!=16 || s->last_errno || s->dropped_frames ||
       s->read_contract!=PLJ110_MIC_READ_EXACT_NONBLOCK || s->max_read_frames<MAX_IO_FRAMES ||
       s->read_frames!=received || s->read_frames>s->captured_frames ||
       s->queued_frames>PLJ110_MIC_RING_FRAMES || s->queued_frames>s->captured_frames-s->read_frames ||
       s->captured_frames>9007199254740991ULL || /* exact Float64 frame indexing */
       (!!s->captured_frames!=!!s->last_host_time) || s->last_host_time>now ||
       !isfinite(ticks_per_frame) || ticks_per_frame<=0)return stream_fault();
    UInt64 progress=s->last_host_time?s->last_host_time:start_host;
    if(progress>now || (double)(now-progress)>=ticks_per_frame*(PLJ110_MIC_RATE/4))return stream_fault();
    return 0;
}
/* D93 RoutingHandler_Record_N51 checks translatedSubPorts.size() against
 * Device_Codec_Aspen::GetMaximumNumberOfInputChannels() (e.g. LivePhoto /
 * front camera studio mic requests multiple subports). Expose 4 interleaved
 * S16 channels and fan out the single real hardware microphone stream. */
enum { PLJ110MicHalChannels = 4 };
static AudioStreamBasicDescription pcm_format(void)
{
    return (AudioStreamBasicDescription){.mSampleRate=PLJ110_MIC_RATE,.mFormatID=kAudioFormatLinearPCM,
        .mFormatFlags=kAudioFormatFlagIsSignedInteger|kAudioFormatFlagIsPacked,
        .mBytesPerPacket=2*PLJ110MicHalChannels,.mFramesPerPacket=1,
        .mBytesPerFrame=2*PLJ110MicHalChannels,.mChannelsPerFrame=PLJ110MicHalChannels,.mBitsPerChannel=16};
}
static int cached_status(struct plj110_mic_status *s)
{
    memset(s,0,sizeof(*s));
    int fd=open(PLJ110_MIC_STATUS_DEVICE,O_RDONLY|O_CLOEXEC);
    if(fd<0)return errno?errno:EIO;
    int e=ioctl(fd,PLJ110_MIC_GET_STATUS_NOWAIT,s)<0?(errno?errno:EIO):0;
    if(close(fd)<0 && !e)e=errno?errno:EIO;
    return e;
}
static bool backend_ready(const struct plj110_mic_status *s)
{
    /* Require the matching kernel's NOWAIT capability before spending a
     * one-shot START. Old kernels cannot supply the real-time freshness gate. */
    return s->version==1 && s->mode==2 && (s->flags&PLJ110_MIC_READY) &&
        !(s->flags&PLJ110_MIC_FAULT) && !s->last_errno &&
        s->source==PLJ110_MIC_SOURCE_INTERNAL && (s->supported_sources&PLJ110_MIC_SOURCE_INTERNAL) &&
        s->rate==PLJ110_MIC_RATE && s->channels==1 && s->sample_bits==16 &&
        s->read_contract==PLJ110_MIC_READ_EXACT_NONBLOCK && s->max_read_frames>=MAX_IO_FRAMES;
}
static bool probe_ready(void)
{
    struct plj110_mic_status s;
    /* Do not advertise/adopt a recording owned by a different control fd. */
    return !cached_status(&s) && backend_ready(&s) && !(s.flags&PLJ110_MIC_RUNNING);
}
static HRESULT query(void *d,REFIID uuid,LPVOID *out)
{
    if(!out)return E_POINTER;*out=NULL;
    CFUUIDRef u=CFUUIDCreateFromUUIDBytes(NULL,uuid);
    bool yes=CFEqual(u,IUnknownUUID)||CFEqual(u,kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(u);if(!yes)return E_NOINTERFACE;*out=d;return S_OK;
}
static ULONG retain_driver(__unused void *d){return 1;}
static ULONG release_driver(__unused void *d){return 1;}
static OSStatus initialize(__unused AudioServerPlugInDriverRef d,AudioServerPlugInHostRef h)
{
    if(!h || !h->PropertiesChanged)return unavailable;
    pthread_mutex_lock(&lock);
    if(host) {
        OSStatus e=host==h?0:unavailable;
        pthread_mutex_unlock(&lock);return e; /* no duplicate timer/host replacement */
    }
    mach_timebase_info_data_t t;
    if(mach_timebase_info(&t)!=KERN_SUCCESS || !t.numer || !t.denom) {
        pthread_mutex_unlock(&lock);return unavailable;
    }
    dispatch_queue_t queue=dispatch_queue_create("com.plj110.microphone.status",NULL);
    if(!queue){pthread_mutex_unlock(&lock);return unavailable;}
    control_timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,queue);
    if(!control_timer){dispatch_release(queue);pthread_mutex_unlock(&lock);return unavailable;}
    ticks_per_frame=1e9*t.denom/t.numer/PLJ110_MIC_RATE;host=h;
    ready=probe_ready();
    notices.listed=ready; /* initial enumeration is performed by the host */
    fprintf(stderr,"PLJ110 MIC HAL: Codec/imic hardware=%s; no fake input device\n",ready?"ready":"unavailable");
    dispatch_source_set_event_handler_f(control_timer,refresh_control_state);
    dispatch_source_set_timer(control_timer,dispatch_time(DISPATCH_TIME_NOW,500*NSEC_PER_MSEC),
        500*NSEC_PER_MSEC,50*NSEC_PER_MSEC);
    pthread_mutex_unlock(&lock);
    dispatch_resume(control_timer);dispatch_release(queue);
    return 0;
}
static OSStatus create(__unused AudioServerPlugInDriverRef d,__unused CFDictionaryRef p,
    __unused const AudioServerPlugInClientInfo *c,__unused AudioObjectID *o){return 'unop';}
static OSStatus destroy(__unused AudioServerPlugInDriverRef d,__unused AudioObjectID o){return 'unop';}
static struct client *find_client(UInt32 id)
{
    for(unsigned i=0;i<MAX_CLIENTS;i++)if(clients[i].used && clients[i].id==id)return &clients[i];
    return NULL;
}
static OSStatus add_client(__unused AudioServerPlugInDriverRef d,AudioObjectID o,const AudioServerPlugInClientInfo *c)
{
    if(o!=CODEC || !c)return bad_object;
    pthread_mutex_lock(&lock);OSStatus e=0;
    if(!find_client(c->mClientID)) {
        struct client *slot=NULL;
        for(unsigned i=0;i<MAX_CLIENTS;i++)if(!clients[i].used){slot=&clients[i];break;}
        if(slot)*slot=(struct client){.id=c->mClientID,.used=true};else e=unavailable;
    }
    pthread_mutex_unlock(&lock);return e;
}
static OSStatus stop_device(void)
{
    if(mic<0)return stop_failed?unavailable:0;
    struct plj110_mic_status before={0},after={0};
    bool baseline=ioctl(mic,PLJ110_MIC_GET_STATUS,&before)==0 && before.version==1;
    bool stopped=ioctl(mic,PLJ110_MIC_STOP)==0;
    bool confirmed=stopped && ioctl(mic,PLJ110_MIC_GET_STATUS,&after)==0 && after.version==1 &&
        baseline && after.generation==before.generation+1 &&
        !(after.flags&PLJ110_MIC_RUNNING) && !after.queued_frames &&
        !((after.flags&PLJ110_MIC_FAULT) && !(before.flags&PLJ110_MIC_FAULT));
    if(!confirmed) {
        /* Keep the control fd for a later StopIO. Never replace it with a
         * new recording after an unacknowledged drain/resource restore. */
        stop_failed=io_fault=true;ready=false;cycle_valid=clock_valid=false;
        memset(cycle_pcm,0,sizeof(cycle_pcm));++seed;
        return unavailable;
    }
    /* A spent cold one-shot budget and a fault cannot remain DeviceIsAlive
     * merely because the last HAL refcount reached zero. */
    if(after.flags&PLJ110_MIC_FAULT)io_fault=true;
    ready=!io_fault && backend_ready(&after);
    int fd=mic;mic=-1;stop_failed=false;
    if(close(fd)<0){io_fault=true;ready=false;return unavailable;}
    return 0;
}
static OSStatus stop_client(struct client *c)
{
    if(c->running) {
        c->running=false;
        if(--running==0) {
            memset(cycle_pcm,0,sizeof(cycle_pcm));cycle_valid=clock_valid=false;
            ++seed;
            fprintf(stderr,"PLJ110 MIC: peak=%u frames=%llu underrun=%llu (Codec stop)\n",peak,received,underrun);
        }
    }
    /* A prior failed StopIO must not become success just because this
     * client's running bit and the HAL user count were already cleared. */
    return !running?stop_device():0;
}
/* Enter with lock held, return unlocked. A change to ready adds/removes
 * the entire Codec subtree. The host enumerates a newly listed device;
 * after removal neither CODEC nor INPUT is a valid notification target.
 * Only a running edge on an existing device is a child notification. */
static void publish_control_and_unlock(void)
{
    bool active=ready && running && !io_fault && !stop_failed;
    if(ready!=notices.listed) {
        notices.listed=ready;
        notices.pending=NoticeList;
        notices.attempts=4;
    } else if(active!=notices.active) {
        if(notices.pending!=NoticeList)notices.pending=NoticeRunning;
        notices.attempts=4;
    }
    notices.active=active;
    if(!host || notices.sending || !notices.pending || !notices.attempts) {
        pthread_mutex_unlock(&lock);return;
    }
    unsigned kind=notices.pending;
    notices.pending=NoticeNone;
    notices.sending=true;
    --notices.attempts;
    pthread_mutex_unlock(&lock);
    const AudioObjectPropertyAddress plugin[]={
        {kAudioPlugInPropertyDeviceList,kAudioObjectPropertyScopeGlobal,0},
        {kAudioObjectPropertyOwnedObjects,kAudioObjectPropertyScopeGlobal,0}};
    const AudioObjectPropertyAddress device={kAudioDevicePropertyDeviceIsRunning,kAudioObjectPropertyScopeGlobal,0};
    OSStatus e=kind==NoticeList ? host->PropertiesChanged(host,PLUGIN,2,plugin)
                                : host->PropertiesChanged(host,CODEC,1,&device);
    /* The existing status timer can retry a refusal three times. A newer
     * list edge always supersedes a running notice, even on reentry. */
    pthread_mutex_lock(&lock);
    notices.sending=false;
    if(e && (kind==NoticeList || notices.pending==NoticeNone))notices.pending=kind;
    pthread_mutex_unlock(&lock);
}
static void refresh_control_state(__unused void *context)
{
    /* GET_STATUS_NOWAIT is a cached kernel snapshot. No POWER/CALIBRATE/
     * DIGITAL_L/START/STOP/read, no automatic retry of any hardware action.
     * Skip a busy HAL/PCM lock; transient contention must not withdraw a
     * qualified device or resurrect a latched IO/STOP fault. */
    if(pthread_mutex_trylock(&lock))return;
    if(running && mic>=0 && ready && !io_fault && !stop_failed) {
        struct plj110_mic_status s;
        (void)stream_status(&s); /* same producer freshness/generation/drop gate as IO */
    } else if(!running && mic<0 && !io_fault && !stop_failed) {
        struct plj110_mic_status s;int e=cached_status(&s);
        if(e!=EAGAIN && e!=EINTR)
            ready=!e && backend_ready(&s) && !(s.flags&PLJ110_MIC_RUNNING);
    }
    /* A fault latched by the real-time callback is published here. */
    publish_control_and_unlock();
}
static OSStatus remove_client(__unused AudioServerPlugInDriverRef d,AudioObjectID o,const AudioServerPlugInClientInfo *c)
{
    if(o!=CODEC || !c)return bad_object;
    pthread_mutex_lock(&lock);struct client *slot=find_client(c->mClientID);
    OSStatus e=slot?stop_client(slot):0;
    if(slot)memset(slot,0,sizeof(*slot));
    publish_control_and_unlock();return e;
}
static OSStatus configuration(__unused AudioServerPlugInDriverRef d,AudioObjectID o,
    __unused UInt64 action,__unused void *info){return o==CODEC?0:bad_object;}

struct value {UInt32 size;bool exists,string;union {UInt32 words[4];Float64 number;CFTypeRef str;
    AudioValueRange range;AudioStreamBasicDescription format;AudioStreamRangedDescription ranged;
    AudioBufferList buffers;AudioChannelLayout layout;AudioServerPlugInCustomPropertyInfo custom;} data;};
static CFDictionaryRef codec_mccs_dict(void)
{
    static CFDictionaryRef dict=NULL;
    if(!dict) {
        SInt32 ch=PLJ110MicHalChannels;
        CFStringRef k=CFSTR("MaxInputChannelCount");
        CFNumberRef n=CFNumberCreate(kCFAllocatorDefault,kCFNumberSInt32Type,&ch);
        if(n) {
            dict=CFDictionaryCreate(kCFAllocatorDefault,(const void **)&k,(const void **)&n,1,
                &kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
            CFRelease(n);
        }
    }
    return dict;
}
static struct value property(AudioObjectID o,const AudioObjectPropertyAddress *a,UInt32 qsize,const void *q)
{
    struct value v={0};if(!a)return v;
    if(o<PLUGIN || o>SOURCE)return v;
    if(a->mElement)return v;
    UInt32 scope=a->mScope,s=a->mSelector;
    if(scope!=kAudioObjectPropertyScopeGlobal && scope!=kAudioObjectPropertyScopeInput && scope!=kAudioObjectPropertyScopeOutput)return v;
#define WORD(x) do {v.exists=true;v.size=4;v.data.words[0]=(x);} while(0)
#define EMPTY() do {v.exists=true;v.size=0;} while(0)
#define STR(x) do {v.exists=v.string=true;v.size=sizeof(CFStringRef);v.data.str=(x);} while(0)
#define NUMBER(x) do {v.exists=true;v.size=sizeof(Float64);v.data.number=(x);} while(0)
    /* UniXNU-sheng i525 admission precedent: queried empty lists must not
     * return unknown-property. These describe no custom properties, clock
     * devices or taps; they neither synthesize input nor bypass READY. */
    if(s==kAudioObjectPropertyCustomPropertyInfoList) {
        if(o==CODEC) {
            v.exists=true;v.size=sizeof(AudioServerPlugInCustomPropertyInfo);
            v.data.custom=(AudioServerPlugInCustomPropertyInfo){
                'MCCs',kAudioServerPlugInCustomPropertyDataTypeCFPropertyList,kAudioServerPlugInCustomPropertyDataTypeNone};
            return v;
        }
        EMPTY();return v;
    }
    if(o==INPUT && s=='taps') {
        EMPTY();return v;
    }
    if(s==kAudioObjectPropertyBaseClass){WORD(o==SOURCE?kAudioSelectorControlClassID:kAudioObjectClassID);return v;}
    if(s==kAudioObjectPropertyClass){WORD(o==PLUGIN?kAudioPlugInClassID:o==CODEC?kAudioDeviceClassID:o==INPUT?kAudioStreamClassID:kAudioDataSourceControlClassID);return v;}
    if(s==kAudioObjectPropertyOwner){WORD(o==PLUGIN?0:o==CODEC?PLUGIN:CODEC);return v;}
    if(s==kAudioObjectPropertyManufacturer){STR(CFSTR("PLJ110"));return v;}
    if(s==kAudioObjectPropertyName){STR(o==PLUGIN?CFSTR("PLJ110Microphone"):o==CODEC?CFSTR("Codec"):o==INPUT?CFSTR("Internal Microphone"):CFSTR("Input Source"));return v;}
    if(o==PLUGIN) {
        switch(s) {
        case kAudioObjectPropertyOwnedObjects:case kAudioPlugInPropertyDeviceList:
            if(ready)WORD(CODEC);else EMPTY();break;
        case kAudioPlugInPropertyTranslateUIDToDevice:
            WORD(0);
            if(qsize==sizeof(CFStringRef) && q && *(CFStringRef const *)q)
                WORD(ready && CFEqual(*(CFStringRef const *)q,CFSTR("Codec"))?CODEC:0);
            break;
        case kAudioPlugInPropertyBoxList:case kAudioPlugInPropertyClockDeviceList:EMPTY();break;
        case kAudioPlugInPropertyTranslateUIDToBox:WORD(0);break;
        case kAudioPlugInPropertyTranslateUIDToClockDevice:WORD(0);break;
        case kAudioPlugInPropertyResourceBundle:STR(CFSTR(""));break;
        }
    } else if(o==CODEC) {
        bool input=scope!=kAudioObjectPropertyScopeOutput;
        switch(s) {
        case kAudioObjectPropertyOwnedObjects:
            EMPTY();if(input){v.size=8;v.data.words[0]=INPUT;v.data.words[1]=SOURCE;}break;
        case kAudioDevicePropertyStreams:if(input)WORD(INPUT);else EMPTY();break;
        case kAudioObjectPropertyControlList:if(input)WORD(SOURCE);else EMPTY();break;
        case kAudioDevicePropertyDeviceUID:STR(CFSTR("Codec"));break;
        case kAudioDevicePropertyModelUID:STR(CFSTR("Codec"));break;
        case kAudioDevicePropertyTransportType:WORD('bltn');break;
        case kAudioDevicePropertyRelatedDevices:WORD(CODEC);break;
        case kAudioDevicePropertyClockDomain:WORD(1);break;
        case PLJ110FrameSize:
            if(plj110_frame_address(a))WORD(__atomic_load_n(&codec_frames,__ATOMIC_ACQUIRE));
            break;
        case PLJ110FrameRange:
            if(plj110_frame_address(a)){
                v.exists=true;v.size=sizeof(AudioValueRange);
                v.data.range=(AudioValueRange){PLJ110MinFrames,PLJ110MaxFrames};
            }
            break;
        case kAudioDevicePropertyDeviceIsAlive:WORD(ready);break;
        case kAudioDevicePropertyDeviceIsRunning:WORD(running!=0 && !io_fault && !stop_failed);break;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:WORD(input && ready);break;
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:WORD(0);break;
        case kAudioDevicePropertyLatency:WORD(256);break;
        case kAudioDevicePropertySafetyOffset:WORD(256);break;
        case kAudioDevicePropertyZeroTimeStampPeriod:WORD(PLJ110MicZeroPeriod);break;
        case kAudioDevicePropertyIsHidden:WORD(0);break;
        case kAudioDevicePropertyNominalSampleRate:NUMBER(PLJ110_MIC_RATE);break;
        case kAudioDevicePropertyAvailableNominalSampleRates:
            v.exists=true;v.size=sizeof(AudioValueRange);v.data.range=(AudioValueRange){PLJ110_MIC_RATE,PLJ110_MIC_RATE};break;
        /* HAL/VirtualAudio derive the device input channel count from the
         * stream configuration, not the stream format. Without it Codec
         * reported 0 input channels: the record route failed with
         * translatedSubPorts > GetMaximumNumberOfInputChannels, the
         * session input channel count stayed 0, BWAudioSourceNode set a
         * 0-channel pull format (-10868) and CMCapture tore the whole
         * graph down right after the first displayed preview frame
         * (2026-12-17, exactly 4 frames per stream). */
        case PLJ110StreamConfiguration: /* 'slay', AudioHardware.h is macOS-only */
            v.exists=true;v.size=sizeof(AudioBufferList);
            v.data.buffers.mNumberBuffers=input?1:0;
            if(input) {
                v.data.buffers.mBuffers[0].mNumberChannels=PLJ110MicHalChannels;
                v.data.buffers.mBuffers[0].mDataByteSize=0;
                v.data.buffers.mBuffers[0].mData=NULL;
            }
            break;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            if(input){v.exists=true;v.size=8;v.data.words[0]=1;v.data.words[1]=2;}
            break;
        case 'ssrc': /* kAudioDevicePropertyDataSource */
            if(input)WORD(MIC_SOURCE);
            break;
        case 'ssra': /* kAudioDevicePropertyDataSources */
            if(input)WORD(MIC_SOURCE);
            break;
        case 'MCCs':
            if(scope==kAudioObjectPropertyScopeGlobal && codec_mccs_dict()) {
                v.exists=v.string=true;v.size=sizeof(CFDictionaryRef);v.data.str=codec_mccs_dict();
            }
            break;
        case kAudioDevicePropertyPreferredChannelLayout:
            if(input){
                v.exists=true;
                v.size=(UInt32)offsetof(AudioChannelLayout,mChannelDescriptions);
                v.data.layout.mChannelLayoutTag=kAudioChannelLayoutTag_DiscreteInOrder|PLJ110MicHalChannels;
            }
            break;
        }
    } else if(o==INPUT) {
        switch(s) {
        case kAudioObjectPropertyOwnedObjects:EMPTY();break;
        case kAudioStreamPropertyIsActive:WORD(ready);break;
        case kAudioStreamPropertyDirection:WORD(1);break;
        case kAudioStreamPropertyTerminalType:WORD(kAudioStreamTerminalTypeMicrophone);break;
        case kAudioStreamPropertyStartingChannel:WORD(1);break;
        case kAudioStreamPropertyLatency:WORD(0);break;
        case kAudioStreamPropertyVirtualFormat:case kAudioStreamPropertyPhysicalFormat:
            v.exists=true;v.size=sizeof(AudioStreamBasicDescription);v.data.format=pcm_format();break;
        case kAudioStreamPropertyAvailableVirtualFormats:case kAudioStreamPropertyAvailablePhysicalFormats:
            v.exists=true;v.size=sizeof(AudioStreamRangedDescription);
            v.data.ranged=(AudioStreamRangedDescription){pcm_format(),{PLJ110_MIC_RATE,PLJ110_MIC_RATE}};break;
        }
    } else {
        switch(s) {
        case kAudioObjectPropertyOwnedObjects:EMPTY();break;
        case kAudioControlPropertyScope:WORD(kAudioObjectPropertyScopeInput);break;
        case kAudioControlPropertyElement:WORD(0);break;
        case kAudioSelectorControlPropertyCurrentItem:case kAudioSelectorControlPropertyAvailableItems:WORD(MIC_SOURCE);break;
        case kAudioSelectorControlPropertyItemName:case kAudioSelectorControlPropertyItemKind:
            if(qsize==4 && q && *(const UInt32 *)q==MIC_SOURCE) {
                if(s==kAudioSelectorControlPropertyItemName)STR(CFSTR("Internal Microphone"));else WORD('micr');
            }break;
        }
    }
#undef WORD
#undef STR
#undef EMPTY
#undef NUMBER
    return v;
}
static Boolean has_property(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused pid_t p,const AudioObjectPropertyAddress *a)
{
    /* Selector-item metadata exists independently of its required qualifier. */
    if(o==SOURCE && a && !a->mElement &&
       (a->mSelector==kAudioSelectorControlPropertyItemName || a->mSelector==kAudioSelectorControlPropertyItemKind))return true;
    pthread_mutex_lock(&lock);bool yes=property(o,a,0,NULL).exists;pthread_mutex_unlock(&lock);return yes;
}
static Boolean settable(AudioObjectID o,const AudioObjectPropertyAddress *a)
{
    return a && !a->mElement && ((o==SOURCE && a->mSelector==kAudioSelectorControlPropertyCurrentItem) ||
        (o==CODEC && a->mSelector==PLJ110FrameSize && plj110_frame_address(a)) ||
        (o==CODEC && a->mSelector=='ssrc' && a->mScope!=kAudioObjectPropertyScopeOutput) ||
        (o==CODEC && a->mSelector==kAudioDevicePropertyNominalSampleRate) ||
        (o==INPUT && (a->mSelector==kAudioStreamPropertyVirtualFormat || a->mSelector==kAudioStreamPropertyPhysicalFormat)));
}
static OSStatus is_settable(AudioServerPlugInDriverRef d,AudioObjectID o,pid_t p,const AudioObjectPropertyAddress *a,Boolean *out)
{
    if(!out)return '!siz';if(!has_property(d,o,p,a))return 'who?';*out=settable(o,a);return 0;
}
static OSStatus get_size(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused pid_t p,
    const AudioObjectPropertyAddress *a,UInt32 n,const void *q,UInt32 *out)
{
    if(!out)return '!siz';pthread_mutex_lock(&lock);struct value v=property(o,a,n,q);pthread_mutex_unlock(&lock);
    if(!v.exists)return 'who?';*out=v.size;return 0;
}
static OSStatus get_data(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused pid_t p,
    const AudioObjectPropertyAddress *a,UInt32 n,const void *q,UInt32 size,UInt32 *out,void *data)
{
    if(!out)return '!siz';*out=0;
    pthread_mutex_lock(&lock);struct value v=property(o,a,n,q);pthread_mutex_unlock(&lock);
    if(!v.exists)return 'who?';if(size<v.size || (v.size && !data))return '!siz';
    if(v.string)CFRetain(v.data.str);if(v.size)memcpy(data,&v.data,v.size);*out=v.size;return 0;
}
static OSStatus set_data(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused pid_t p,
    const AudioObjectPropertyAddress *a,__unused UInt32 n,__unused const void *q,UInt32 size,const void *data)
{
    if(!settable(o,a))return 'who?';if(!data)return '!siz';
    if(o==CODEC && a->mSelector==PLJ110FrameSize)return plj110_set_frames(&codec_frames,size,data);
    if(o==CODEC && a->mSelector=='ssrc')return size==4?0:'!dat';
    if(o==SOURCE)return size==4?0:'!dat';
    if(o==CODEC)return size==sizeof(Float64) && *(const Float64 *)data==PLJ110_MIC_RATE?0:'!dat';
    if(size!=sizeof(AudioStreamBasicDescription))return '!siz';
    const AudioStreamBasicDescription *f=data,expected=pcm_format();
    return f->mSampleRate==expected.mSampleRate && f->mFormatID==expected.mFormatID &&
        f->mFormatFlags==expected.mFormatFlags && f->mBytesPerPacket==expected.mBytesPerPacket &&
        f->mFramesPerPacket==expected.mFramesPerPacket && f->mBytesPerFrame==expected.mBytesPerFrame &&
        f->mChannelsPerFrame==expected.mChannelsPerFrame && f->mBitsPerChannel==expected.mBitsPerChannel?0:'!dat';
}
static OSStatus start_io(__unused AudioServerPlugInDriverRef d,AudioObjectID o,UInt32 id)
{
    if(o!=CODEC)return bad_object;
    pthread_mutex_lock(&lock);struct client *c=find_client(id);OSStatus e=0;
    if(!c)e=bad_object;
    else if(stop_failed || io_fault || (mic>=0 && !running))e=unavailable;
    else if(running) {
        /* Existing users do not authorize a new client after kernel fault.
         * Inspect the authoritative stream/generation, not just a refcount. */
        struct plj110_mic_status s={0};
        if(mic<0 || ioctl(mic,PLJ110_MIC_GET_STATUS,&s)<0 || s.version!=1 ||
           (s.flags&(PLJ110_MIC_RUNNING|PLJ110_MIC_READY|PLJ110_MIC_FAULT))!=(PLJ110_MIC_RUNNING|PLJ110_MIC_READY) ||
           s.generation!=capture_generation || s.dropped_frames) {e=stream_fault();}
        else if(!c->running){c->running=true;++running;}
    }
    else if(!c->running) {
        if(!running) {
            /* Reprobe is authoritative, including a backend published after
             * Initialize. Never leave ready false after a qualified START. */
            ready=probe_ready();
            if(!ready)e=unavailable;
            else {
                mic=open(PLJ110_MIC_DEVICE,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
                struct plj110_mic_config config={.version=1,.rate=PLJ110_MIC_RATE,.channels=1,.sample_bits=16,.source=PLJ110_MIC_SOURCE_INTERNAL};
                int start_errno=mic<0?errno:(ioctl(mic,PLJ110_MIC_START,&config)<0?errno:0);
                if(mic<0 || start_errno) {
                    /* The exclusive fd can become busy between a clean
                     * status probe and open; START may also lose the shared
                     * speaker lease. Neither EBUSY permanently faults input.
                     * Require a new probe and explicit StartIO in both cases. */
                    bool busy=start_errno==EBUSY;
                    fprintf(stderr,"PLJ110 MIC HAL: START -> %d%s\n",start_errno,busy?" (busy, retry allowed)":"");
                    if(!busy)io_fault=true;
                    ready=false;
                    if(mic>=0)(void)stop_device();
                    e=unavailable;
                } else {
                    struct plj110_mic_status s={0};
                    if(ioctl(mic,PLJ110_MIC_GET_STATUS,&s)<0 || s.version!=1 ||
                       (s.flags&(PLJ110_MIC_RUNNING|PLJ110_MIC_READY|PLJ110_MIC_FAULT))!=(PLJ110_MIC_RUNNING|PLJ110_MIC_READY) ||
                       s.read_contract!=PLJ110_MIC_READ_EXACT_NONBLOCK || s.max_read_frames<MAX_IO_FRAMES ||
                       s.read_frames || s.dropped_frames || s.last_errno) {
                        io_fault=true;ready=false;(void)stop_device();e=unavailable;
                    } else {capture_generation=s.generation;start_host=mach_absolute_time();anchor=0;
                        ++seed;received=underrun=0;peak=0;cycle_valid=clock_valid=false;}
                }
            }
        }
        if(!e){c->running=true;++running;}
    }
    publish_control_and_unlock();
    return e;
}
static OSStatus stop_io(__unused AudioServerPlugInDriverRef d,AudioObjectID o,UInt32 id)
{
    if(o!=CODEC)return bad_object;
    pthread_mutex_lock(&lock);struct client *c=find_client(id);
    OSStatus e=c?stop_client(c):bad_object;publish_control_and_unlock();
    return e;
}
static OSStatus timestamp(__unused AudioServerPlugInDriverRef d,AudioObjectID o,UInt32 id,
    Float64 *sample,UInt64 *time,UInt64 *out_seed)
{
    if(o!=CODEC || !sample || !time || !out_seed)return bad_object;
    if(pthread_mutex_trylock(&lock))return unavailable;
    struct client *c=find_client(id);struct plj110_mic_status s;
    OSStatus e=c && c->running?stream_status(&s):unavailable;
    if(!e) {
        /* No first-data success and no wall-clock-only frame advancement.
         * Backend host time is its real delivered block's estimate, not a
         * measured hardware clock. Use nominal 48k interpolation only after
         * that evidence and clamp the timeline to produced PCM frames. */
        if(!s.captured_frames)e=unavailable;
        else {
            if(!clock_valid) {
                long double span=(long double)(s.captured_frames-1)*ticks_per_frame;
                if(span>=(long double)s.last_host_time)e=stream_fault();
                else {anchor=s.last_host_time-(UInt64)span;clock_valid=true;}
            }
            if(!e) {
                Float64 frame=(Float64)(((s.captured_frames-1)/PLJ110MicZeroPeriod)*PLJ110MicZeroPeriod);
                long double offset=(long double)frame*ticks_per_frame;
                if(offset>(long double)(UINT64_MAX-anchor))e=stream_fault();
                else {*sample=frame;*time=anchor+(UInt64)offset;*out_seed=seed;}
            }
        }
    }
    pthread_mutex_unlock(&lock);return e;
}
static OSStatus will_io(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused UInt32 id,
    UInt32 operation,Boolean *will,Boolean *in_place)
{
    if(o!=CODEC || !will || !in_place)return bad_object;
    *will=operation==kAudioServerPlugInIOOperationReadInput;*in_place=true;return 0;
}
static OSStatus begin_end(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused UInt32 id,
    __unused UInt32 operation,__unused UInt32 frames,__unused const AudioServerPlugInIOCycleInfo *cycle)
{return o==CODEC?0:bad_object;}
static void mic_expand_channels(int16_t *dst,const int16_t *mono,UInt32 frames)
{
    for(UInt32 i=0;i<frames;i++) {
        int16_t sample=mono[i];
        for(unsigned ch=0;ch<PLJ110MicHalChannels;ch++)dst[i*PLJ110MicHalChannels+ch]=sample;
    }
}
static OSStatus do_io(__unused AudioServerPlugInDriverRef d,AudioObjectID o,AudioObjectID stream,UInt32 id,
    UInt32 operation,UInt32 frames,const AudioServerPlugInIOCycleInfo *cycle,void *buffer,__unused void *secondary)
{
    if(o!=CODEC || stream!=INPUT || operation!=kAudioServerPlugInIOOperationReadInput)return bad_object;
    if(frames>MAX_IO_FRAMES || (!buffer && frames))return '!siz';
    if(!frames)return 0;
    const size_t out_bytes=(size_t)frames*2*PLJ110MicHalChannels;
    /* Failed/underflow cycles return an error, never successful padded PCM.
     * Never allocate, log, sleep,
     * wait on a mutex, or conceal a permanent hardware error in the IO path. */
    memset(buffer,0,out_bytes);
    if(pthread_mutex_trylock(&lock))return unavailable;
    struct client *c=find_client(id);OSStatus e=0;
    if(!c || !c->running || mic<0 || !ready || io_fault || stop_failed) {
        pthread_mutex_unlock(&lock);return unavailable;
    }
    bool timed=cycle && (cycle->mInputTime.mFlags&kAudioTimeStampSampleTimeValid) &&
        isfinite(cycle->mInputTime.mSampleTime) && cycle->mInputTime.mSampleTime>=0 &&
        cycle->mInputTime.mSampleTime<=9007199254740991.0 &&
        floor(cycle->mInputTime.mSampleTime)==cycle->mInputTime.mSampleTime;
    if(!timed){pthread_mutex_unlock(&lock);return '!dat';}
    struct plj110_mic_status before,after;
    e=stream_status(&before);
    if(e){pthread_mutex_unlock(&lock);return e;}
    if(c && c->running && ready && !io_fault && !stop_failed && timed && cycle_valid && cycle_seed==seed && cycle_frames==frames &&
       cycle_sample==cycle->mInputTime.mSampleTime) {
        /* Multiple HAL clients asking for the same input cycle must hear
         * the same samples, not advance the physical microphone twice. */
        mic_expand_channels(buffer,cycle_pcm,frames);pthread_mutex_unlock(&lock);return 0;
    }
    if(cycle_valid && cycle->mInputTime.mSampleTime<cycle_sample+cycle_frames) {
        /* Reject an old/overlapping cycle or same start with a new length;
         * never consume fresh PCM in response to a replayed input cycle. */
        pthread_mutex_unlock(&lock);return '!dat';
    }
    /* The qualified kernel checks/dequeues the entire request atomically.
     * EAGAIN consumes no samples: retry the same cycle, without inserting
     * silence or advancing a fan-out cache. A short read violates contract. */
    int16_t mono[MAX_IO_FRAMES];
    ssize_t n=read(mic,mono,(size_t)frames*2);
    if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) {
        underrun+=frames;pthread_mutex_unlock(&lock);return unavailable;
    }
    if(n==(ssize_t)frames*2){received+=frames;
        for(UInt32 i=0;i<frames;i++){int v=mono[i];unsigned a=(unsigned)(v<0?-v:v);if(a>peak)peak=a;}}
    else e=stream_fault();
    /* A dequeue of stale backlog is not producer progress. Recheck actual
     * kernel generation/drops/producer host time after all nonblocking reads
     * and before publishing a new fan-out cache. */
    if(!e)e=stream_status(&after);
    /* A transient NOWAIT collision after a successful read cannot undo
     * the dequeue. Retain it privately for a same-cycle retry. Every cache
     * hit must pass stream_status again before copying to the HAL. */
    cycle_valid=!io_fault && ready && !stop_failed && n==(ssize_t)frames*2;
    if(cycle_valid) {
        memcpy(cycle_pcm,mono,(size_t)frames*2);
        cycle_sample=cycle->mInputTime.mSampleTime;
        cycle_seed=seed;cycle_frames=frames;
        if(!e)mic_expand_channels(buffer,mono,frames);
    }
    pthread_mutex_unlock(&lock);return e;
}
static AudioServerPlugInDriverInterface interface={NULL,query,retain_driver,release_driver,initialize,
    create,destroy,add_client,remove_client,configuration,configuration,has_property,is_settable,
    get_size,get_data,set_data,start_io,stop_io,timestamp,will_io,begin_end,do_io,begin_end};
static AudioServerPlugInDriverInterface *driver=&interface;
void *PLJ110Microphone_Create(__unused CFAllocatorRef allocator,CFUUIDRef type)
{return type && CFEqual(type,kAudioServerPlugInTypeUUID)?&driver:NULL;}

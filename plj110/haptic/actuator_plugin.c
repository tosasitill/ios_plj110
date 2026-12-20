/* Native iOS Actuator HAL. Property/COM convention: HakiOS audio_plugin.c
 * and PLJ110Microphone (MIT; LICENSE.hakios). No Apple file patching or UIKit
 * swizzling: The single actuator takes one
 * 48 kHz Float32 stream. AUHapticSynth's SamplerBase rejects integer PCM
 * and interleaved multichannel output. Quantize only at the kernel queue.
 * IO only copies into a bounded queue; all syscalls/notifications are deferred.
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <math.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <os/log.h>
#include "../kernel/src/bsd/dev/plj110_haptic.h"
#include "../audio/hal_frames.h"
/* D93 requests 256 frames. Never advertise more than one kernel packet. */
static UInt32 actuator_frames=192;
_Static_assert(PLJ110_HAPTIC_MAX_FRAMES >= 256, "D93 Actuator buffer must fit");
/* The HAL software clock is not the IO buffer size or a physical FIFO
 * cursor. The SDK requires at least 10923 frames per zero timestamp.
 * 12288 is three whole 4096-frame rings, or exactly 256 ms at 48 kHz. */
enum {PLUGIN=1,ACTUATOR=2,OUTPUT=3,MAX_CLIENTS=64,QUEUE=16,PERIOD=12288};
#define PERIOD_NS 256000000ULL
_Static_assert(PERIOD >= 10923 && PERIOD % PLJ110_HAPTIC_RING == 0, "invalid clock period");
_Static_assert(PERIOD * 1000000000ULL == PERIOD_NS * PLJ110_HAPTIC_INPUT_RATE, "invalid clock rate");
#define LEAD_NS 20000000ULL
struct client {UInt32 id;bool used,running;};
static struct client clients[MAX_CLIENTS];
static struct plj110_haptic_packet queue[QUEUE];
static uint64_t due_at[QUEUE];
static unsigned first,count,running;
static int fd=-1;
static bool ready,fault,stop_failed,dirty,cycle_valid;
static Float64 last_sample;
static mach_timebase_info_data_t clock_base;
static UInt32 last_frames,last_hash;
static uint64_t generation,sequence,anchor,seed=1,last_due;
/* diag32: a fault used to be permanent until mediaserverd restarted; every
 * later StartIO failed and AQMEIO timed out (CMSession hang, mediaserverd
 * killed when Camera re-routed audio). Faults now end with a clean STOP. */
static unsigned late_drops,fault_logs,restarts,full_rejects,expired_at_start;
#define HLOG(...) os_log(OS_LOG_DEFAULT,"PLJ110 HAPTIC HAL: " __VA_ARGS__)
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static AudioServerPlugInHostRef host;
static dispatch_source_t timer;
static atomic_uint refs=1;
static uint64_t now_ns(void)
{mach_timebase_info_data_t t;mach_timebase_info(&t);return (uint64_t)((__uint128_t)mach_absolute_time()*t.numer/t.denom);}
static bool qualified(const struct plj110_haptic_status *s)
{
    return s->version==1 && (s->mode==2 || s->mode==3) && s->input_rate==48000 && s->rtp_rate==12000 &&
        (s->chip_id==0x9371 || s->chip_id==0x9381) &&
        (s->flags&(PLJ110_HAPTIC_READY|PLJ110_HAPTIC_FAULT|PLJ110_HAPTIC_OFF_FAILED))==PLJ110_HAPTIC_READY;
}
static bool discover(bool passive)
{
    /* Probe runs under lock, never in the realtime mix callback. Bounded
     * unified-log evidence distinguishes open, ioctl and unqualified status. */
    static unsigned probes;
    static bool previous_busy;
    int f=open("/dev/plj110-haptic-status",O_RDONLY|O_CLOEXEC);
    struct plj110_haptic_status s={0};
    int open_error=f<0?errno:0;
    /* Do not hold the HAL property mutex waiting for the driver's write
     * and device locks on every idle poll. An explicit StartIO still needs
     * its own fresh status; it never inherits a cached READY. */
    unsigned long cmd=passive?PLJ110_HAPTIC_GET_STATUS_NOWAIT:PLJ110_HAPTIC_GET_STATUS;
    int result=f>=0?ioctl(f,cmd,&s):-1;
    int status_error=f>=0 && result<0?errno:0;
    bool ok=result==0 && qualified(&s);
    if(f>=0)close(f);
    if(probes<4) {
        ++probes;
        HLOG("probe open_errno=%d status_errno=%d mode=%u flags=%x qualified=%d",
             open_error,status_error,s.mode,s.flags,ok);
    }
    /* A single busy poll is inconclusive, not a hot-unplug. Never create
     * readiness from it, and revoke stale readiness at the second miss. */
    bool busy=passive && (status_error==EAGAIN || status_error==EINTR);
    bool retain=busy && !previous_busy && ready;
    previous_busy=busy;
    return ok || retain;
}
static struct client *client(UInt32 id)
{for(unsigned i=0;i<MAX_CLIENTS;i++)if(clients[i].used && clients[i].id==id)return &clients[i];return NULL;}
/* Client intent survives a fault-stop for deferred reopen. It does not
 * make a closed writer live or authorize the old clock during that gap. */
static bool live_io_locked(void)
{return running && fd>=0 && ready && !fault && !stop_failed;}
/* A ready idle endpoint may be selected before StartIO. If clients still
 * expect IO after a fault-stop, wait for the writer to actually reopen. */
static bool output_available_locked(void)
{return ready && !fault && !stop_failed && (!running || fd>=0);}
static void fault_io(const char *why)
{if(!fault){++seed;dirty=true;if(fault_logs<64){fault_logs++;HLOG("fault: %{public}s fd=%d running=%u queued=%u",why,fd,running,count);}}
 fault=true;ready=false;cycle_valid=false;}
static OSStatus stop_device(void)
{
    if(fd<0)return stop_failed?'nope':0;
    struct plj110_haptic_status a={0},b={0};
    bool before=ioctl(fd,PLJ110_HAPTIC_GET_STATUS,&a)==0 && a.version==1;
    bool stopped=ioctl(fd,PLJ110_HAPTIC_STOP)==0;
    bool after=ioctl(fd,PLJ110_HAPTIC_GET_STATUS,&b)==0 && b.version==1;
    if(!before || !stopped || !after || b.generation!=a.generation+1 || b.queued_frames ||
        (b.flags&(PLJ110_HAPTIC_RUNNING|PLJ110_HAPTIC_OFF_FAILED)) || b.hw_state) {
        stop_failed=true;fault_io("STOP not confirmed");return 'nope'; /* retain fd for STOP retry */
    }
    HLOG("stop gen=%llu writes=%llu pending=%u expired=%u full=%u",
         (unsigned long long)generation,(unsigned long long)sequence,count,
         late_drops-expired_at_start,full_rejects);
    int old=fd;fd=-1;stop_failed=false;first=count=0;cycle_valid=false;
    memset(queue,0,sizeof(queue));
    if(close(old)<0){fault_io("close");return 'nope';}
    if(fault){fault=false;++seed;dirty=true;HLOG("fault cleared after clean STOP gen=%llu",(unsigned long long)b.generation);}
    ready=qualified(&b);return 0;
}
enum {NoticeList=1,NoticeDevice=2,NoticeRoute=4,NoticeStream=8};
static unsigned changed_notices;
/* Caller holds lock; the timer alone delivers/retries across the host ABI. */
static void note_change(bool availability_changed)
{
    changed_notices|=NoticeList|NoticeDevice;
    if(availability_changed)changed_notices|=NoticeRoute|NoticeStream;
}
static void notify(unsigned changed)
{
    static unsigned pending,remaining,wait;
    if(!host)return;
    if(changed){pending|=changed;remaining=4;wait=0;}
    if(!pending || !remaining)return;
    if(wait){--wait;return;}
    --remaining;wait=499; /* timer runs every 1 ms; at most 3 retries */
    AudioObjectPropertyAddress p[]={
        {kAudioPlugInPropertyDeviceList,kAudioObjectPropertyScopeGlobal,0},
        {kAudioObjectPropertyOwnedObjects,kAudioObjectPropertyScopeGlobal,0}};
    AudioObjectPropertyAddress d[]={
        {kAudioDevicePropertyDeviceIsAlive,kAudioObjectPropertyScopeGlobal,0},
        {kAudioDevicePropertyDeviceIsRunning,kAudioObjectPropertyScopeGlobal,0},
        {kAudioDevicePropertyDeviceCanBeDefaultDevice,kAudioObjectPropertyScopeOutput,0},
        {kAudioDevicePropertyDeviceCanBeDefaultSystemDevice,kAudioObjectPropertyScopeOutput,0}};
    AudioObjectPropertyAddress stream={kAudioStreamPropertyIsActive,kAudioObjectPropertyScopeGlobal,0};
    if((pending&NoticeList) && !host->PropertiesChanged(host,PLUGIN,2,p))
        pending&=~NoticeList;
    if((pending&NoticeDevice) && !host->PropertiesChanged(host,ACTUATOR,pending&NoticeRoute?4:2,d))
        pending&=~(NoticeDevice|NoticeRoute);
    if((pending&NoticeStream) && !host->PropertiesChanged(host,OUTPUT,1,&stream))
        pending&=~NoticeStream;
    if(!remaining)pending=0;
}
static OSStatus start_device(void)
{
    ready=discover(false);if(!ready){HLOG("start: status device not qualified");return 'nope';}
    fd=open("/dev/plj110-haptic",O_WRONLY|O_NONBLOCK|O_CLOEXEC);
    struct plj110_haptic_start s={.version=1,.conversion=PLJ110_HAPTIC_RETUNE,.intensity=1000,.sharpness=650};
    if(fd<0 || ioctl(fd,PLJ110_HAPTIC_START,&s)<0) {
        int err=errno;HLOG("start: open/START failed fd=%d errno=%d",fd,err);
        if(fd>=0)(void)stop_device();return 'nope';
    }
    struct plj110_haptic_status state;
    if(ioctl(fd,PLJ110_HAPTIC_GET_STATUS,&state)<0 || !qualified(&state) ||
       !(state.flags&PLJ110_HAPTIC_RUNNING) || state.generation!=s.generation) {
        fault_io("start status");(void)stop_device();return 'nope';
    }
    expired_at_start=late_drops;full_rejects=0;
    generation=s.generation;sequence=0;anchor=mach_absolute_time();
    first=count=0;cycle_valid=false;++seed;return 0;
}
/* Both paths hold lock. A delayed dispatch timer must not let expired
 * feedback block a new event. Only completed writes advance sequence. */
static bool discard_expired_head(uint64_t now)
{
    if(!count || now<=due_at[first] || now-due_at[first]<=50000000ULL)return false;
    ++late_drops;
    first=(first+1)%QUEUE;--count;
    return true;
}
static void service(__unused void *context)
{
    static unsigned tick;
    if(pthread_mutex_trylock(&lock))return;
    bool was=ready,available=output_available_locked();
    if(fd>=0 && !fault && running) {
        /* Never retry a partial write: that violates the packet contract.
         * EAGAIN means kernel accepted NOTHING, so retain this exact packet.
         * Long stale queues fault instead of replaying old feedback later. */
        unsigned budget=4;
        while(count && budget--) {
            /* Release LEAD early: the kernel then completes its 20 ms
             * prefill (+ boost startup) by the presentation time instead
             * of starting it there (log 329/330 "delayed"). */
            if(now_ns()+LEAD_NS<due_at[first])break;
            if(discard_expired_head(now_ns()))continue;
            struct plj110_haptic_packet *p=&queue[first];
            size_t bytes=24+(size_t)p->frames*2;
            /* The driver increments its counter only when it commits the
             * whole packet. Expired local entries consume no wire sequence. */
            p->sequence=sequence;
            ssize_t n=write(fd,p,bytes);
            if(n<0 && (errno==EAGAIN || errno==EINTR))break;
            if(n!=(ssize_t)bytes) {
                int err=n<0?errno:0;
                if(fault_logs<64)HLOG("write returned %ld of %lu errno=%d",
                                     (long)n,(unsigned long)bytes,err);
                fault_io(n<0?"write failed":"short write");break;
            }
            ++sequence;
            static unsigned first_writes;
            if(sequence==1 && first_writes<8) {
                ++first_writes;
                HLOG("first complete write frames=%u",p->frames);
            }
            memset(p,0,sizeof(*p));first=(first+1)%QUEUE;--count;
        }
    }
    if(fault && fd>=0 && !stop_failed)(void)stop_device();
    if(++tick%500==0) {
        if(!running && fd<0 && !fault && !stop_failed)ready=discover(true);
        /* Clients still running after a fault-stop: reopen like StartIO. */
        if(running && fd<0 && !fault && !stop_failed && restarts<64) {
            OSStatus r=start_device();restarts++;HLOG("restart after fault: %d",(int)r);dirty=true;
        }
        if(running && fd>=0 && !fault) {
            struct plj110_haptic_status s;
            int result=ioctl(fd,PLJ110_HAPTIC_GET_STATUS_NOWAIT,&s);
            if(result<0 && (errno==EAGAIN || errno==EINTR)){}
            else if(result<0 || !qualified(&s) || !(s.flags&PLJ110_HAPTIC_RUNNING) || s.generation!=generation)fault_io("status check");
        }
    }
    bool changed=dirty || was!=ready;dirty=false;
    bool output_changed=available!=output_available_locked();
    if(changed || output_changed)note_change(output_changed);
    unsigned notices=changed_notices;changed_notices=0;
    pthread_mutex_unlock(&lock);notify(notices);
}
static ULONG retain_driver(__unused void *d){return atomic_fetch_add(&refs,1)+1;}
static ULONG release_driver(__unused void *d)
{
    /* The singleton and its dispatch timer live for the audio server's
     * lifetime. Releasing an interface must never advertise unloadability. */
    unsigned n=atomic_load(&refs);
    while(n>1 && !atomic_compare_exchange_weak(&refs,&n,n-1)){}
    return n>1?n-1:1;
}
static HRESULT query(void *d,REFIID iid,LPVOID *out)
{
    if(!out)return E_POINTER;*out=NULL;
    CFUUIDRef u=CFUUIDCreateFromUUIDBytes(NULL,iid);
    bool ok=u && (CFEqual(u,IUnknownUUID) || CFEqual(u,kAudioServerPlugInDriverInterfaceUUID));
    if(u)CFRelease(u);if(!ok)return E_NOINTERFACE;retain_driver(d);*out=d;return S_OK;
}
static OSStatus initialize(__unused AudioServerPlugInDriverRef d,AudioServerPlugInHostRef h)
{
    if(!h || !h->PropertiesChanged)return 'nope';pthread_mutex_lock(&lock);
    if(host){OSStatus e=host==h?0:'nope';pthread_mutex_unlock(&lock);return e;}
    mach_timebase_info_data_t t;if(mach_timebase_info(&t)!=KERN_SUCCESS || !t.numer || !t.denom)
        {pthread_mutex_unlock(&lock);return 'nope';}
    dispatch_queue_t q=dispatch_queue_create("com.plj110.haptic.actuator",NULL);
    timer=q?dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,q):NULL;
    if(!timer){if(q)dispatch_release(q);pthread_mutex_unlock(&lock);return 'nope';}
    clock_base=t;host=h;ready=discover(true);
    dispatch_source_set_event_handler_f(timer,service);
    dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_MSEC),NSEC_PER_MSEC,100000);
    bool initial_ready=ready;
    pthread_mutex_unlock(&lock);dispatch_resume(timer);dispatch_release(q);
    HLOG("Actuator initialized qualified=%d",initial_ready);return 0;
}
static OSStatus create(__unused AudioServerPlugInDriverRef d,__unused CFDictionaryRef p,
    __unused const AudioServerPlugInClientInfo *c,__unused AudioObjectID *o){return 'unop';}
static OSStatus destroy(__unused AudioServerPlugInDriverRef d,__unused AudioObjectID o){return 'unop';}
static OSStatus add_client(__unused AudioServerPlugInDriverRef d,AudioObjectID o,const AudioServerPlugInClientInfo *c)
{
    if(o!=ACTUATOR || !c)return '!obj';pthread_mutex_lock(&lock);OSStatus e=0;
    if(!client(c->mClientID)) {
        struct client *slot=NULL;for(unsigned i=0;i<MAX_CLIENTS;i++)if(!clients[i].used){slot=&clients[i];break;}
        if(slot)*slot=(struct client){.id=c->mClientID,.used=true};else e='nope';
    }
    pthread_mutex_unlock(&lock);return e;
}
static OSStatus stop_client(struct client *c)
{if(c->running){c->running=false;if(!--running)++seed;}return running?0:stop_device();}
static OSStatus remove_client(__unused AudioServerPlugInDriverRef d,AudioObjectID o,const AudioServerPlugInClientInfo *c)
{
    if(o!=ACTUATOR || !c)return '!obj';pthread_mutex_lock(&lock);struct client *s=client(c->mClientID);
    bool available=output_available_locked();
    OSStatus e=s?stop_client(s):0;if(s)memset(s,0,sizeof(*s));
    bool changed=available!=output_available_locked();
    note_change(changed);
    pthread_mutex_unlock(&lock);return e;
}
static OSStatus config(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused UInt64 a,__unused void *i)
{return o==ACTUATOR?0:'!obj';}
enum { PLJ110StreamConfiguration = 0x736c6179 }; /* slay; AudioHardware.h is macOS-only */
/* Single-actuator 48 kHz mono Float32 matching d42_actuator_general.dspg
 * (busChannelCounts [[1,1]]) and AUHapticSynth SamplerBase. */
enum { PLJ110ActuatorChannels = 2 };
static AudioStreamBasicDescription format(void)
{return (AudioStreamBasicDescription){48000,kAudioFormatLinearPCM,kAudioFormatFlagIsFloat|kAudioFormatFlagIsPacked,
    4*PLJ110ActuatorChannels,1,4*PLJ110ActuatorChannels,PLJ110ActuatorChannels,32,0};}
struct value {UInt32 size;bool exists,string;union {UInt32 words[2];Float64 number;CFStringRef str;
    AudioValueRange range;AudioStreamBasicDescription pcm;AudioStreamRangedDescription ranged;
    AudioBufferList buffers;AudioChannelLayout layout;} data;};
/* OwnedObjects has an optional, possibly unaligned array of AudioClassIDs.
 * The only owned children here are a device and its output stream. */
static bool wants_class(UInt32 size,const void *classes,AudioClassID child)
{
    if(!size)return true;
    if(!classes || size%sizeof(AudioClassID))return false;
    for(UInt32 pos=0;pos<size;pos+=sizeof(AudioClassID)) {
        AudioClassID c;
        memcpy(&c,(const uint8_t *)classes+pos,sizeof(c));
        if(c==child || c==kAudioObjectClassID || c==kAudioObjectClassIDWildcard)return true;
    }
    return false;
}
static struct value property(AudioObjectID o,const AudioObjectPropertyAddress *a,UInt32 qs,const void *q)
{
    struct value v={0};if(!a || o<PLUGIN || o>OUTPUT || a->mElement)return v;
    UInt32 s=a->mSelector,scope=a->mScope;
    if(scope!=kAudioObjectPropertyScopeGlobal && scope!=kAudioObjectPropertyScopeInput && scope!=kAudioObjectPropertyScopeOutput)return v;
#define WORD(x) do{v.exists=true;v.size=4;v.data.words[0]=(x);}while(0)
#define EMPTY() do{v.exists=true;v.size=0;}while(0)
#define STR(x) do{v.exists=v.string=true;v.size=sizeof(CFStringRef);v.data.str=CFSTR(x);}while(0)
#define NUMBER(x) do{v.exists=true;v.size=8;v.data.number=(x);}while(0)
    if(s==kAudioObjectPropertyCustomPropertyInfoList || (o==OUTPUT && s=='taps')){EMPTY();return v;}
    if(s==kAudioObjectPropertyBaseClass){WORD(kAudioObjectClassID);return v;}
    if(s==kAudioObjectPropertyClass){WORD(o==PLUGIN?kAudioPlugInClassID:o==ACTUATOR?kAudioDeviceClassID:kAudioStreamClassID);return v;}
    if(s==kAudioObjectPropertyOwner){WORD(o==PLUGIN?0:o==ACTUATOR?PLUGIN:ACTUATOR);return v;}
    if(s==kAudioObjectPropertyManufacturer){STR("PLJ110");return v;}
    if(s==kAudioObjectPropertyName){STR("Actuator");return v;}
    if(o==PLUGIN)switch(s) {
        case kAudioObjectPropertyOwnedObjects:case kAudioPlugInPropertyDeviceList:
            if(ready && (s==kAudioPlugInPropertyDeviceList || wants_class(qs,q,kAudioDeviceClassID)))WORD(ACTUATOR);
            else EMPTY();
            break;
        case kAudioPlugInPropertyTranslateUIDToDevice:
            WORD(qs==sizeof(CFStringRef) && q && *(CFStringRef const *)q && ready && CFEqual(*(CFStringRef const *)q,CFSTR("Actuator"))?ACTUATOR:0);break;
        case kAudioPlugInPropertyBoxList:case kAudioPlugInPropertyClockDeviceList:EMPTY();break;
        case kAudioPlugInPropertyTranslateUIDToBox:case kAudioPlugInPropertyTranslateUIDToClockDevice:WORD(0);break;
        case kAudioPlugInPropertyResourceBundle:STR("");break;
    } else if(o==ACTUATOR) {
        bool output=scope!=kAudioObjectPropertyScopeInput;
        switch(s) {
        case kAudioObjectPropertyOwnedObjects:case kAudioDevicePropertyStreams:
            if(output && (s==kAudioDevicePropertyStreams || wants_class(qs,q,kAudioStreamClassID)))WORD(OUTPUT);
            else EMPTY();
            break;
        case kAudioObjectPropertyControlList:EMPTY();break;
        /* HAL/VirtualAudio count channels from the stream configuration,
         * not the stream format (speaker/mic lost their routes that way,
         * 2026-12-17). Actuator is mono out, no input. */
        case PLJ110StreamConfiguration: /* kAudioDevicePropertyStreamConfiguration */
            v.exists=true;v.size=sizeof(AudioBufferList);
            v.data.buffers.mNumberBuffers=output?1:0;
            if(output){v.data.buffers.mBuffers[0].mNumberChannels=PLJ110ActuatorChannels;
                v.data.buffers.mBuffers[0].mDataByteSize=0;
                v.data.buffers.mBuffers[0].mData=NULL;}
            break;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            v.exists=true;v.size=8;v.data.words[0]=1;v.data.words[1]=1;break;
        case kAudioDevicePropertyPreferredChannelLayout:
            v.exists=true;v.size=offsetof(AudioChannelLayout,mChannelDescriptions);
            v.data.layout.mChannelLayoutTag=output?kAudioChannelLayoutTag_Mono:kAudioChannelLayoutTag_UseChannelDescriptions;break;
        case kAudioDevicePropertyDeviceUID:STR("Actuator");break;
        case kAudioDevicePropertyModelUID:STR("Actuator");break; /* HakiOS D22: VirtualAudio keys d22_actuator_general on UID==ModelUID */
        case kAudioDevicePropertyTransportType:WORD(kAudioDeviceTransportTypeBuiltIn);break;
        case kAudioDevicePropertyRelatedDevices:WORD(ACTUATOR);break;
        case kAudioDevicePropertyClockDomain:WORD(1);break;
        case PLJ110FrameSize:
            if(plj110_frame_address(a))WORD(__atomic_load_n(&actuator_frames,__ATOMIC_ACQUIRE));
            break;
        case PLJ110FrameRange:
            if(plj110_frame_address(a)){
                v.exists=true;v.size=sizeof(AudioValueRange);
                v.data.range=(AudioValueRange){PLJ110MinFrames,PLJ110_HAPTIC_MAX_FRAMES};
            }
            break;
        case kAudioDevicePropertyDeviceIsAlive:WORD(ready);break;
        case kAudioDevicePropertyDeviceIsRunning:WORD(live_io_locked());break;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            WORD(output && output_available_locked());break;
        case kAudioDevicePropertyIsHidden:WORD(0);break;
        case kAudioDevicePropertyLatency:WORD(480);break;
        case kAudioDevicePropertySafetyOffset:WORD(240);break;
        case kAudioDevicePropertyZeroTimeStampPeriod:WORD(PERIOD);break;
        case kAudioDevicePropertyNominalSampleRate:NUMBER(48000);break;
        case kAudioDevicePropertyAvailableNominalSampleRates:v.exists=true;v.size=sizeof(AudioValueRange);v.data.range=(AudioValueRange){48000,48000};break;
        }
    } else switch(s) {
        case kAudioObjectPropertyOwnedObjects:EMPTY();break;
        case kAudioStreamPropertyIsActive:WORD(output_available_locked());break;
        case kAudioStreamPropertyDirection:WORD(0);break;
        case kAudioStreamPropertyTerminalType:WORD(kAudioStreamTerminalTypeUnknown);break;
        case kAudioStreamPropertyStartingChannel:WORD(1);break;
        case kAudioStreamPropertyLatency:WORD(0);break;
        case kAudioStreamPropertyVirtualFormat:case kAudioStreamPropertyPhysicalFormat:v.exists=true;v.size=sizeof(AudioStreamBasicDescription);v.data.pcm=format();break;
        case kAudioStreamPropertyAvailableVirtualFormats:case kAudioStreamPropertyAvailablePhysicalFormats:
            v.exists=true;v.size=sizeof(AudioStreamRangedDescription);v.data.ranged=(AudioStreamRangedDescription){format(),{48000,48000}};break;
    }
#undef WORD
#undef EMPTY
#undef STR
#undef NUMBER
    return v;
}
static Boolean has(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused pid_t p,const AudioObjectPropertyAddress *a)
{pthread_mutex_lock(&lock);bool yes=property(o,a,0,NULL).exists;pthread_mutex_unlock(&lock);return yes;}
static bool settable(AudioObjectID o,const AudioObjectPropertyAddress *a)
{return a && !a->mElement && ((o==ACTUATOR && a->mSelector==PLJ110FrameSize && plj110_frame_address(a)) ||
    (o==ACTUATOR && a->mSelector==kAudioDevicePropertyNominalSampleRate) ||
    (o==OUTPUT && (a->mSelector==kAudioStreamPropertyVirtualFormat || a->mSelector==kAudioStreamPropertyPhysicalFormat)));}
static OSStatus is_settable(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused pid_t p,const AudioObjectPropertyAddress *a,Boolean *out)
{if(!out)return '!siz';if(!has(d,o,p,a))return 'who?';*out=settable(o,a);return 0;}
static OSStatus get_size(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused pid_t p,const AudioObjectPropertyAddress *a,UInt32 qs,const void *q,UInt32 *out)
{if(!out)return '!siz';pthread_mutex_lock(&lock);struct value v=property(o,a,qs,q);pthread_mutex_unlock(&lock);if(!v.exists)return 'who?';*out=v.size;return 0;}
static OSStatus get_data(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused pid_t p,const AudioObjectPropertyAddress *a,UInt32 qs,const void *q,UInt32 size,UInt32 *out,void *data)
{if(!out)return '!siz';*out=0;pthread_mutex_lock(&lock);struct value v=property(o,a,qs,q);pthread_mutex_unlock(&lock);
    if(!v.exists)return 'who?';if(size<v.size || (v.size && !data))return '!siz';if(v.string)CFRetain(v.data.str);
    if(v.size)memcpy(data,&v.data,v.size);*out=v.size;return 0;}
static OSStatus set_data(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused pid_t p,const AudioObjectPropertyAddress *a,__unused UInt32 qs,__unused const void *q,UInt32 size,const void *data)
{
    if(!settable(o,a))return 'who?';if(!data)return '!siz';
    if(o==ACTUATOR && a->mSelector==PLJ110FrameSize)
        return plj110_set_frames_bounded(&actuator_frames,size,data,PLJ110_HAPTIC_MAX_FRAMES);
    if(o==ACTUATOR)return size==8 && *(const Float64 *)data==48000?0:'!dat';
    if(size!=sizeof(AudioStreamBasicDescription))return '!siz';
    const AudioStreamBasicDescription *f=data,expected=format();
    return f->mSampleRate==48000 && f->mFormatID==expected.mFormatID && (f->mFormatFlags & ~kAudioFormatFlagIsNonInterleaved)==expected.mFormatFlags &&
        f->mBytesPerPacket==4 && f->mFramesPerPacket==1 && f->mBytesPerFrame==4 && f->mChannelsPerFrame==expected.mChannelsPerFrame && f->mBitsPerChannel==expected.mBitsPerChannel?0:'!dat';
}
static OSStatus start_io(__unused AudioServerPlugInDriverRef d,AudioObjectID o,UInt32 id)
{
    if(o!=ACTUATOR)return '!obj';pthread_mutex_lock(&lock);struct client *c=client(id);OSStatus e=0;
    bool available=output_available_locked();
    if(c && fault && fd<0 && !stop_failed){fault=false;++seed;HLOG("start: stale fault cleared (device stopped)");}
    if(!c)e='!obj';else if(fault || stop_failed || (running && !live_io_locked())) {
        e='nope';HLOG("start refused: fault=%d stop_failed=%d",fault,stop_failed);
    }
    else if(!c->running) {
        if(!running)e=start_device();
        if(!e){c->running=true;++running;}
        HLOG("start client=%u result=%d running=%u gen=%llu",(unsigned)id,(int)e,running,(unsigned long long)generation);
    }
    bool changed=available!=output_available_locked();
    note_change(changed);
    pthread_mutex_unlock(&lock);return e;
}
static OSStatus stop_io(__unused AudioServerPlugInDriverRef d,AudioObjectID o,UInt32 id)
{
    if(o!=ACTUATOR)return '!obj';
    pthread_mutex_lock(&lock);
    bool available=output_available_locked();
    struct client *c=client(id);
    OSStatus e=c?stop_client(c):'!obj';
    bool changed=available!=output_available_locked();
    note_change(changed);
    pthread_mutex_unlock(&lock);return e;
}
static OSStatus timestamp(__unused AudioServerPlugInDriverRef d,AudioObjectID o,UInt32 id,Float64 *sample,UInt64 *time,UInt64 *out_seed)
{
    if(o!=ACTUATOR || !sample || !time || !out_seed)return '!obj';
    if(pthread_mutex_trylock(&lock))return 'nope';struct client *c=client(id);OSStatus e=0;
    const uint64_t now=mach_absolute_time();
    if(!c || !c->running || !live_io_locked() || !clock_base.numer ||
       !clock_base.denom || now<anchor)e='nope';
    else {
        /* Quantize from a fixed anchor, never by repeated rounded additions.
         * Return the first tick at or after the most recent boundary, not a
         * future tick. This is a software clock, not measured playback. */
        const uint64_t scaled=PERIOD_NS*clock_base.denom;
        const uint64_t periods=(uint64_t)((__uint128_t)(now-anchor)*clock_base.numer/scaled);
        const uint64_t ticks=(uint64_t)(((__uint128_t)periods*scaled+
                                        clock_base.numer-1)/clock_base.numer);
        *sample=(Float64)periods*PERIOD;*time=anchor+ticks;*out_seed=seed;
    }
    pthread_mutex_unlock(&lock);return e;
}
static OSStatus will(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused UInt32 id,UInt32 operation,Boolean *out,Boolean *in_place)
{if(o!=ACTUATOR || !out || !in_place)return '!obj';*out=operation==kAudioServerPlugInIOOperationWriteMix;*in_place=true;return 0;}
static OSStatus begin_end(__unused AudioServerPlugInDriverRef d,AudioObjectID o,__unused UInt32 id,__unused UInt32 operation,__unused UInt32 frames,__unused const AudioServerPlugInIOCycleInfo *cycle)
{return o==ACTUATOR?0:'!obj';}
static int16_t actuator_sample(float x)
{
    if (!isfinite(x)) return 0;
    if (x >= 1.0f) return INT16_MAX;
    if (x <= -1.0f) return INT16_MIN;
    return (int16_t)(x * 32768.0f);
}
static OSStatus do_io(__unused AudioServerPlugInDriverRef d,AudioObjectID o,AudioObjectID stream,UInt32 id,UInt32 operation,UInt32 frames,const AudioServerPlugInIOCycleInfo *cycle,void *buffer,__unused void *secondary)
{
    if(o!=ACTUATOR || stream!=OUTPUT || operation!=kAudioServerPlugInIOOperationWriteMix)return '!obj';
    if(frames>PLJ110_HAPTIC_MAX_FRAMES || (!buffer && frames))return '!siz';if(!frames)return 0;
    if(!cycle || !(cycle->mOutputTime.mFlags&kAudioTimeStampSampleTimeValid) ||
       !isfinite(cycle->mOutputTime.mSampleTime) || cycle->mOutputTime.mSampleTime<0 ||
       cycle->mOutputTime.mSampleTime>9007199254740991.0)return '!dat';
    /* Fractional IO-cycle sample times are normal while the HAL tracks the
     * clock (r2193: 2185 '!dat' refusals); floor keeps cycles contiguous. */
    if(pthread_mutex_trylock(&lock))return 'nope';
    struct client *c=client(id);OSStatus e=0;
    if(!c || !c->running || !live_io_locked())e='nope';
    Float64 sample=floor(cycle->mOutputTime.mSampleTime);
    uint32_t hash=2166136261u;const uint8_t *bytes=buffer;
    for(unsigned i=0;i<frames*(4*PLJ110ActuatorChannels);i++)hash=(hash^bytes[i])*16777619u;
    bool duplicate=cycle_valid && sample==last_sample && frames==last_frames && hash==last_hash;
    if(!e && !duplicate) {
        if(cycle_valid && sample+2<last_sample+last_frames)e='!dat'; /* <=2 frames: clock drift */
        else if(count==QUEUE && !discard_expired_head(now_ns())){++full_rejects;e='nope';}
        else {
            /* Preserve scheduled inter-event gaps instead of appending the
             * next tap immediately behind earlier PCM. A valid host time
             * schedules delivery on the software render clock. With no host
             * time, an empty queue means the idle gap already passed in real
             * time; queued unscheduled discontinuities are not accepted. */
            uint64_t due=now_ns();bool timed=(cycle->mOutputTime.mFlags&kAudioTimeStampHostTimeValid)!=0;
            if(timed) {
                mach_timebase_info_data_t t;mach_timebase_info(&t);
                due=(uint64_t)((__uint128_t)cycle->mOutputTime.mHostTime*t.numer/t.denom);
                if(due>now_ns()+100000000ULL)e='!dat';
            }
            if(cycle_valid && sample>last_sample+last_frames && count && !timed)e='!dat';
            if(cycle_valid && timed && due<last_due)e='!dat';
            if(e){pthread_mutex_unlock(&lock);return e;}
            unsigned n=(first+count)%QUEUE;struct plj110_haptic_packet *p=&queue[n];
            p->version=1;p->frames=frames;p->generation=generation;
            const Float32 *in=buffer;
            for(unsigned i=0;i<frames;i++) {
                float s=in[i*PLJ110ActuatorChannels];
                if(PLJ110ActuatorChannels>1)s+=in[i*PLJ110ActuatorChannels+1];
                p->samples[i]=actuator_sample(s);
            }
            due_at[n]=due;++count;
            last_sample=sample;last_frames=frames;last_hash=hash;last_due=due;cycle_valid=true;
        }
    }
    pthread_mutex_unlock(&lock);return e;
}
static AudioServerPlugInDriverInterface interface={NULL,query,retain_driver,release_driver,initialize,
    create,destroy,add_client,remove_client,config,config,has,is_settable,get_size,get_data,set_data,
    start_io,stop_io,timestamp,will,begin_end,do_io,begin_end};
static AudioServerPlugInDriverInterface *driver=&interface;
void *PLJ110Haptic_Create(__unused CFAllocatorRef allocator,CFUUIDRef type)
{
    if(!type || !CFEqual(type,kAudioServerPlugInTypeUUID))return NULL;
    retain_driver(&driver);
    return &driver;
}

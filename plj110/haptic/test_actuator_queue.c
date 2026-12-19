/* Host only: run the real actuator callbacks and deferred queue against a
 * scripted, in-memory endpoint. No hardware access or running dispatch timer. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../kernel/src/bsd/dev/plj110_haptic.h"

enum { STATUS_FD=901, PCM_FD=902, CLIENT_ID=123, FRAMES=256 };
static struct plj110_haptic_status device = {
    .version=1, .flags=PLJ110_HAPTIC_READY, .chip_id=0x9381, .mode=3,
    .input_rate=48000, .rtp_rate=12000
};
static uint64_t expected;
static unsigned attempts, stops;
static int reject,probe_error;
static unsigned blocking_probes,passive_probes;
static ssize_t accepted= -1;
static bool deny_writer, fail_stop;
static int mock_open(const char *path,int flags,...)
{
    if(!strcmp(path,"/dev/plj110-haptic-status")) {
        assert((flags&O_ACCMODE)==O_RDONLY);
        return STATUS_FD;
    }
    assert(!strcmp(path,"/dev/plj110-haptic") && (flags&O_ACCMODE)==O_WRONLY);
    if(deny_writer){errno=EPERM;return -1;}
    return PCM_FD;
}
static int mock_close(int f)
{
    assert(f==STATUS_FD || f==PCM_FD);
    return 0;
}
static int mock_ioctl(int f,unsigned long cmd,...)
{
    va_list ap;
    va_start(ap,cmd);
    if(cmd==PLJ110_HAPTIC_GET_STATUS || cmd==PLJ110_HAPTIC_GET_STATUS_NOWAIT) {
        assert(f==STATUS_FD || f==PCM_FD);
        if(f==STATUS_FD) {
            if(cmd==PLJ110_HAPTIC_GET_STATUS)++blocking_probes;
            else ++passive_probes;
            if(probe_error){va_end(ap);errno=probe_error;return -1;}
        }
        *va_arg(ap,struct plj110_haptic_status *)=device;
    } else if(cmd==PLJ110_HAPTIC_START) {
        assert(f==PCM_FD && device.flags==PLJ110_HAPTIC_READY);
        va_arg(ap,struct plj110_haptic_start *)->generation=++device.generation;
        device.flags|=PLJ110_HAPTIC_RUNNING;
        expected=0;
    } else {
        assert(f==PCM_FD && cmd==PLJ110_HAPTIC_STOP);
        ++stops;
        if(fail_stop){va_end(ap);errno=EIO;return -1;}
        ++device.generation;
        device.flags=PLJ110_HAPTIC_READY;
    }
    va_end(ap);
    return 0;
}
static ssize_t mock_write(int f,const void *buffer,size_t bytes)
{
    const struct plj110_haptic_packet *p=buffer;
    assert(f==PCM_FD && (device.flags&PLJ110_HAPTIC_RUNNING));
    assert(p->version==1 && p->generation==device.generation && p->frames==FRAMES);
    assert(bytes==24+FRAMES*2);
    ++attempts;
    if(p->sequence!=expected) {
        fprintf(stderr,"wire sequence %llu; expected %llu\n",
                (unsigned long long)p->sequence,(unsigned long long)expected);
        exit(1);
    }
    if(reject){errno=reject;return -1;}
    if(accepted>=0)return accepted;
    ++expected;
    return (ssize_t)bytes;
}

/* Keep the test independent of scheduler stalls; an expired entry has due=0. */
static uint64_t mock_ticks=5000000000ULL;
static uint64_t mock_absolute_time(void){return mock_ticks;}
#define mach_absolute_time mock_absolute_time
#define open mock_open
#define close mock_close
#define ioctl mock_ioctl
#define write mock_write
#include "actuator_plugin.c"
#undef mach_absolute_time
#undef open
#undef close
#undef ioctl
#undef write

static void enqueue(AudioServerPlugInDriverRef d,unsigned cycle_index)
{
    AudioServerPlugInIOCycleInfo cycle={0};
    Float32 pcm[FRAMES*PLJ110ActuatorChannels]={0.5f,0.0f,-0.5f,0.0f};
    cycle.mOutputTime.mFlags=kAudioTimeStampSampleTimeValid;
    cycle.mOutputTime.mSampleTime=(double)cycle_index*FRAMES;
    assert((*d)->DoIOOperation(d,ACTUATOR,OUTPUT,CLIENT_ID,kAudioServerPlugInIOOperationWriteMix,
                                FRAMES,&cycle,pcm,NULL)==0);
}
static UInt32 read_word(AudioServerPlugInDriverRef d,AudioObjectPropertySelector sel)
{
    AudioObjectPropertyAddress address={sel,kAudioObjectPropertyScopeGlobal,0};
    UInt32 used=0,value=0;
    assert((*d)->GetPropertyData(d,ACTUATOR,0,&address,0,NULL,sizeof(value),&used,&value)==0);
    assert(used==sizeof(value));return value;
}

static UInt32 output_property(AudioServerPlugInDriverRef d,AudioObjectID obj,
                              AudioObjectPropertySelector sel,AudioObjectPropertyScope scope)
{
    AudioObjectPropertyAddress address={sel,scope,0};
    UInt32 used=0,value=0;
    assert((*d)->GetPropertyData(d,obj,0,&address,0,NULL,sizeof(value),&used,&value)==0);
    assert(used==sizeof(value));return value;
}

static void check_availability(AudioServerPlugInDriverRef d,bool available)
{
    const UInt32 keys[]={kAudioDevicePropertyDeviceCanBeDefaultDevice,
                         kAudioDevicePropertyDeviceCanBeDefaultSystemDevice};
    for(unsigned i=0;i<2;i++){
        assert(output_property(d,ACTUATOR,keys[i],kAudioObjectPropertyScopeOutput)==available);
        assert(output_property(d,ACTUATOR,keys[i],kAudioObjectPropertyScopeInput)==0);
    }
    assert(output_property(d,OUTPUT,kAudioStreamPropertyIsActive,kAudioObjectPropertyScopeGlobal)==available);
}

static unsigned route_notices;
static unsigned reject_list_notices, accepted_list_notices;
static OSStatus observe_route(AudioServerPlugInHostRef h,AudioObjectID obj,UInt32 n,
                              const AudioObjectPropertyAddress *a)
{
    assert(h==host);
    assert(!pthread_mutex_trylock(&lock));
    bool available=output_available_locked();
    pthread_mutex_unlock(&lock);
    /* The host may re-enter the property callbacks synchronously. */
    check_availability(&driver,available);
    if(obj==PLUGIN) {
        assert(n==2 && a[0].mSelector==kAudioPlugInPropertyDeviceList &&
               a[1].mSelector==kAudioObjectPropertyOwnedObjects);
        if(reject_list_notices) {
            --reject_list_notices;
            return kAudioHardwareUnspecifiedError;
        }
        ++accepted_list_notices;
    }
    for(UInt32 i=0;i<n;++i){
        if(obj==ACTUATOR && a[i].mScope==kAudioObjectPropertyScopeOutput){
            if(a[i].mSelector==kAudioDevicePropertyDeviceCanBeDefaultDevice)route_notices|=1;
            if(a[i].mSelector==kAudioDevicePropertyDeviceCanBeDefaultSystemDevice)route_notices|=2;
        }
        if(obj==OUTPUT && a[i].mScope==kAudioObjectPropertyScopeGlobal &&
           a[i].mSelector==kAudioStreamPropertyIsActive)route_notices|=4;
    }
    return 0;
}

static void check_owned(AudioServerPlugInDriverRef d,AudioObjectID obj,
                        const void *qualifier,UInt32 bytes,AudioObjectID expected_id)
{
    AudioObjectPropertyAddress a={kAudioObjectPropertyOwnedObjects,kAudioObjectPropertyScopeGlobal,0};
    UInt32 need=0,n=0,id=0;
    assert((*d)->GetPropertyDataSize(d,obj,0,&a,bytes,qualifier,&need)==0);
    assert(need==(expected_id?sizeof(id):0));
    assert((*d)->GetPropertyData(d,obj,0,&a,bytes,qualifier,sizeof(id),&n,&id)==0);
    assert(n==need && id==expected_id);
}

static void check_idle_probe(AudioServerPlugInDriverRef d)
{
    /* Losing a single nonblocking poll must not flap the Actuator route.
     * Sustained contention cannot keep an old READY observation forever. */
    assert(passive_probes && !blocking_probes);
    unsigned old=passive_probes;
    probe_error=EAGAIN;
    for(unsigned i=0;i<500;i++)service(NULL);
    check_availability(d,true);
    assert(!route_notices && passive_probes==old+1);
    probe_error=EINTR;
    for(unsigned i=0;i<500;i++)service(NULL);
    check_availability(d,false);
    assert(route_notices==7);route_notices=0;
    for(unsigned i=0;i<500;i++)service(NULL);
    check_availability(d,false);
    assert(!route_notices);
    probe_error=0;
    for(unsigned i=0;i<500;i++)service(NULL);
    check_availability(d,true);
    assert(route_notices==7);route_notices=0;
    probe_error=EIO;
    for(unsigned i=0;i<500;i++)service(NULL);
    check_availability(d,false);
    assert(route_notices==7);route_notices=0;
    probe_error=0;
    for(unsigned i=0;i<500;i++)service(NULL);
    check_availability(d,true);
    assert(route_notices==7);route_notices=0;
    assert(!blocking_probes && passive_probes==old+6 && !running && fd<0 && !attempts);
    puts("PASS: nonblocking idle discovery, bounded busy grace, hard failure and recovery");
}

static void check_discovery(AudioServerPlugInDriverRef d)
{
    static const AudioServerPlugInHostInterface observer={.PropertiesChanged=observe_route};
    const AudioClassID control=kAudioControlClassID, base=kAudioObjectClassID;
    const AudioClassID all=kAudioObjectClassIDWildcard, classes[]={control,kAudioStreamClassID};
    uint8_t raw[sizeof(classes)+1];
    memcpy(raw+1,classes,sizeof(classes));
    host=&observer;
    check_availability(d,false);
    check_owned(d,PLUGIN,NULL,0,0);
    unsigned writes=attempts;
    reject_list_notices=1;
    for(int i=0;i<500;i++)service(NULL);
    assert(route_notices==7 && accepted_list_notices==0 && reject_list_notices==0);
    route_notices=0;
    check_availability(d,true);
    check_owned(d,PLUGIN,NULL,0,ACTUATOR);
    check_owned(d,PLUGIN,&control,sizeof(control),0);
    check_owned(d,PLUGIN,&base,sizeof(base),ACTUATOR);
    check_owned(d,ACTUATOR,&all,sizeof(all),OUTPUT);
    check_owned(d,ACTUATOR,&control,sizeof(control),0);
    check_owned(d,ACTUATOR,raw+1,sizeof(classes),OUTPUT);
    check_owned(d,ACTUATOR,raw+1,sizeof(classes)-1,0);
    check_owned(d,ACTUATOR,NULL,sizeof(classes),0);
    check_owned(d,OUTPUT,&base,sizeof(base),0);
    for(int i=0;i<500;i++)service(NULL);
    if(accepted_list_notices!=1) {
        fputs("FAIL: host lost Actuator discovery after a transient DeviceList rejection\n",stderr);
        exit(1);
    }
    assert(route_notices==0);
    device.flags=PLJ110_HAPTIC_FAULT;
    reject_list_notices=99;
    for(int i=0;i<2500;i++)service(NULL);
    assert(route_notices==7 && reject_list_notices==95 && accepted_list_notices==1);
    route_notices=0;
    check_availability(d,false);check_owned(d,PLUGIN,NULL,0,0);
    device.flags=PLJ110_HAPTIC_READY;
    reject_list_notices=0;
    for(int i=0;i<500;i++)service(NULL);
    assert(route_notices==7 && accepted_list_notices==2);route_notices=0;
    check_availability(d,true);
    assert(!running && fd<0 && writes==attempts);
    puts("PASS: actuator enumeration, class filters, ready/lost/recovered notifications without IO");
}

static void check_clock(AudioServerPlugInDriverRef d)
{
    assert(read_word(d,kAudioDevicePropertyZeroTimeStampPeriod)==12288);
    assert(read_word(d,PLJ110FrameSize)==192); /* unrelated client mix buffer */
    const mach_timebase_info_data_t rates[]={{1,1},{125,3},{7,3}};
    for(unsigned i=0;i<sizeof(rates)/sizeof(rates[0]);++i){
        clock_base=rates[i];
        assert((*d)->StartIO(d,ACTUATOR,CLIENT_ID)==0);
        UInt64 start=mock_ticks, stamp=0, timeline=0, initial=0;
        Float64 sample=-1;
        assert((*d)->GetZeroTimeStamp(d,ACTUATOR,CLIENT_ID,&sample,&stamp,&initial)==0);
        assert(sample==0 && stamp==start);
        for(unsigned i=1;i<=65;i++){
            UInt64 n=i==65?100000000:i;
            UInt64 ticks=(n*256000000ULL*clock_base.denom+clock_base.numer-1)/clock_base.numer;
            UInt64 prior=((n-1)*256000000ULL*clock_base.denom+clock_base.numer-1)/clock_base.numer;
            for(int delta=-1;delta<=1;delta++){
                mock_ticks=start+ticks+delta;
                assert((*d)->GetZeroTimeStamp(d,ACTUATOR,CLIENT_ID,&sample,&stamp,&timeline)==0);
                assert(timeline==initial && stamp<=mock_ticks);
                assert(stamp==start+(delta<0?prior:ticks));
                assert(sample==(Float64)(n-(delta<0))*12288);
            }
        }
        mock_ticks=start-1;
        assert((*d)->GetZeroTimeStamp(d,ACTUATOR,CLIENT_ID,&sample,&stamp,&timeline)!=0);
        mock_ticks=start;
        assert((*d)->StopIO(d,ACTUATOR,CLIENT_ID)==0);
    }
    puts("PASS: actuator clock: 3 timebases, 585 boundary samples and no future timestamps");
}

static void check_reopen(AudioServerPlugInDriverRef d)
{
    AudioServerPlugInClientInfo other={.mClientID=CLIENT_ID+1};
    assert((*d)->AddDeviceClient(d,ACTUATOR,&other)==0);
    assert((*d)->StartIO(d,ACTUATOR,CLIENT_ID)==0);
    UInt64 stamp=0, old_seed=0, timeline=0;
    Float64 sample=0;
    assert((*d)->GetZeroTimeStamp(d,ACTUATOR,CLIENT_ID,&sample,&stamp,&old_seed)==0);
    assert(read_word(d,kAudioDevicePropertyDeviceIsRunning)==1);
    route_notices=0;
    enqueue(d,0);reject=EIO;service(NULL);reject=0;
    check_availability(d,false);assert(route_notices==7);route_notices=0;
    assert(fd<0 && !fault && !stop_failed && running==1 && !count);
    assert(read_word(d,kAudioDevicePropertyDeviceIsRunning)==0);
    assert((*d)->GetZeroTimeStamp(d,ACTUATOR,CLIENT_ID,&sample,&stamp,&timeline)!=0);
    assert((*d)->StartIO(d,ACTUATOR,CLIENT_ID)!=0);
    assert((*d)->StartIO(d,ACTUATOR,other.mClientID)!=0 && running==1);
    unsigned before=attempts;
    deny_writer=true;
    for(unsigned i=0;i<500;i++)service(NULL);
    assert(fd<0 && !count && attempts==before);
    check_availability(d,false);assert(route_notices==0);
    assert(read_word(d,kAudioDevicePropertyDeviceIsRunning)==0);
    assert((*d)->GetZeroTimeStamp(d,ACTUATOR,CLIENT_ID,&sample,&stamp,&timeline)!=0);
    deny_writer=false;
    ++mock_ticks;
    for(unsigned i=0;i<500 && fd<0;i++)service(NULL);
    assert(fd==PCM_FD && running==1 && !count && attempts==before);
    check_availability(d,true);assert(route_notices==7);
    assert(read_word(d,kAudioDevicePropertyDeviceIsRunning)==1);
    assert((*d)->GetZeroTimeStamp(d,ACTUATOR,CLIENT_ID,&sample,&stamp,&timeline)==0);
    assert(timeline!=old_seed && sample==0 && stamp==mock_ticks);
    assert((*d)->StartIO(d,ACTUATOR,CLIENT_ID)==0 && running==1);
    assert((*d)->StartIO(d,ACTUATOR,other.mClientID)==0 && running==2);
    enqueue(d,0);service(NULL);
    assert(expected==1 && attempts==before+1);
    assert((*d)->RemoveDeviceClient(d,ACTUATOR,&other)==0 && running==1);
    assert((*d)->StopIO(d,ACTUATOR,CLIENT_ID)==0);
    assert(read_word(d,kAudioDevicePropertyDeviceIsRunning)==0);
    puts("PASS: no stale running, timestamp, or StartIO while stopped; fresh restart, two clients");
}

static void check_lifetime(void)
{
    assert(!PLJ110Haptic_Create(NULL,NULL));
    AudioServerPlugInDriverRef d=PLJ110Haptic_Create(NULL,kAudioServerPlugInTypeUUID);
    assert(d && *d);
    void *other=NULL;
    assert(!(*d)->QueryInterface(d,CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID),&other));
    assert(other==d);
    /* Balance the factory and QI references; the static timer still owns one. */
    assert((*d)->Release(d)==2);
    assert((*d)->Release(d)==1);
    assert((*d)->Release(d)==1);
    assert((*d)->AddRef(d)==2 && (*d)->Release(d)==1);
}

int main(void)
{
    AudioStreamBasicDescription fmt=format();
    assert(fmt.mChannelsPerFrame==PLJ110ActuatorChannels && fmt.mBitsPerChannel==32 && fmt.mBytesPerFrame==4*PLJ110ActuatorChannels);
    assert(fmt.mFormatFlags==(kAudioFormatFlagIsFloat|kAudioFormatFlagIsPacked));
    assert(actuator_sample(NAN)==0 && actuator_sample(INFINITY)==0);
    assert(actuator_sample(-1.5f)==INT16_MIN && actuator_sample(1.5f)==INT16_MAX);
    assert(actuator_sample(0.5f)==16384 && actuator_sample(-0.5f)==-16384);
    check_lifetime();
    AudioServerPlugInDriverRef d=PLJ110Haptic_Create(NULL,kAudioServerPlugInTypeUUID);
    AudioServerPlugInClientInfo c={.mClientID=CLIENT_ID};
    assert(d && *d && (*d)->AddDeviceClient(d,ACTUATOR,&c)==0);
    check_discovery(d);
    check_idle_probe(d);
    probe_error=EAGAIN;
    assert((*d)->StartIO(d,ACTUATOR,CLIENT_ID)!=0 && fd<0 && !running);
    assert(blocking_probes==1);
    check_availability(d,false);
    probe_error=0;
    deny_writer=true;
    assert((*d)->StartIO(d,ACTUATOR,CLIENT_ID)!=0 && fd<0 && !running);
    deny_writer=false;
    assert((*d)->StartIO(d,ACTUATOR,CLIENT_ID)==0);
    /* Dropped first packet, next still due. */
    enqueue(d,0);enqueue(d,1);due_at[first]=0;
    service(NULL);
    assert(expected==1 && attempts==1 && !count && late_drops==1);
    /* Retry before consume, then expire that same head. Do not replay it. */
    enqueue(d,2);enqueue(d,3);
    reject=EAGAIN;service(NULL);
    reject=EINTR;service(NULL);
    assert(expected==1 && attempts==3 && count==2);
    reject=0;due_at[first]=0;service(NULL);
    assert(expected==2 && attempts==4 && !count && late_drops==2);
    for(unsigned i=4;i<4+QUEUE*2;++i){enqueue(d,i);service(NULL);}
    assert(expected==2+QUEUE*2 && !count);
    enqueue(d,4+QUEUE*2);reject=EAGAIN;service(NULL);
    assert(count==1 && expected==2+QUEUE*2);
    reject=0;service(NULL);
    assert(!count && expected==3+QUEUE*2);
    assert((*d)->StopIO(d,ACTUATOR,CLIENT_ID)==0);

    /* A delayed worker leaves a full queue. Preserve live entries and
     * admit the next cycle as soon as the oldest packet expires. */
    assert((*d)->StartIO(d,ACTUATOR,CLIENT_ID)==0);
    for(unsigned i=0;i<QUEUE;++i)enqueue(d,i);
    assert(count==QUEUE && !discard_expired_head(due_at[first]+50000000ULL));
    AudioServerPlugInIOCycleInfo next={0};
    next.mOutputTime.mFlags=kAudioTimeStampSampleTimeValid;
    next.mOutputTime.mSampleTime=QUEUE*FRAMES;
    Float32 samples[FRAMES*PLJ110ActuatorChannels]={0};
    assert(do_io(d,ACTUATOR,OUTPUT,CLIENT_ID,kAudioServerPlugInIOOperationWriteMix,
                 FRAMES,&next,samples,NULL)=='nope');
    assert(full_rejects==1 && count==QUEUE && !sequence);
    due_at[first]=0;
    enqueue(d,QUEUE);
    assert(count==QUEUE && late_drops==3 && !sequence);
    while(count)service(NULL);
    assert(expected==QUEUE);
    assert((*d)->StopIO(d,ACTUATOR,CLIENT_ID)==0);

    /* Short, zero and fatal returns are terminal, never resubmitted. A
     * failed STOP quarantines the descriptor until a confirmed STOP. */
    for(int i=0;i<3;++i) {
        unsigned before=attempts, prev_stops=stops;
        assert((*d)->StartIO(d,ACTUATOR,CLIENT_ID)==0);
        enqueue(d,0);enqueue(d,1);
        accepted=i==0?17:i==1?0:-1;reject=i==2?EIO:0;
        fail_stop=i==2;
        service(NULL);service(NULL);
        assert(attempts==before+1 && stops==prev_stops+1 && expected==0);
        if(fail_stop)assert(stop_failed && fault && fd==PCM_FD);
        else assert(fd<0 && !count);
        fail_stop=false;reject=0;accepted=-1;
        assert((*d)->StopIO(d,ACTUATOR,CLIENT_ID)==0 && fd<0 && !count);
    }
    check_clock(d);
    check_reopen(d);
    assert((*d)->RemoveDeviceClient(d,ACTUATOR,&c)==0);
    puts("PASS: actuator HAL drop, retry, wrap, generation, short write, STOP quarantine");
    return 0;
}

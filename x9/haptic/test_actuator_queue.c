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
#include "../kernel/src/bsd/dev/x9_haptic.h"

enum { STATUS_FD=901, PCM_FD=902, CLIENT_ID=123, FRAMES=256 };
static struct x9_haptic_status device = {
    .version=1, .flags=X9_HAPTIC_READY, .chip_id=0x9381, .mode=3,
    .input_rate=48000, .rtp_rate=12000
};
static uint64_t expected;
static unsigned attempts, stops;
static int reject;
static ssize_t accepted= -1;
static bool deny_writer, fail_stop;
static int mock_open(const char *path,int flags,...)
{
    if(!strcmp(path,"/dev/x9-haptic-status")) {
        assert((flags&O_ACCMODE)==O_RDONLY);
        return STATUS_FD;
    }
    assert(!strcmp(path,"/dev/x9-haptic") && (flags&O_ACCMODE)==O_WRONLY);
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
    if(cmd==X9_HAPTIC_GET_STATUS || cmd==X9_HAPTIC_GET_STATUS_NOWAIT) {
        assert(f==STATUS_FD || f==PCM_FD);
        *va_arg(ap,struct x9_haptic_status *)=device;
    } else if(cmd==X9_HAPTIC_START) {
        assert(f==PCM_FD && device.flags==X9_HAPTIC_READY);
        va_arg(ap,struct x9_haptic_start *)->generation=++device.generation;
        device.flags|=X9_HAPTIC_RUNNING;
        expected=0;
    } else {
        assert(f==PCM_FD && cmd==X9_HAPTIC_STOP);
        ++stops;
        if(fail_stop){va_end(ap);errno=EIO;return -1;}
        ++device.generation;
        device.flags=X9_HAPTIC_READY;
    }
    va_end(ap);
    return 0;
}
static ssize_t mock_write(int f,const void *buffer,size_t bytes)
{
    const struct x9_haptic_packet *p=buffer;
    assert(f==PCM_FD && (device.flags&X9_HAPTIC_RUNNING));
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
static uint64_t mock_absolute_time(void){return 5000000000ULL;}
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
    int16_t pcm[FRAMES]={1};
    cycle.mOutputTime.mFlags=kAudioTimeStampSampleTimeValid;
    cycle.mOutputTime.mSampleTime=(double)cycle_index*FRAMES;
    assert((*d)->DoIOOperation(d,ACTUATOR,OUTPUT,CLIENT_ID,kAudioServerPlugInIOOperationWriteMix,
                                FRAMES,&cycle,pcm,NULL)==0);
}
int main(void)
{
    AudioServerPlugInDriverRef d=X9Haptic_Create(NULL,kAudioServerPlugInTypeUUID);
    AudioServerPlugInClientInfo c={.mClientID=CLIENT_ID};
    assert(d && *d && (*d)->AddDeviceClient(d,ACTUATOR,&c)==0);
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
    assert((*d)->RemoveDeviceClient(d,ACTUATOR,&c)==0);
    puts("PASS: actuator HAL drop, retry, wrap, generation, short write, STOP quarantine");
    return 0;
}

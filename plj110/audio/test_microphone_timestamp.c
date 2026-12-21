/* Offline macOS HAL contract test. Only a synthetic, nonblocking status
 * supplier; no Initialize, StartIO, device open, capture or PCM transfer. */
#include <assert.h>
#include <unistd.h>
#include <errno.h>
#include <stdarg.h>
#include <mach/mach_time.h>
#include <sys/ioctl.h>
#include <stdint.h>
#include <stdio.h>
#include "../kernel/src/bsd/dev/plj110_microphone.h"

static struct plj110_mic_status page;
static int collide, reads;
static ssize_t fake_read(int fd, void *dst, size_t bytes)
{
    assert(fd==47 && bytes==2 && page.queued_frames==1);
    *(int16_t *)dst=-735;
    page.read_frames++; page.queued_frames--; reads++;
    collide=1;
    return 2;
}
static uint64_t now_ticks;
static uint64_t fake_time(void) { return now_ticks; }
static int fake_status(int fd, unsigned long request, ...)
{
    assert(fd == 47 && request == PLJ110_MIC_GET_STATUS_NOWAIT);
    va_list args; va_start(args, request);
    struct plj110_mic_status *out=va_arg(args, struct plj110_mic_status *);
    va_end(args);
    assert(out);
    if(collide){collide=0;errno=EAGAIN;return -1;}
    *out = page;
    return 0;
}

#define mach_absolute_time fake_time
#define read fake_read
#define ioctl fake_status
#include "microphone_plugin.c"
#undef read
#undef ioctl
#undef mach_absolute_time

static UInt32 word(AudioServerPlugInDriverRef d, AudioObjectPropertySelector selector)
{
    const AudioObjectPropertyAddress a = {selector, kAudioObjectPropertyScopeGlobal, 0};
    UInt32 v = 0, n = 0;
    assert(!(*d)->GetPropertyData(d, CODEC, 0, &a, 0, NULL, sizeof(v), &n, &v));
    assert(n == sizeof(v));
    return v;
}

int main(void)
{
    AudioServerPlugInDriverRef d = PLJ110Microphone_Create(NULL, kAudioServerPlugInTypeUUID);
    assert(d && *d);
    const UInt32 period = word(d, kAudioDevicePropertyZeroTimeStampPeriod);
    if (period < 10923 || period != 16384 || PLJ110_MIC_RING_FRAMES % period) {
        fprintf(stderr, "invalid HAL microphone zero timestamp period: %u\n", period);
        return 1;
    }
    assert(word(d, PLJ110FrameSize) == 512 && MAX_IO_FRAMES == 4096);
    const UInt64 origin = 9000000000ULL;
    page = (struct plj110_mic_status){
        .version=1, .mode=2, .generation=19, .flags=PLJ110_MIC_READY | PLJ110_MIC_RUNNING,
        .supported_sources=PLJ110_MIC_SOURCE_INTERNAL, .source=PLJ110_MIC_SOURCE_INTERNAL,
        .rate=PLJ110_MIC_RATE, .channels=1, .sample_bits=16,
        .read_contract=PLJ110_MIC_READ_EXACT_NONBLOCK, .max_read_frames=MAX_IO_FRAMES
    };
    mic=47; clients[0]=(struct client){.id=7,.used=true,.running=true};
    ticks_per_frame=500; start_host=now_ticks=origin; capture_generation=19;
    running=1; ready=true;
    Float64 sample=0; UInt64 time=0, tag=0;
    assert((*d)->GetZeroTimeStamp(d,CODEC,7,&sample,&time,&tag)!=0 && !io_fault && !clock_valid);
    unsigned changes=0;
    for (uint64_t f=0; f<=2*PLJ110_MIC_RING_FRAMES; ++f) {
        page.captured_frames=f+1;
        page.queued_frames=1;
        page.read_frames=received=f;
        page.last_host_time=now_ticks=origin+f*500;
        assert(!(*d)->GetZeroTimeStamp(d,CODEC,7,&sample,&time,&tag));
        if (sample!=changes*period) ++changes;
        assert(sample==changes*period && sample==(f/period)*period);
        assert(time==origin+(UInt64)sample*500 && time<=now_ticks && tag==1 && !io_fault);
    }
    assert(changes==4 && (*d)->GetZeroTimeStamp(d,CODEC,8,&sample,&time,&tag)!=0);
    AudioServerPlugInIOCycleInfo cycle={0};
    cycle.mInputTime.mFlags=kAudioTimeStampSampleTimeValid;
    int16_t buf[4]={1,2,3,4};
    for(int i=0;i<3;i++){
        OSStatus e=do_io(d,CODEC,INPUT,7,kAudioServerPlugInIOOperationReadInput,1,&cycle,buf,NULL);
        assert(e==(i?0:unavailable) && reads==1 && !io_fault);
        for(int ch=0;ch<4;ch++)assert(buf[ch]==(i?-735:0));
    }
    now_ticks+=500*(PLJ110_MIC_RATE/4);
    assert((*d)->GetZeroTimeStamp(d,CODEC,7,&sample,&time,&tag)!=0 && io_fault && !clock_valid);
    mic=-1;
    puts("PASS: microphone zero period 16384, 65537 cursor positions, no stale/empty timeline");
    return 0;
}

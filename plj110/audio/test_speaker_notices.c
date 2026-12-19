/* Synthetic public HAL host only; no service, IO, device or routing. */
#include "speaker_notices.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { Plugin = 1, Device, Output };
static unsigned calls[4], reject[4], accepted[4], order[32], total, current;
static OSStatus receive(AudioServerPlugInHostRef host, AudioObjectID object, UInt32 count,
                        const AudioObjectPropertyAddress *addresses)
{
    assert(host && object>=Plugin && object<=Output && total<32);
    ++calls[object]; order[total++]=object;
    if (object==Plugin) {
        assert(count==2 && addresses[0].mSelector==kAudioPlugInPropertyDeviceList);
    } else if (object==Device) {
        assert(count==7 && addresses[0].mSelector==kAudioDevicePropertyDeviceIsAlive);
        assert(addresses[3].mSelector==kAudioDevicePropertyDeviceCanBeDefaultDevice);
        assert(addresses[3].mScope==kAudioObjectPropertyScopeOutput);
    } else assert(count==1 && addresses[0].mSelector==kAudioStreamPropertyIsActive);
    if (reject[object]) { --reject[object]; return kAudioHardwareUnspecifiedError; }
    accepted[object]=current;
    return 0;
}
static PLJ110SpeakerNotices state;
static void tick(bool changed)
{
    static const AudioServerPlugInHostInterface h={.PropertiesChanged=receive};
    plj110_speaker_notify(&state,&h,changed,Plugin,Device,Output);
}
int main(void)
{
    tick(false); assert(total==0);
    current=1; reject[Device]=1; tick(true);
    assert(total==3 && order[0]==Plugin && order[1]==Device && order[2]==Output);
    assert(!accepted[Device]);
    tick(false);
    if (accepted[Device]!=1) {
        fputs("FAIL: host missed late Speaker readiness after one rejection\n",stderr);
        return 1;
    }
    assert(total==4 && calls[Device]==2 && calls[Plugin]==1 && calls[Output]==1);
    tick(false); assert(total==4);

    current=2; reject[Plugin]=1; reject[Output]=2; tick(true);
    tick(false); tick(false); tick(false);
    assert(calls[Device]==3 && calls[Plugin]==3 && calls[Output]==4);
    assert(accepted[Plugin]==2 && accepted[Output]==2);
    /* A withdrawal supersedes a delayed "ready" notice. */
    current=3; reject[Device]=1; tick(true);
    current=4; tick(true); assert(accepted[Device]==4);
    unsigned quiet=total;
    tick(false); assert(total==quiet);
    /* A permanent rejection cannot create an unbounded retry loop. */
    current=5; reject[Device]=99; unsigned before=calls[Device]; tick(true);
    for (unsigned n=0;n<100;n++) tick(false);
    assert(calls[Device]==before+4 && accepted[Device]==4);
    current=6; reject[Device]=0; tick(true);
    assert(accepted[Device]==6 && total==quiet+9);
    puts("PASS: late Speaker ready, independent bounded redelivery, revocation, recovery");
}

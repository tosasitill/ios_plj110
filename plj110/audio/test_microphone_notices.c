/* Offline HAL lifecycle test. Only synthetic status, no physical device,
 * server initialization, capture, PCM transfer or recorded samples. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../kernel/src/bsd/dev/plj110_microphone.h"

static struct plj110_mic_status page;
static int probe_error, open_error;
static unsigned attempts, starts, stops;
static int status_open(const char *path, int flags, ...)
{
    if (!strcmp(path, PLJ110_MIC_DEVICE)) {
        assert(flags == (O_RDONLY | O_NONBLOCK | O_CLOEXEC));
        ++attempts;
        if (open_error) { errno=open_error; return -1; }
        return 46;
    }
    assert(!strcmp(path, PLJ110_MIC_STATUS_DEVICE) && flags == (O_RDONLY | O_CLOEXEC));
    return 45;
}
static int fake_close(int fd) { assert(fd == 45 || fd == 46); return 0; }
static int fake_status(int fd, unsigned long request, ...)
{
    if (fd == 46 && request == PLJ110_MIC_START) {
        ++starts;
        page.flags = PLJ110_MIC_READY | PLJ110_MIC_RUNNING;
        ++page.generation;
        return 0;
    }
    if (fd == 46 && request == PLJ110_MIC_STOP) {
        ++stops;
        page.flags = PLJ110_MIC_READY;
        ++page.generation;
        return 0;
    }
    assert((fd == 45 && request == PLJ110_MIC_GET_STATUS_NOWAIT) ||
           (fd == 46 && request == PLJ110_MIC_GET_STATUS));
    if (probe_error) { errno=probe_error; return -1; }
    va_list args; va_start(args, request);
    struct plj110_mic_status *out=va_arg(args, struct plj110_mic_status *);
    va_end(args);
    *out=page;
    return 0;
}

#define open status_open
#define close fake_close
#define ioctl fake_status
#include "microphone_plugin.c"
#undef ioctl
#undef close
#undef open

static unsigned lists, children, stale, refuse;
static bool listed, reenter;

static bool has_codec(void)
{
    const AudioObjectPropertyAddress a = {kAudioPlugInPropertyDeviceList,kAudioObjectPropertyScopeGlobal,0};
    UInt32 n=0;
    AudioObjectID id=0;
    assert(!interface.GetPropertyData(&driver,PLUGIN,0,&a,0,NULL,sizeof(id),&n,&id));
    assert(!n || (n == sizeof(id) && id == CODEC));
    return n != 0;
}
static OSStatus changed(AudioServerPlugInHostRef owner, AudioObjectID id, UInt32 n,
                        const AudioObjectPropertyAddress *keys)
{
    assert(owner==host && n && keys);
    assert(!pthread_mutex_trylock(&lock));
    pthread_mutex_unlock(&lock);
    if (id == PLUGIN) {
        assert(n==2 && keys[0].mSelector==kAudioPlugInPropertyDeviceList &&
               keys[1].mSelector==kAudioObjectPropertyOwnedObjects);
        ++lists;
        if (refuse) { --refuse; return kAudioHardwareUnspecifiedError; }
        listed=has_codec();
        if (reenter) {
            reenter=false;
            const AudioServerPlugInClientInfo info={.mClientID=7};
            assert(!interface.RemoveDeviceClient(&driver,CODEC,&info));
        }
    } else {
        ++children;
        if (!listed) { ++stale; return kAudioHardwareBadObjectError; }
        if (lists >= 11)
            assert(id==CODEC && n==1 && keys[0].mSelector==kAudioDevicePropertyDeviceIsRunning);
    }
    return 0;
}

int main(void)
{
    const AudioServerPlugInHostInterface callbacks = {.PropertiesChanged=changed};
    host=&callbacks;
    page=(struct plj110_mic_status){
        .version=1, .mode=2, .generation=7, .flags=PLJ110_MIC_READY,
        .supported_sources=PLJ110_MIC_SOURCE_INTERNAL, .source=PLJ110_MIC_SOURCE_INTERNAL,
        .rate=PLJ110_MIC_RATE, .channels=1, .sample_bits=16,
        .read_contract=PLJ110_MIC_READ_EXACT_NONBLOCK, .max_read_frames=MAX_IO_FRAMES
    };
    /* Codec appears, is withdrawn while another owner is active, reappears. */
    refresh_control_state(NULL);
    assert(listed && has_codec());
    page.flags |= PLJ110_MIC_RUNNING;
    refresh_control_state(NULL);
    assert(!listed && !has_codec());
    if (stale) {
        fprintf(stderr,"FAIL: %u callbacks targeted removed microphone objects\n",stale);
        return 1;
    }
    reenter=true; page.flags=PLJ110_MIC_READY;
    refresh_control_state(NULL);
    assert(listed && !reenter && !children && lists==3);
    probe_error=EAGAIN;
    refresh_control_state(NULL);
    probe_error=EINTR;
    refresh_control_state(NULL);
    probe_error=0;
    assert(lists==3 && listed);
    /* A host refusing the list must not get callbacks on unknown children. */
    refuse=1; page.flags=0;
    refresh_control_state(NULL);
    assert(lists==4 && listed && !has_codec());
    refresh_control_state(NULL);
    assert(lists==5 && !listed && !children);
    refuse=10; page.flags=PLJ110_MIC_READY;
    for (unsigned i=0; i<12; ++i) refresh_control_state(NULL);
    assert(lists==9 && !listed && !children);
    refuse=0; page.flags=0;
    refresh_control_state(NULL);
    page.flags=PLJ110_MIC_READY;
    refresh_control_state(NULL);
    assert(listed && lists==11 && !children);
    /* Only start/stop on an existing device changes its running property.
     * Drive the same control callbacks with synthetic healthy status. */
    mic=46; running=1; clients[0]=(struct client){.id=7,.used=true,.running=true};
    page.flags|=PLJ110_MIC_RUNNING; capture_generation=page.generation;
    assert(!interface.StartIO(&driver,CODEC,7));
    assert(!interface.StartIO(&driver,CODEC,7));
    assert(children==1 && lists==11 && listed);
    assert(!interface.StopIO(&driver,CODEC,7));
    assert(children==2 && lists==11 && listed && !stale);
    children=0;
    /* A competing owner can acquire the exclusive fd after our status
     * check. Unavailability is immediate, but the next explicit StartIO
     * must remain eligible after a clean probe. Never start on a timer. */
    open_error=EBUSY;
    assert(interface.StartIO(&driver,CODEC,7)==unavailable);
    assert(attempts==1 && !starts && stops==1 && mic<0 && !listed && !running);
    open_error=0;
    refresh_control_state(NULL);
    if (io_fault || !listed) {
        fprintf(stderr,"FAIL: transient open EBUSY latched a permanent microphone failure\n");
        return 1;
    }
    assert(attempts==1 && !starts && stops==1);
    assert(!interface.StartIO(&driver,CODEC,7));
    assert(attempts==2 && starts==1 && stops==1 && running==1);
    assert(!interface.StopIO(&driver,CODEC,7));
    assert(!running && starts==1 && stops==2 && !io_fault && listed && !stale);
    children=0;
    /* A real-time fault stays latched even after a successful STOP and
     * a healthy backend snapshot. The driver cannot start in that state. */
    mic=46; running=1; clients[0]=(struct client){.id=7,.used=true,.running=true};
    page.flags|=PLJ110_MIC_RUNNING;
    assert(stream_fault()==unavailable);
    refresh_control_state(NULL);
    assert(!listed && !has_codec());
    assert(!interface.StopIO(&driver,CODEC,7));
    assert(mic<0 && io_fault && !listed && !has_codec());
    assert(interface.StartIO(&driver,CODEC,7)==unavailable);
    assert(!stale && !children);
    /* Access denial is not contention. A good status snapshot cannot
     * clear it, and a refused open owns nothing to start or stop. */
    io_fault=false;
    refresh_control_state(NULL);
    assert(listed);
    open_error=EPERM;
    assert(interface.StartIO(&driver,CODEC,7)==unavailable);
    refresh_control_state(NULL);
    assert(io_fault && !listed && !running && attempts==3 && starts==1 && stops==3);
    puts("PASS: microphone topology, reentrancy, bounded retry, EBUSY recovery, faulted STOP, EPERM");
    return 0;
}

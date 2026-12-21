"""Run the AP-only registration and shared mic paths with no physical IO."""
import os
import pathlib
import shlex
import subprocess
import tempfile
import unittest

DEV = pathlib.Path(__file__).resolve().parents[1] / 'kernel/src/bsd/dev'
PREAMBLE = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#define KERNEL 1
#include "plj110_audio.h"
#include "plj110_audio_resources.h"
typedef uintptr_t vm_offset_t;
#define BE_LEAD_FRAMES (PLJ110_AUDIO_PERIOD*8u)
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s failed at %d\n", #x, __LINE__); return 1; } } while (0)
"""
STUBS = r"""
static int missing, alias;
static int cnt_device(unsigned slave,uint32_t *off)
{ *off=alias?1:slave; return missing && slave==0x35 ? ENOENT:0; }
static int spk_be_lock, holds, released, registrations, status_error;
static PLJ110AudioResourceStatus owner={.version=PLJ110_AUDIO_RESOURCE_STATUS_VERSION,
                                  .owner=PLJ110AudioResourceSpeaker,.ticket=9};
int plj110_audio_resources_status(PLJ110AudioResourceStatus *s)
{ *s=owner; return status_error; }
static void lck_mtx_lock(int *l){ if (*l) __builtin_trap(); *l=1; }
static void lck_mtx_unlock(int *l){ if (!*l) __builtin_trap(); *l=0; }
static int bringup_hold(bool prepare)
{
    if (!spk_be_lock || prepare) __builtin_trap();
    ++holds;
    b.ticket=9; b.generation=3; b.dma=0x10000; b.dma_bus=0x20000;
    b.dsp=b.tfa=b.clock=b.pads=b.afe_registered=true;
    static uint32_t afe;
    b.afe=&afe;
    return 0;
}
static void teardown(void){ ++released; }
static int be_start(void *c,const int16_t *p,uint32_t f,uint64_t *a){ __builtin_trap(); }
static int be_stop(void *c){ __builtin_trap(); }
static uint16_t ctrl, alarm;
static int read_error, submit_error;
static const uint8_t slaves[]={0x34,0x35};
static int plj110_tfa_plj110_read16(uint8_t addr,uint8_t reg,uint16_t *v)
{ *v=reg?alarm:ctrl; return read_error; }
static int16_t last;
static int plj110_speaker_afe_submit(const int16_t *p,uint32_t frames)
{
    for(unsigned i=0;i<2*frames;i++)if(p[i]>2048 || p[i]<-2048)__builtin_trap();
    last=p[2*frames-1]; return submit_error;
}
static int be_position(void *c,uint64_t *p,uint64_t *u){ __builtin_trap(); }
int plj110_audio_register_backend(const struct plj110_audio_backend *be)
{
    ++registrations;
    return be==&plj110_speaker_guarded_ap && be->verified==PLJ110AudioNeedBackend ? 0 : EINVAL;
}
"""
CHECK = r"""
int main(void)
{
    CHECK(plj110_speaker_backend_register()==ENXIO);
    /* PLJ110 PA34 readback. Exercise each protection independently. */
    ctrl=0xf671; alarm=0x7eaf; CHECK(!pa_guard(0));
    ctrl|=0x800; CHECK(pa_guard(1)==EIO);
    ctrl=0;
    for(unsigned bit=2;bit<=8;bit<<=1) {
        alarm=0x0e ^ bit; CHECK(pa_guard(0)==EIO);
    }
    alarm=0x1e; CHECK(pa_guard(1)==EIO);
    alarm=0x0e; read_error=EAGAIN; CHECK(pa_guard(1)==EIO);
    read_error=0;
    int16_t filtered[PLJ110_AUDIO_PERIOD*2];
    int16_t quiet[PLJ110_AUDIO_PERIOD*2]={600,-300};
    struct ap_filter filter={0};
    ap_filter_period(&filter,quiet,filtered);
    CHECK(filtered[0]==600 && filtered[1]==-300);
    int16_t loud[PLJ110_AUDIO_PERIOD*2]={8192,-4096};
    filter=(struct ap_filter){0};
    ap_filter_period(&filter,loud,filtered);
    CHECK(filtered[0]==2048 && filtered[1]==-1024);
    int16_t input[PLJ110_AUDIO_PERIOD*2];
    for(unsigned i=0;i<PLJ110_AUDIO_PERIOD*2;i++)input[i]=i%2?INT16_MIN:INT16_MAX;
    submit_error=EAGAIN;
    CHECK(be_submit(NULL,input,PLJ110_AUDIO_PERIOD)==EAGAIN && !ap_filter_state.dc[0]);
    submit_error=0;
    CHECK(!be_submit(NULL,input,PLJ110_AUDIO_PERIOD) && ap_filter_state.dc[0]>0);
    CHECK(!be_submit(NULL,input,PLJ110_AUDIO_PERIOD) && last==0);
    b.lazy=true; missing=1;
    CHECK(plj110_speaker_backend_register()==ENOENT);
    missing=0; alias=1;
    CHECK(plj110_speaker_backend_register()==EINVAL);
    alias=0;
    CHECK(!plj110_speaker_backend_register() && registrations==1);
    registrations=0;
    CHECK(b.lazy && !registrations && !holds && !released && !spk_be_lock);
    CHECK(!plj110_speaker_backend_hold_for_mic() && plj110_speaker_backend_base_held());
    CHECK(!plj110_speaker_backend_register());
    b.lazy=false; /* eager hold must not swap out the mic's shared base either */
    CHECK(!plj110_speaker_backend_register());
    owner.owner=PLJ110AudioResourceMic;
    CHECK(plj110_speaker_backend_register()==ESTALE);
    owner.owner=PLJ110AudioResourceSpeaker; owner.ticket=4;
    CHECK(plj110_speaker_backend_register()==ESTALE);
    owner.ticket=b.ticket; owner.held_error=EIO;
    CHECK(plj110_speaker_backend_register()==EIO);
    owner.held_error=0; status_error=EIO;
    CHECK(plj110_speaker_backend_register()==EIO);
    status_error=0;
    CHECK(!plj110_speaker_backend_hold_for_mic() && plj110_speaker_backend_base_held());
    b.broken=true;
    CHECK(plj110_speaker_backend_register()==EIO);
    CHECK(plj110_speaker_backend_hold_for_mic()==EIO && !plj110_speaker_backend_base_held());
    CHECK(registrations==2 && holds==1 && !released && !spk_be_lock);
    return 0;
}
"""


class SpeakerAdmission(unittest.TestCase):
    def test_guarded_ap_requires_both_profiles_and_valid_lease(self):
        src = (DEV / 'plj110_speaker_bringup.c').read_text()
        state = src[src.index('#define DMA_BYTES'):src.index('/* audio43:')]
        mic = src[src.index('int plj110_speaker_backend_hold_for_mic('):
                  src.index('static int be_start_locked(', src.index('int plj110_speaker_backend_base_held('))]
        guard = src[src.index('static int pa_guard('):src.index('static uint64_t guard_frame;')]
        submit = src[src.index('static int be_submit('):src.index('static int be_position(')]
        register = src[src.index('const struct plj110_audio_backend plj110_speaker_guarded_ap='):]
        with tempfile.TemporaryDirectory() as directory:
            exe = pathlib.Path(directory) / 'check'
            subprocess.run([os.getenv('CC', 'cc'), '-x', 'c', '-std=c11', '-Wall', '-Werror',
                            '-I', DEV, *shlex.split(os.getenv('CFLAGS', '')), '-o', exe, '-'],
                           input=PREAMBLE+state+STUBS+guard+submit+mic+register+CHECK, text=True, check=True)
            subprocess.run([exe], check=True)


if __name__ == '__main__':
    unittest.main()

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
#include "x9_audio.h"
#include "x9_audio_resources.h"
typedef uintptr_t vm_offset_t;
#define BE_LEAD_FRAMES (X9_AUDIO_PERIOD*8u)
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s failed at %d\n", #x, __LINE__); return 1; } } while (0)
"""
STUBS = r"""
static int spk_be_lock, holds, released, registrations, status_error;
static X9AudioResourceStatus owner={.version=X9_AUDIO_RESOURCE_STATUS_VERSION,
                                  .owner=X9AudioResourceSpeaker,.ticket=9};
int x9_audio_resources_status(X9AudioResourceStatus *s)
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
static int be_submit(void *c,const int16_t *p,uint32_t f){ __builtin_trap(); }
static int be_position(void *c,uint64_t *p,uint64_t *u){ __builtin_trap(); }
int x9_audio_register_backend(const struct x9_audio_backend *be)
{
    ++registrations;
    return be->verified==X9_AUDIO_REQUIRED ? 0 : EINVAL;
}
"""
CHECK = r"""
int main(void)
{
    CHECK(x9_speaker_backend_register()==ENXIO);
    b.lazy=true;
    CHECK(x9_speaker_backend_register()==ENXIO);
    CHECK(b.lazy && !registrations && !holds && !released && !spk_be_lock);
    CHECK(!x9_speaker_backend_hold_for_mic() && x9_speaker_backend_base_held());
    CHECK(x9_speaker_backend_register()==ENXIO); /* AP hold, not PA calibration */
    b.lazy=false; /* eager hold must not swap out the mic's shared base either */
    CHECK(x9_speaker_backend_register()==ENXIO);
    owner.owner=X9AudioResourceMic;
    CHECK(x9_speaker_backend_register()==ESTALE);
    owner.owner=X9AudioResourceSpeaker; owner.ticket=4;
    CHECK(x9_speaker_backend_register()==ESTALE);
    owner.ticket=b.ticket; owner.held_error=EIO;
    CHECK(x9_speaker_backend_register()==EIO);
    owner.held_error=0; status_error=EIO;
    CHECK(x9_speaker_backend_register()==EIO);
    status_error=0;
    CHECK(!x9_speaker_backend_hold_for_mic() && x9_speaker_backend_base_held());
    b.broken=true;
    CHECK(x9_speaker_backend_register()==EIO);
    CHECK(x9_speaker_backend_hold_for_mic()==EIO && !x9_speaker_backend_base_held());
    CHECK(!registrations && holds==1 && !released && !spk_be_lock);
    return 0;
}
"""


class SpeakerAdmission(unittest.TestCase):
    def test_ap_hold_is_not_a_protected_output(self):
        src = (DEV / 'x9_speaker_bringup.c').read_text()
        state = src[src.index('#define DMA_BYTES'):src.index('/* audio43:')]
        mic = src[src.index('int x9_speaker_backend_hold_for_mic('):
                  src.index('static int be_start_locked(', src.index('int x9_speaker_backend_base_held('))]
        register = src[src.index('int x9_speaker_backend_register('):]
        with tempfile.TemporaryDirectory() as directory:
            exe = pathlib.Path(directory) / 'check'
            subprocess.run([os.getenv('CC', 'cc'), '-x', 'c', '-std=c11', '-Wall', '-Werror',
                            '-I', DEV, *shlex.split(os.getenv('CFLAGS', '')), '-o', exe, '-'],
                           input=PREAMBLE+state+STUBS+mic+register+CHECK, text=True, check=True)
            subprocess.run([exe], check=True)


if __name__ == '__main__':
    unittest.main()

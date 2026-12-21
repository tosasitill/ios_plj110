"""Compile actual XNU ring producer/read with single-threaded host shims."""
from pathlib import Path
import tempfile, subprocess

dev = Path(__file__).resolve().parents[1] / 'kernel/src/bsd/dev'
src = (dev / 'plj110_microphone.c').read_text()
code = r'''
#include "plj110_microphone.h"
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/param.h>
#define IO_NDELAY 1
#include <time.h>
#define lck_mtx_lock(x) ((void)0)
#define lck_mtx_unlock(x) ((void)0)
#define lck_mtx_try_lock(x) true
#define mach_absolute_time() 100
#define wakeup(x) ((void)0)
#define msleep(...) EWOULDBLOCK
#define user_ssize_t long
struct uio {long n; int16_t pcm[8];};
#define uio_resid(u) ((u)->n)
static int uiomove(char *p,int n,struct uio *u){
 memcpy(u->pcm,p,n);u->n-=n;return 0;
}
static struct plj110_mic_status st;
static unsigned head,count,deliver_peak;
static uint64_t deliver_logged_at;
static int16_t ring[PLJ110_MIC_RING_FRAMES],read_pcm[PLJ110_MIC_MAX_READ_FRAMES];
''' + src[src.index('int plj110_mic_deliver('):src.index('void plj110_mic_backend_fault(')] + src[src.index('static int mic_read('):src.index('static const struct cdevsw mic_cdev')] + r'''
int main(void){
 st.generation=3;st.flags=PLJ110_MIC_RUNNING;head=PLJ110_MIC_RING_FRAMES-1;
 int16_t data[]={-32768,17,42};struct uio u={6};
 assert(plj110_mic_deliver(2,data,2,1)==ESTALE);
 assert(!plj110_mic_deliver(3,data,2,1));
 assert(mic_read(1,&u,1)==EAGAIN && count==2 && u.n==6);
 assert(!plj110_mic_deliver(3,data+2,1,2));
 assert(!mic_read(1,&u,1) && !memcmp(data,u.pcm,6) && !count && st.read_frames==3);
 u.n=2;st.flags=PLJ110_MIC_FAULT;st.last_errno=EOVERFLOW;
 assert(mic_read(1,&u,1)==EOVERFLOW);
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'pcm'
    subprocess.run(['cc','-I',dev,'-x','c','-','-o',exe],input=code,text=True,check=True)
    subprocess.run([exe],check=True)

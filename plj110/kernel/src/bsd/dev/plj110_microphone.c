/* Bounded PCM capture for MT6993. No hardware access until a real backend is
 * registered and a permitted client explicitly starts recording. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/kauth.h>
#include <sys/file_internal.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <miscfs/devfs/devfs.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <pexpert/device_tree.h>
#include "plj110_microphone.h"
#include "plj110_mic_mt6993.h"
#include "plj110_mic_bringup.h"
_Static_assert(sizeof(struct plj110_mic_status)==104,"PCM status ABI size");

extern int plj110_early_is(void);
extern int plj110_arg(const char *, int);
LCK_GRP_DECLARE(mic_group, "plj110-microphone");
LCK_MTX_DECLARE(mic_lock, &mic_group);
LCK_MTX_DECLARE(mic_control_lock, &mic_group);
LCK_MTX_DECLARE(mic_read_lock, &mic_group);
static struct plj110_mic_status st = {.version=1, .rate=PLJ110_MIC_RATE,
    .channels=1, .sample_bits=16, .source=PLJ110_MIC_SOURCE_INTERNAL,
    .read_contract=PLJ110_MIC_READ_EXACT_NONBLOCK,.max_read_frames=PLJ110_MIC_MAX_READ_FRAMES};
static struct plj110_mic_backend hw;
static int16_t ring[PLJ110_MIC_RING_FRAMES];
static uint32_t head, count;
static bool opened, hardware_active;
static unsigned deliver_peak; static uint64_t deliver_logged_at;
/* Memory-only boot mode. PID1 uses the same ADT/explicit-arg decision as
 * devfs; it must not independently default plj110_mic or infer DMA readiness. */
int plj110_microphone_mode(void)
{ return (int)__atomic_load_n(&st.mode, __ATOMIC_ACQUIRE); }
/* Protected across uiomove by mic_read_lock. Do not add an 8KiB buffer to
 * the kernel stack or allocate from the real-time nonblocking read path. */
static int16_t read_pcm[PLJ110_MIC_MAX_READ_FRAMES];

static bool permitted(struct proc *p)
{
    uid_t uid=kauth_cred_getuid(kauth_cred_get());
    char name[32]={0};
    if(!uid)return true;
    proc_name(proc_pid(p),name,sizeof(name));
    return uid==501 && (!strcmp(name,"mediaserverd") || !strcmp(name,"audiomxd"));
}
/* control + PCM locks held; no backend may wait for a worker with PCM locked. */
static int stop_locked(void)
{
    bool active=hardware_active;
    st.flags&=~PLJ110_MIC_RUNNING;
    ++st.generation; head=count=0;
    wakeup(&count);
    int e=0;
    if(active) {
        lck_mtx_unlock(&mic_lock);
        e=hw.stop();
        lck_mtx_lock(&mic_lock);
        if(!e) {
            hardware_active=false;
            /* A board that has only qualified one cold transaction cannot
             * advertise restart readiness after that transaction is spent. */
            if(hw.flags&PLJ110_MIC_BACKEND_COLD_ONESHOT)st.flags&=~PLJ110_MIC_READY;
        }
        else {st.flags|=PLJ110_MIC_FAULT;st.flags&=~PLJ110_MIC_READY;st.last_errno=e;}
    }
    return e;
}
int plj110_mic_register_backend(const struct plj110_mic_backend *p)
{
    if(!p || p->version!=3 || (p->flags&~PLJ110_MIC_BACKEND_COLD_ONESHOT) || !p->start || !p->commit || !p->stop)return EINVAL;
    lck_mtx_lock(&mic_control_lock);lck_mtx_lock(&mic_lock);
    int e=st.mode!=2?EPERM:hw.version?EBUSY:0;
    if(!e) {hw=*p;st.supported_sources=PLJ110_MIC_SOURCE_INTERNAL;st.flags=PLJ110_MIC_READY;}
    lck_mtx_unlock(&mic_lock);lck_mtx_unlock(&mic_control_lock);return e;
}
int plj110_mic_deliver(uint64_t generation,const int16_t *pcm,uint32_t frames,uint64_t time)
{
    if(!pcm || !frames || frames>PLJ110_MIC_RING_FRAMES || !time)return EINVAL;
    lck_mtx_lock(&mic_lock);int e=0;
    if(!(st.flags&PLJ110_MIC_RUNNING) || generation!=st.generation)e=ESTALE;
    else if(time<=st.last_host_time || time>mach_absolute_time())e=EINVAL;
    else if(count+frames>PLJ110_MIC_RING_FRAMES) {
        /* Refuse an entire incoming block rather than overwrite old PCM
         * and let a consumer present the gap as continuous audio. The
         * backend must stop/fault on this error; drops are visible first. */
        st.dropped_frames+=frames;e=ENOBUFS;
    }
    else {
        uint32_t tail=(head+count)%PLJ110_MIC_RING_FRAMES;
        uint32_t n=MIN(frames,PLJ110_MIC_RING_FRAMES-tail);
        memcpy(ring+tail,pcm,n*2);memcpy(ring,pcm+n,(frames-n)*2);
        count+=frames;st.captured_frames+=frames;st.last_host_time=time;
        for(uint32_t i=0;i<frames;i++){int v=pcm[i];unsigned a=(unsigned)(v<0?-v:v);
            if(a>deliver_peak)deliver_peak=a;}
        if(st.captured_frames-deliver_logged_at>=PLJ110_MIC_RATE){
            deliver_logged_at=st.captured_frames;
            printf("PLJ110 MIC: peak=%u frames=%llu dropped=%llu\n",deliver_peak,
                   st.captured_frames,st.dropped_frames);}
        wakeup(&count);
    }
    lck_mtx_unlock(&mic_lock);return e;
}
void plj110_mic_backend_fault(uint64_t generation,int error)
{
    lck_mtx_lock(&mic_lock);
    if(generation==st.generation) {
        st.flags=PLJ110_MIC_FAULT;st.last_errno=error?error:EIO;
        ++st.generation;head=count=0;wakeup(&count);
    }
    lck_mtx_unlock(&mic_lock);
}
void plj110_mic_backend_drop(uint64_t generation,uint32_t frames)
{
    lck_mtx_lock(&mic_lock);
    if(generation==st.generation)st.dropped_frames+=frames;
    lck_mtx_unlock(&mic_lock);
}
static int mic_open(dev_t d,int f,__unused int t,struct proc *p)
{
    if(f&FWRITE)return EACCES;
    if(minor(d)==0)return 0; /* separate status node: never starts capture */
    if(minor(d)!=1 || !permitted(p))return EPERM;
    lck_mtx_lock(&mic_control_lock);lck_mtx_lock(&mic_lock);
    int e=opened?EBUSY:0;if(!e)opened=true;
    lck_mtx_unlock(&mic_lock);lck_mtx_unlock(&mic_control_lock);return e;
}
static int mic_close(dev_t d,__unused int f,__unused int t,__unused struct proc *p)
{
    if(minor(d)!=1)return 0;
    lck_mtx_lock(&mic_control_lock);lck_mtx_lock(&mic_lock);
    int e=stop_locked();opened=false;
    /* No retained recording from the previous session. Static storage avoids
     * freeing memory while a canceled read or DMA completion is returning. */
    bzero(ring,sizeof(ring));
    lck_mtx_unlock(&mic_lock);lck_mtx_unlock(&mic_control_lock);return e;
}
static int mic_ioctl(dev_t d,u_long cmd,caddr_t data,__unused int f,struct proc *p)
{
    if(cmd==PLJ110_MIC_GET_HARDWARE) {
        plj110_mic_mt6993_get_hardware((void *)data);return 0;
    }
    if(cmd==PLJ110_MIC_GET_BOARD) {
        plj110_mic_mt6993_get_board((void *)data);return 0;
    }
    if(cmd==PLJ110_MIC_GET_AFE) {
        plj110_mic_mt6993_get_afe((void *)data);return 0;
    }
    if(cmd==PLJ110_MIC_GET_ANALOG) {
        plj110_mic_mt6993_get_analog((void *)data);return 0;
    }
    if(cmd==PLJ110_MIC_GET_DIGITAL) {
        plj110_mic_mt6993_get_digital((void *)data);return 0;
    }
    if(cmd==PLJ110_MIC_GET_DMA) {
        plj110_mic_mt6993_get_dma((void *)data);return 0;
    }
    if(cmd==PLJ110_MIC_GET_SIGNAL) {
        plj110_mic_mt6993_get_signal((void *)data);return 0;
    }
    if(cmd==PLJ110_MIC_POWER_PROBE || cmd==PLJ110_MIC_CALIBRATE || cmd==PLJ110_MIC_ANALOG_L || cmd==PLJ110_MIC_DIGITAL_L) {
        if(minor(d)!=0 || kauth_cred_getuid(kauth_cred_get())!=0)return EPERM;
        /* mode1/status remain strictly passive. No implicit capture backend. */
        /* mode is immutable after devfs publication. The AFE lock serializes
         * probe against registration/capture; don't invert register's
         * AFE -> mic_control lock order here. */
        if(st.mode!=2)return EPERM;
        if(cmd==PLJ110_MIC_DIGITAL_L)return plj110_mic_mt6993_digital_l();
        if(cmd==PLJ110_MIC_ANALOG_L)return plj110_mic_mt6993_analog_l();
        return cmd==PLJ110_MIC_CALIBRATE?plj110_mic_mt6993_calibrate():plj110_mic_mt6993_power_probe();
    }
    if(cmd==PLJ110_MIC_GET_STATUS || cmd==PLJ110_MIC_GET_STATUS_NOWAIT) {
        if(cmd==PLJ110_MIC_GET_STATUS_NOWAIT) {
            if(!lck_mtx_try_lock(&mic_lock))return EAGAIN;
        } else lck_mtx_lock(&mic_lock);
        st.queued_frames=count;
        memcpy(data,&st,sizeof(st));lck_mtx_unlock(&mic_lock);return 0;
    }
    if(cmd!=PLJ110_MIC_START && cmd!=PLJ110_MIC_STOP)return ENOTTY;
    if(minor(d)!=1 || !permitted(p))return EPERM;
    lck_mtx_lock(&mic_control_lock);lck_mtx_lock(&mic_lock);int e=0;
    if(cmd==PLJ110_MIC_STOP)e=stop_locked();
    else {
        const struct plj110_mic_config *c=(const void *)data;
        if(c->version!=1 || c->rate!=PLJ110_MIC_RATE || c->channels!=1 || c->sample_bits!=16 ||
           c->source!=PLJ110_MIC_SOURCE_INTERNAL || c->reserved[0] || c->reserved[1] || c->reserved[2])e=EINVAL;
        else if(st.mode!=2 || !(st.flags&PLJ110_MIC_READY) || (st.flags&PLJ110_MIC_FAULT))e=ENXIO;
        else if(st.flags&PLJ110_MIC_RUNNING)e=EBUSY;
        else {
            head=count=0;++st.generation;st.last_host_time=0;deliver_peak=0;deliver_logged_at=0;
            st.captured_frames=st.read_frames=st.dropped_frames=0;st.last_errno=0;
            uint64_t generation=st.generation;
            hardware_active=true;
            lck_mtx_unlock(&mic_lock);e=hw.start(generation);lck_mtx_lock(&mic_lock);
            if(!e && generation==st.generation && !(st.flags&PLJ110_MIC_FAULT)) {
                /* Publish PCM acceptance before authorizing the DMA worker.
                 * Keep control serialization, but never hold mic_lock across
                 * AFE callbacks: the worker takes AFE -> PCM locks. */
                st.flags|=PLJ110_MIC_RUNNING;
                lck_mtx_unlock(&mic_lock);e=hw.commit(generation);lck_mtx_lock(&mic_lock);
            }
            if(!e && (generation!=st.generation || (st.flags&PLJ110_MIC_FAULT)))
                e=st.last_errno?st.last_errno:EIO;
            if(e) {
                /* audio43: EBUSY = shared audio lease/AFE owned by the speaker
                 * (or a refused admission before any capture state). The
                 * backend's own guards (dma_stuck, RESTORE_FAILED) stay
                 * sticky inside it, so only a clean stop may keep READY. */
                bool busy=e==EBUSY;
                if(!busy){st.flags|=PLJ110_MIC_FAULT;st.flags&=~PLJ110_MIC_READY;}
                st.last_errno=e;
                int off=stop_locked();
                if(busy && off){st.flags|=PLJ110_MIC_FAULT;st.flags&=~PLJ110_MIC_READY;}
                /* The HAL's readiness gate requires last_errno==0. */
                if(busy && !off)st.last_errno=0;
                printf("PLJ110 MIC: START refused -> %d stop=%d (%s)\n",e,off,
                    busy && !off?"busy, READY kept, retry allowed":"FAULT for this boot");
            } else printf("PLJ110 MIC: START -> 0 gen=%llu\n",(unsigned long long)st.generation);
        }
    }
    lck_mtx_unlock(&mic_lock);lck_mtx_unlock(&mic_control_lock);return e;
}
static int mic_read(dev_t d,struct uio *uio,int flags)
{
    if(minor(d)!=1)return ENOTSUP;
    if(uio_resid(uio)<0 || uio_resid(uio)%2)return EINVAL;
    if(!uio_resid(uio))return 0;
    bool nonblock=flags&IO_NDELAY;
    if(nonblock) {if(!lck_mtx_try_lock(&mic_read_lock))return EAGAIN;}
    else lck_mtx_lock(&mic_read_lock);
    if(nonblock && !lck_mtx_try_lock(&mic_lock)) {
        lck_mtx_unlock(&mic_read_lock);return EAGAIN;
    }
    if(!nonblock)lck_mtx_lock(&mic_lock);
    int e=0;uint64_t generation=st.generation;
    if(st.flags&PLJ110_MIC_FAULT)e=st.last_errno?st.last_errno:EIO;
    else if(!(st.flags&PLJ110_MIC_RUNNING))e=ENXIO;
    else if(!count && !nonblock) {
        struct timespec timeout={0,100000000};
        e=msleep(&count,&mic_lock,PCATCH,"plj110-mic",&timeout);
        if(e==EWOULDBLOCK)e=EAGAIN;
    }
    if((!e || e==EAGAIN) && (st.flags&PLJ110_MIC_FAULT))e=st.last_errno?st.last_errno:EIO;
    if(!e && (generation!=st.generation || !(st.flags&PLJ110_MIC_RUNNING)))e=ECANCELED;
    uint32_t wanted=(uint32_t)MIN((uint64_t)uio_resid(uio)/2,
        nonblock?PLJ110_MIC_MAX_READ_FRAMES:512u);
    /* Check the whole bounded request under the same PCM lock as dequeue.
     * An underflow must not move head/count or spend half a HAL cycle. */
    if(!e && (!count || (nonblock && count<wanted)))e=EAGAIN;
    uint32_t n=e?0:MIN(wanted,count);
    for(uint32_t i=0;i<n;i++)read_pcm[i]=ring[(head+i)%PLJ110_MIC_RING_FRAMES];
    head=(head+n)%PLJ110_MIC_RING_FRAMES;count-=n;
    lck_mtx_unlock(&mic_lock);
    if(n) {
        user_ssize_t before=uio_resid(uio);e=uiomove((char *)read_pcm,n*2,uio);
        lck_mtx_lock(&mic_lock);
        if(generation==st.generation) {
            uint32_t transferred=(uint32_t)(before-uio_resid(uio))/2;
            st.read_frames+=transferred;st.dropped_frames+=n-transferred;
        }
        lck_mtx_unlock(&mic_lock);
    }
    if(n)bzero(read_pcm,n*2);
    lck_mtx_unlock(&mic_read_lock);return e;
}
static const struct cdevsw mic_cdev={.d_open=mic_open,.d_close=mic_close,
    .d_read=mic_read,.d_write=eno_rdwrt,.d_ioctl=mic_ioctl,.d_stop=eno_stop,
    .d_reset=eno_reset,.d_select=eno_select,.d_mmap=eno_mmap,.d_strategy=eno_strat};
void plj110_microphone_init(void)
{
    if(!plj110_early_is())return;
    /* ADT is a mode-only fallback, not a readiness/ownership assertion.
     * Explicit plj110_mic=0 also overrides it. Reject malformed properties.
     * No ADT property: mode 2 (native capture, default since audio47). */
    int fallback=2;DTEntry chosen;const void *p=NULL;unsigned size=0;
    if(SecureDTLookupEntry(NULL,"/chosen",&chosen)==kSuccess &&
       SecureDTGetProperty(chosen,"plj110-microphone-mode",&p,&size)==kSuccess && size==4) {
        uint32_t value=0;memcpy(&value,p,sizeof(value));
        if(value<=2)fallback=(int)value;
    }
    int mode=plj110_arg("plj110_mic",fallback);if(mode!=1 && mode!=2)return;
    if(st.mode)return;__atomic_store_n(&st.mode,mode,__ATOMIC_RELEASE);
    int major=cdevsw_add(-1,&mic_cdev);
    if(major<0){st.last_errno=ENXIO;return;}
    if(!devfs_make_node(makedev(major,0),DEVFS_CHAR,501,501,0644,"plj110-mic-status") ||
       !devfs_make_node(makedev(major,1),DEVFS_CHAR,501,501,0600,"plj110-mic"))st.last_errno=ENOMEM;
    if(mode==2 && !st.last_errno && !plj110_arg("plj110_mic_boot",0) && plj110_arg("plj110_mic_bind",1))
        (void)plj110_mic_bringup_bind();
    printf("PLJ110 MIC: mode=%d PCM=48000/mono/S16; backend=%u; no synthetic samples\n",mode,hw.version);
}
static void capture_account(struct plj110_mic_capture_result *r)
{
    while(count) {
        int16_t v=ring[head];head=(head+1)%PLJ110_MIC_RING_FRAMES;count--;
        if(r->frames<8)r->first[r->frames]=v;
        if(!r->frames || v<r->min)r->min=v;
        if(!r->frames || v>r->max)r->max=v;
        if(!v)r->zeros++;
        r->sum+=v;r->sum_squares+=(uint64_t)((int32_t)v*(int32_t)v);r->frames++;
    }
}
int plj110_mic_kernel_capture(uint32_t ms,struct plj110_mic_capture_result *r)
{
    if(!r)return EINVAL;
    bzero(r,sizeof(*r));
    if(ms<100 || ms>5000)return EINVAL;
    lck_mtx_lock(&mic_control_lock);lck_mtx_lock(&mic_lock);
    int e=opened?EBUSY:(st.mode!=2 || !(st.flags&PLJ110_MIC_READY) || (st.flags&PLJ110_MIC_FAULT))?ENXIO:
        (st.flags&PLJ110_MIC_RUNNING)?EBUSY:0;
    if(e){r->start_errno=e;lck_mtx_unlock(&mic_lock);lck_mtx_unlock(&mic_control_lock);return e;}
    opened=true; /* userspace cannot open/steal the stream meanwhile */
    head=count=0;++st.generation;st.last_host_time=0;deliver_peak=0;deliver_logged_at=0;
    st.captured_frames=st.read_frames=st.dropped_frames=0;st.last_errno=0;
    uint64_t generation=st.generation;
    hardware_active=true;
    lck_mtx_unlock(&mic_lock);e=hw.start(generation);lck_mtx_lock(&mic_lock);
    if(!e && generation==st.generation && !(st.flags&PLJ110_MIC_FAULT)) {
        st.flags|=PLJ110_MIC_RUNNING;
        lck_mtx_unlock(&mic_lock);e=hw.commit(generation);lck_mtx_lock(&mic_lock);
    }
    if(!e && (generation!=st.generation || (st.flags&PLJ110_MIC_FAULT)))e=st.last_errno?st.last_errno:EIO;
    r->start_errno=e;
    if(!e) {
        uint64_t end,now=mach_absolute_time();
        nanoseconds_to_absolutetime((uint64_t)ms*1000000ull,&end);end+=now;
        while(now<end) {
            capture_account(r);
            if(generation!=st.generation || !(st.flags&PLJ110_MIC_RUNNING)) {
                r->run_errno=st.last_errno?st.last_errno:EIO;break;
            }
            struct timespec t={0,20000000};
            (void)msleep(&count,&mic_lock,0,"plj110-mic-boot",&t);
            now=mach_absolute_time();
        }
        if(generation==st.generation && (st.flags&PLJ110_MIC_RUNNING)) {
            capture_account(r);
            if(!r->frames)r->run_errno=ETIMEDOUT;
        } else if(!r->run_errno)r->run_errno=st.last_errno?st.last_errno:EIO;
    }
    r->captured=st.captured_frames;r->dropped=st.dropped_frames;r->last_errno=st.last_errno;
    if(e){st.flags|=PLJ110_MIC_FAULT;st.flags&=~PLJ110_MIC_READY;st.last_errno=e;}
    r->stop_errno=stop_locked();
    opened=false;
    lck_mtx_unlock(&mic_lock);lck_mtx_unlock(&mic_control_lock);
    return e?e:r->run_errno?r->run_errno:r->stop_errno;
}

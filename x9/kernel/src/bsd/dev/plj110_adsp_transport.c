/* Independent implementation of OPPO ADSP-v3 mtk-mbox/adsp_core wire ABI.
 * Polling deliberately has no IRQ consumer racing slot copies/clear.
 * Physical board bring-up and audio shared-DMA descriptors remain separate. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include "plj110_adsp_transport.h"
#include "plj110_ipi_dma.h"
extern int plj110_early_is(void);
extern int plj110_arg(const char *,int);

enum { SET=0x100/4, CLR=0x10c/4, AUDIO_IPI=9, READY_IPI=13,
       WDT_IPI=0, IPI_COUNT=35, EVENT_COUNT=16 };
struct transport {
    struct plj110_adsp_platform hw;
    PLJ110AudioDSPStatus status;
    bool registered, powered, halted;
    int access_error;
    uint32_t head, count;
    struct plj110_adsp_event events[EVENT_COUNT];
};
LCK_GRP_DECLARE(adsp_group,"plj110-adsp");
LCK_MTX_DECLARE(adsp_lock0,&adsp_group);
LCK_MTX_DECLARE(adsp_lock1,&adsp_group);
static struct transport cores[2];
_Static_assert(sizeof(PLJ110AudioDSPStatus)==128,"ADSP cached status v2 size");
static lck_mtx_t *locks[2]={&adsp_lock0,&adsp_lock1};

static uint32_t rd(volatile uint32_t *p)
{
    uint32_t v=*p; __asm__ volatile("dmb oshld":::"memory"); return v;
}
static void wr(volatile uint32_t *p,uint32_t v)
{
    *p=v; __asm__ volatile("dsb sy":::"memory");
}
static uint64_t deadline(uint32_t milliseconds)
{
    uint64_t ticks; nanoseconds_to_absolutetime((uint64_t)milliseconds*1000000,&ticks);
    return mach_absolute_time()+ticks;
}
static void pause_poll(void) { delay_for_interval(1,1000*NSEC_PER_USEC); }
/* Bounded raw evidence for AUDIO_IPI and malformed RX (first 16 per boot). */
static uint32_t raw_logs;
static void raw_log(const char *why,uint32_t core,uint32_t pending,uint32_t id,uint32_t len,const uint8_t *d)
{
    if(raw_logs>=16)return; raw_logs++;
    uint32_t w[4]={0,0,0,0};
    for(unsigned i=0;d && i<16 && i<len;i++)w[i/4]|=(uint32_t)d[i]<<((i%4)*8);
    printf("PLJ110 ADSP RX: %s core=%u pending=%x ipi=%u len=%u hdr=%08x %08x %08x %08x\n",
           why,core,pending,id,len,w[0],w[1],w[2],w[3]);
}
/* OPPO check_msg_format: the slot may be longer than the message; only a
 * SHORTER slot is an error. Trim to header+payload before strict decode. */
static uint32_t audio_bytes(const uint8_t *p,uint32_t n)
{
    if(n<16)return n;
    uint32_t size=p[4]==1?((uint32_t)p[8]|((uint32_t)p[9]<<8)|((uint32_t)p[10]<<16)|((uint32_t)p[11]<<24)):
                  p[4]==2?PLJ110_DSP_DMA_INFO_BYTES:0;
    if(size>PLJ110_DSP_PAYLOAD_MAX)return n;
    return n>=16+size?16+size:n;
}
static int poison(struct transport *t,int error)
{
    if(!t->status.primary_error)t->status.primary_error=(uint32_t)error;
    t->status.state=PLJ110DSPQuarantined; t->status.error=t->status.primary_error;
    return error;
}
static void begin_operation(struct transport *t)
{t->access_error=0;t->status.primary_error=t->status.cleanup_error=0;}
static int qualify(struct transport *t,uint32_t stage)
{
    if(t->access_error)return t->access_error;
    if(t->status.lease_checks!=UINT64_MAX)t->status.lease_checks++;
    int e=!t->powered || !t->hw.power_held(t->hw.context)?ENXIO:t->hw.validate(t->hw.context);
    if(e==EAGAIN)e=EIO; /* not an empty receive or a safe no-send retry */
    if(e) {
        t->access_error=e;
        if(!t->status.lease_error){t->status.lease_error=(uint32_t)e;t->status.guard_stage=stage;}
        return poison(t,e);
    }
    return 0;
}
static int queue_event(struct transport *t,const struct plj110_adsp_event *e)
{
    if(t->count==EVENT_COUNT) {
        t->status.event_overflows++; return poison(t,ENOBUFS);
    }
    t->events[(t->head+t->count)%EVENT_COUNT]=*e;
    t->count++; t->status.event_pending=t->count; return 0;
}
/* Caller holds power/wake ownership and core mutex. Copy the outer header
 * once; bound its untrusted byte length BEFORE touching payload. DSP holds
 * this pin until CLR, so the copied slot is stable. Tail padding is ignored.
 * Linux sends fixed 60-slot direct RX; len remains the inner byte length. */
static int receive(struct transport *t,struct plj110_adsp_event *e,uint32_t stage)
{
    int error=qualify(t,stage);if(error)return error;
    uint32_t pending=rd(t->hw.rx+CLR);
    if(!pending)return EAGAIN;
    if(pending!=1) {raw_log("pending",t->hw.core,pending,0,0,NULL);t->status.malformed++; return poison(t,EPROTO);} /* never clear another pin */
    uint32_t id=rd(t->hw.rx),len=rd(t->hw.rx+1);
    /* options/reserved are not validated on RX: OPPO's RX handler ignores
     * them and no captured firmware reply proves an echo requirement. */
    if(id>=IPI_COUNT || len>PLJ110_ADSP_EVENT_BYTES) {
        raw_log("size",t->hw.core,pending,id,len,NULL);
        wr(t->hw.rx+CLR,1); t->status.malformed++; return poison(t,EMSGSIZE);
    }
    bzero(e,sizeof(*e)); e->id=id; e->length=len; e->generation=t->status.generation;
    for(uint32_t i=0;i<len;i+=4) {
        uint32_t v=rd(t->hw.rx+4+i/4);
        for(uint32_t j=0;j<4 && i+j<len;j++)e->data[i+j]=(uint8_t)(v>>(j*8));
    }
    wr(t->hw.rx+CLR,1); /* release only after complete private copy */
    t->status.received++; t->status.last_ipi=id; return 0;
}
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
}
static int dispatch(struct transport *t,const struct plj110_adsp_event *e,
                    const struct plj110_dsp_message *request,
                    struct plj110_dsp_message *reply,bool *matched)
{
    if(e->id==WDT_IPI)return poison(t,EIO);
    if(e->id==READY_IPI) {
        if(e->length!=4 || get32(e->data)!=t->hw.core) {
            raw_log("ready",t->hw.core,1,e->id,e->length,e->data);
            t->status.malformed++; return poison(t,EPROTO);
        }
        /* A READY while running is an unrequested DSP restart, not recovery
         * of a timed-out command or permission to reuse its task/message ID. */
        if(t->status.state!=PLJ110DSPBooting)return poison(t,ESTALE);
        t->status.state=PLJ110DSPOnline; t->status.ready_count++; return 0;
    }
    if(e->id==AUDIO_IPI) {
        struct plj110_dsp_message m;
        int error=plj110_dsp_decode(e->data,audio_bytes(e->data,e->length),&m);
        raw_log(error?"audio-bad":"audio",t->hw.core,1,e->id,e->length,e->data);
        /* FROM_DSP to KERNEL or HAL are both legal (OPPO forwards TO_HAL
         * messages to the HAL path); only TO_KERNEL can complete a request. */
        /* An ACK_BACK echoes the request's layers; any other DSP message
         * must be FROM_DSP to KERNEL or HAL. */
        if(error || (m.ack!=PLJ110DSPAckBack && (m.source!=2 || m.target>1))) {
            t->status.malformed++; return poison(t,error?error:EPROTO);
        }
        if(m.ack!=PLJ110DSPAckBack && m.target==0)return queue_event(t,e);
        if(m.ack==PLJ110DSPAckBack) {
            if(!request || !plj110_dsp_ack_matches(request,&m) || *matched) {
                t->status.stray_acks++; return poison(t,ESTALE);
            }
            *reply=m; *matched=true; t->status.matched_acks++; return 0;
        }
    }
    return queue_event(t,e); /* logger/timesync/audio events, no callback recursion */
}
static int finish_wake(struct transport *t,int error)
{
    if(error && error!=EAGAIN && !t->status.primary_error)t->status.primary_error=(uint32_t)error;
    int release=t->hw.wake_unlock(t->hw.context);
    if(release) {
        t->status.wake_errors++;t->status.cleanup_error=(uint32_t)release;
        poison(t,t->status.primary_error?(int)t->status.primary_error:release);
        return error && error!=EAGAIN?error:release;
    }
    if(error && error!=EAGAIN)t->status.error=(uint32_t)error;
    return error;
}
int plj110_adsp_register_transport(const struct plj110_adsp_platform *p)
{
    int mode=plj110_arg("plj110_audio",0);
    if(!plj110_early_is() || (mode!=1 && mode!=2))return ENXIO;
    if(mode==2 && p && p->core==1 && plj110_arg("plj110_dsp_dual",0)!=1)return ENXIO;
    if(!p || p->version!=PLJ110_ADSP_PLATFORM_VERSION || p->core>=2 || !p->tx || !p->rx || p->tx==p->rx ||
       ((uintptr_t)p->tx&3) || ((uintptr_t)p->rx&3) || !p->power_on || !p->power_off ||
       !p->stop_and_reset || !p->core_start || !p->wake_lock || !p->wake_unlock ||
       !p->power_held || !p->validate)return EINVAL;
    lck_mtx_lock(locks[p->core]); struct transport *t=&cores[p->core];
    int e=t->registered?EBUSY:0;
    if(!e) {
        t->hw=*p; t->registered=true;
        t->status.version=PLJ110_AUDIO_DSP_STATUS_VERSION; t->status.core=p->core; t->status.state=PLJ110DSPOffline;
    }
    lck_mtx_unlock(locks[p->core]); return e;
}
int plj110_adsp_status(uint32_t core,PLJ110AudioDSPStatus *s)
{
    if(core>=2 || !s)return EINVAL;
    lck_mtx_lock(locks[core]); *s=cores[core].status;
    s->version=PLJ110_AUDIO_DSP_STATUS_VERSION; s->core=core;
    lck_mtx_unlock(locks[core]); return 0;
}
int plj110_adsp_boot(uint32_t core)
{
    if(core>=2)return EINVAL;
    lck_mtx_lock(locks[core]); struct transport *t=&cores[core]; int e=0;
    if(!t->registered)e=ENXIO;
    else if(t->status.state==PLJ110DSPOnline || t->status.state==PLJ110DSPBooting)e=EBUSY;
    else if(t->status.generation==UINT32_MAX)e=EOVERFLOW; /* never reuse a reset generation */
    else {
        begin_operation(t);t->status.lease_error=t->status.guard_stage=0;
        bool reset_ok=false;
        /* Partial power-on/reset failure is retained for explicit shutdown,
         * not automatically retried with another destructive reset. */
        if(!t->powered) {
            e=t->hw.power_on(t->hw.context);
            if(!e)t->powered=true;
            else t->powered=t->hw.power_held(t->hw.context);
        }
        if(!e){t->halted=false;e=t->hw.stop_and_reset(t->hw.context);}
        if(!e){reset_ok=true;e=qualify(t,PLJ110DSPGuardBoot);}
        if(!e)t->halted=true;
        if(!e) {
            t->status.generation++;
            t->head=t->count=t->status.event_pending=0; bzero(t->events,sizeof(t->events));
            /* Core is HALTED. Discard old inbound pin, never clear AP's TX
             * bit ourselves to hide a firmware that has not consumed it. */
            uint32_t pending=rd(t->hw.rx+CLR);
            if(pending&~1u)e=EPROTO;
            else if(pending)wr(t->hw.rx+CLR,1);
            if(!e && rd(t->hw.tx+SET))e=EBUSY;
        }
        if(!e) {
            t->status.state=PLJ110DSPBooting; t->status.error=0;
            t->halted=false; /* a failed start can still be executing */
            e=t->hw.core_start(t->hw.context);
        }
        uint64_t until=deadline(2000);
        while(!e && t->status.state==PLJ110DSPBooting) {
            if(mach_absolute_time()>=until) {t->status.timeouts++; e=ETIMEDOUT; break;}
            struct plj110_adsp_event event; bool matched=false;
            int r=receive(t,&event,PLJ110DSPGuardBoot);
            if(!r)e=dispatch(t,&event,NULL,NULL,&matched);
            else if(r!=EAGAIN)e=r;
            if(!e && mach_absolute_time()>=until){t->status.timeouts++;e=ETIMEDOUT;}
            if(!e && t->status.state==PLJ110DSPBooting) {
                if(mach_absolute_time()>=until) {t->status.timeouts++; e=ETIMEDOUT;}
                else pause_poll();
            }
        }
        if(e) {
            poison(t,e); /* preserve the main failure before any cleanup */
            /* stop is required even if core_start only partially succeeded.
             * Do NOT drop the power lease when reset failed. */
            if(t->powered && reset_ok && !t->access_error) {
                int off=qualify(t,PLJ110DSPGuardCleanup);
                if(!off){t->halted=false;off=t->hw.stop_and_reset(t->hw.context);}
                if(!off)off=qualify(t,PLJ110DSPGuardCleanup);
                if(!off)t->halted=true;
                if(!off)off=t->hw.power_off(t->hw.context);
                if(!off && t->hw.power_held(t->hw.context))off=EIO;
                if(!off)t->powered=false;
                t->status.cleanup_error=(uint32_t)off;
            } else if(t->powered)t->status.cleanup_error=(uint32_t)(t->access_error?t->access_error:e);
        }
    }
    if (!e)
        printf("PLJ110 ADSP: core %u READY generation=%u\n", core, t->status.generation);
    lck_mtx_unlock(locks[core]); return e;
}
static void discard_events(struct transport *t)
{
    t->head=t->count=t->status.event_pending=0; bzero(t->events,sizeof(t->events));
}
static int halt_locked(struct transport *t)
{
    if(!t->registered)return ENXIO;
    if(!t->powered)return 0;
    /* AFE's explicit quiesce and later restore may both ask to halt. Recheck
     * the retained physical lease, but do not replay an already completed
     * reset. A failed qualification requires the next explicit halt/reset. */
    if(t->halted && t->status.state==PLJ110DSPOffline && !t->access_error)
        return qualify(t,PLJ110DSPGuardStop);
    begin_operation(t);t->halted=false;
    int e=t->hw.stop_and_reset(t->hw.context);
    if(!e)e=qualify(t,PLJ110DSPGuardStop);
    if(!e)t->halted=true;
    return e;
}
static int release_locked(struct transport *t)
{
    if(!t->registered)return ENXIO;
    if(!t->powered)return 0;
    if(!t->halted || t->status.state==PLJ110DSPOnline || t->status.state==PLJ110DSPBooting)return EBUSY;
    int e=qualify(t,PLJ110DSPGuardCleanup);
    if(!e)e=t->hw.power_off(t->hw.context);
    if(!e && t->hw.power_held(t->hw.context))e=EIO;
    if(!e)t->powered=false;
    return e;
}
static void stopped(struct transport *t,int e)
{
    if(!t->registered)return;
    discard_events(t);
    if(e)poison(t,e);
    else {t->status.state=PLJ110DSPOffline;t->status.error=0;}
}
int plj110_adsp_halt(uint32_t core)
{
    if(core>=2)return EINVAL;
    lck_mtx_lock(locks[core]);struct transport *t=&cores[core];
    int e=halt_locked(t);stopped(t,e);
    lck_mtx_unlock(locks[core]);return e;
}
int plj110_adsp_release(uint32_t core)
{
    if(core>=2)return EINVAL;
    lck_mtx_lock(locks[core]);struct transport *t=&cores[core];
    int e=release_locked(t);
    /* Refusing premature release must not hide an online session or discard
     * its events. Only a physically halted core can reach successful release. */
    if(e && e!=EBUSY)poison(t,e);
    lck_mtx_unlock(locks[core]);return e;
}
int plj110_adsp_shutdown(uint32_t core)
{
    if(core>=2)return EINVAL;
    lck_mtx_lock(locks[core]); struct transport *t=&cores[core]; int e=0;
    if(!t->registered)e=ENXIO;
    else e=halt_locked(t);
    stopped(t,e);
    if(!e)e=release_locked(t);
    if(e && t->registered)poison(t,e);
    lck_mtx_unlock(locks[core]); return e;
}
int plj110_adsp_poll(uint32_t core)
{
    if(core>=2)return EINVAL;
    lck_mtx_lock(locks[core]); struct transport *t=&cores[core]; int e=0;
    if(t->status.state!=PLJ110DSPOnline)e=ENXIO;
    else {
        begin_operation(t);
        if((e=t->hw.wake_lock(t->hw.context))) {t->status.wake_errors++;poison(t,e);}
        else {
            struct plj110_adsp_event event; bool matched=false;
            e=receive(t,&event,PLJ110DSPGuardPoll);
            if(!e)e=dispatch(t,&event,NULL,NULL,&matched);
            e=finish_wake(t,e);
        }
    }
    lck_mtx_unlock(locks[core]); return e;
}
int plj110_adsp_next_event(uint32_t core,struct plj110_adsp_event *e)
{
    if(core>=2 || !e)return EINVAL;
    lck_mtx_lock(locks[core]); struct transport *t=&cores[core]; int r=EAGAIN;
    if(t->status.state!=PLJ110DSPOnline)r=ENXIO;
    else if(t->count) {
        *e=t->events[t->head]; bzero(&t->events[t->head],sizeof(*e));
        t->head=(t->head+1)%EVENT_COUNT; t->count--; t->status.event_pending=t->count; r=0;
    }
    lck_mtx_unlock(locks[core]); return r;
}
static int request_qualify(struct transport *t,uint32_t stage,
    const struct plj110_adsp_request_guard *g,const struct plj110_dsp_message *m)
{
    int e=qualify(t,stage);
    if(!e && g) {
        e=t->status.generation!=g->generation?ESTALE:g->validate(g->context,m);
        if(e==EAGAIN)e=EIO;
        if(e)e=poison(t,e);
    }
    return e;
}
static int request_common(uint32_t core,const struct plj110_dsp_message *request,
    struct plj110_dsp_message *reply,uint32_t timeout_ms,const struct plj110_adsp_request_guard *guard)
{
    if(core>=2 || !request || request->source!=1 || request->target!=2 ||
       request->ack==PLJ110DSPAckBack || (request->ack==PLJ110DSPNeedAck && !reply) ||
       !timeout_ms || timeout_ms>250)return EINVAL;
    if(request->type==PLJ110DSPDMA && !guard)return ENOTSUP;
    /* Own a private snapshot before locking or touching hardware. DMA is
     * region-index only and requires a fresh physical guard. */
    struct plj110_dsp_message message=*request;
    int e=plj110_ipi_dma_request_authorize(core,&message,guard);
    if(e)return e; /* Reject foreign GET/PAYLOAD/guard before wake/MMIO. */
    uint8_t wire[PLJ110_DSP_MESSAGE_MAX]={0}; uint32_t bytes=sizeof(wire);
    e=plj110_dsp_encode(&message,wire,&bytes); if(e)return e;
    lck_mtx_lock(locks[core]); struct transport *t=&cores[core];
    struct plj110_dsp_message answer; bool matched=false;
    if(t->status.state!=PLJ110DSPOnline)e=ENXIO;
    else {
        begin_operation(t);
        e=t->hw.wake_lock(t->hw.context);
        if(e){t->status.wake_errors++;poison(t,e);lck_mtx_unlock(locks[core]);return e;}
        e=request_qualify(t,PLJ110DSPGuardSend,guard,&message);
        /* Drain at most one preexisting event. If more remain, return EAGAIN
         * without a doorbell. A stale ACK cannot match the new request. */
        struct plj110_adsp_event event;
        int r=e?e:receive(t,&event,PLJ110DSPGuardSend);
        if(!r)e=dispatch(t,&event,NULL,NULL,&matched);
        else if(r!=EAGAIN)e=r;
        if(!e && rd(t->hw.rx+CLR))e=EAGAIN;
        if(!e && rd(t->hw.tx+SET))e=poison(t,EBUSY);
        if(!e)e=request_qualify(t,PLJ110DSPGuardSend,guard,&message);
        if(!e) {
            /* mtk_ipi_msg_hd: four LE u32, followed by explicit audio_ipi
             * bytes, never a copied host struct. Guarded region-DMA has an
             * explicit legacy opaque dma_addr token, not a DSP address. */
            wr(t->hw.tx,AUDIO_IPI); wr(t->hw.tx+1,bytes);
            wr(t->hw.tx+2,0xffff0000u); wr(t->hw.tx+3,0xdeadbeefu);
            for(uint32_t i=0;i<bytes;i+=4)wr(t->hw.tx+4+i/4,get32(wire+i));
            __asm__ volatile("dsb sy":::"memory"); wr(t->hw.tx+SET,1);
            t->status.sent++; t->status.last_message=message.id; t->status.error=0;
            uint64_t consumed_by=deadline(1),acked_by=deadline(timeout_ms);
            bool consumed=false;
            while(!e) {
                bool waiting_consumption=!consumed;
                bool waiting_ack=message.ack==PLJ110DSPNeedAck && !matched;
                uint64_t now=mach_absolute_time();
                if((!consumed && now>=consumed_by) ||
                   (message.ack==PLJ110DSPNeedAck && !matched && now>=acked_by)) {
                    t->status.timeouts++; e=poison(t,ETIMEDOUT); break;
                }
                /* Once consumed, SET can only become busy from an unexpected
                 * other owner. No pipelining is allowed on this transport. */
                e=request_qualify(t,PLJ110DSPGuardWait,guard,&message);if(e)break;
                now=mach_absolute_time();
                if((waiting_consumption && now>=consumed_by) || (waiting_ack && now>=acked_by)) {
                    t->status.timeouts++;e=poison(t,ETIMEDOUT);break;
                }
                uint32_t pending=rd(t->hw.tx+SET);
                if(pending&~1u) {e=poison(t,EPROTO); break;}
                bool busy=(pending&1)!=0;
                if(consumed && busy) {e=poison(t,EBUSY); break;}
                if(!busy)consumed=true;
                r=receive(t,&event,PLJ110DSPGuardWait);
                if(!r)e=dispatch(t,&event,&message,&answer,&matched);
                else if(r!=EAGAIN)e=r;
                if(e)break;
                now=mach_absolute_time();
                if((waiting_consumption && now>=consumed_by) || (waiting_ack && now>=acked_by)) {
                    t->status.timeouts++;e=poison(t,ETIMEDOUT);break;
                }
                if(consumed && (message.ack!=PLJ110DSPNeedAck || matched))break;
                now=mach_absolute_time();
                if((!consumed && now>=consumed_by) ||
                   (message.ack==PLJ110DSPNeedAck && !matched && now>=acked_by)) {
                    t->status.timeouts++; e=poison(t,ETIMEDOUT); break;
                }
                /* TX consumption is usually microseconds, not a 1ms sleep. */
                if(!consumed)delay(10); else pause_poll();
            }
        }
        if(!e)e=request_qualify(t,PLJ110DSPGuardWait,guard,&message);
        e=finish_wake(t,e);
        if(!e && message.ack==PLJ110DSPNeedAck)*reply=answer;
    }
    lck_mtx_unlock(locks[core]); return e;
}
int plj110_adsp_request(uint32_t core,const struct plj110_dsp_message *request,
                    struct plj110_dsp_message *reply,uint32_t timeout_ms)
{return request_common(core,request,reply,timeout_ms,NULL);}
int plj110_adsp_request_guarded(uint32_t core,const struct plj110_dsp_message *request,
    struct plj110_dsp_message *reply,uint32_t timeout_ms,const struct plj110_adsp_request_guard *guard)
{
    if(!guard || guard->version!=1 || !guard->generation || !guard->validate)return EINVAL;
    const struct plj110_adsp_request_guard g=*guard;
    return request_common(core,request,reply,timeout_ms,&g);
}

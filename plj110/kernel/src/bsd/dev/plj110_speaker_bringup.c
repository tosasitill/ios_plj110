/* One-shot PLJ110 speaker bring-up for the plj110_dsp_boot test path (mode2).
 * Composes the existing combined-mode components in their documented lock
 * order instead of the unsupplied production lease providers:
 *   Speaker ticket -> ADSP AP-only hold (speaker_control 3: board votes
 *   adopted, NO DSP reset/launch; logs 253-277) -> AUDIO/APLL2 clock
 *   sublease -> I2S4 pads -> AFE DL24->OUT4 (CPU producer) -> both TFA9865
 *   started per OPPO tfa98xx_v6.14.2 (tfa986x_specific, tfaRunStartup,
 *   tfa_dev_set_state) from the board's own container -> AMPE=1 -> a short
 *   low-level 1 kHz tone -> AMPE=0/PWDN=1 -> reverse teardown.
 * The container bytes come from generated/plj110_tfa_container.inc (built from
 * .local, gitignored; an empty stub refuses before any hardware access).
 * Every step logs "PLJ110 SPK:"; the first failure stops forward progress and
 * still runs the teardown of whatever was acquired. Never retried. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/locks.h>
#include <machine/machine_routines.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include "plj110_audio_resources.h"
#include "plj110_adsp_mt6993.h"
#include "plj110_adsp_transport.h"
#include "plj110_speaker_mt6993.h"
#include "plj110_speaker_pads.h"
#include "plj110_speaker_afe.h"
#include "plj110_speaker_dl24.h"
#include "plj110_tfa.h"
#include "plj110_speaker_bringup.h"
#include "plj110_audio.h"
#include "../../../generated/plj110_tfa_container.inc"
extern void IOSleep(unsigned int);
/* Logs 260/261: the SoC stopped (black screen, keys and USB dead) and the
 * last ~1 KiB of console never left the device; pstore has no console and
 * the UFS sidecar lags further. Sleep after each bring-up step's line so the
 * USB console drains before the next hardware step. Not used after the AFE
 * starts streaming (a 250 ms gap would underrun the 20 ms prefill). */
extern int plj110_arg(const char *,int);
#define SPKLOG(...) do{printf(__VA_ARGS__);if(plj110_arg("plj110_spk_pace",0))IOSleep(600);}while(0)
extern int plj110_early_is(void);
extern ppnum_t pmap_find_phys(pmap_t,addr64_t);

#define DMA_BYTES 65536u
#define RATE 48000u
static struct {
    uint64_t ticket;
    uint32_t generation;
    volatile uint32_t *afe;
    vm_offset_t dma;
    uint64_t dma_bus;
    bool tfa,afe_held,afe_prepared,pads,clock,dsp,pa_on[2];
    bool held; /* backend mode: chain held from a start until the mic asks for it */
    bool lazy; /* shared base may be taken later; not a playback grant */
    bool afe_registered; /* plj110_speaker_afe has no unregister: register once */
    bool broken; /* a yield teardown did not complete: never re-hold */
} b;
/* audio43: serializes be_start/be_stop (service lock) against the mic's
 * yield request (mic ioctl thread). Takes no mic lock. */
LCK_GRP_DECLARE(spk_be_group,"plj110-spk-backend");
LCK_MTX_DECLARE(spk_be_lock,&spk_be_group);

/* ---------------- TFA9865 (two slaves, same sequence) ---------------- */
static const uint8_t slaves[2]={0x34,0x35};
static int bf_get(unsigned i,uint16_t field,uint16_t *v)
{
    uint16_t x;int e=plj110_tfa_plj110_read16(slaves[i],(uint8_t)(field>>8),&x);if(e)return e;
    unsigned pos=(field>>4)&15,len=(field&15)+1;
    uint32_t mask=len>=16?0xffffu:((1u<<len)-1);
    *v=(uint16_t)((x>>pos)&mask);return 0;
}
static int bf_set(unsigned i,uint16_t field,uint16_t value)
{
    uint8_t reg=(uint8_t)(field>>8);unsigned pos=(field>>4)&15,len=(field&15)+1;
    uint32_t mask=(len>=16?0xffffu:((1u<<len)-1))<<pos;
    uint16_t x;int e=plj110_tfa_plj110_read16(slaves[i],reg,&x);if(e)return e;
    uint16_t next=(uint16_t)((x&~mask)|(((uint32_t)value<<pos)&mask));
    return next==x?0:plj110_tfa_plj110_write16(slaves[i],reg,next);
}
static int wait_bf(unsigned i,uint16_t field,uint16_t want,unsigned tries)
{
    for(unsigned n=0;n<tries;n++) {
        uint16_t v;int e=bf_get(i,field,&v);if(e)return e;
        if(v==want)return 0;
        delay(1000);
    }
    return ETIMEDOUT;
}
/* Minimal container walk (format checked by plj110_tfa98xx.c's rules plus the
 * v6.14.2 enum: 29..32 reserved, 33 revid). Returns item descriptors. */
static uint32_t le32(const uint8_t *p){return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static uint16_t le16(const uint8_t *p){return (uint16_t)(p[0]|(p[1]<<8));}
static int cnt_ok(uint32_t off,uint32_t n){return off>=54 && off<=plj110_tfa_container_bytes && n<=plj110_tfa_container_bytes-off;}
static int cnt_device(unsigned slave,uint32_t *dev)
{
    const uint8_t *p=plj110_tfa_container;
    if(plj110_tfa_container_bytes<54 || p[0]!='P' || p[1]!='M' || le32(p+6)!=plj110_tfa_container_bytes || le16(p+40)!=2)return EINVAL;
    for(unsigned k=0;k<2;k++) {
        uint32_t d=le32(p+46+k*4),o=d&0xffffff;
        if((d>>24) || !cnt_ok(o,12))return EINVAL;
        if(p[o+2]==slave && !p[o+1]){if(!cnt_ok(o+12,p[o]*4u))return EINVAL;*dev=o;return 0;}
    }
    return ENOENT;
}
static int write_item(unsigned i,uint32_t d)
{
    const uint8_t *p=plj110_tfa_container;uint32_t t=d>>24,o=d&0xffffff;
    if(t==16) {
        if(!cnt_ok(o,4))return EINVAL;
        return bf_set(i,le16(p+o+2),le16(p+o));
    }
    if(t==2) { /* reg8, value LE16, mask LE16 */
        if(!cnt_ok(o,5))return EINVAL;
        uint16_t x;int e=plj110_tfa_plj110_read16(slaves[i],p[o],&x);if(e)return e;
        uint16_t m=le16(p+o+3),v=le16(p+o+1);
        return plj110_tfa_plj110_write16(slaves[i],p[o],(uint16_t)((x&~m)|(v&m)));
    }
    return 0;
}
static int write_device_regs(unsigned i,unsigned *count)
{
    uint32_t dev;int e=cnt_device(slaves[i],&dev);if(e)return e;
    const uint8_t *p=plj110_tfa_container;*count=0;
    for(unsigned k=0;k<p[dev];k++) {
        uint32_t d=le32(p+dev+12+k*4),t=d>>24;
        if(t==5 || t==4 || t==1)break; /* patch, file, profile */
        if(t==16 || t==2){e=write_item(i,d);if(e)return e;(*count)++;}
    }
    return 0;
}
/* OPPO/NXP select a profile by INDEX, the same index on every device (log
 * 259: profile 0 is "speaker" on 0x34 but "speakerR" on 0x35). */
static int write_profile_regs(unsigned i,unsigned index,unsigned *count)
{
    uint32_t dev;int e=cnt_device(slaves[i],&dev);if(e)return e;
    const uint8_t *p=plj110_tfa_container;*count=0;unsigned seen=0;
    for(unsigned k=0;k<p[dev];k++) {
        uint32_t d=le32(p+dev+12+k*4),po=d&0xffffff;
        if((d>>24)!=1)continue;
        if(seen++!=index)continue;
        if(!cnt_ok(po,8) || le16(p+po+2)!=0x1234 || !p[po])return EINVAL;
        char name[33]={0};uint32_t no=le32(p+po+4)&0xffffff;
        for(unsigned c=0;c<32 && cnt_ok(no+c,1) && p[no+c];c++)name[c]=(char)p[no+c];
        printf("PLJ110 SPK: PA%x profile %u = %s\n",slaves[i],index,name);
        unsigned items=p[po]-1u;if(!cnt_ok(po+8,items*4))return EINVAL;
        for(unsigned n=0;n<items;n++) {
            uint32_t pd=le32(p+po+8+n*4),t=pd>>24;
            if(t==17)break; /* default section */
            if(t==16 || t==2){e=write_item(i,pd);if(e)return e;(*count)++;}
        }
        return 0;
    }
    return ENOENT;
}
static const uint8_t init_reg[]={0x00,0x02,0x50,0x5a,0x5b,0x5c,0x5f,0x62,0x63,0x67,0x68,0x74,0x75,0x78,0x7c,0xcf,0xd7,0xdd};
static const uint16_t init_val[]={0xf241,0x0628,0xc000,0x5f4c,0x74e2,0x302b,0x00a0,0x05c4,0x80d4,0x0066,0x0820,0x60f0,0x0e00,0x0001,0x10f2,0x2cd7,0x1000,0x0036};
_Static_assert(sizeof(init_reg)==sizeof(init_val)/2,"TFA9865 MN1A3 table");
/* tfa986x_specific + tfaRunStartup up to (not including) INIT_CF. */
static int tfa_init_one(unsigned i)
{
    uint16_t rev=0,audfs=0,fract=0,x;int e=plj110_tfa_plj110_read16(slaves[i],3,&rev);
    if(!e && (rev&0xff)!=0x66)e=ENOTSUP;
    if(!e)e=bf_get(i,0x0203,&audfs);
    if(!e)e=bf_get(i,0x0256,&fract);
    SPKLOG("PLJ110 SPK: PA%x I2CR + leave powerdown\n",slaves[i]);
    if(!e)e=plj110_tfa_plj110_write16(slaves[i],0x00,0x0002); /* I2CR */
    if(!e){delay(2000);e=bf_set(i,0x0000,0);}             /* PWDN=0 */
    if(!e)e=bf_set(i,0x0460,0);                           /* MANAOOSC=0 */
    if(!e)e=wait_bf(i,0x1203,1,50);                       /* MANSTATE=1 */
    uint32_t revid=rev;
    if(!e) {
        uint16_t ts=0,lpm=0,dcdc=0,dev=0;
        e=bf_get(i,0xf3b1,&ts);if(!e)e=bf_get(i,0xf090,&lpm);
        if(!e)e=bf_get(i,0xf4f0,&dcdc);if(!e)e=bf_get(i,0x0687,&dev);
        if(!e) {
            if(ts) {
                revid=rev-1u;
                if(lpm)revid=dcdc?revid:((1u<<20)|revid);
                else revid=(1u<<16)|revid;
                if(dcdc)revid-=1;
            }
            revid+=(uint32_t)(dev&3)*0x100000u;
        }
        SPKLOG("PLJ110 SPK: PA%x rev=%04x revid=%x type_sel=%u lpm=%u dcdc=%u devrev=%u audfs=%u fractdel=%u\n",
               slaves[i],rev,revid,ts,lpm,dcdc,dev&3,audfs,fract);
        /* Log 258: both PAs read reg03=0x9866 -> revid 0x19865, absent from
         * OPPO tfa986x_specific's table: the vendor driver takes `default`
         * (warning only, NO chip table) and Android starts it that way.
         * 0x13a65 keeps its generated table; anything else is refused. */
        if(!e && revid!=0x13a65 && revid!=0x19865)e=ENOTSUP;
    }
    /* Log 260: the whole system stopped right after the rev line (screen
     * black, USB gone). Mark each key-unlock access so the next stop shows
     * which transfer it was. */
    if(!e){SPKLOG("PLJ110 SPK: PA%x unlock 0f\n",slaves[i]);e=plj110_tfa_plj110_write16(slaves[i],0x0f,0x5a6b);} /* unhide keys */
    if(!e){SPKLOG("PLJ110 SPK: PA%x unlock read fb\n",slaves[i]);e=plj110_tfa_plj110_read16(slaves[i],0xfb,&x);}
    if(!e){SPKLOG("PLJ110 SPK: PA%x unlock a0 (fb=%04x)\n",slaves[i],x);e=plj110_tfa_plj110_write16(slaves[i],0xa0,(uint16_t)(x^0x005a));}
    if(!e)e=plj110_tfa_plj110_write16(slaves[i],0x0f,0x5a6b);
    if(!e){SPKLOG("PLJ110 SPK: PA%x unlock a1\n",slaves[i]);e=plj110_tfa_plj110_write16(slaves[i],0xa1,0x005a);} /* key2 unlock */
    if(!e && revid==0x13a65)
        for(unsigned k=0;!e && k<sizeof(init_reg);k++)e=plj110_tfa_plj110_write16(slaves[i],init_reg[k],init_val[k]);
    else if(!e)SPKLOG("PLJ110 SPK: PA%x revid %x: OPPO default branch, no chip table\n",slaves[i],revid);
    if(!e)SPKLOG("PLJ110 SPK: PA%x powerdown + container\n",slaves[i]);
    if(!e)e=bf_set(i,0x0000,1);                           /* PWDN=1 */
    if(!e)e=wait_bf(i,0x1203,0,50);                       /* MANSTATE=0 */
    if(!e)e=bf_set(i,0x0460,1);                           /* MANAOOSC=1 */
    if(!e)e=bf_set(i,0x0203,audfs);
    if(!e)e=bf_set(i,0x0256,fract);
    unsigned nd=0,np=0;
    if(!e)e=write_device_regs(i,&nd);
    if(!e)e=write_profile_regs(i,0,&np);
    SPKLOG("PLJ110 SPK: PA%x init result=%d device_items=%u profile_items=%u\n",slaves[i],e,nd,np);
    return e;
}
static int pa_mute(void *ctx,uint64_t ticket)
{
    (void)ctx;(void)ticket;
    if(!b.tfa)return EIO; /* no real PA access -> no mute proof */
    int first=0;
    for(unsigned i=0;i<2;i++) {
        int e=bf_set(i,0x0030,0);                         /* AMPE=0 */
        uint16_t v=1;if(!e)e=bf_get(i,0x0030,&v);
        if(!e && v)e=EIO;
        if(e && !first)first=e;
    }
    return first;
}
static void pa_report(const char *when)
{
    for(unsigned i=0;i<2;i++) {
        uint16_t r0=0,r10=0,r11=0,r12=0,r13=0;
        int e=plj110_tfa_plj110_read16(slaves[i],0x00,&r0);
        if(!e)e=plj110_tfa_plj110_read16(slaves[i],0x10,&r10);
        if(!e)e=plj110_tfa_plj110_read16(slaves[i],0x11,&r11);
        if(!e)e=plj110_tfa_plj110_read16(slaves[i],0x12,&r12);
        if(!e)e=plj110_tfa_plj110_read16(slaves[i],0x13,&r13);
        printf("PLJ110 SPK: PA%x %s err=%d sysctrl=%04x flags10=%04x stat11=%04x stat12=%04x flags13=%04x\n",
               slaves[i],when,e,r0,r10,r11,r12,r13);
    }
}

/* ---------------- AFE platform (CPU producer) ---------------- */
static int dl24_drained(void *ctx,uint64_t ticket,uint64_t bus,uint32_t bytes)
{
    (void)ctx;(void)ticket;(void)bus;(void)bytes;
    if(!b.afe)return ENXIO;
    uint32_t con=b.afe[0x46d0/4],out4=b.afe[0x1580/4];
    if((con&(1u<<28)) || (out4&1))return EBUSY;
    uint32_t c0=b.afe[0x46bc/4];delay(500);
    return b.afe[0x46bc/4]==c0?0:EBUSY;
}
static int afe_acquire(void *ctx){b.afe_held=true;return pa_mute(ctx,b.ticket);}
static int afe_release(void *ctx){(void)ctx;b.afe_held=false;return 0;}
static int afe_mute(void *ctx){return pa_mute(ctx,b.ticket);}
static int afe_quiesce(void *ctx){return dl24_drained(ctx,b.ticket,0,0);}
static int afe_sync(void *ctx,uint32_t off,uint32_t bytes)
{
    (void)ctx;
    if(off>DMA_BYTES || bytes>DMA_BYTES-off)return EINVAL;
    uint64_t ctr;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
    const uint64_t line=4ULL<<((ctr>>16)&15);
    uint64_t va=(b.dma+off)&~(line-1),end=b.dma+off+bytes;
    for(;va<end;va+=line)__asm__ volatile("dc cvac, %0"::"r"(va):"memory");
    __asm__ volatile("dsb sy":::"memory");return 0;
}
static bool afe_held(void *ctx){(void)ctx;return b.afe_held;}
static int afe_validate(void *ctx)
{
    (void)ctx;
    int e=plj110_speaker_mt6993_clock_validate(b.ticket);
    if(!e)e=plj110_speaker_pads_validate(b.ticket);
    return e;
}
static int afe_halt(void *ctx){(void)ctx;return 0;} /* CPU producer */

/* ---------------- tone ---------------- */
static int16_t sine_q15(uint32_t phase) /* 48 samples per 1 kHz cycle */
{
    static const int16_t q[13]={0,4277,8481,12539,16384,19947,23170,25996,28378,30273,31651,32487,32767};
    uint32_t k=phase%48;
    if(k<=12)return q[k];
    if(k<=24)return q[24-k];
    if(k<=36)return (int16_t)-q[k-24];
    return (int16_t)-q[48-k];
}
static void fill(int16_t *pcm,uint32_t frames,uint32_t *phase,int shift)
{
    for(uint32_t f=0;f<frames;f++) {
        int16_t v=shift<0?0:(int16_t)(sine_q15((*phase)++)>>shift);
        pcm[f*2]=v;pcm[f*2+1]=v;
    }
}

/* CLKS wait that keeps the DL24 ring fed: a bare 200 ms poll would let the
 * ~120 ms of queued silence drain and the AFE watchdog stop the stream. */
static int wait_clks_fed(unsigned i,int16_t *pcm,uint32_t *phase,uint64_t *submitted)
{
    for(unsigned n=0;n<200;n++) {
        uint16_t v=0;int e=bf_get(i,0x1100,&v);if(e)return e;
        if(v==1)return 0;
        uint64_t played=0;e=plj110_speaker_afe_position(&played);
        if(e && e!=EAGAIN)return e;
        if(!e && *submitted-played<9600) {
            fill(pcm,960,phase,-1);e=plj110_speaker_afe_submit(pcm,960);
            if(!e)*submitted+=960;else if(e!=EAGAIN)return e;
        }
        delay(1000);
    }
    return ETIMEDOUT;
}

static void teardown(void)
{
    int e;
    if(b.tfa) {
        for(unsigned i=0;i<2;i++) {
            e=bf_set(i,0x0030,0);if(!e)e=bf_set(i,0x0000,1);
            printf("PLJ110 SPK: PA%x off (AMPE=0 PWDN=1) -> %d\n",slaves[i],e);
        }
    }
    if(b.afe_prepared){e=plj110_speaker_afe_stop();printf("PLJ110 SPK: afe stop -> %d\n",e);if(!e)b.afe_prepared=false;}
    /* AP-only hold: the DSP never ran, so there is no halt (op 1 refuses). */
    if(b.pads){e=plj110_speaker_pads_release(b.ticket);printf("PLJ110 SPK: pads release -> %d\n",e);if(!e)b.pads=false;}
    if(b.clock && !b.pads){e=plj110_speaker_mt6993_clock_release(b.ticket);printf("PLJ110 SPK: clock release -> %d\n",e);if(!e)b.clock=false;}
    if(b.dsp && !b.clock){e=plj110_adsp_mt6993_speaker_control(4,b.ticket);printf("PLJ110 SPK: board AP-only release -> %d\n",e);if(!e)b.dsp=false;}
    if(b.tfa){e=plj110_tfa_plj110_session_close();printf("PLJ110 SPK: i2c6 session close -> %d\n",e);b.tfa=false;}
    if(b.ticket && !b.dsp && !b.clock && !b.pads && !b.afe_prepared) {
        e=plj110_audio_resources_release(PLJ110AudioResourceSpeaker,b.ticket);
        printf("PLJ110 SPK: ticket release -> %d\n",e);if(!e)b.ticket=0;
    }
}

static int bringup_hold(bool prepare)
{
    if(!plj110_early_is() || plj110_arg("plj110_audio",0)!=2)return ENXIO;
    SPKLOG("PLJ110 SPK: start container=%u bytes\n",plj110_tfa_container_bytes);
    uint32_t probe;int e=plj110_tfa_container_bytes?cnt_device(0x34,&probe):ENOENT;
    if(!e)e=cnt_device(0x35,&probe);
    if(e){SPKLOG("PLJ110 SPK: container refused %d (no hardware touched)\n",e);return e;}
    /* KMA_PERMANENT: a retried lazy hold reuses the first buffer. */
    e=b.dma?0:kmem_alloc_contig(kernel_map,&b.dma,DMA_BYTES,PAGE_MASK,0,0,
        KMA_DATA|KMA_ZERO|KMA_PERMANENT,VM_KERN_MEMORY_IOKIT)==KERN_SUCCESS?0:ENOMEM;
    if(!e) {
        ppnum_t first=pmap_find_phys(kernel_pmap,(addr64_t)b.dma);
        b.dma_bus=ptoa_64(first);if(!first)e=ENOMEM;
        for(uint32_t off=0;!e && off<DMA_BYTES;off+=PAGE_SIZE)
            if(ptoa_64(pmap_find_phys(kernel_pmap,(addr64_t)(b.dma+off)))!=b.dma_bus+off)e=ENOMEM;
        if(!e)afe_sync(NULL,0,DMA_BYTES);
    }
    SPKLOG("PLJ110 SPK: dma va=%lx bus=%llx -> %d\n",(unsigned long)b.dma,b.dma_bus,e);
    if(!e){e=plj110_audio_resources_claim(PLJ110AudioResourceSpeaker,&b.ticket);SPKLOG("PLJ110 SPK: ticket=%llu -> %d\n",b.ticket,e);}
    if(!e){e=plj110_tfa_plj110_session_open();b.tfa=!e;SPKLOG("PLJ110 SPK: i2c6 session -> %d\n",e);}
    if(!e)pa_report("inherited");
    for(unsigned i=0;!e && i<2;i++)e=tfa_init_one(i); /* ends in PWDN=1: amplifier off */
    if(!e)SPKLOG("PLJ110 SPK: board AP-only hold begin (no DSP reset/launch)\n");
    if(!e){e=plj110_adsp_mt6993_speaker_control(3,b.ticket);b.dsp=!e || plj110_adsp_mt6993_speaker_ap_only();SPKLOG("PLJ110 SPK: board AP-only hold -> %d\n",e);}
    if(!e){b.generation=plj110_adsp_mt6993_speaker_generation(b.ticket);
           if(!b.generation)e=ESTALE;
           if(!e)e=plj110_adsp_mt6993_speaker_online(b.ticket,b.generation);
           SPKLOG("PLJ110 SPK: board gen=%x online -> %d\n",b.generation,e);}
    if(!e) {
        struct plj110_speaker_clock_policy cp={PLJ110_SPEAKER_CLOCK_POLICY_VERSION,b.generation,b.ticket,NULL,dl24_drained};
        SPKLOG("PLJ110 SPK: clock acquire begin\n");
        e=plj110_speaker_mt6993_clock_acquire(&cp);b.clock=true;
        PLJ110AudioClockStatus cs;bzero(&cs,sizeof(cs));plj110_speaker_mt6993_clock_status(&cs);
        SPKLOG("PLJ110 SPK: clock acquire -> %d flags=%x stage=%u error=%u reg=%x val=%x\n",
               e,cs.flags,cs.stage,cs.error,cs.last_register,cs.last_value);
    }
    if(!e){e=plj110_speaker_mt6993_clock_afe(b.ticket,&b.afe);SPKLOG("PLJ110 SPK: clock afe -> %d\n",e);}
    if(!e) {
        struct plj110_speaker_pads_policy pp={PLJ110_SPEAKER_PADS_POLICY_VERSION,b.generation,b.ticket,NULL,pa_mute,dl24_drained};
        SPKLOG("PLJ110 SPK: pads acquire begin\n");
        e=plj110_speaker_pads_acquire(&pp);b.pads=true;SPKLOG("PLJ110 SPK: pads acquire -> %d\n",e);
    }
    if(!e) {
        struct plj110_speaker_afe_platform ap={0};
        ap.version=PLJ110_SPEAKER_AFE_PLATFORM_VERSION;ap.verified=PLJ110_SPEAKER_AFE_RESOURCES;
        ap.dma_bytes=DMA_BYTES;ap.memif=PLJ110_SPEAKER_DL24_MEMIF;ap.afe=b.afe;
        ap.dma=(void *)b.dma;ap.dma_bus=b.dma_bus;
        ap.acquire=afe_acquire;ap.release=afe_release;ap.mute=afe_mute;ap.quiesce=afe_quiesce;
        ap.sync_device=afe_sync;ap.held=afe_held;ap.validate=afe_validate;ap.halt_producer=afe_halt;
        ap.producer=PLJ110AFEProducerCPU;ap.generation=0;
        /* audio43 re-hold after a mic yield: the AFE engine stays registered
         * (same permanent AFE mapping and DMA buffer, callbacks read b.*). */
        static volatile uint32_t *registered_afe;
        if(b.afe_registered)e=registered_afe==b.afe?0:EIO;
        else {e=plj110_speaker_afe_register(&ap);if(!e){b.afe_registered=true;registered_afe=b.afe;}}
        SPKLOG("PLJ110 SPK: afe register -> %d%s\n",e,b.afe_registered?" (registered once per boot)":"");
        if(!e && prepare){e=plj110_speaker_afe_prepare_on_ticket(b.ticket);b.afe_prepared=true;SPKLOG("PLJ110 SPK: afe prepare -> %d\n",e);}
    }
    return e;
}
static int bringup_oneshot(void)
{
    int e=bringup_hold(true);
    static int16_t pcm[960*2];uint32_t phase=0;uint64_t anchor=0;
    if(!e)SPKLOG("PLJ110 SPK: afe start begin\n");
    if(!e){fill(pcm,960,&phase,-1);e=plj110_speaker_afe_start(pcm,960,&anchor);printf("PLJ110 SPK: afe start (silence) -> %d\n",e);}
    /* Keep ~100 ms of silence queued while both PAs leave powerdown: their
     * PLL locks to BCK/WS (CLKS). */
    uint64_t played=0,submitted=960;
    if(!e) {
        for(unsigned n=0;!e && n<5;n++){fill(pcm,960,&phase,-1);e=plj110_speaker_afe_submit(pcm,960);if(!e)submitted+=960;}
        plj110_speaker_afe_position(&played);
        printf("PLJ110 SPK: silence queued submitted=%llu played=%llu -> %d\n",submitted,played,e);
    }
    for(unsigned i=0;!e && i<2;i++) {
        e=bf_set(i,0x0120,1);if(!e)e=bf_set(i,0x0000,0);  /* INIT_CF: MANSCONF=1 PWDN=0 */
        if(!e)e=wait_clks_fed(i,pcm,&phase,&submitted);   /* CLKS, 200 ms */
        printf("PLJ110 SPK: PA%x clocks -> %d\n",slaves[i],e);
        if(e==ETIMEDOUT)pa_report("no-clks");
    }
    /* The CLKS wait kept the ring fed; no unconditional extra submit (it
     * could exceed the ring and fail with EAGAIN). */
    if(!e)pa_report("powered");
    /* User request (2026-11-14, log 286): a quiet 1 kHz test. TFA986x is a
     * probus device: OPPO tfa_dev_set_state(OPERATING) and unmute both just
     * set AMPE=1 (set_mute is tfa_set_mute_nodsp), mute is AMPE=0.
     * plj110_spk_tone=0 keeps the old silent run (AMPE forced 0). */
    bool tone=plj110_arg("plj110_spk_tone",0)!=0; /* user 287: no boot beep */
    for(unsigned i=0;!e && i<2;i++) {
        e=bf_set(i,0x0030,tone?1:0);
        uint16_t v=tone?0:1;if(!e)e=bf_get(i,0x0030,&v);
        if(!e && v!=(tone?1:0))e=EIO;
        if(!e)b.pa_on[i]=tone;
        printf("PLJ110 SPK: PA%x AMPE=%u -> %d\n",slaves[i],tone?1:0,e);
    }
    if(!e)pa_report(tone?"amp-on":"amp-off");
    printf("PLJ110 SPK: %s\n",tone?"tone run: 1 kHz at -24 dB for 2 s":"quiet run: AMPE=0, silence only");
    /* -24 dB (>>4) 1 kHz for ~2 s, refilled from the hardware cursor. */
    phase=0;unsigned tone_frames=2u*RATE,sent=0;
    uint64_t start=mach_absolute_time(),limit;nanoseconds_to_absolutetime(4000000000ULL,&limit);
    while(!e && sent<tone_frames) {
        e=plj110_speaker_afe_position(&played);if(e)break;
        if(submitted-played<9600) {
            fill(pcm,960,&phase,tone?4:-1);e=plj110_speaker_afe_submit(pcm,960);
            if(!e){submitted+=960;sent+=960;}else if(e==EAGAIN)e=0;
        } else delay(5000);
        if(mach_absolute_time()-start>limit){e=ETIMEDOUT;break;}
    }
    printf("PLJ110 SPK: tone sent=%u submitted=%llu played=%llu -> %d\n",sent,submitted,played,e);
    if(b.tfa)pa_report("after-tone");
    /* Mute first, then let silence drain the ring before stopping. */
    if(b.pa_on[0]||b.pa_on[1]){int m=pa_mute(NULL,b.ticket);printf("PLJ110 SPK: mute -> %d\n",m);}
    teardown();
    PLJ110AudioAmpStatus as;bzero(&as,sizeof(as));plj110_tfa_plj110_status(&as);
    printf("PLJ110 SPK: done result=%d i2c flags=%x stage=%u error=%u restore=%u writes=%u req=%x\n",
           e,as.flags,as.stage,as.error,as.restore_error,as.revision_read,as.request_status);
    return e;
}

/* ---------------- PLJ110Audio backend (CoreAudio output) ----------------
 * User request after log 287: no boot beep, connect the speaker to iOS.
 * Boot holds ticket -> TFA init (PWDN=1) -> board AP-only hold -> clocks ->
 * pads -> AFE register for the whole boot. Each PLJ110Audio session:
 *   start:    AFE prepare (borrowed ticket) + start with the service prefill
 *   position: AFE cursor, then a non-blocking PA state machine in OPPO order:
 *             MANSCONF=1/PWDN=0 (one PA per call), wait CLKS on both (log
 *             286/287: ~6 ms), then AMPE=1 with readback. 200 ms limit.
 *   submit:   fixed -18 dB headroom (user: -24 dBFS tone was too loud; iOS
 *             volume is applied in the HAL on top), then AFE copy.
 *   stop:     AMPE=0, PWDN=1 (OPPO tfa_dev_stop before clocks go), AFE stop.
 * The service serializes callbacks under its lock; the AFE watchdog mutes
 * via pa_mute on its own faults. The mic cannot claim the shared lease while
 * this is held (it returns EBUSY before any MMIO). */
enum { PaIdle, PaPower0, PaPower1, PaClocks, PaOn };
static struct { unsigned state; uint64_t t0; } pa;
/* 80 ms START prefill (PREFILL_MAX). Steady-state silence uses the lower
 * service watermark so late HAL cycles can still contribute PCM. */
#define BE_LEAD_FRAMES (PLJ110_AUDIO_PERIOD*8u)
/* The AP drives DL24 directly. Keep the protection in the producer so
 * every client, including a non-HAL writer, traverses it. Per OPPO TFA986x
 * field table (tfa986x_tfafieldnames.h): 0x00[11] = BYPOCP (OPPO's speaker
 * profile sets 0x00[10] BYPUVP=1), 0x10[3:1] = flag_otpok/uvpok/ovpok
 * (1=OK, 0=alarm), and 0x10[4] = flag_ocp_alarm (1=alarm). Never clear alarms. */
static int pa_guard(unsigned i)
{
    uint16_t ctrl=0, alarm=0;
    int e=plj110_tfa_plj110_read16(slaves[i],0,&ctrl);
    if(!e)e=plj110_tfa_plj110_read16(slaves[i],0x10,&alarm);
    if(!e && ((ctrl&0x800) || ((alarm&0x0e)!=0x0e) || (alarm&0x10)))e=EIO;
    if(e)printf("PLJ110 SPK: PA%x guard ctrl=%04x status=%04x err=%d\n",slaves[i],ctrl,alarm,e);
    return e==EAGAIN?EIO:e; /* position EAGAIN would defer shutdown */
}

/* DC rejection and a stereo-linked peak ceiling per
 * 10 ms block. State advances only when the AFE accepts the whole block.
 * The board route has no ADSP excursion model or speaker feedback. */
#define AP_PCM_PEAK_LIMIT 2048u
struct ap_filter { int32_t dc[2]; };
static struct ap_filter ap_filter_state;
static void ap_filter_period(struct ap_filter *state,const int16_t *in,int16_t *out)
{
    /* be_submit is serialized by the audio service. Keep the wide
     * intermediate off the kernel stack and narrow after limiting. */
    static int32_t filtered[PLJ110_AUDIO_PERIOD*PLJ110_AUDIO_CHANNELS];
    unsigned peak=0;
    for(unsigned n=0;n<PLJ110_AUDIO_PERIOD*PLJ110_AUDIO_CHANNELS;n++) {
        int32_t delta=(int32_t)in[n]*16384-state->dc[n&1];
        state->dc[n&1]+=delta/64;
        int32_t v=delta/16384;
        unsigned mag=(unsigned)(v<0?-v:v);
        if(mag>peak)peak=mag;
        filtered[n]=v;
    }
    for(unsigned n=0;n<PLJ110_AUDIO_PERIOD*PLJ110_AUDIO_CHANNELS;n++)
        out[n]=(int16_t)(peak>AP_PCM_PEAK_LIMIT?
            filtered[n]*(int32_t)AP_PCM_PEAK_LIMIT/(int32_t)peak:filtered[n]);
}
static uint64_t guard_frame;
static unsigned guard_channel;
static int be_pa_step(void)
{
    int e=0;
    switch(pa.state) {
    case PaPower0: case PaPower1: {
        unsigned i=pa.state==PaPower0?0:1;
        e=bf_set(i,0x0120,1);if(!e)e=bf_set(i,0x0000,0); /* INIT_CF: MANSCONF=1 PWDN=0 */
        if(!e)pa.state++;
        break;
    }
    case PaClocks: {
        uint16_t c0=0,c1=0;e=bf_get(0,0x1100,&c0);if(!e)e=bf_get(1,0x1100,&c1);
        if(!e && c0==1 && c1==1) {
            for(unsigned i=0;!e && i<2;i++)e=pa_guard(i);
            for(unsigned i=0;!e && i<2;i++) {
                e=bf_set(i,0x0030,1);uint16_t v=0;if(!e)e=bf_get(i,0x0030,&v);
                if(!e && v!=1)e=EIO;if(!e)b.pa_on[i]=true;
            }
            if(!e){pa.state=PaOn;printf("PLJ110 SPK BACKEND: PA clocks locked, AMPE=1\n");}
        } else if(!e) {
            uint64_t lim;nanoseconds_to_absolutetime(200000000ULL,&lim);
            if(mach_absolute_time()-pa.t0>lim)e=ETIMEDOUT;
        }
        break;
    }
    default: break;
    }
    if(e){printf("PLJ110 SPK BACKEND: PA step %u -> %d\n",pa.state,e);pa_report("backend-fault");}
    return e;
}
static int be_stop_locked(void)
{
    int first=0,e;
    if(b.tfa) {
        e=pa_mute(NULL,b.ticket);if(e && !first)first=e;
        for(unsigned i=0;i<2;i++){e=bf_set(i,0x0000,1);if(e && !first)first=e;b.pa_on[i]=false;}
    }
    pa.state=PaIdle;
    if(b.afe_prepared){e=plj110_speaker_afe_stop();if(!e)b.afe_prepared=false;else if(!first)first=e;}
    printf("PLJ110 SPK BACKEND: stop -> %d\n",first);
    return first;
}
static int be_stop(void *ctx)
{
    (void)ctx;lck_mtx_lock(&spk_be_lock);int e=be_stop_locked();
    lck_mtx_unlock(&spk_be_lock);return e;
}
static int be_start_locked(const int16_t *prefill,uint32_t frames,uint64_t *anchor);
static int be_start(void *ctx,const int16_t *prefill,uint32_t frames,uint64_t *anchor)
{
    (void)ctx;lck_mtx_lock(&spk_be_lock);int e=be_start_locked(prefill,frames,anchor);
    lck_mtx_unlock(&spk_be_lock);return e;
}
/* audio43 (log 301): the speaker kept the shared audio lease from its first
 * start until reboot, so every later mic START got EBUSY. Android runs both
 * through one AFE; here the lease is exclusive, so an IDLE speaker (no AFE
 * stream, PA state idle) hands the whole chain back on the mic's request,
 * exactly the teardown the one-shot path uses, and re-takes it lazily on
 * its next start. A playing speaker refuses (mic START returns EBUSY and
 * may retry). Called from the mic board admission without speaker locks. */
int plj110_speaker_backend_yield(void)
{
    lck_mtx_lock(&spk_be_lock);int e=0;
    if(!b.held)e=b.ticket?EBUSY:0;
    else if(!b.lazy || b.broken)e=EBUSY;
    else if(b.afe_prepared || pa.state!=PaIdle)e=EBUSY;
    else {
        teardown();
        if(b.ticket || b.dsp || b.clock || b.pads || b.tfa || b.afe_prepared){b.broken=true;e=EIO;}
        else b.held=false;
    }
    printf("PLJ110 SPK BACKEND: yield chain to mic -> %d%s\n",e,
        e==EBUSY?" (speaker busy)":e?" (teardown incomplete, speaker retired)":" (re-taken on next start)");
    lck_mtx_unlock(&spk_be_lock);return e;
}
/* audio46: the mic borrows the speaker's AFE base (ENGEN 26M/APLL2, CBIP,
 * SPM/DRAM request, sidebands) instead of owning it, exactly one owner per
 * shared bit. So before a mic START the idle speaker chain is taken (PA stays
 * PWDN=1) and then kept for the boot, as before audio43; it is never torn
 * down under a running mic. Called without mic locks held by speaker code. */
int plj110_speaker_backend_hold_for_mic(void)
{
    lck_mtx_lock(&spk_be_lock);int e=0;
    if(!b.lazy && !b.held)e=ENXIO;
    else if(b.broken)e=EIO;
    else if(!b.held) {
        e=bringup_hold(false);
        if(e) {
            teardown();
            if(b.ticket || b.dsp || b.clock || b.pads || b.tfa)b.broken=true;
        } else b.held=true;
        printf("PLJ110 SPK BACKEND: chain taken for mic (AFE base shared) -> %d\n",e);
    }
    lck_mtx_unlock(&spk_be_lock);return e;
}
int plj110_speaker_backend_base_held(void)
{
    lck_mtx_lock(&spk_be_lock);
    int held=b.held && !b.broken && b.clock && b.pads && b.ticket;
    lck_mtx_unlock(&spk_be_lock);return held;
}
static int be_start_locked(const int16_t *prefill,uint32_t frames,uint64_t *anchor)
{
    if(b.afe_prepared || pa.state!=PaIdle)return EBUSY;
    if(b.broken)return EIO;
    if(!b.held) {
        /* Lazy hold (combined spk+mic image): the boot mic test ran first and
         * released the lease; take the chain now, on the first iOS start.
         * Logs 282/284/287 hung when a second audio subsystem started after
         * the first, so this line marks where to look if playback hangs. */
        printf("PLJ110 SPK BACKEND: start, taking the speaker chain now (lazy hold)\n");
        if(!b.lazy)return ENXIO;
        int h=bringup_hold(false);
        if(h) {
            teardown();
            if(b.ticket || b.dsp || b.clock || b.pads || b.tfa)b.broken=true;
            /* EBUSY = the mic owns the lease (recording): the service clears
             * it on STOP and the next start retries. */
            printf("PLJ110 SPK BACKEND: lazy hold -> %d%s\n",h,b.broken?" (teardown incomplete)":"");
            return h;
        }
        b.held=true;printf("PLJ110 SPK BACKEND: lazy hold -> 0\n");
    }
    if(!b.tfa || !b.clock || !b.pads || !b.afe_registered || !b.dma || !b.dma_bus ||
       !b.ticket || !b.dsp || !plj110_adsp_mt6993_speaker_ap_only())return ENXIO;
    if(!prefill || frames!=BE_LEAD_FRAMES)return EINVAL;
    for(unsigned n=0;n<frames*PLJ110_AUDIO_CHANNELS;n++)if(prefill[n])return EINVAL;
    for(unsigned i=0;i<2;i++){int err=pa_guard(i);if(err)return err;}
    ap_filter_state=(struct ap_filter){0};
    guard_frame=0;guard_channel=0;
    int e=plj110_speaker_afe_prepare_on_ticket(b.ticket);b.afe_prepared=true;
    if(!e)e=plj110_speaker_afe_start(prefill,frames,anchor);
    if(!e){pa.state=PaPower0;pa.t0=mach_absolute_time();}
    printf("PLJ110 SPK BACKEND: start frames=%u -> %d\n",frames,e);
    return e; /* on error the service calls stop (backendHeld) */
}
static int be_submit(void *ctx,const int16_t *pcm,uint32_t frames)
{
    (void)ctx;
    static int16_t scaled[PLJ110_AUDIO_PERIOD*PLJ110_AUDIO_CHANNELS];
    if(!pcm || frames!=PLJ110_AUDIO_PERIOD)return EINVAL;
    struct ap_filter next=ap_filter_state;
    ap_filter_period(&next,pcm,scaled);
    int e=plj110_speaker_afe_submit(scaled,frames);
    if(!e)ap_filter_state=next;
    return e;
}
static int be_position(void *ctx,uint64_t *frames,uint64_t *underruns)
{
    (void)ctx;
    int e=plj110_speaker_afe_position(frames);
    if(!e) {
        *underruns=0;
        if(pa.state!=PaOn)e=be_pa_step();
        else if(*frames>=guard_frame) {
            e=pa_guard(guard_channel);
            guard_channel^=1;
            guard_frame=*frames+PLJ110_AUDIO_RATE/20;
        }
    }
    return e;
}
int plj110_speaker_bringup_run(void)
{
    if(!plj110_early_is() || plj110_arg("plj110_audio",0)!=2)return ENXIO;
    if(!plj110_arg("plj110_spk_backend",1))return bringup_oneshot();
    if(plj110_arg("plj110_spk_lazy",1)) {
        b.lazy=true;
        printf("PLJ110 SPK: lazy shared base configured, speaker hardware not acquired\n");
        return 0;
    }
    int e=bringup_hold(false);
    if(e){teardown();printf("PLJ110 SPK: backend hold failed -> %d\n",e);return e;}
    b.held=true;
    printf("PLJ110 SPK: shared base held (PA PWDN=1, AFE idle); output not qualified\n");
    return 0;
}
/* Only this immutable callback set may use the guarded AP contract. */
const struct plj110_audio_backend plj110_speaker_guarded_ap={
    PLJ110_AUDIO_BACKEND_VERSION,PLJ110AudioNeedBackend,BE_LEAD_FRAMES,NULL,
    be_start,be_stop,be_submit,be_position
};
int plj110_speaker_backend_register(void)
{
    uint32_t left=0,right=0;
    int e=cnt_device(0x34,&left);
    if(!e)e=cnt_device(0x35,&right);
    if(e || left==right)return e?e:EINVAL;
    lck_mtx_lock(&spk_be_lock);
    if(b.broken)e=EIO;
    else if(!b.held && !b.lazy)e=ENXIO;
    else if(b.held) {
        PLJ110AudioResourceStatus owner={0};
        e=plj110_audio_resources_status(&owner);
        if(!e && (owner.version!=PLJ110_AUDIO_RESOURCE_STATUS_VERSION ||
           owner.owner!=PLJ110AudioResourceSpeaker || !b.ticket || owner.ticket!=b.ticket))e=ESTALE;
        if(!e && owner.held_error)e=EIO;
        if(!e && (!b.afe_registered || !b.dma || !b.dma_bus || !b.tfa ||
                  !b.clock || !b.pads || !b.dsp))e=ENXIO;
    }
    lck_mtx_unlock(&spk_be_lock);
    if(e)return e;
    return plj110_audio_register_backend(&plj110_speaker_guarded_ap);
}

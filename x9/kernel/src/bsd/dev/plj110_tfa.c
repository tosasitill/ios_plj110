/* Explicit I2C6 reg03 reads only. OPPO mt6991-i2c FIFO v2 + captured PLJ110 DT.
 * Borrow only ALREADY ON clocks / ALREADY ROUTED pads; never power/reset a PA,
 * change a shared PLL, take APDMA clock, scan a slave, or expose MMIO to users.
 * I2C6 also has display/charger fixtures: idle/shadow/IRQ/DMA admission is
 * mandatory. Diagnostic and native production use the SAME controller
 * mutex; the native lease excludes this probe for its whole lifetime.
 * A bus read necessarily writes its register-address byte and AP FIFO CSRs;
 * the diagnostic never writes a PA register value. The native suffix can
 * perform validated full-revision AMPE-off and read paired factory shadows
 * through its actual I2C6 child, separately from this probe. Neither is
 * plj110_tfa_bus verified=7 or a calibration/profile/playback grant. Explicit
 * native Re25 programming below separately requires actual profile/MTP and
 * whole-SmartPA exclusion suppliers; no diagnostic invokes it.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <mach/vm_types.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <vm/pmap.h>
#include "plj110_tfa.h"
#include "plj110_i2c6.h"
#include "plj110_pa_reset.h"
#include "plj110_audio_resources.h"
#include "plj110_adsp_mt6993.h"
#include "plj110_adsp_transport.h"
extern vm_offset_t ml_io_map(vm_offset_t,vm_size_t);
extern ppnum_t pmap_find_phys(pmap_t,addr64_t);
extern int plj110_early_is(void);
extern int plj110_arg(const char *,int);
extern int PLJ110PMIFAcquire(void);
extern void PLJ110PMIFRelease(void);
LCK_GRP_DECLARE(i2c6_group,"plj110-i2c6");
LCK_MTX_DECLARE(i2c6_lock,&i2c6_group);
static bool native_bus_held;
enum { DATA=0, MASK=8, STAT=0xc, CTRL=0x10, LEN=0x14, TRANS=0x18,
    DELAY=0x1c, TIMING=0x20, START=0x24, EXT=0x28, LTIMING=0x2c,
    HS=0x30, IO=0x34, FIFO_CLR=0x38, SDA=0x3c, AUX=0x44, DIV=0x48,
    MULTI=0x8c, MIS=0x90, ADDR=0x94, FIFO_STATUS=0xf4 };
static const unsigned regs[]={CTRL,LEN,TRANS,DELAY,AUX,ADDR,
    TIMING,EXT,LTIMING,HS,SDA,DIV,IO,MIS,MASK};
enum { MASK_SLOT=sizeof(regs)/sizeof(regs[0])-1 };
static const unsigned reset_regs[]={0x8b,0xa3,0xa7,0xb9,0xd5,0xd6};
static const unsigned supply_regs[]={0x24b,0x2087,0x20a2,0x20af};
struct journal {
    vm_offset_t pmif,gpio,gate,perao,bus,dma,top,mainpll,univpll;
    uint32_t saved[sizeof(regs)/sizeof(regs[0])], expected[sizeof(regs)/sizeof(regs[0])];
    bool bus_stuck,pmif_stuck,clock_saved;
    bool stale_mask; /* only while WE ungated a gated clock: no live owner */
};
static struct journal j;
static PLJ110AudioAmpStatus s={.version=PLJ110_TFA_BOARD_STATUS_VERSION};
static uint32_t rr(vm_offset_t b,unsigned r)
{
    uint32_t v=*(volatile uint32_t *)(b+r);
    __asm__ volatile("dmb oshld":::"memory");return v;
}
static void wr(vm_offset_t b,unsigned r,uint32_t v)
{*(volatile uint32_t *)(b+r)=v;__asm__ volatile("dsb sy":::"memory");}
static int pmif_wait(unsigned expected)
{
    uint64_t ticks;nanoseconds_to_absolutetime(1000000,&ticks);
    uint64_t end=mach_absolute_time()+ticks;
    for(unsigned i=0;i<1000;i++) {
        uint32_t v=rr(j.pmif,0x8a8);s.pmif_status=v;
        if(v&(1u<<18))return EIO;
        if(((v>>1)&7)==expected)return 0;
        if(mach_absolute_time()>=end)break;delay(1);
    }
    return ETIMEDOUT;
}
static int pmic_read(unsigned sid,unsigned reg,uint32_t *value)
{
    if(j.pmif_stuck)return EIO;
    if(!(rr(j.pmif,0)&1))return ENXIO;
    int e=pmif_wait(0);if(e)return e; /* no request: never clear inherited valid */
    wr(j.pmif,0x880,(3u<<30)|(sid<<24)|reg);
    e=pmif_wait(6);
    if(!e) {
        *value=rr(j.pmif,0x894)&255;wr(j.pmif,0x8a4,1);e=pmif_wait(0);
    }
    if(e) {
        /* Only our late response, while still holding PLJ110PMIF mutex. Timeout
         * remains a failed probe even if draining succeeds; no retry. */
        uint32_t v=rr(j.pmif,0x8a8);s.pmif_status=v;
        if(!(v&(1u<<18)) && ((v>>1)&7)==6) {
            (void)rr(j.pmif,0x894);wr(j.pmif,0x8a4,1);
            if(pmif_wait(0))j.pmif_stuck=true;
        } else j.pmif_stuck=true;
    }
    return e;
}
static int pmic_snapshot(uint32_t *reset,uint32_t *supply)
{
    for(unsigned i=0;i<6;i++) {int e=pmic_read(3,reset_regs[i],&reset[i]);if(e)return e;}
    for(unsigned i=0;i<4;i++) {int e=pmic_read(5,supply_regs[i],&supply[i]);if(e)return e;}
    return 0;
}
static int pmic_admit(void)
{
    /* OPPO tfa98xx_ext_reset: reset-polarity=0 pulses LOW then HIGH.
     * MT6661-3 GPIO10/11 must be digital SW outputs, deasserted HIGH
     * with physical DI HIGH. The captured output-low pinctrl is asserted
     * reset, not PA readiness; this probe never deasserts it itself. */
    /* Log 254: LK leaves GPIO10/11 as INPUTS reading HIGH (DIR=1 DO=1
     * DI=d), i.e. the reset line is externally held deasserted. Accept either
     * driven-HIGH output or input-HIGH; never accept a LOW level. */
    if((s.reset[2]&12)!=12 || (s.reset[3]&63) || (s.reset[4]&12)!=12 || (s.reset[5]&12)!=12)return EBUSY;
    for(unsigned b=4;b<=8;b<<=1)
        if((s.reset[0]&b) && !(s.reset[1]&b))return EBUSY; /* driven LOW */
    if((s.reset[0]&12)!=12)s.flags|=PLJ110PAResetInput;
    /* Only the LEFT supply is described by DT. Require stable explicit SW
     * 1.8V/on/non-LP/no-HW votes; keep full DA byte as evidence, not a guessed
     * all-rails-ready predicate. Successful I2C ACK is not right-rail proof. */
    /* HW_OP_EN0 (254: 0x80) is an extra hardware ON vote, not an off state;
     * recorded, not required to be zero for a read-only reg03 access. */
    if(s.supply[0]!=0xd0 || (s.supply[1]&3)!=1)return ENXIO;
    if(s.supply[3])s.flags|=PLJ110PASupplyHWVote;
    return 0;
}
static uint32_t pin_state(unsigned n)
{
    return ((rr(j.gpio,0x300+(n/4)*16)>>((n%4)*8))&31) |
        (((rr(j.gpio,(n/32)*16)>>(n%32))&1)<<8) |
        (((rr(j.gpio,0x100+(n/32)*16)>>(n%32))&1)<<9) |
        (((rr(j.gpio,0x200+(n/32)*16)>>(n%32))&1)<<10);
}
static int clock_check(void)
{
    s.gate=rr(j.gate,0xe00);s.dma_gate=rr(j.perao,0x14);
    /* Do not read an off-clock controller OR APDMA bank. PERAO1 AP_DMA
     * physical gate bit26 (I2C is just an alias), DT base 0x16640000. */
    if((s.gate&4) || (s.dma_gate&(1u<<26)))return ENXIO;
    if((rr(j.top,0x338)&(1u<<26)) || !(rr(j.top,0x278)&(1u<<28)))return ENXIO;
    /* Shared DMA parent PERI_AXI: do not trust its leaf gate alone.
     * ULPOSC parent1 is unsupported until its own readiness is established. */
    uint32_t acfg=rr(j.top,0x10),ap=(acfg>>8)&3;
    if((acfg&(1u<<15)) || ap==1 || (rr(j.top,0x330)&(1u<<30)) ||
       !(rr(j.top,0x270)&(1u<<30)))return ENXIO;
    if(ap && !(rr(j.mainpll,0x34)&(1u<<4)))return ENXIO;
    uint32_t acon=ap?rr(j.mainpll,0xc):0;
    if(j.clock_saved && (s.dma_parent!=ap || s.dma_pll_con1!=acon))return EBUSY;
    uint32_t cfg=rr(j.top,0x110),parent=(cfg>>24)&3;
    if(cfg&(1u<<31))return ENXIO;
    vm_offset_t pll=parent==2?j.mainpll:j.univpll;
    if(parent && !(rr(pll,0x34)&(1u<<4)))return ENXIO;
    uint32_t con=parent?rr(pll,0xc):0;
    if(j.clock_saved && (s.parent!=parent || s.pll_con1!=con))return EBUSY;
    uint64_t hz=26000000;
    if(parent) {
        uint64_t d=(uint64_t)16384*(1u<<((con>>24)&7));
        hz=((uint64_t)(con&0x3fffff)*26000000+d-1)/d;
        hz/=parent==1?20:parent==2?16:10;
    }
    if(hz<1000000 || hz>500000000)return ENOTSUP;
    s.dma_parent=ap;s.dma_pll_con1=acon;
    s.parent=parent;s.pll_con1=con;s.nominal_parent_hz=(uint32_t)hz;j.clock_saved=true;
    for(unsigned i=0;i<2;i++) {
        s.pin[i]=pin_state(114+i);
        if((s.pin[i]&31)!=1 || !(s.pin[i]&(1u<<10)))return EBUSY;
    }
    return 0;
}
static int idle(void)
{
    int e=clock_check();if(e)return e;
    for(unsigned i=0;i<2;i++) {
        vm_offset_t b=j.bus+i*0x10000;
        s.bank_start[i]=rr(b,START);s.bank_mask[i]=rr(b,MASK);
        s.bank_status[i]=rr(b,STAT);s.bank_fifo[i]=rr(b,FIFO_STATUS);
        if(s.bank_start[i] || (s.bank_mask[i] && !(i==0 && j.stale_mask)) || s.bank_status[i] ||
           (s.bank_fifo[i]&31) || rr(b,MULTI) ||
           (rr(b,CTRL)&(1u|4u|128u|256u|512u)))return EBUSY;
    }
    s.dma_enable=rr(j.dma,8);return s.dma_enable&1?EBUSY:0;
}
static int put(unsigned reg,uint32_t v)
{
    for(unsigned i=0;i<sizeof(regs)/sizeof(regs[0]);i++)if(regs[i]==reg) {
        /* Journal before the write, including a possibly landed failure. */
        s.dirty_mask|=1u<<i;j.expected[i]=v;wr(j.bus,reg,v);return rr(j.bus,reg)==v?0:EIO;
    }
    return EINVAL;
}
static bool factor(unsigned n,unsigned *sample,unsigned *step)
{
    for(unsigned a=1;a<=8;a++)if(n%a==0 && n/a && n/a<=64) {
        *sample=a;*step=n/a;return true;
    }
    return false;
}
static int timing(void)
{
    uint64_t hz=s.nominal_parent_hz;unsigned div=0,hs=0,ht=0,ls=0,lt=0,ext=0,total=0;
    bool found=false;
    for(div=1;div<=32 && !found;div++) {
        ext=(unsigned)((hz/div)*5/1000000);if(ext>255)continue;
        total=(unsigned)((hz+(uint64_t)div*98000-1)/((uint64_t)div*98000))+1;
        if(total<4 || total>1024)continue;
        unsigned ideal=total*45/100;
        for(unsigned delta=0;delta<=total/2 && !found;delta++)for(unsigned side=0;side<2 && !found;side++) {
            if(side && delta>ideal)continue;
            unsigned h=side?ideal-delta:ideal+delta;
            if(h<2 || h>=total-1 || h*1000<total*410 || h*1000>=total*490)continue;
            found=factor(h,&hs,&ht) && factor(total-h,&ls,&lt);
        }
    }
    if(!found)return ENOTSUP;div--;
    int e=idle();if(e)return e;
    const unsigned r[]={TIMING,EXT,LTIMING,HS,SDA,DIV,IO,MIS,DELAY};
    const uint32_t v[]={((hs-1)<<8)|(ht-1),(ext<<8)|1,((ls-1)<<6)|(lt-1),
        0,0,((div-1)<<8)|(div-1),3,0,2};
    /* Log 257: a timing CSR did not read back as written (session open EIO
     * at stage 5). Timing fields may have reserved/unimplemented bits on this
     * controller revision: journal the ACTUAL value (restore stays exact) and
     * print every mismatch instead of refusing. Transfer CSRs stay strict. */
    printf("PLJ110 SPK: i2c6 timing parent=%llu div=%u total=%u hs=%u/%u ls=%u/%u ext=%u\n",
           hz,div,total,hs,ht,ls,lt,ext);
    for(unsigned i=0;i<sizeof(r)/sizeof(r[0]);i++) {
        e=put(r[i],v[i]);
        if(e==EIO) {
            for(unsigned k=0;k<sizeof(regs)/sizeof(regs[0]);k++)if(regs[k]==r[i]) {
                uint32_t actual=rr(j.bus,r[i]);j.expected[k]=actual;
                printf("PLJ110 SPK: i2c6 timing reg=%02x wrote=%x read=%x saved=%x\n",r[i],v[i],actual,j.saved[k]);
            }
            e=0;
        }
        if(e)return e;
    }
    s.timing_hz=(uint32_t)(hz/(div*total));return 0;
}
static int read_revision(unsigned i)
{
    int e=idle();if(e)return e;
    /* One register byte, two big-endian result bytes. No PA value write. */
    const unsigned r[]={CTRL,ADDR,LEN,AUX,TRANS};
    const uint32_t v[]={ (j.saved[0]&~(2u|4u|16u|256u|512u))|2u|8u|16u|32u,
        (0x34u+i)<<1,1,2,2 };
    for(unsigned k=0;k<sizeof(r)/sizeof(r[0]);k++){e=put(r[k],v[k]);if(e)return e;}
    s.last_slave=0x34+i;wr(j.bus,FIFO_CLR,1);
    *(volatile uint8_t *)(j.bus+DATA)=3;__asm__ volatile("dsb sy":::"memory");
    if((rr(j.bus,FIFO_STATUS)&31)!=1) {
        wr(j.bus,FIFO_CLR,1);if(idle())j.bus_stuck=true;return EIO;
    }
    wr(j.bus,START,(1u<<14)|1);
    uint64_t ticks;nanoseconds_to_absolutetime(5000000,&ticks);
    uint64_t end=mach_absolute_time()+ticks;uint32_t status=0;
    for(unsigned n=0;n<1000;n++) {
        status=rr(j.bus,STAT);if(status)break;
        if(mach_absolute_time()>=end)break;delay(5);
    }
    s.request_status=status;s.request_start=rr(j.bus,START);s.request_fifo=rr(j.bus,FIFO_STATUS);
    if(!status || (s.request_start&1)) {j.bus_stuck=true;return ETIMEDOUT;}
    /* Unknown/arbitration/config status is not permission to clear it or
     * cancel the request. Only completed ACK/NACK belongs to this probe. */
    if(status&~7u) {j.bus_stuck=true;return EIO;}
    if(status!=1)e=EIO;
    if(!e) {
        if((s.request_fifo&31)!=2)e=EIO;
        else {
            uint16_t rev=(uint16_t)((unsigned)*(volatile uint8_t *)(j.bus+DATA)<<8);
            rev|=*(volatile uint8_t *)(j.bus+DATA);
            s.revision[i]=rev;s.revision_read|=1u<<i;
            unsigned family=rev&255;
            if(family==0x72 || family==0x73 || family==0x74)s.known_family|=1u<<i;
            else e=ENOTSUP;
        }
    }
    wr(j.bus,STAT,status);wr(j.bus,FIFO_CLR,1);wr(j.bus,START,0);
    if(idle()){j.bus_stuck=true;if(!e)e=EIO;}return e;
}
static int restore(void)
{
    if(!s.dirty_mask)return 0;
    if(j.bus_stuck)return EBUSY;
    int e=idle();if(e)return e;
    for(unsigned i=0;i<sizeof(regs)/sizeof(regs[0]);i++)if(s.dirty_mask&(1u<<i)) {
        uint32_t current=rr(j.bus,regs[i]);
        if(current!=j.saved[i]) {
            if(current!=j.expected[i])return EBUSY; /* changed by an unknown owner */
            wr(j.bus,regs[i],j.saved[i]);if(rr(j.bus,regs[i])!=j.saved[i])return EIO;
        }
        s.dirty_mask&=~(1u<<i); /* never replay restored fields */
    }
    s.flags&=~PLJ110PAJournalHeld;return 0;
}
int plj110_tfa_plj110_probe(void)
{
    lck_mtx_lock(&i2c6_lock);
    if(native_bus_held || (s.flags&PLJ110PAProbeAttempted)) {
        lck_mtx_unlock(&i2c6_lock);return EBUSY;
    } /* a busy native lease does not consume the once-per-boot attempt */
    s.flags=PLJ110PAProbeAttempted;s.stage=PLJ110PAStageMap;
    j.pmif=ml_io_map(0x1c018000,0x2000);j.gpio=ml_io_map(0x1002d000,0x1000);
    j.gate=ml_io_map(0x129d0000,0x1000);j.perao=ml_io_map(0x16640000,0x1000);
    j.bus=ml_io_map(0x12990000,0x20000);j.dma=ml_io_map(0x16410000,0x10000);
    j.top=ml_io_map(0x1c210000,0x1000);
    j.mainpll=ml_io_map(0x1c213000,0x100);j.univpll=ml_io_map(0x1c213100,0x100);
    int e=0;
    if(!j.pmif || !j.gpio || !j.gate || !j.perao || !j.bus || !j.dma ||
       !j.top || !j.mainpll || !j.univpll)e=ENOMEM;
    bool locked=false;
    if(!e) {s.stage=PLJ110PAStagePMIC;e=PLJ110PMIFAcquire()?EBUSY:0;locked=!e;}
    if(!e)e=pmic_snapshot(s.reset,s.supply);
    if(!e){s.flags|=PLJ110PAPMICCaptured;e=pmic_admit();}
    /* Hold the shared PMIF mutex from live snapshot through FIFO restore;
     * this prevents XNU rail/reset changes, not unknown remote ownership. */
    /* Log 255: LK leaves imps_i2c6 gated (STA 0x129d0e00=0x1e). Ungate ONLY
     * bit2 via CLR 0xE04 (OPPO clk-mt6993-peri imps_cg_regs) for this probe
     * and gate it again via SET 0xE08 after the controller is restored. No
     * mux/PLL/APDMA write; a gated parent still fails clock_check. */
    bool ungated=false;
    if(!e) {
        s.stage=PLJ110PAStageClock;
        if(rr(j.gate,0xe00)&4) {
            wr(j.gate,0xe04,4);delay(10);
            if(rr(j.gate,0xe00)&4)e=ENXIO;
            else {ungated=true;j.stale_mask=true;s.flags|=PLJ110PAClockUngated;}
        }
    }
    if(!e){e=clock_check();}
    if(!e){s.stage=PLJ110PAStageIdle;e=idle();}
    if(!e) {
        for(unsigned i=0;i<sizeof(regs)/sizeof(regs[0]);i++)j.saved[i]=rr(j.bus,regs[i]);
        s.flags|=PLJ110PABusCaptured|PLJ110PAJournalHeld;
        /* Log 256: LK leaves INTR_MASK=0x3f8 with START/STAT/FIFO idle. Clear
         * it (journaled, restored) so no completion IRQ reaches an SPI XNU
         * does not service; then idle again requires MASK=0. */
        if(j.saved[MASK_SLOT]){e=put(MASK,0);if(!e)s.flags|=PLJ110PAMaskCleared;}
        j.stale_mask=false;
        s.stage=PLJ110PAStageTiming;if(!e)e=timing();
    }
    if(!e){s.stage=PLJ110PAStageLeft;e=read_revision(0);}
    if(!e){s.stage=PLJ110PAStageRight;e=read_revision(1);}
    if(!e) {
        s.stage=PLJ110PAStageRecheck;e=pmic_snapshot(s.reset_after,s.supply_after);
        if(!e && (memcmp(s.reset,s.reset_after,sizeof(s.reset)) ||
           memcmp(s.supply,s.supply_after,sizeof(s.supply))))e=EBUSY;
        if(!e)s.flags|=PLJ110PAPMICStable;
    }
    /* Primary failure stage/error preserved; restore gets its own errno. */
    s.error=(uint32_t)e;s.restore_error=(uint32_t)restore();
    if(!e && s.restore_error)s.stage=PLJ110PAStageRestore;
    if(!s.dirty_mask)s.flags&=~PLJ110PAJournalHeld;
    if(j.pmif_stuck || j.bus_stuck || s.restore_error)s.flags|=PLJ110PAPoisoned;
    /* Re-gate only after a clean controller restore; a stuck/dirty bus keeps
     * its clock so nothing is left mid-transfer without a clock. */
    if(ungated && !j.bus_stuck && !s.restore_error && !s.dirty_mask) {
        wr(j.gate,0xe08,4);delay(10);
        if(rr(j.gate,0xe00)&4)s.flags|=PLJ110PAClockRegated;
    }
    if(locked)PLJ110PMIFRelease();
    if(!e && !s.restore_error){s.flags|=PLJ110PAProbeComplete;s.stage=PLJ110PAStageDone;}
    int result=e?e:(int)s.restore_error;
    lck_mtx_unlock(&i2c6_lock);return result;
}
int plj110_tfa_plj110_status(PLJ110AudioAmpStatus *out)
{
    if(!out)return EINVAL;lck_mtx_lock(&i2c6_lock);*out=s;
    lck_mtx_unlock(&i2c6_lock);return 0;
}
/* Separate state: diagnostic observations never authorize native writes. */
#include "plj110_i2c6_native.inc"
#include "plj110_pa_native.inc"

/* ---- Speaker bring-up session (plj110_dsp_boot test path only) ----
 * Same admission as the probe (PMIC reset/supply snapshot, already-on
 * parents, stale INTR_MASK, journaled CSRs), then arbitrary reg8/value16
 * big-endian transfers to 0x34/0x35 until close restores the controller
 * and gates imps_i2c6 again. PMIF is released right after the snapshot:
 * the session never touches PMIC. One session per boot; excludes the probe. */
static bool session_open,session_ungated;
static int xfer(unsigned slave,uint8_t reg,bool write,uint16_t value,uint16_t *out)
{
    if(slave!=0x34 && slave!=0x35)return EINVAL;
    if(j.bus_stuck)return EIO;
    int e=idle();if(e)return e;
    const unsigned r[]={CTRL,ADDR,LEN,AUX,TRANS};
    uint32_t base=j.saved[0]&~(2u|4u|16u|256u|512u);
    const uint32_t v[]={write?base|8u|32u:base|2u|8u|16u|32u, slave<<1,
        write?3u:1u, write?0u:2u, write?1u:2u};
    for(unsigned k=0;k<5;k++){e=put(r[k],v[k]);if(e)return e;}
    s.last_slave=slave;wr(j.bus,FIFO_CLR,1);
    *(volatile uint8_t *)(j.bus+DATA)=reg;
    if(write) {
        *(volatile uint8_t *)(j.bus+DATA)=(uint8_t)(value>>8);
        *(volatile uint8_t *)(j.bus+DATA)=(uint8_t)value;
    }
    __asm__ volatile("dsb sy":::"memory");
    if((rr(j.bus,FIFO_STATUS)&31)!=(write?3u:1u)) {
        wr(j.bus,FIFO_CLR,1);if(idle())j.bus_stuck=true;return EIO;
    }
    wr(j.bus,START,write?1u:((1u<<14)|1u));
    uint64_t ticks;nanoseconds_to_absolutetime(5000000,&ticks);
    uint64_t end=mach_absolute_time()+ticks;uint32_t status=0;
    for(unsigned n=0;n<1000;n++) {
        status=rr(j.bus,STAT);if(status)break;
        if(mach_absolute_time()>=end)break;delay(5);
    }
    s.request_status=status;s.request_start=rr(j.bus,START);s.request_fifo=rr(j.bus,FIFO_STATUS);
    if(!status || (s.request_start&1)) {j.bus_stuck=true;return ETIMEDOUT;}
    if(status&~7u) {j.bus_stuck=true;return EIO;}
    if(status!=1)e=EIO; /* NACK */
    if(!e && !write) {
        if((s.request_fifo&31)!=2)e=EIO;
        else {
            uint16_t x=(uint16_t)((unsigned)*(volatile uint8_t *)(j.bus+DATA)<<8);
            x|=*(volatile uint8_t *)(j.bus+DATA);*out=x;
        }
    }
    wr(j.bus,STAT,status);wr(j.bus,FIFO_CLR,1);wr(j.bus,START,0);
    if(idle()){j.bus_stuck=true;if(!e)e=EIO;}return e;
}
int plj110_tfa_plj110_session_open(void)
{
    lck_mtx_lock(&i2c6_lock);
    /* audio43: a session cleanly closed by session_close (journal restored,
     * not poisoned, stage Done) may be reopened for a speaker re-hold after
     * the mic borrowed the lease. A failed/held/poisoned bus stays refused. */
    bool reopen=(s.flags&PLJ110PAProbeAttempted) && !session_open && s.stage==PLJ110PAStageDone &&
        !(s.flags&(PLJ110PAPoisoned|PLJ110PAJournalHeld)) && !s.dirty_mask && !j.bus_stuck;
    if(native_bus_held || session_open || ((s.flags&PLJ110PAProbeAttempted) && !reopen)){lck_mtx_unlock(&i2c6_lock);return EBUSY;}
    s.flags=PLJ110PAProbeAttempted;s.stage=PLJ110PAStageMap;
    j.pmif=ml_io_map(0x1c018000,0x2000);j.gpio=ml_io_map(0x1002d000,0x1000);
    j.gate=ml_io_map(0x129d0000,0x1000);j.perao=ml_io_map(0x16640000,0x1000);
    j.bus=ml_io_map(0x12990000,0x20000);j.dma=ml_io_map(0x16410000,0x10000);
    j.top=ml_io_map(0x1c210000,0x1000);
    j.mainpll=ml_io_map(0x1c213000,0x100);j.univpll=ml_io_map(0x1c213100,0x100);
    int e=0;
    if(!j.pmif || !j.gpio || !j.gate || !j.perao || !j.bus || !j.dma ||
       !j.top || !j.mainpll || !j.univpll)e=ENOMEM;
    if(!e){s.stage=PLJ110PAStagePMIC;e=PLJ110PMIFAcquire()?EBUSY:0;}
    if(!e) {
        e=pmic_snapshot(s.reset,s.supply);
        if(!e){s.flags|=PLJ110PAPMICCaptured;e=pmic_admit();}
        PLJ110PMIFRelease();
    }
    session_ungated=false;
    if(!e) {
        s.stage=PLJ110PAStageClock;
        if(rr(j.gate,0xe00)&4) {
            wr(j.gate,0xe04,4);delay(10);
            if(rr(j.gate,0xe00)&4)e=ENXIO;
            else {session_ungated=true;j.stale_mask=true;s.flags|=PLJ110PAClockUngated;}
        }
    }
    if(!e)e=clock_check();
    if(!e){s.stage=PLJ110PAStageIdle;e=idle();}
    if(!e) {
        for(unsigned i=0;i<sizeof(regs)/sizeof(regs[0]);i++)j.saved[i]=rr(j.bus,regs[i]);
        s.flags|=PLJ110PABusCaptured|PLJ110PAJournalHeld;
        if(j.saved[MASK_SLOT]){e=put(MASK,0);if(!e)s.flags|=PLJ110PAMaskCleared;}
        j.stale_mask=false;
        s.stage=PLJ110PAStageTiming;if(!e)e=timing();
    }
    s.error=(uint32_t)e;
    if(!e){session_open=true;s.stage=PLJ110PAStageLeft;}
    else {
        s.restore_error=(uint32_t)restore();
        if(session_ungated && !j.bus_stuck && !s.restore_error && !s.dirty_mask)wr(j.gate,0xe08,4);
    }
    lck_mtx_unlock(&i2c6_lock);return e;
}
int plj110_tfa_plj110_read16(unsigned slave,uint8_t reg,uint16_t *out)
{
    if(!out)return EINVAL;
    lck_mtx_lock(&i2c6_lock);int e=session_open?xfer(slave,reg,false,0,out):ENXIO;
    lck_mtx_unlock(&i2c6_lock);return e;
}
int plj110_tfa_plj110_write16(unsigned slave,uint8_t reg,uint16_t value)
{
    lck_mtx_lock(&i2c6_lock);int e=session_open?xfer(slave,reg,true,value,NULL):ENXIO;
    if(!e)s.revision_read++; /* reused as a write counter in session mode */
    lck_mtx_unlock(&i2c6_lock);return e;
}
int plj110_tfa_plj110_session_close(void)
{
    lck_mtx_lock(&i2c6_lock);int e=session_open?0:ENXIO;
    if(!e) {
        session_open=false;
        s.restore_error=(uint32_t)restore();e=(int)s.restore_error;
        if(!s.dirty_mask)s.flags&=~PLJ110PAJournalHeld;
        if(j.bus_stuck || s.restore_error)s.flags|=PLJ110PAPoisoned;
        if(session_ungated && !j.bus_stuck && !s.restore_error && !s.dirty_mask) {
            wr(j.gate,0xe08,4);delay(10);
            if(rr(j.gate,0xe00)&4)s.flags|=PLJ110PAClockRegated;
        }
        if(!e)s.stage=PLJ110PAStageDone;
    }
    lck_mtx_unlock(&i2c6_lock);return e;
}

/* ISP8s PHY3.0 inactive analog/CTLE lifetime, under camera_control_lock.
 * Real A+B banks for unsplit DPHY4/CPHY3, not only A or MAC-top.
 * Initial controls and each confirmed mutation are journaled independently.
 * RGS/RO results are excluded from control guards; ANA9 is NEVER written,
 * despite vendor power_on writing completion=1 after a fixed delay.
 * Source: MT6993 csirx_phyA_init/setting/power_on and mtk-devinfo, not the
 * UniXNU/HakiOS Qualcomm PHY, SMMUv2 or physical-address DMA route.
 */
#include <pexpert/device_tree.h>
#include "plj110_camera_phy.h"
#include "plj110_camera_calibration.h"
_Static_assert(sizeof(struct plj110_camera_calibration)==PLJ110_CAM_CALIBRATION_BYTES,"calibration ABI");
enum { CAM_PHY_A, CAM_PHY_B, CAM_PHY_D, CAM_PHY_C, CAM_PHY_BANKS,
    CAM_PHY_MAX_REGS=128, CAM_PHY_NO_REG=CAM_PHY_MAX_REGS };
#define CAM_PHY_CAL_MASK 0x003f0000u
#define CAM_PHY_DELAY_FORCE_EN 0x301u
#define CAM_PHY_DELAY_EN 0x100u
#define CAM_PHY_DELAY_APPLY 0x200u
#define CAM_PHY_EQ_OVERRIDE_MASK 0xff7fu /* IS_RDC bit7 is not a CTLE parameter */
#define CAM_PHY_EQ_OVERRIDE 0xbu        /* IS2/BW3; DG0/DG1/LATCH/SR0/SR1 all0 */
struct cam_phy_desc { unsigned offset; uint32_t mask, idle_zero; };
/* Named writable controls, no AD/packet/IRQ-result banks. Mixed force words
 * include only RG bits; reads of their adjacent RO fields are not guards. */
static const struct cam_phy_desc cam_phy_analog[]={
    {0x000,0xf7ffffff,0x07008803}, /* CDPHY_RX_ANA_0 */
    {0x004,0x77007777,0x77000000}, /* CDPHY_RX_ANA_1 */
    {0x008,0x77f31f1f,0x00f30000}, /* CDPHY_RX_ANA_2 */
    {0x00c,0x79f31f1f,0x70000000}, /* CDPHY_RX_ANA_3 */
    {0x010,0x77771f1f,0x00000000}, /* CDPHY_RX_ANA_4 */
    {0x014,0xc707ffff,0x00000000}, /* CDPHY_RX_ANA_5 */
    {0x018,0x1f1f1f1f,0x00000000}, /* CDPHY_RX_ANA_6 */
    {0x01c,0x1f1f1f1f,0x00000000}, /* CDPHY_RX_ANA_7 */
    {0x020,0xf73fffff,0xf73f0000}, /* CDPHY_RX_ANA_8 */
    {0x028,0xbfbfbfbf,0x80808080}, /* CDPHY_RX_ANA_10 */
    {0x02c,0x0000bfbf,0x00008080}, /* CDPHY_RX_ANA_11 */
    {0x030,0x3f3f3f3f,0x00000000}, /* CDPHY_RX_ANA_12 */
    {0x034,0x00031f1f,0x00000000}, /* CDPHY_RX_ANA_13 */
    {0x038,0x073f0177,0x003f0000}, /* CDPHY_RX_ANA_14 */
    {0x040,0x00000333,0x00000000}, /* CDPHY_RX_ANA_FORCE_MODE_0 */
    {0x044,0x01330733,0x01330733}, /* CDPHY_RX_ANA_FORCE_MODE_EN_0 */
    {0x050,0x00000111,0x00000000}, /* CDPHY_RX_ANA_FORCE_MODE_1 */
    {0x054,0x00000111,0x00000111}, /* CDPHY_RX_ANA_FORCE_MODE_EN_1 */
    {0x060,0x00000333,0x00000000}, /* CDPHY_RX_ANA_FORCE_MODE_2 */
    {0x064,0x00000333,0x00000333}, /* CDPHY_RX_ANA_FORCE_MODE_EN_2 */
    {0x070,0x00000333,0x00000000}, /* CDPHY_RX_ANA_FORCE_MODE_3 */
    {0x074,0x00000333,0x00000333}, /* CDPHY_RX_ANA_FORCE_MODE_EN_3 */
    {0x080,0x00000133,0x00000000}, /* CDPHY_RX_ANA_FORCE_MODE_4 */
    {0x084,0x00000133,0x00000133}, /* CDPHY_RX_ANA_FORCE_MODE_EN_4 */
    {0x090,0x00000707,0x00000000}, /* CDPHY_RX_ANA_FORCE_MODE_5 */
    {0x094,0x0000f707,0x0000f707}, /* CDPHY_RX_ANA_FORCE_MODE_EN_5 */
    {0x0b0,0x000003ff,0x00000300}, /* delay EN/APPLY must be inactive */
    {0x0b4,0x00000301,0x00000301}, /* CDPHY_RX_ANA_FORCE_MODE_EN_6 */
    {0x0c0,0x000003ff,0x00000300},
    {0x0c4,0x00000301,0x00000301}, /* CDPHY_RX_ANA_FORCE_MODE_EN_7 */
    {0x0d0,0x000003ff,0x00000300},
    {0x0d4,0x00000301,0x00000301}, /* CDPHY_RX_ANA_FORCE_MODE_EN_8 */
    {0x0f0,0xff3ffffb,0xff000003}, /* CDPHY_RX_ANA_SETTING_0 */
    {0x0f4,0x7fff73ff,0x00007300}, /* CDPHY_RX_ANA_SETTING_1 */
    {0x100,0x01f3f3f3,0x00c3c3c3}, /* CDPHY_RX_ASYM_AFIFO_CTRL_0 */
    {0x110,0x00131313,0x00111111}, /* ULPS unsupported: enables/forced CG off */
    {0x118,0x0ff1ffff,0x00010000}, /* escape sample delay inactive */
    {0x150,0x0000ffff,0x0000ffff}, /* ULPS IRQ_EN/CLR; never write */
    {0x160,1,1}, {0x168,0x11,0x11} /* PMSR and forced digital CG */
};
struct cam_phy_reg {
    unsigned bank, offset; uint32_t mask, idle_zero, before, expected, owned;
};
static struct {
    vm_offset_t bank[CAM_PHY_BANKS];
    struct cam_phy_reg reg[CAM_PHY_MAX_REGS];
    unsigned count,pending_reg;
    uint32_t pending_next,calibration_pending,calibration_done;
    uint64_t epoch;
    bool held,close_attempted;
    int error;
    struct plj110_camera_phy_status status;
} cam_phy;
static void cam_phy_meter_status(void);
static void cam_phy_status(void)
{
    cam_phy_meter_status();
    cam_phy.status.last_errno=cam_phy.error;cam_phy.status.pending_reg=cam_phy.pending_reg;
    cam_phy.status.calibration_pending=cam_phy.calibration_pending;
    cam_phy.status.calibration_done=cam_phy.calibration_done;cam_phy.status.dirty_count=0;
    for(unsigned n=0;n<cam_phy.count;n++)if(cam_phy.reg[n].owned)cam_phy.status.dirty_count++;
    if(cam_phy.error && cam_phy.held)cam_phy.status.flags|=PLJ110_CAM_PHY_RETAINED;
    else cam_phy.status.flags&=~PLJ110_CAM_PHY_RETAINED;
}
static int cam_phy_fault(int e)
{if(!cam_phy.error)cam_phy.error=e;cam_phy_status();return e;}
static int cam_phy_calibration(unsigned sensor,uint32_t *word)
{
    struct plj110_camera_calibration h;
    DTEntry chosen;const void *p=NULL;unsigned int n=0;
    if(SecureDTLookupEntry(NULL,"/chosen",&chosen)!=kSuccess ||
       SecureDTGetProperty(chosen,"plj110-camera-calibration",&p,&n)!=kSuccess ||
       !p || n!=sizeof(h))return CAM_FAIL(ENXIO);
    memcpy(&h,p,sizeof(h));
    if(h.version!=2 || h.flags!=PLJ110_CAM_CALIBRATION_LK_DATA || h.port_mask!=15 ||
       h.word_count<=0x1dc/4 || h.word_count>400)return CAM_FAIL(EINVAL);
    switch(sensor) {
    case PLJ110_CAMERA_BACK:*word=h.main;break;
    case PLJ110_CAMERA_FRONT:*word=h.front;break;
    case PLJ110_CAMERA_TELEPHOTO:*word=h.telephoto;break;
    case PLJ110_CAMERA_ULTRAWIDE:*word=h.ultrawide;break;
    default:return CAM_FAIL(EINVAL);
    }
    /* Do not print devinfo or copy calibration words into persisted logs. */
    return 0;
}
static unsigned cam_phy_add(unsigned bank,unsigned offset,uint32_t mask,uint32_t idle_zero)
{
    unsigned n;
    if(cam_phy.count>=CAM_PHY_MAX_REGS)return CAM_PHY_NO_REG;
    n=cam_phy.count++;cam_phy.reg[n]=(struct cam_phy_reg){bank,offset,mask,idle_zero,0,0,0};return n;
}
static uint32_t cam_phy_read(unsigned n)
{const struct cam_phy_reg *r=&cam_phy.reg[n];return cam_rr(cam_phy.bank[r->bank],r->offset)&r->mask;}
static int cam_phy_clock_guard(void);
/* Bits whose inherited value means another owner is actively using the PHY. */
static uint32_t cam_phy_live_mask(unsigned bank,unsigned offset)
{
    if(bank<=CAM_PHY_B && offset==0)return 0x803u;          /* BG CORE/LPF, OS_CAL_RSTB */
    if(bank<=CAM_PHY_B && offset==0x20)return CAM_PHY_CAL_MASK;
    if(bank==CAM_PHY_D && offset==0)return 0xf03u;           /* DPHY LC/LD enable */
    if(bank==CAM_PHY_C && offset==0)return 0xffu;            /* CPHY LPRX/HSRX enable */
    if(bank==CAM_PHY_C && offset==0x168)return 0xfu;         /* CPHY valid pipe */
    return 0;
}
/* Deliberately non-recursive: only the MM base and our own controls. MAC
 * and OUTMUX call this too, keeping PHY conflicts above their teardown. */
static int cam_phy_guard_untimed(void)
{
    int e;
    if(!cam_phy.held)return 0;
    if(cam_phy.epoch!=cam_rx_live.sensor_epoch || cam_rx_live.epoch!=cam_mm_live.epoch)return CAM_FAIL(ESTALE);
    e=cam_mm_guard(&cam_mm,true);if(e)return e;
    e=cam_phy_clock_guard();if(e)return e;
    for(unsigned n=0;n<cam_phy.count;n++) {
        uint32_t v=cam_phy_read(n);
        bool allowed=v==cam_phy.reg[n].expected || (n==cam_phy.pending_reg && v==cam_phy.pending_next);
        e=cam_source_observe(cam_phy.bank[cam_phy.reg[n].bank],cam_phy.reg[n].offset,v,&allowed);
        if(e)return e;
        if(!allowed) {
            /* Android never reads PHY config back; log and adopt. */
            static unsigned adopt_logs;
            if(adopt_logs<16){adopt_logs++;
                printf("PLJ110 CAMERA PHY ADOPT: bank=%u off=%x expected=%x actual=%x\n",
                    cam_phy.reg[n].bank,cam_phy.reg[n].offset,cam_phy.reg[n].expected,v);}
            cam_phy.reg[n].expected=v;
        }
    }
    /* ANA9 completion is not monitored: Android never reads it. */
    return 0;
}
static int cam_phy_guard(void)
{
    static unsigned hits;uint64_t t0=mach_absolute_time();
    int e=cam_phy_guard_untimed();
    cam_slow_note("cam_phy_guard",&hits,t0);
    return e;
}
static int cam_phy_dependencies(void)
{
    int e=cam_phy_guard();if(!e)e=cam_rx_session_guard();
    if(!e)e=cam_mac_guard();if(!e)e=cam_out_guard();return e;
}
static unsigned cam_phy_find(unsigned bank,unsigned offset)
{for(unsigned n=0;n<cam_phy.count;n++)if(cam_phy.reg[n].bank==bank&&cam_phy.reg[n].offset==offset)return n;return CAM_PHY_NO_REG;}
static bool cam_phy_delay_value(unsigned bank,unsigned offset)
{return bank<=CAM_PHY_B && (offset==0xb0 || offset==0xc0 || offset==0xd0);}
/* The force registers mix software RG controls with RO observations.
 * Preserve reserved bits, but never carry RO_DA or RO_AD samples into a
 * write. A CPHY delay override does not pulse DPHY DELAY_APPLY; an external
 * asserted APPLY fails the normal expected guard instead of being replayed.
 * This is not a generic strobe writer for future DPHY deskew work. */
static uint32_t cam_phy_write_zero(unsigned bank,unsigned offset)
{
    if(cam_phy_delay_value(bank,offset))return 0x03ff0000u;
    if(bank<=CAM_PHY_B && offset==0xb4)return 0xffff0000u;
    return 0;
}
/* Only a single uncertain posted control write. For mixed words, preserve
 * reserved bits but do NOT replay read-only results or command strobes. */
static int cam_phy_write(unsigned bank,unsigned offset,uint32_t mask,uint32_t value)
{
    unsigned n=cam_phy_find(bank,offset);
    struct cam_phy_reg *r;
    uint32_t raw,next,v;
    int e;
    if(n==CAM_PHY_NO_REG)return CAM_FAIL(EINVAL);
    r=&cam_phy.reg[n];if(mask&~r->mask)return CAM_FAIL(EINVAL);
    if(cam_phy_delay_value(bank,offset) && (mask&CAM_PHY_DELAY_APPLY))return CAM_FAIL(ENOTSUP);
    if(cam_phy.pending_reg!=CAM_PHY_NO_REG)return CAM_FAIL(EBUSY);
    e=cam_phy_dependencies();if(e)return e;
    raw=cam_rr(cam_phy.bank[bank],offset);
    if((raw&r->mask)!=r->expected)return CAM_FAIL(ESTALE);
    next=(raw&~(mask|cam_phy_write_zero(bank,offset)))|(value&mask);
    if((next&r->mask)==r->expected)return 0;
    /* +20 is ANA8 only in A/B. DPHY_TOP+20 is ordinary data-lane HS
     * timing: its settle/trail bits must never post analog calibration. */
    if(bank<=CAM_PHY_B && offset==0x20 && (mask&CAM_PHY_CAL_MASK) && (value&CAM_PHY_CAL_MASK))
        cam_phy.calibration_pending|=1u<<bank;
    r->owned|=mask;cam_phy.pending_reg=n;cam_phy.pending_next=next&r->mask;
    cam_rw(cam_phy.bank[bank],offset,next);v=cam_phy_read(n);
    if(v!=cam_phy.pending_next)return CAM_FAIL(EIO);
    r->expected=v;cam_phy.pending_reg=CAM_PHY_NO_REG;
    return cam_phy_dependencies();
}
static int cam_phy_pause(unsigned us)
{int e=cam_phy_dependencies();if(e)return e;delay(us);return cam_phy_dependencies();}
#include "plj110_camera_phy_clock.inc"
#include "plj110_camera_phy_digital.inc"
/* Vendor fixed timing inputs are ns, not register values. Use only fresh
 * CKGEN_CK2 counts. Require both samples to agree in register space as well
 * as <=2 counter ticks; no nominal312MHz or caller-supplied frequency.
 * Measurement is relative to the configured26MHz reference; its absolute
 * ppm and runtime DVFS authority are NOT inferred from this calculation. */
static int cam_phy_timing_values(uint32_t count,uint64_t *hz,uint32_t *settle,uint32_t *trail)
{
    uint64_t ck=(uint64_t)count*26000000*2/1024;
    uint64_t value;
    bool cphy=cam_phy.status.cphy!=0;
    *hz=ck;
    value=((cphy?57ull:100ull)*ck+999999999)/1000000000;
    if(!cphy) {if(value<=6)return CAM_FAIL(ERANGE);value-=6;}
    if(!value || value>255)return CAM_FAIL(ERANGE);
    *settle=(uint32_t)value;*trail=0;
    if(!cphy) {
        /* hhfront pixel_rate864M /4 lanes *RAW10 =2160Mbps.
         * vendor ui_224 uses integer MHz first, then integer ns division. */
        uint64_t ui_224=224000ull/(cam_phy.status.nominal_data_rate/1000000);
        uint64_t trail_ns=cam_phy.status.sensor==PLJ110_CAMERA_ULTRAWIDE?71:64;
        value=ui_224>=trail_ns?((ui_224-trail_ns)*ck+999999999)/1000000000:0;
        if(value>1023)return CAM_FAIL(ERANGE);*trail=(uint32_t)value;
    }
    return 0;
}
static int cam_phy_timing_locked(uint64_t epoch)
{
    uint64_t hz[2];
    uint32_t settle[2],trail[2],c0,c1,word;
    unsigned sel;
    bool cphy;
    int e;
    if(!cam_phy.held || cam_phy.epoch!=epoch || cam_phy.close_attempted)return CAM_FAIL(ESTALE);
    if(cam_phy.error)return cam_phy.error;
    if(cam_out.held || (cam_phy.status.flags&PLJ110_CAM_PHY_CTLE_ATTEMPTED))return CAM_FAIL(EBUSY);
    if(cam_phy.status.flags&PLJ110_CAM_PHY_TIMING_ATTEMPTED)return CAM_FAIL(EALREADY);
    if(!(cam_phy.status.flags&PLJ110_CAM_PHY_CALIBRATED) || cam_phy.calibration_done!=3 ||
       cam_phy.calibration_pending)return CAM_FAIL(ENXIO);
    e=cam_phy_dependencies();if(e)return e;
    cphy=cam_phy.status.cphy!=0;
    cam_phy.status.flags|=PLJ110_CAM_PHY_TIMING_ATTEMPTED;cam_phy.status.stage=8;
    e=cam_phy_meter_sample(0);if(!e)e=cam_phy_meter_sample(1);
    if(e)return cam_phy_fault(e);
    c0=cam_phy.status.clock_count[0];c1=cam_phy.status.clock_count[1];
    if((c0>c1?c0-c1:c1-c0)>2)return cam_phy_fault(CAM_FAIL(ERANGE));
    for(unsigned k=0;k<2;k++) {
        e=cam_phy_timing_values(cam_phy.status.clock_count[k],&hz[k],&settle[k],&trail[k]);
        if(e)return cam_phy_fault(e);
    }
    /* Android computes settle once from its DT clock; a one-tick sample
     * difference must not fail on a rounding boundary. */
    sel=c0>=c1?0:1;
    if(settle[0]!=settle[1] || trail[0]!=trail[1])
        printf("PLJ110 CAMERA PHY ADOPT: settle %u/%u trail %u/%u, using sample %u\n",
            settle[0],settle[1],trail[0],trail[1],sel);
    settle[0]=settle[sel];trail[0]=trail[sel];
    cam_phy.status.stage=9;
    word=(settle[0]<<18)|(trail[0]<<8)|(cphy?0:0x10000000u)|(trail[0]?0x20000000u:0);
    for(unsigned k=0;k<4&&!e;k++)e=cam_phy_write(CAM_PHY_D,0x20+k*4,0x33ffffff,word);
    for(unsigned k=0;k<2&&!e;k++)e=cam_phy_write(CAM_PHY_D,0x10+k*4,0x50ff00ff,
        cphy?(settle[0]<<16):0x10000000u); /* DPHY CK settle0/prepare0/en1/option0 */
    if(!e && cphy)e=cam_phy_write(CAM_PHY_C,0x18,16,16); /* POST valid only */
    if(!e)e=cam_phy_digital_settings();
    if(!e)e=cam_phy_dependencies();
    if(e)return cam_phy_fault(e);
    cam_phy.status.csi_clock_hz=hz[c0>=c1?0:1];
    cam_phy.status.data_settle=settle[0];cam_phy.status.clock_settle=cphy?settle[0]:0;
    cam_phy.status.hs_trail=trail[0];cam_phy.status.flags|=PLJ110_CAM_PHY_TIMING_CONFIGURED;
    cam_phy.status.flags|=PLJ110_CAM_PHY_DIGITAL_CONFIGURED;
    cam_phy.status.stage=11;cam_phy_status();return 0;
}
static int cam_phy_timing_restore(void)
{
    int e=cam_phy_meter_restore();if(e)return e;
    e=cam_phy_digital_stop();if(e)return e;
    /* No PHY lanes or deskew DELAY_EN/PERIODIC/APPLY were enabled. After
     * stopping the generic deskew configuration, restore digital controls
     * before analog power-off; this is NOT a receive/IRQ-history drain. */
    for(unsigned i=cam_phy.count;i;i--) {
        struct cam_phy_reg *r=&cam_phy.reg[i-1];
        if(r->bank>=CAM_PHY_D && r->owned) {
            e=cam_phy_write(r->bank,r->offset,r->owned,r->before);if(e)return e;
            r->owned=0;
        }
    }
    return 0;
}
/* Final sensor override, following the generic PHY power/calibration and
 * (when connected) digital configuration, not the generic EQ band table.
 * hhfront/hhtele_static_ctle_param have BW3/CDR0; hhmain preview selects
 * hhmain_cdr_0x9, BW3/CDR9. All other CTLE parameters are zero, with the
 * vendor IS floor2. Both unsplit profiles use both real analog banks.
 * For CPHY the vendor common delay-enable helper still forces the three
 * DPHY delay paths. Its CPHY code setter writes ANA6/7/13 only; there is
 * NO DELAY_APPLY pulse and no DPHY delay-code write in this operation. */
static int cam_phy_ctle_locked(uint64_t epoch)
{
    bool cphy;
    uint32_t cdr=cam_phy.status.sensor==PLJ110_CAMERA_BACK?9:0;
    int e;
    if(!cam_phy.held || epoch!=cam_phy.epoch)return CAM_FAIL(ESTALE);
    if(cam_phy.error)return cam_phy.error;
    if(cam_phy.close_attempted)return CAM_FAIL(ESTALE);
    if(cam_out.held)return CAM_FAIL(EBUSY);
    if(cam_phy.status.flags&PLJ110_CAM_PHY_CTLE_ATTEMPTED)return CAM_FAIL(EALREADY);
    if(!(cam_phy.status.flags&PLJ110_CAM_PHY_CALIBRATED) ||
       cam_phy.calibration_done!=3 || cam_phy.calibration_pending)return CAM_FAIL(ENXIO);
    cphy=sensors[cam_phy.status.sensor-1].cphy!=0;
    if(cam_phy.status.cphy!=(cphy?1u:0u))return CAM_FAIL(EINVAL);
    e=cam_phy_dependencies();if(e)return e;
    cam_phy.status.flags|=PLJ110_CAM_PHY_CTLE_ATTEMPTED;cam_phy.status.stage=6;
    for(unsigned b=CAM_PHY_A;b<=CAM_PHY_B&&!e;b++) {
        cam_phy.status.bank=b;
        if(cphy && cdr) {
            for(unsigned k=0;k<3&&!e;k++) {
                unsigned offset=0xb0+0x10*k;
                e=cam_phy_write(b,offset+4,CAM_PHY_DELAY_FORCE_EN,CAM_PHY_DELAY_FORCE_EN);
                if(!e)e=cam_phy_write(b,offset,CAM_PHY_DELAY_EN,CAM_PHY_DELAY_EN);
            }
            if(!e)e=cam_phy_write(b,0x18,0x1f000000,cdr<<24);
            if(!e)e=cam_phy_write(b,0x34,0x1f,cdr);
            if(!e)e=cam_phy_write(b,0x1c,0x1f000000,cdr<<24);
            if(!e)e=cam_phy_write(b,0x34,0x1f00,cdr<<8);
        }
        if(!e)e=cam_phy_write(b,0x14,CAM_PHY_EQ_OVERRIDE_MASK,CAM_PHY_EQ_OVERRIDE);
    }
    if(!e)e=cam_phy_dependencies();
    if(e)return cam_phy_fault(e);
    cam_phy.status.cdr_delay=cdr;cam_phy.status.eq_control=CAM_PHY_EQ_OVERRIDE;
    cam_phy.status.flags|=PLJ110_CAM_PHY_CTLE_CONFIGURED;cam_phy.status.stage=7;
    cam_phy_status();return 0;
}
/* Disable our forced delay routing before CAL_EN/RSTB/LPF/CORE go down.
 * Admission proved all force enables and VAL EN/APPLY zero. Never write
 * an untouched register or manufacture an APPLY transition. If a posted
 * configuration was uncertain, close first qualifies exact old/new; this
 * helper is restoration only, not a retry of the failed original request. */
static int cam_phy_ctle_unforce(void)
{
    int e=0;
    for(unsigned i=2;i&&!e;i--)for(unsigned k=3;k&&!e;k--) {
        unsigned b=i-1,offset=0xb0+0x10*(k-1);
        unsigned n=cam_phy_find(b,offset+4);
        struct cam_phy_reg *r;
        if(n==CAM_PHY_NO_REG)return CAM_FAIL(EINVAL);
        r=&cam_phy.reg[n];
        if(r->owned) {
            /* diag43: inherited force (previous session): keep it, as the
             * vendor flow does, instead of failing the close with EBUSY. */
            if(r->before&CAM_PHY_DELAY_FORCE_EN)
                printf("PLJ110 CAMERA PHY CTLE KEEP: bank=%u off=%x before=%x (inherited force)\n",b,offset+4,r->before);
            e=cam_phy_write(b,offset+4,r->owned,r->before);
            if(!e)r->owned=0;
        }
        n=cam_phy_find(b,offset);if(n==CAM_PHY_NO_REG)return CAM_FAIL(EINVAL);
        r=&cam_phy.reg[n];
        if(!e && r->owned) {
            if(r->before&(CAM_PHY_DELAY_EN|CAM_PHY_DELAY_APPLY))
                printf("PLJ110 CAMERA PHY CTLE KEEP: bank=%u off=%x before=%x (inherited delay)\n",b,offset,r->before);
            e=cam_phy_write(b,offset,r->owned,r->before);
            if(!e)r->owned=0;
        }
    }
    return e;
}
/* Configure the preview bands. Rates are sensor table-derived
 * nominal settings, NOT hardware measurements or a SENINF throughput vote.
 * Termination defaults occur only for an explicitly present all-zero LK
 * word, as vendor apply_efuse_data; missing data never silently defaults. */
static int cam_phy_settings(uint32_t efuse,bool cphy)
{
    int e=0;
    bool slow=cphy && cam_phy.status.nominal_data_rate<2500000000ull;
    bool fast_dphy=!cphy && cam_phy.status.nominal_data_rate>=2500000000ull;
    if(cam_phy.status.nominal_data_rate>=4500000000ull)return CAM_FAIL(ENOTSUP);
    for(unsigned b=CAM_PHY_A;b<=CAM_PHY_B&&!e;b++) {
        unsigned shift=b==CAM_PHY_A?27:12;
        uint32_t term[3];
        for(unsigned k=0;k<3;k++)term[k]=efuse?(efuse>>(shift-5*k))&31:16;
#define PHY_SET(o,m,v) do { if(!e)e=cam_phy_write(b,(o),(m),(v)); } while(0)
        PHY_SET(4,0x777,0x444); /* LP thresholds/VREF */
        PHY_SET(8,0x77031f1f,0x44000000|term[0]|(term[0]<<8)); /* ALP, selfcal off */
        PHY_SET(0xc,0x09f01f1f,(cphy?0x09400000:0x09000000)|term[1]|(term[1]<<8));
        PHY_SET(0x10,0x1f1f,term[2]|(term[2]<<8));
        PHY_SET(0x14,0xffbf,cphy?(slow?0x99:0x117):(fast_dphy?0x15:4)); /* MT6993 preview bands */
        PHY_SET(0x38,0x03000100,slow?0x01000100:0x01000000); /* LDO LP1/X26M0, EQ_OS_IS */
        PHY_SET(0x18,0x1f1f1f1f,cphy?(slow?0x0a090909:0x06080808):0x04090909);
        PHY_SET(0x1c,0x1f1f1f1f,cphy?(slow?0x0a090909:0x06080808):0x04090909);
        if(cphy)PHY_SET(0x34,0x1f1f,slow?0xa0a:0x606);
        PHY_SET(0x20,0xffff,0x400); /* MT6993 reserve, not MT6899 */
        PHY_SET(0x100,0x202020,0x202020); /* three 16-bit AFIFOs; no FLUSH/CLEAR */
        PHY_SET(0,cphy?0x007000c0:0x007077c0,cphy?0x100000:(0x7c0|(b==CAM_PHY_A?0x4000:0)));
        /* set_phya_clk precedes _set_csi. CPHY vendor setting0=322
         * overwrites REF_CK_SEL to0, unlike DPHY's retained A oscillator1.
         * Do not silently turn the CPHY word into32a or claim an osc rate. */
        if(cphy)PHY_SET(0xf0,0xf03ffffb,0x322); /* no SW_RST/DELAY_APPLY */
        else if(b==CAM_PHY_A)PHY_SET(0xf0,0x100000f8,0x28);
        if(b==CAM_PHY_A)PHY_SET(0xf4,0x7fff00fc,cphy?0x416000c4:0x40630044);
#undef PHY_SET
    }
    return e;
}
/* Fresh 0 -> all six1 only. A fixed delay or writing CPLT=1 is never
 * evidence of calibration. ANA9's unknown ack semantics are not guessed.
 * A timeout/error AFTER CAL_EN write leaves the request pending forever
 * for this boot; close must not reset/disable it to manufacture drain. */
static int cam_phy_power_calibrate(unsigned b)
{
    uint32_t sample;
    int e;
    cam_phy.status.bank=b;cam_phy.status.stage=3;
    e=cam_phy_pause(200);if(e)return e; /* admitted CORE/LPF/RSTB/CAL already0 */
    e=cam_phy_write(b,0,1,1);if(!e)e=cam_phy_pause(30);
    if(!e)e=cam_phy_write(b,0,2,2);if(!e)e=cam_phy_pause(5);
    if(!e)e=cam_phy_write(b,0,0x800,0x800);if(!e)e=cam_phy_pause(1);
    if(e)return e;
    cam_phy.status.completion[b]=cam_rr(cam_phy.bank[b],0x24);
    if(cam_phy.status.completion[b]&CAM_PHY_CAL_MASK)
        printf("PLJ110 CAMERA PHY INHERITED: bank=%u ANA9=%x before CAL_EN (Android does not check)\n",
            b,cam_phy.status.completion[b]);
    /* Mark BEFORE the posted request. No exact readback exception consumes
     * this calibration; only the real status observations below may do so. */
    e=cam_phy_write(b,0x20,CAM_PHY_CAL_MASK,CAM_PHY_CAL_MASK);if(e)return e;
    e=cam_phy_pause(25);if(e)return e;
    cam_phy.status.stage=4;
    /* Android csirx_phyA_power_on: fixed udelay(25), then sets the six
     * RGS_*_OS_CAL_CPLT bits; it never polls or checks completion. */
    sample=cam_rr(cam_phy.bank[b],0x24);
    cam_rw(cam_phy.bank[b],0x24,sample|CAM_PHY_CAL_MASK);
    cam_phy.status.completion[b]=cam_rr(cam_phy.bank[b],0x24);
    printf("PLJ110 CAMERA PHY ADOPT: bank=%u ANA9 %x->%x after CAL_EN+25us (Android fixed delay, no poll)\n",
        b,sample,cam_phy.status.completion[b]);
    cam_phy.calibration_pending&=~(1u<<b);cam_phy.calibration_done|=1u<<b;
    return 0;
}
static int cam_phy_open_locked(uint64_t epoch,struct plj110_camera_phy_status *s)
{
    static vm_offset_t maps[PLJ110_CAMERA_SENSOR_COUNT][CAM_PHY_BANKS];
    struct plj110_camera_pipeline plan;
    uint32_t again[CAM_PHY_MAX_REGS],efuse;
    unsigned idx=(s->sensor-1);
    int e;
    if(cam_phy.held)return CAM_FAIL(EALREADY);
    if(cam_out.held)return CAM_FAIL(EBUSY);
    if(!cam_rx_sensor_held_locked(epoch) || cam_rx_live.error || cam_rx_live.close_attempted || !cam_mac.held || cam_mac.close_attempted ||
       cam_mac.epoch!=epoch || !(cam_mac.status.flags&PLJ110_CAM_MAC_CONFIGURED) || cam_mac.error)return CAM_FAIL(ESTALE);
    e=cam_pipeline_plan(s->sensor,&plan);if(e)return e;
    const struct plj110_camera_sensor *profile=cam_sensor_profile(s->sensor);
    if(!profile || plan.csi_port!=profile->csi_port || plan.cphy!=profile->cphy ||
       plan.lanes!=profile->lanes || plan.dt!=0x2b)return CAM_FAIL(ENOTSUP);
    e=cam_phy_calibration(s->sensor,&efuse);if(e)return e;
    e=cam_mac_dependencies();if(e)return e;
    cam_phy.count=0;
    for(unsigned b=0;b<CAM_PHY_BANKS;b++) {
        if(!maps[idx][b])maps[idx][b]=ml_io_map(plan.csi_base+b*0x1000ull,b?0x1000:0xf00);
        cam_phy.bank[b]=maps[idx][b];if(!cam_phy.bank[b])return CAM_FAIL(ENOMEM);
    }
    for(unsigned b=CAM_PHY_A;b<=CAM_PHY_B;b++)
        for(unsigned n=0;n<sizeof(cam_phy_analog)/sizeof(cam_phy_analog[0]);n++) {
            const struct cam_phy_desc *d=&cam_phy_analog[n];cam_phy_add(b,d->offset,d->mask,d->idle_zero);
        }
    cam_phy_add(CAM_PHY_D,0,0x80000f03,0x80000f03); /* LC/LD enable, SW_RST */
    cam_phy_add(CAM_PHY_D,8,0x3ff03,0x3ff03); /* HS lane/PN swap all off */
    cam_phy_add(CAM_PHY_D,0x94,0xc000000f,0xf); /* IRQ EN only */
    cam_phy_add(CAM_PHY_C,0,0xf00ff,0xf00ff); /* LP/HS/BIST lanes */
    cam_phy_add(CAM_PHY_C,0x168,0xf,0xf); /* valid-pipe */
    cam_phy_add(CAM_PHY_C,0xf0,0x8000f1ff,0xf0ff); /* IRQ EN only */
    cam_phy_add(CAM_PHY_D,0x50,UINT32_MAX,0xc0000100); /* includes APPLY_SEL[23:22] */
    cam_phy_add(CAM_PHY_D,0x100,0x70f,0x10f); /* BIST/lane + PHY2MAC gen off */
    cam_phy_add(CAM_PHY_D,0x41c,0xffffff01,1); /* idle SR BIST off */
    cam_phy_add(CAM_PHY_C,0x100,0xffffff0f,0xf0f); /* state-check and count-init off */
    for(unsigned k=0;k<2;k++)cam_phy_add(CAM_PHY_D,0x10+k*4,0x50ff00ff,0);
    for(unsigned k=0;k<4;k++)cam_phy_add(CAM_PHY_D,0x20+k*4,0x73ffffff,0x40000000);
    cam_phy_add(CAM_PHY_C,0x18,0x1fffff11,0); /* POST detect/config, no RO debug */
    cam_phy_add(CAM_PHY_D,4,0x80777777,0); /* fixed DPHY lane-select; lanes remain off */
    cam_phy_add(CAM_PHY_D,0x44,UINT32_MAX,0); /* deskew pattern/mask, not received data */
    cam_phy_add(CAM_PHY_D,0x54,0xff7fffff,0); /* deskew timing */
    cam_phy_add(CAM_PHY_D,0x58,0xf70000ff,0x20000000); /* DBG_CLR must never be replayed */
    for(unsigned k=0;k<4;k++)cam_phy_add(CAM_PHY_D,0x60+4*k,0x00f33f03,0x00010003);
    cam_phy_add(CAM_PHY_D,0x88,UINT32_MAX,UINT32_MAX); /* DESKEW IRQ_EN off, never CLR/status */
    cam_phy_add(CAM_PHY_D,0xf0,UINT32_MAX,0); /* upstream SPARE0=31, not analog SETTING0 */
    cam_phy_add(CAM_PHY_D,0x180,0xffffff7f,0x57); /* normal DPHY: CAL/ALP/preamble idle off */
    cam_phy_add(CAM_PHY_D,0x400,1,1); /* LRTE PHYA_SYNC_INIT_ENABLE off */
    cam_phy_add(CAM_PHY_D,0x418,0xffff13ff,0x00111300); /* LRTE idle clocks/method inactive */
    cam_phy_add(CAM_PHY_C,0x130,UINT32_MAX,3); /* CAL/ALP off */
    cam_phy_add(CAM_PHY_C,0x134,0x808fffff,0x80800000); /* TINIT/ALP HSRX off */
    cam_phy_add(CAM_PHY_C,0x208,0xf3,3); /* LRTE POST encode/replace off */
    if(cam_phy.count>=CAM_PHY_MAX_REGS)return CAM_FAIL(EOVERFLOW);
    e=cam_mm_guard(&cam_mm,true);if(e)return e;
    for(unsigned n=0;n<cam_phy.count;n++)cam_phy.reg[n].before=cam_phy_read(n);
    delay(10);e=cam_mm_guard(&cam_mm,true);if(e)return e;
    for(unsigned n=0;n<cam_phy.count;n++)again[n]=cam_phy_read(n);
    for(unsigned n=0;n<cam_phy.count;n++) {
        struct cam_phy_reg *r=&cam_phy.reg[n];
        if(again[n]!=r->before) {
            printf("PLJ110 CAMERA PHY UNSTABLE: bank=%u off=%x %x->%x\n",r->bank,r->offset,r->before,again[n]);
            return CAM_FAIL(ESTALE);
        }
        /* Android RMW-programs these without inspecting them. Refuse only
         * real live-use bits (power/cal/lane enables); log the rest. */
        if(r->before&r->idle_zero&cam_phy_live_mask(r->bank,r->offset)) {
            printf("PLJ110 CAMERA PHY BUSY: bank=%u off=%x before=%x live=%x\n",r->bank,r->offset,
                r->before,cam_phy_live_mask(r->bank,r->offset));
            return CAM_FAIL(EBUSY);
        }
        if(r->before&r->idle_zero)
            printf("PLJ110 CAMERA PHY INHERITED: bank=%u off=%x before=%x idle_zero=%x (adopted like Android)\n",
                r->bank,r->offset,r->before,r->idle_zero);
        r->expected=r->before;
    }
    for(unsigned b=0;b<2;b++)if(cam_rr(cam_phy.bank[b],0x24)&CAM_PHY_CAL_MASK)
        printf("PLJ110 CAMERA PHY INHERITED: bank=%u ANA9=%x at open (Android ignores)\n",b,cam_rr(cam_phy.bank[b],0x24));
    cam_phy.status=*s;cam_phy.status.flags=PLJ110_CAM_PHY_ATTEMPTED|PLJ110_CAM_PHY_LK_EFUSE;
    if(!efuse)cam_phy.status.flags|=PLJ110_CAM_PHY_DEFAULT_TERM;
    cam_phy.status.csi_port=plan.csi_port;cam_phy.status.cphy=plan.cphy;
    cam_phy.status.nominal_data_rate=sensors[s->sensor-1].data_rate;
    cam_phy.epoch=epoch;cam_phy.held=true;cam_phy.close_attempted=false;
    cam_phy.error=0;cam_phy.pending_reg=CAM_PHY_NO_REG;
    cam_phy.calibration_pending=cam_phy.calibration_done=0;cam_phy.status.stage=2;
    e=cam_phy_settings(efuse,plan.cphy!=0);
    for(unsigned b=0;b<2&&!e;b++)e=cam_phy_power_calibrate(b);
    if(!e) {cam_phy.status.flags|=PLJ110_CAM_PHY_CALIBRATED;cam_phy.status.stage=5;}
    else cam_phy_fault(e);
    for(unsigned b=0;b<2;b++)cam_phy.status.ref_ck[b]=
        (cam_phy.reg[cam_phy_find(b,0xf0)].expected>>3)&1; /* no MMIO on error */
    cam_phy_status();*s=cam_phy.status;return e;
}
/* Before OUTMUX retirement too: do not change a posted command's input
 * environment under an unconsumed analog calibration. No retry/poll here. */
static int cam_phy_retirement_guard(uint64_t epoch)
{
    int e;
    if(!cam_phy.held)return 0;
    if(epoch!=cam_phy.epoch)return CAM_FAIL(ESTALE);
    if(cam_phy.calibration_pending || cam_phy.status.deskew_reset_pending)
        printf("PLJ110 CAMERA PHY ADOPT: retire with cal_pending=%x deskew_pending=%u (Android poweroff is unconditional)\n",
            cam_phy.calibration_pending,cam_phy.status.deskew_reset_pending);
    e=cam_phy_meter_retirement_guard();if(e)return e;
    return cam_phy_guard();
}
static int cam_phy_close_locked(uint64_t epoch)
{
    int e;
    if(!cam_phy.held)return 0;
    if(epoch!=cam_phy.epoch || cam_phy.close_attempted)return CAM_FAIL(ESTALE);
    cam_phy.close_attempted=true;
    e=cam_phy_retirement_guard(epoch);
    if(!e && cam_phy.pending_reg!=CAM_PHY_NO_REG) {
        struct cam_phy_reg *r=&cam_phy.reg[cam_phy.pending_reg];uint32_t v=cam_phy_read(cam_phy.pending_reg);
        if(v!=r->expected && v!=cam_phy.pending_next)e=CAM_FAIL(ESTALE);
        else {r->expected=v;cam_phy.pending_reg=CAM_PHY_NO_REG;}
    }
    if(!e)e=cam_phy_dependencies();
    if(!e)e=cam_phy_timing_restore();
    if(!e)e=cam_phy_ctle_unforce();
    /* Reverse bank power, preserving source/async clocks until config is
     * restored. Neither digital lanes nor MAC/OUTMUX DL were enabled. */
    for(unsigned i=2;i&&!e;i--) {
        unsigned b=i-1;
        e=cam_phy_write(b,0x20,CAM_PHY_CAL_MASK,0);
        if(!e)e=cam_phy_write(b,0,0x800,0);
        if(!e)e=cam_phy_write(b,0,2,0);
        if(!e)e=cam_phy_write(b,0,1,0);
        if(!e)e=cam_phy_pause(200);
    }
    for(unsigned i=cam_phy.count;i&&!e;i--) {
        struct cam_phy_reg *r=&cam_phy.reg[i-1];
        if(r->owned)e=cam_phy_write(r->bank,r->offset,r->owned,r->before);
        if(!e)r->owned=0;
    }
    if(!e)e=cam_phy_dependencies();
    if(e) {
        /* Android _poweroff = csirx_phyA_power_on(0) on both banks, without
         * conditions. Never leave a held PHY that wedges the next session. */
        cam_phy_fault(e);
        for(unsigned b=0;b<2;b++) {
            cam_rw(cam_phy.bank[b],0x20,cam_rr(cam_phy.bank[b],0x20)&~CAM_PHY_CAL_MASK);
            cam_rw(cam_phy.bank[b],0,cam_rr(cam_phy.bank[b],0)&~0x803u);
        }
        delay(200);
        cam_phy_meter_force_release();
        printf("PLJ110 CAMERA PHY ADOPT: close errno=%d, forced Android power-off; ANA0=%x/%x lifetime released\n",
            e,cam_rr(cam_phy.bank[0],0),cam_rr(cam_phy.bank[1],0));
        cam_phy.pending_reg=CAM_PHY_NO_REG;cam_phy.calibration_pending=0;
        cam_phy.status.deskew_reset_pending=0;
    } else cam_phy.status.flags|=PLJ110_CAM_PHY_RESTORED;
    cam_phy.held=false;cam_phy.epoch=0;
    cam_phy.status.restore_errno=e;cam_phy_status();
    printf("PLJ110 CAMERA PHY CLOSE: sensor=%u epoch=%llu flags=%x errno=%u restore=%d dirty=%u "
        "pending=%u cal=%x/%x clock=%u/%u/%x/%u deskew-reset=%u/%u (inactive PHY config; NOT IRQ/DMA drain)\n",
        cam_phy.status.sensor,epoch,cam_phy.status.flags,cam_phy.status.last_errno,e,
        cam_phy.status.dirty_count,cam_phy.pending_reg,cam_phy.calibration_pending,cam_phy.calibration_done,
        cam_phy.status.clock_pending,cam_phy.status.clock_busy_seen,cam_phy.status.clock_dirty_mask,
        cam_phy.status.clock_pending_field,cam_phy.status.deskew_reset_pending,cam_phy.status.deskew_reset_released);
    return e;
}
int plj110_camera_sensor_session_prepare_analog(uint64_t epoch,struct plj110_camera_phy_status *s)
{
    struct cam_sensor_ap ap;
    uint8_t byte=0;
    int e;
    if(!s)return CAM_FAIL(EINVAL);
    lck_mtx_lock(&camera_control_lock);memset(s,0,sizeof(*s));s->sensor_epoch=epoch;
    e=cam_sensor_session_match(epoch);
    if(!e && cam_sensor_live.error)e=cam_sensor_live.error;
    if(!e && (cam_sensor_live.phase!=CAM_SENSOR_CONFIGURED || session.capture || session.stream))e=CAM_FAIL(EBUSY);
    if(!e && cam_phy.held)e=CAM_FAIL(EALREADY);
    if(!e && cam_out.held)e=CAM_FAIL(EBUSY);
    if(!e && (!cam_rx_sensor_held_locked(epoch)||!cam_mac.held))e=CAM_FAIL(ENXIO);
    if(!e) {
        s->sensor=cam_sensor_live.probe.sensor;
        ap=(struct cam_sensor_ap){&cam_journal.sensor,cam_sensor_slave(s->sensor)};
        e=cam_sensor_ap_read(&ap,0x0100,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
        if(!e)e=cam_sensor_ap_read(&ap,0x0104,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
        if(e)cam_sensor_session_fault(e);
        if(!e)e=cam_phy_open_locked(epoch,s);
        if(!e)e=cam_sensor_ap_read(&ap,0x0100,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
        if(!e)e=cam_sensor_ap_read(&ap,0x0104,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
        if(!e)e=cam_sensor_ap_guard(&ap);
        if(e && cam_phy.held) {cam_phy_fault(e);cam_rx_session_fault(e);cam_sensor_session_fault(e);}
        else if(e && cam_rx_live.error)cam_sensor_session_fault(e);
        if(cam_phy.held)*s=cam_phy.status;
    }
    s->last_errno=e;lck_mtx_unlock(&camera_control_lock);return e;
}
int plj110_camera_sensor_session_configure_ctle(uint64_t epoch,struct plj110_camera_phy_status *s)
{
    struct cam_sensor_ap ap;
    uint8_t byte=0;
    int e;
    if(!s)return CAM_FAIL(EINVAL);
    lck_mtx_lock(&camera_control_lock);memset(s,0,sizeof(*s));s->sensor_epoch=epoch;
    e=cam_sensor_session_match(epoch);
    if(!e && cam_sensor_live.error)e=cam_sensor_live.error;
    if(!e && (cam_sensor_live.phase!=CAM_SENSOR_CONFIGURED || session.capture || session.stream))e=CAM_FAIL(EBUSY);
    if(!e && (!cam_phy.held || cam_phy.epoch!=epoch || cam_phy.close_attempted))e=CAM_FAIL(ESTALE);
    if(!e && cam_phy.error)e=cam_phy.error;
    if(!e && (cam_phy.status.flags&PLJ110_CAM_PHY_CTLE_ATTEMPTED))e=CAM_FAIL(EALREADY);
    if(!e && cam_out.held)e=CAM_FAIL(EBUSY);
    if(!e) {
        s->sensor=cam_sensor_live.probe.sensor;
        ap=(struct cam_sensor_ap){&cam_journal.sensor,cam_sensor_slave(s->sensor)};
        e=cam_sensor_ap_read(&ap,0x0100,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
        if(!e)e=cam_sensor_ap_read(&ap,0x0104,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
        if(!e)e=cam_phy_ctle_locked(epoch);
        if(!e)e=cam_sensor_ap_read(&ap,0x0100,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
        if(!e)e=cam_sensor_ap_read(&ap,0x0104,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
        if(!e)e=cam_sensor_ap_guard(&ap);
        if(e) {cam_phy_fault(e);cam_rx_session_fault(e);cam_sensor_session_fault(e);}
    }
    if(cam_phy.held && cam_phy.epoch==epoch)*s=cam_phy.status;
    s->last_errno=e;lck_mtx_unlock(&camera_control_lock);return e;
}
int plj110_camera_sensor_session_configure_timing(uint64_t epoch,struct plj110_camera_phy_status *s)
{
    struct cam_sensor_ap ap;
    uint8_t byte=0;
    int e;
    if(!s)return CAM_FAIL(EINVAL);
    lck_mtx_lock(&camera_control_lock);memset(s,0,sizeof(*s));s->sensor_epoch=epoch;
    e=cam_sensor_session_match(epoch);
    if(!e && cam_sensor_live.error)e=cam_sensor_live.error;
    if(!e && (cam_sensor_live.phase!=CAM_SENSOR_CONFIGURED || session.capture || session.stream))e=CAM_FAIL(EBUSY);
    if(!e && (!cam_phy.held || cam_phy.epoch!=epoch || cam_phy.close_attempted))e=CAM_FAIL(ESTALE);
    if(!e && cam_phy.error)e=cam_phy.error;
    if(!e && (cam_phy.status.flags&PLJ110_CAM_PHY_TIMING_ATTEMPTED))e=CAM_FAIL(EALREADY);
    if(!e && (cam_out.held || (cam_phy.status.flags&PLJ110_CAM_PHY_CTLE_ATTEMPTED)))e=CAM_FAIL(EBUSY);
    if(!e) {
        s->sensor=cam_sensor_live.probe.sensor;
        ap=(struct cam_sensor_ap){&cam_journal.sensor,cam_sensor_slave(s->sensor)};
        e=cam_sensor_ap_read(&ap,0x0100,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
        if(!e)e=cam_sensor_ap_read(&ap,0x0104,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
        if(!e)e=cam_phy_timing_locked(epoch);
        if(!e)e=cam_sensor_ap_read(&ap,0x0100,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
        if(!e)e=cam_sensor_ap_read(&ap,0x0104,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
        if(!e)e=cam_sensor_ap_guard(&ap);
        if(e) {cam_phy_fault(e);cam_rx_session_fault(e);cam_sensor_session_fault(e);}
    }
    if(cam_phy.held && cam_phy.epoch==epoch)*s=cam_phy.status;
    s->last_errno=e;lck_mtx_unlock(&camera_control_lock);return e;
}

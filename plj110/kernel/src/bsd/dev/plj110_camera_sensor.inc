/* Common bounded sensor table/readback path. No MMIO or platform registration.
 * Expected controls are public hhmain/hhfront preview mode facts, not a copied
 * vendor initialization program. Generated register tables stay out of git.
 * Front fab read follows hhfront Imx615_fab_read. An optional owned-session
 * callback applies the module's preloaded QSC/SPC/LRC after init and before
 * preview, just as set_sensor_cali does. No AF/OIS access here.
 * Read-port exit is attempted once before reset/power restore, even on timeout. */
_Static_assert(sizeof(struct plj110_camera_config)==720,"camera config ABI");
#include "plj110_camera_burst.h"
struct cam_sensor_io {
    void *context;
    int (*read)(void *, uint16_t, uint8_t *);
    int (*write)(void *, uint16_t, uint8_t);
    int (*read_word)(void *, uint16_t, uint16_t *);
    int (*write_word)(void *, uint16_t, uint16_t);
    /* Optional seq/burst writes (vendor wr_seq_p8/p16 shape): one message,
     * start register + consecutive payload, count capped by the caller to
     * the AP FIFO. NULL keeps the one-register-per-message path. */
    int (*write_seq)(void *, uint16_t, const uint8_t *, unsigned);
    int (*write_word_seq)(void *, uint16_t, const uint16_t *, unsigned);
    int (*calibrate)(struct cam_sensor_io *, uint32_t, struct plj110_camera_config *);
    uint64_t deadline;
};
struct cam_sensor_tables { const uint16_t *init, *preview; uint32_t ni, np; };
static struct cam_sensor_tables cam_sensor_tables(uint32_t which)
{
    if(which==PLJ110_CAMERA_BACK && cam_video_mode==HAKIOS_CAMERA_MODE_VIDEO60)
        return (struct cam_sensor_tables){plj110_hhmain_init,plj110_hhmain_hs_video,
            PLJ110_HHMAIN_INIT_COUNT,PLJ110_HHMAIN_HS_VIDEO_COUNT};
    if(which==PLJ110_CAMERA_BACK)return (struct cam_sensor_tables){plj110_hhmain_init,
        plj110_hhmain_preview,PLJ110_HHMAIN_INIT_COUNT,PLJ110_HHMAIN_PREVIEW_COUNT};
    if(which==PLJ110_CAMERA_FRONT)return (struct cam_sensor_tables){plj110_hhfront_init,plj110_hhfront_preview,
        PLJ110_HHFRONT_INIT_COUNT,PLJ110_HHFRONT_PREVIEW_COUNT};
    if(which==PLJ110_CAMERA_TELEPHOTO)return (struct cam_sensor_tables){plj110_hhtele_init,plj110_hhtele_preview,
        PLJ110_HHTELE_INIT_COUNT,PLJ110_HHTELE_PREVIEW_COUNT};
    return (struct cam_sensor_tables){0}; /* Never feed Samsung words to byte writes. */
}
static bool cam_sensor_forbidden(uint16_t reg)
{
    /* 0101 is applied separately with verified mounting-specific value.
     * Do not let a generated table start streaming, reset, hold updates,
     * enter OTP programming/read mode or alter sensor ID registers. */
    return reg==0x0100 || reg==0x0101 || reg==0x0103 || reg==0x0104 ||
        reg==0x0016 || reg==0x0017 || (reg>=0x0a00 && reg<=0x0aff);
}
static int cam_sensor_validate_table(const uint16_t *p, uint32_t n)
{
    if(!n || n%2 || n>4096)return CAM_FAIL(ENOTSUP);
    for(uint32_t i=0;i<n;i+=2)
        if(cam_sensor_forbidden(p[i]) || p[i+1]>255)return CAM_FAIL(EINVAL);
    return 0;
}
/* Vendor wr_ob_type: 1=36db, 2=30db, 0=not selected since open/control.
 * Values remain generated GPL artifacts; only this narrow register contract
 * is part of the overlay. Preview's initial values are NOT either selection. */
static const uint16_t *cam_tele_ob_table(uint32_t type)
{
    return type==1?plj110_hhtele_ob_optimize_36db:
        type==2?plj110_hhtele_ob_optimize_30db:NULL;
}
static int cam_tele_ob_preflight(void)
{
    const uint16_t regs[]={0x3b00,0x3b01,0x38d0,0x38d1,
        0x38a0,0x38a1,0x38a2,0x38a3};
    const uint32_t counts[]={PLJ110_HHTELE_OB_OPTIMIZE_36DB_COUNT,
        PLJ110_HHTELE_OB_OPTIMIZE_30DB_COUNT};
    for(unsigned i=0;i<2;i++) {
        const uint16_t *p=cam_tele_ob_table(i+1);
        int e=cam_sensor_validate_table(p,counts[i]);
        if(e)return e;
        if(counts[i]!=16)return CAM_FAIL(EINVAL);
        for(unsigned j=0;j<8;j++)if(p[j*2]!=regs[j])return CAM_FAIL(EINVAL);
    }
    return 0;
}
static int cam_sensor_table_value(struct cam_sensor_tables t, uint16_t reg, uint32_t *v)
{
    bool found=false;
    for(uint32_t i=0;i<t.ni;i+=2)if(t.init[i]==reg){*v=t.init[i+1];found=true;}
    for(uint32_t i=0;i<t.np;i+=2)if(t.preview[i]==reg){*v=t.preview[i+1];found=true;}
    return found?0:ENOENT;
}
static void cam_sensor_sample(struct plj110_camera_config *r, uint32_t *n,
                              uint16_t reg, uint8_t value)
{
    if(*n<PLJ110_CAM_CFG_SAMPLES)r->sample[(*n)++]=
        (struct plj110_camera_config_sample){reg,value,UINT32_MAX};
}
#include "plj110_camera_sensor_word.inc"
static int cam_sensor_config_preflight(uint32_t which, struct plj110_camera_config *r)
{
    if(which==PLJ110_CAMERA_ULTRAWIDE)return cam_uw_preflight(r);
    struct cam_sensor_tables t=cam_sensor_tables(which);
    memset(r->sample,0,sizeof(r->sample));r->flags&=~PLJ110_CAM_CFG_TABLE_VALID;
    r->stage=PLJ110_CAM_CFG_TABLE_CHECK;r->observed=UINT32_MAX;
    r->init_pairs=t.ni/2;r->preview_pairs=t.np/2;
    r->blockers=PLJ110_CAM_CFG_NEED_FACTORY|PLJ110_CAM_CFG_NEED_RECEIVER|
        PLJ110_CAM_CFG_NEED_DMA_MAP|PLJ110_CAM_CFG_NEED_DRAIN;
    int e=cam_sensor_validate_table(t.init,t.ni);
    if(!e)e=cam_sensor_validate_table(t.preview,t.np);
    if(!e && which==PLJ110_CAMERA_TELEPHOTO)e=cam_tele_ob_preflight();
    if(e)return e;
    bool back=which==PLJ110_CAMERA_BACK,tele=which==PLJ110_CAMERA_TELEPHOTO;uint32_t n=0;
#define CAM_SAMPLE(reg,value) cam_sensor_sample(r,&n,reg,value)
#define CAM_WORD(reg,value) do { CAM_SAMPLE(reg,(value)>>8); CAM_SAMPLE((reg)+1,(value)&255); } while(0)
    CAM_SAMPLE(0x0100,0);CAM_SAMPLE(0x0104,0);CAM_SAMPLE(0x0101,sensors[which-1].mirror);
    CAM_WORD(0x0136,0x1800);CAM_SAMPLE(0x0111,(back||tele)?3:2);
    CAM_SAMPLE(0x0112,10);CAM_SAMPLE(0x0113,10);CAM_SAMPLE(0x0114,(back||tele)?2:3);
    CAM_WORD(0x0342,sensors[which-1].line_length);CAM_WORD(0x0340,sensors[which-1].frame_lines);
    CAM_WORD(0x034c,sensors[which-1].width);CAM_WORD(0x034e,sensors[which-1].height);
    CAM_WORD(0x040c,sensors[which-1].width);CAM_WORD(0x040e,sensors[which-1].height);
    CAM_SAMPLE(0x0900,1);CAM_SAMPLE(0x0901,0x22);CAM_SAMPLE(0x0902,(back||tele)?0:8);
    CAM_SAMPLE(0x0301,back?8:5);CAM_SAMPLE(0x0303,2);CAM_SAMPLE(0x0305,(back||tele)?4:3);
    CAM_WORD(0x0306,(back||tele)?0x016e:0x010e);CAM_SAMPLE(0x030b,1);
    CAM_SAMPLE(0x030d,tele?6:back?4:12);
    CAM_WORD(0x030e,tele?0x0196:back?(cam_video_mode==HAKIOS_CAMERA_MODE_VIDEO60?0x01d8:0x0226):0x0438);
    if(which==PLJ110_CAMERA_FRONT)CAM_SAMPLE(0x0310,1);
    CAM_WORD(0x0202,(back||tele)?1000:7594);CAM_WORD(0x0204,tele?0x1334:back?0:112);
    if(back){CAM_SAMPLE(0x0110,1);CAM_SAMPLE(0x30a2,3);CAM_SAMPLE(0x30a4,3);CAM_SAMPLE(0x30a6,3);}
#undef CAM_WORD
#undef CAM_SAMPLE
    for(uint32_t i=0;i<n;i++) {
        struct plj110_camera_config_sample *s=&r->sample[i];uint32_t value=UINT32_MAX;
        if(s->reg==0x0100 || s->reg==0x0101 || s->reg==0x0104)continue;
        e=cam_sensor_table_value(t,(uint16_t)s->reg,&value);
        if(e || value!=s->expected) {
            r->reg=s->reg;r->expected=s->expected;
            /* This is a source-table mismatch, not a hardware observation. */
            return CAM_FAIL(EINVAL);
        }
    }
    if(which==PLJ110_CAMERA_FRONT) {
        /* The two fab-dependent patches belong AFTER init and BEFORE preview.
         * Reject a changed table that would unconditionally apply/undo them. */
        const uint16_t patch[]={0x574b,0x5765};
        for(unsigned i=0;i<2;i++) {
            uint32_t value=UINT32_MAX;
            if(!cam_sensor_table_value(t,patch[i],&value)) {
                r->reg=patch[i];return CAM_FAIL(EINVAL);
            }
        }
    }
    r->flags|=PLJ110_CAM_CFG_TABLE_VALID;return 0;
}
static int cam_sensor_io_read(struct cam_sensor_io *io, uint16_t reg, uint8_t *v)
{
    if(mach_absolute_time()>=io->deadline)return CAM_FAIL(ETIMEDOUT);
    int e=io->read(io->context,reg,v);
    if(!e && mach_absolute_time()>=io->deadline)e=CAM_FAIL(ETIMEDOUT);
    return e;
}
static int cam_sensor_config_write(struct cam_sensor_io *io, uint16_t reg, uint8_t v,
                                    struct plj110_camera_config *r, bool cleanup)
{
    r->reg=reg;r->expected=v;r->observed=UINT32_MAX;
    if(!cleanup && mach_absolute_time()>=io->deadline)return CAM_FAIL(ETIMEDOUT);
    r->attempted++; /* BEFORE possibly ambiguous I2C write, not a pre-budget rejection */
    int e=io->write(io->context,reg,v);
    if(!e)r->written++; /* An ACK still counts if the total budget expired meanwhile. */
    if(!e && !cleanup && mach_absolute_time()>=io->deadline)e=CAM_FAIL(ETIMEDOUT);
    return e;
}
static int cam_sensor_front_fab(struct cam_sensor_io *io, struct plj110_camera_config *r)
{
    /* hhfront open: read page7f, wait1ms, read ready/fab, optional2ms,
     * close read port, init, patch574b/5765 only for ready1/b4/01.
     * No scan, OTP programming or repeated polls. I2C errors are NOT bytes. */
    uint8_t fab[3]={0};bool port_attempted=false;
    r->stage=PLJ110_CAM_CFG_FAB;r->table_index=0;
    int e=cam_sensor_config_write(io,0x0a02,0x7f,r,false);
    if(!e) {
        port_attempted=true; /* before enable, including ambiguous enable */
        e=cam_sensor_config_write(io,0x0a00,1,r,false);
    }
    if(!e)delay(1000);
    const uint16_t reg[]={0x0a01,0x0a1f,0x0a20};
    unsigned read=0;
    for(unsigned i=0;i<3 && !e;i++) {
        r->table_index=i;r->reg=reg[i];r->expected=UINT32_MAX;r->observed=UINT32_MAX;
        e=cam_sensor_io_read(io,reg[i],&fab[i]);
        if(!e){r->observed=fab[i];read++;}
    }
    bool b4=!e && fab[0]==1 && fab[1]==0xb4 && fab[2]==1;
    if(b4)delay(2000);
    int off=0;
    uint32_t index=r->table_index,failed_reg=r->reg,expected=r->expected,observed=r->observed;
    if(port_attempted) {
        r->stage=PLJ110_CAM_CFG_FAB_EXIT;r->table_index=0;
        /* Cleanup is one independently bounded transfer, not a retry or
         * continuation of init past its deadline. Reset restore still follows. */
        off=cam_sensor_config_write(io,0x0a00,0,r,true);
    }
    printf("PLJ110 CAMERA FAB: read=%u ready/fab=%02x/%02x/%02x variant=%u errno=%d port_exit=%d (front-only read port, no calibration)\n",
        read,fab[0],fab[1],fab[2],b4,e,off);
    if(e) {
        r->stage=PLJ110_CAM_CFG_FAB;r->table_index=index;r->reg=failed_reg;
        r->expected=expected;r->observed=observed;return e;
    }
    if(off)return off;
    if(mach_absolute_time()>=io->deadline)return CAM_FAIL(ETIMEDOUT);
    r->flags|=PLJ110_CAM_CFG_FAB_READ;
    if(b4)r->flags|=PLJ110_CAM_CFG_FAB_B4;
    return 0;
}
static int cam_sensor_load_table(struct cam_sensor_io *io, const uint16_t *p,
                                 uint32_t n, struct plj110_camera_config *r)
{
    /* Burst consecutive registers into one seq message (2 address bytes +
     * up to 14 payload bytes = the 16-byte AP FIFO), as the vendor table
     * load does; forbidden controls stay single gated writes. attempted/
     * written keep counting pairs, so receipts are unchanged. On a burst
     * error the journal names the run start: the bus status does not say
     * which payload byte NACKed, and no retry is attempted either way. */
    for(uint32_t i=0;i<n;) {
        unsigned run=io->write_seq?
            plj110_cam_burst_run(p,n/2,i/2,1,PLJ110_CAM_BURST_MSG_BYTES-2,
                cam_sensor_forbidden):1;
        r->table_index=i/2;
        if(run<=1) {
            int e=cam_sensor_config_write(io,p[i],(uint8_t)p[i+1],r,false);
            if(e)return e;
            i+=2;continue;
        }
        uint8_t values[PLJ110_CAM_BURST_MSG_BYTES-2];
        for(unsigned k=0;k<run;k++)values[k]=(uint8_t)p[i+2*k+1];
        r->reg=p[i];r->expected=run;r->observed=UINT32_MAX;
        if(mach_absolute_time()>=io->deadline)return CAM_FAIL(ETIMEDOUT);
        r->attempted+=run; /* BEFORE possibly ambiguous I2C write */
        int e=io->write_seq(io->context,p[i],values,run);
        if(!e)r->written+=run;
        if(!e && mach_absolute_time()>=io->deadline)e=CAM_FAIL(ETIMEDOUT);
        if(e)return e;
        i+=2*run;
    }
    return 0;
}
static int cam_sensor_configure(struct cam_sensor_io *io, uint32_t which,
                                 struct plj110_camera_config *r)
{
    /* This bounds the common init/preview table software work, not sensor
     * settling or frame time. The module calibration's EEPROM preload and
     * many byte FIFO sensor writes each have their own independent budget;
     * do not let work already spent here consume their time. */
    uint64_t span;nanoseconds_to_absolutetime(io->calibrate?15000000000ULL:5000000000ULL,&span);
    io->deadline=mach_absolute_time()+span;
    if(which==PLJ110_CAMERA_ULTRAWIDE)return cam_uw_configure(io,r);
    struct cam_sensor_tables t=cam_sensor_tables(which);uint8_t v=0;
    /* Cold reset plus explicit standby/hold read before the FIRST table write.
     * Refuse unexpected streaming, never issue stream-off as a blind recovery. */
    r->stage=PLJ110_CAM_CFG_IDLE;
    const uint16_t idle[]={0x0100,0x0104};
    for(unsigned i=0;i<2;i++) {
        r->reg=idle[i];r->expected=0;r->observed=UINT32_MAX;
        int e=cam_sensor_io_read(io,idle[i],&v);if(e)return e;
        r->observed=v;if(v)return CAM_FAIL(EBUSY);
    }
    r->flags|=PLJ110_CAM_CFG_STANDBY;
    int e=which==PLJ110_CAMERA_FRONT?cam_sensor_front_fab(io,r):0;if(e)return e;
    r->stage=PLJ110_CAM_CFG_INIT;e=cam_sensor_load_table(io,t.init,t.ni,r);
    if(!e && (r->flags&PLJ110_CAM_CFG_FAB_B4)) {
        r->stage=PLJ110_CAM_CFG_FAB_PATCH;r->table_index=0;
        e=cam_sensor_config_write(io,0x574b,1,r,false);
        if(!e){r->table_index=1;e=cam_sensor_config_write(io,0x5765,0x33,r,false);}
        if(!e) {
            uint32_t n=0;while(n<PLJ110_CAM_CFG_SAMPLES && r->sample[n].reg)n++;
            if(n+2>PLJ110_CAM_CFG_SAMPLES)return CAM_FAIL(EOVERFLOW);
            cam_sensor_sample(r,&n,0x574b,1);cam_sensor_sample(r,&n,0x5765,0x33);
        }
    }
    if(!e && io->calibrate)e=io->calibrate(io,which,r);
    if(!e){r->stage=PLJ110_CAM_CFG_PREVIEW;e=cam_sensor_load_table(io,t.preview,t.np,r);}
    if(e)return e;
    r->stage=PLJ110_CAM_CFG_MIRROR;r->table_index=0;
    e=cam_sensor_config_write(io,0x0101,sensors[which-1].mirror,r,false);if(e)return e;
    r->flags|=PLJ110_CAM_CFG_WRITTEN;r->stage=PLJ110_CAM_CFG_READBACK;
    /* Read only stable controls, NOT vendor microcode/write-only commands.
     * First two samples recheck stream/hold after all table writes. */
    for(unsigned i=0;i<PLJ110_CAM_CFG_SAMPLES && r->sample[i].reg;i++) {
        struct plj110_camera_config_sample *s=&r->sample[i];
        r->table_index=i;r->reg=s->reg;r->expected=s->expected;r->observed=UINT32_MAX;
        e=cam_sensor_io_read(io,(uint16_t)s->reg,&v);if(e)return e;
        r->observed=s->observed=v;r->read_count++;
        if(v!=s->expected)return CAM_FAIL(EIO);
    }
    r->flags|=PLJ110_CAM_CFG_VERIFIED;return 0;
}

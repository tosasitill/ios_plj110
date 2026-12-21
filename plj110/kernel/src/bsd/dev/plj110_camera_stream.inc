/* Actual native sensor 0100 commands, sole control + IRQ mutex owner.
 * ISP8s adaptor streaming_control and hhmain/hhfront reg_addr_stream=0100,
 * reg_addr_frame_count=0005. Use the already-owned AP FIFO transaction,
 * never grant 0100 to the generic table writer or call a no-op backend.
 * Single immutable S1/credit/request; no replay, new credit, reset or map
 * release. Sensor OFF/FF is not complete RAW/AXI/IRQ/worker/map retirement.
 */
static int cam_stream_guard_locked(const struct plj110_camera_sensor *s,bool before_on)
{
    boolean_t old;
    int e;
    if(!plj110_camera_sensor_valid(s->sensor))return CAM_FAIL(EINVAL);
    if(s!=&sensors[s->sensor-1] || !session.capture || !session.stream ||
       cam_sensor_live.phase!=CAM_SENSOR_CONFIGURED || cam_sensor_live.close_attempted ||
       !cam_source.captured || cam_source.phase!=CAM_SOURCE_ARMED || cam_source.error ||
       cam_source.pending!=CAM_SOURCE_STEPS || cam_source.epoch!=cam_sensor_live.epoch ||
       cam_sv.epoch!=cam_source.epoch || cam_sv.status.sensor!=s->sensor)return CAM_FAIL(ESTALE);
    old=cam_irq_spin_take();
    e=cam_irq_fbc.error?cam_irq_fbc.error:cam_irq_fbc.source_error;
    if(!e && (!cam_irq_fbc.bound || cam_irq_fbc.epoch!=cam_source.epoch ||
       cam_irq.epoch!=cam_source.epoch || !cam_irq.prepared || !cam_irq.owns ||
       cam_irq.close_attempted || cam_irq_fbc.request.frame.sensor!=s->sensor ||
       cam_irq_fbc.request.frame.generation!=session.generation ||
       memcmp(&cam_irq_fbc.request,&cam_sv.request,sizeof(cam_sv.request))))e=CAM_FAIL(ESTALE);
    cam_irq_spin_drop(old);if(e)return e;
    e=cam_sv_request_guard_locked(cam_source.epoch,cam_irq.slot);if(e)return e;
    e=cam_irq_mapping();if(!e)e=cam_irq_power();if(!e)e=cam_irq_wait_rwp();
    if(!e)e=cam_irq_config(false);
    if(!e && before_on)e=cam_irq_credit_guard_locked(cam_source.epoch);
    return e;
}
static int cam_stream_control_note_locked(uint8_t value,bool off)
{
    uint32_t bit=off?CAM_STREAM_OFF:CAM_STREAM_ON;
    uint8_t prior=off?1:0,target=off?0:1;
    boolean_t old=cam_irq_spin_take();
    int e=cam_irq_fbc.source_error;
    cam_irq_fbc.source_control=value;
    cam_irq_fbc.source_sampled|=1;
    if(!e && (!(cam_irq_fbc.source_issued&bit) ||
       cam_irq_fbc.source_phase!=(off?CAM_STREAM_OFF_PENDING:CAM_STREAM_ON_PENDING)))e=CAM_FAIL(ESTALE);
    if(!e && value!=target && ((cam_irq_fbc.source_seen&bit) || value!=prior))e=CAM_FAIL(ESTALE);
    if(!e) {
        if(value==target)cam_irq_fbc.source_seen|=bit;
        cam_irq_fbc.source_samples=value==target?cam_irq_fbc.source_samples+1:0;
    }
    if(e && !cam_irq_fbc.source_error)cam_irq_fbc.source_error=e;
    cam_irq_spin_drop(old);return e;
}
/* Read/record after the real AP transfer, BEFORE any next control guard
 * can observe a later counter or IRQ. No native callback under spin. */
static int cam_stream_read_control_locked(struct cam_sensor_ap *ap,bool off)
{
    uint8_t byte;
    int e=cam_sensor_ap_read(ap,0x0100,&byte);
    return e?e:cam_stream_control_note_locked(byte,off);
}
static int cam_stream_set_locked(const struct plj110_camera_sensor *s,uint8_t value)
{
    const bool off=value==0;
    const uint32_t bit=off?CAM_STREAM_OFF:CAM_STREAM_ON;
    struct cam_sensor_ap ap;
    uint64_t span,end=0,started=mach_absolute_time();
    boolean_t old;
    uint8_t byte=0,control=0,frame_count=0,prior_control=0;
    uint32_t issued=0,ack=0,seen=0,samples=0,phase=0,idle_samples=0,sampled=0,fc_polls=0;
    bool command=false;
    int e;
    if(!s || value>1)return CAM_FAIL(EINVAL);
    lck_mtx_lock(&camera_irq_lock);
    if(off)cam_repeat_stop_locked(cam_sensor_live.epoch);
    e=cam_stream_guard_locked(s,!off);if(e)goto out;
    if(off) {
        e=cam_repeat_wait_before_source_off_locked(cam_sensor_live.epoch);
        if(e)goto out;
    }
    old=cam_irq_spin_take();
    if(cam_irq_fbc.source_issued&bit)e=CAM_FAIL(EBUSY);
    else if(off) {
        if(cam_irq_fbc.source_phase!=CAM_STREAM_RUNNING ||
           !(cam_irq_fbc.source_ack&CAM_STREAM_ON))e=CAM_FAIL(ESTALE);
    } else if(cam_irq_fbc.source_phase!=CAM_STREAM_IDLE || cam_irq_fbc.source_issued)e=CAM_FAIL(ESTALE);
    cam_irq_spin_drop(old);if(e)goto out;
    ap=(struct cam_sensor_ap){&cam_journal.sensor,cam_sensor_slave(s->sensor)};
    /* Fresh actual prior/hold observations. Idle-on additionally checks
     * the vendor frame-count OFF sentinel; no stable arbitrary rebase. */
    for(unsigned sample=0;sample<2;sample++) {
        e=cam_stream_guard_locked(s,!off);if(e)goto out;
        e=cam_sensor_ap_read(&ap,0x0100,&byte);if(e)goto out;
        old=cam_irq_spin_take();cam_irq_fbc.source_prior_control=byte;
        cam_irq_fbc.source_sampled|=4;cam_irq_spin_drop(old);
        if(byte!=(off?1:0)){e=CAM_FAIL(ESTALE);goto out;}
        e=cam_sensor_ap_read(&ap,0x0104,&byte);if(e)goto out;
        if(byte){e=CAM_FAIL(EBUSY);goto out;}
        if(!off && !sample) {
            /* Android streaming_control never reads frame_count before ON. */
            e=cam_sensor_ap_read(&ap,0x0005,&byte);if(e)goto out;
            if(byte!=0xff)printf("PLJ110 CAMERA SENSOR STREAM INHERITED: frame_count=%x before ON (Android never checks)\n",byte);
        }
    }
    /* Android set_engines_mux_ready(true) precedes the sensor START. */
    if(!off){e=cam_out_ready_raise_locked(cam_source.epoch);if(e)goto out;}
    e=cam_stream_guard_locked(s,!off);if(e)goto out;
    /* Fixed bounded observation, not a FPS/rate lease inferred from pclk.
     * Budget includes actual AP write/read transactions and last guards. */
    /* 396: one guard pass is ~0.65 s; the old 500 ms could not fit one poll. */
    nanoseconds_to_absolutetime(CAM_GUARD_BUDGET_NS,&span);end=mach_absolute_time()+span;
    old=cam_irq_spin_take();
    if(cam_irq_fbc.source_error || cam_irq_fbc.error || (cam_irq_fbc.source_issued&bit))
        e=cam_irq_fbc.source_error?cam_irq_fbc.source_error:cam_irq_fbc.error?cam_irq_fbc.error:ESTALE;
    if(!e) {
        cam_irq_fbc.source_issued|=bit;cam_irq_fbc.source_samples=0;
        cam_irq_fbc.source_sampled&=4;cam_irq_fbc.source_frame_count=0;
        cam_irq_fbc.source_phase=off?CAM_STREAM_OFF_PENDING:CAM_STREAM_ON_PENDING;
        if(off)cam_irq_fbc.source_off_time=mach_absolute_time();
        else cam_irq_fbc.source_on_time=mach_absolute_time();
        command=true;
    }
    cam_irq_spin_drop(old);if(e)goto out;
    e=cam_sensor_ap_guard(&ap);if(e)goto out;
    if(mach_absolute_time()>=end){e=CAM_FAIL(ETIMEDOUT);goto out;}
    {
        const uint8_t tx[3]={0x01,0x00,value};
        /* Already journaled BEFORE the possibly posted AP START. Generic
         * cam_sensor_ap_write still forbids stream/hold/reset. The existing
         * FIFO engine proves real stopped COMP/NACK retirement; no retry. */
        e=cam_bus_transfer(ap.bus,ap.slave,tx,sizeof(tx),NULL);if(e)goto out;
    }
    for(unsigned poll=0;poll<500;poll++) {
        if(mach_absolute_time()>=end){e=CAM_FAIL(ETIMEDOUT);break;}
        e=cam_stream_guard_locked(s,false);if(e)break;
        e=cam_stream_read_control_locked(&ap,off);if(e)break;
        old=cam_irq_spin_take();samples=cam_irq_fbc.source_samples;cam_irq_spin_drop(old);
        if(samples>=2) {
            if(!off)break;
            e=cam_sensor_ap_read(&ap,0x0005,&byte);if(e)break;
            old=cam_irq_spin_take();cam_irq_fbc.source_frame_count=byte;
            cam_irq_fbc.source_sampled|=2;cam_irq_spin_drop(old);
            if(byte==0xff)idle_samples++;
            else if(++fc_polls>=101) {
                /* Android check_stream_off: ~1 frame budget; a timeout only logs. */
                printf("PLJ110 CAMERA SENSOR STREAM ADOPT: frame_count=%x not FF %u ms after OFF (Android only logs)\n",byte,fc_polls);
                break;
            }
            if(idle_samples==2)break;
        }
        delay(1000);
    }
    if(!e && samples<2)e=CAM_FAIL(ETIMEDOUT);
    if(!e)e=cam_stream_guard_locked(s,false);
    if(!e)e=cam_sensor_ap_guard(&ap);
    if(!e) {
        e=cam_sensor_ap_read(&ap,0x0104,&byte);if(!e && byte)e=CAM_FAIL(EBUSY);
    }
    if(!e)e=cam_stream_read_control_locked(&ap,off);
    if(!e)e=cam_stream_guard_locked(s,false);
    if(!e && off) {
        e=cam_sensor_ap_read(&ap,0x0005,&byte);
        if(!e) {
            old=cam_irq_spin_take();cam_irq_fbc.source_frame_count=byte;
            cam_irq_fbc.source_sampled|=2;cam_irq_spin_drop(old);
            if(byte!=0xff && fc_polls<101)
                printf("PLJ110 CAMERA SENSOR STREAM ADOPT: final frame_count=%x after OFF (Android only logs)\n",byte);
        }
        if(!e)e=cam_stream_guard_locked(s,false);
    }
    if(!e && mach_absolute_time()>=end)e=CAM_FAIL(ETIMEDOUT);
    if(!e) {
        old=cam_irq_spin_take();
        if(cam_irq_fbc.error || cam_irq_fbc.source_error)
            e=cam_irq_fbc.error?cam_irq_fbc.error:cam_irq_fbc.source_error;
        else {
            cam_irq_fbc.source_ack|=bit;
            cam_irq_fbc.source_phase=off?CAM_STREAM_STOPPED:CAM_STREAM_RUNNING;
        }
        cam_irq_spin_drop(old);
    }
    if(!e && !off)cam_out_settle_locked(); /* deferred OUTMUX cfg_done, now with VSYNC */
out:
    old=cam_irq_spin_take();
    if(e && command && !cam_irq_fbc.source_error)cam_irq_fbc.source_error=e;
    issued=cam_irq_fbc.source_issued;ack=cam_irq_fbc.source_ack;seen=cam_irq_fbc.source_seen;
    samples=cam_irq_fbc.source_samples;phase=cam_irq_fbc.source_phase;
    sampled=cam_irq_fbc.source_sampled;
    prior_control=cam_irq_fbc.source_prior_control;
    control=cam_irq_fbc.source_control;frame_count=cam_irq_fbc.source_frame_count;
    cam_irq_spin_drop(old);
    /* Failure cannot be repaired with an unissued opposite command. Keep
     * the original stream attempt, RAW slot, credit, map and power pinned. */
    if(e && command)e=cam_irq_fault(e);
    uint64_t elapsed_ns;absolutetime_to_nanoseconds(mach_absolute_time()-started,&elapsed_ns);
    printf("PLJ110 CAMERA SENSOR STREAM: epoch=%llu sensor=%u off=%u phase=%u issued=%x ack=%x "
        "seen=%x prior_control=%x control=%x frame_count=%x sampled=%x samples=%u idle_samples=%u wall_ms=%llu errno=%d "
        "(real AP 0100; NOT RAW/AXI/IRQ/worker/map drain)\n",
        cam_source.epoch,s->sensor,off,phase,issued,ack,seen,prior_control,control,frame_count,sampled,samples,idle_samples,
        elapsed_ns/1000000ull,e);
    if(e)printf("PLJ110 CAMERA FBC NOTE LAST: bank=%u control=%x counter=%x prior=%x want=%x fbc_err=%d src_err=%d irq_err=%d\n",
        cam_irq_fbc_diag.bank,cam_irq_fbc_diag.control,cam_irq_fbc_diag.counter,cam_irq_fbc_diag.prior,
        cam_irq_fbc_diag.want,cam_irq_fbc.error,cam_irq_fbc.source_error,cam_irq.error);
    if(cam_irq_tolerated.count)
        printf("PLJ110 CAMERA CAMSV TOLERATED: count=%u err=%x cq=%x enq_err=%u (Android camsv_handle_err logs only)\n",
            cam_irq_tolerated.count,cam_irq_tolerated.err,cam_irq_tolerated.cq,cam_irq_tolerated.enq);
    lck_mtx_unlock(&camera_irq_lock);return e;
}

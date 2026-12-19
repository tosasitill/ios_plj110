/* Own-code audio status and raw S16LE/stereo/48k playback tool. No install. */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include "../kernel/src/bsd/dev/plj110_audio.h"
#include "../kernel/src/bsd/dev/plj110_tfa98xx.h"
#include "../kernel/src/bsd/dev/plj110_tfa_multimsg.h"
#include "../kernel/src/bsd/dev/plj110_tfa_re25.h"
#include "../kernel/src/bsd/dev/plj110_speaker_afe.h"
#include "../kernel/src/bsd/dev/plj110_tfa.h"
#include "../kernel/src/bsd/dev/plj110_i2c6.h"
#include "../kernel/src/bsd/dev/plj110_pa_vdd_left.h"
#include "../kernel/src/bsd/dev/plj110_audio_resources.h"
#include "../kernel/src/bsd/dev/plj110_speaker_mt6993.h"
#include "../kernel/src/bsd/dev/plj110_speaker_pll.h"
#include "../kernel/src/bsd/dev/plj110_speaker_path.h"
static volatile sig_atomic_t interrupted;
_Static_assert(sizeof(PLJ110AudioI2C6Status)==128,"native I2C6 status ABI");
_Static_assert(sizeof(PLJ110AudioLeftVDDStatus)==64,"LEFT VDD status ABI");
static int left_vdd_status(io_connect_t c) {
    PLJ110AudioLeftVDDStatus s={0};size_t n=sizeof(s);
    kern_return_t r=IOConnectCallStructMethod(c,PLJ110AudioLeftVDDStatusSelector,NULL,0,&s,&n);
    if(r||n!=sizeof(s)||s.version!=PLJ110_PA_LEFT_VDD_STATUS_VERSION) {
        fprintf(stderr,"LEFT VDD status/ABI failed: 0x%x\n",r);return 1;
    }
    printf("LEFT VDD cached: generation=%u flags=0x%x error=%u restore-error=%u dirty=0x%x uncertain=0x%x pending=%u\n",
        s.generation,s.flags,s.error,s.restore_error,s.dirty,s.uncertain,s.pending);
    printf("SID5 LNC0_8 last-observed: VSEL=0x%x SW_EN/LP=0x%x DA=0x%x HW_OP=0x%x ticket=%llu lease=%llu\n",
        s.selector,s.control,s.da,s.hw_op,(unsigned long long)s.ticket,(unsigned long long)s.lease);
    puts("Cached only. LEFT digital regulator state, not RIGHT power, analogue voltage, boost, PA configuration, output commitment or Ready. No MMIO/recovery/power writes.");
    return 0;
}
static int i2c6_status(io_connect_t c) {
    PLJ110AudioI2C6Status s={0};size_t n=sizeof(s);
    kern_return_t r=IOConnectCallStructMethod(c,PLJ110AudioI2C6StatusSelector,NULL,0,&s,&n);
    if(r||n!=sizeof(s)||s.version!=PLJ110_I2C6_STATUS_VERSION) {
        fprintf(stderr,"native I2C6 status/ABI failed: 0x%x\n",r);return 1;
    }
    printf("I2C6 cached: generation=%u flags=0x%x error=%u dirty=0x%x uncertain=0x%x pending=%u terminal=0x%x\n",
        s.generation,s.flags,s.error,s.dirty,s.uncertain,s.pending,s.terminal);
    printf("parent=%u dma-parent=%u source-bound=%uHz scl-bound=%uHz last=0x%x/reg0x%x %s tx-bytes=%u requests=%llu completed=%llu writes=%llu\n",
        s.parent,s.dma_parent,s.nominal_hz,s.timing_hz,s.slave,s.reg,s.reading?"read":"write",s.tx_bytes,
        (unsigned long long)s.requests,(unsigned long long)s.completed,(unsigned long long)s.write_attempts);
    for(unsigned i=0;i<2;i++)printf("bank%u last-observed: START=0x%x STAT=0x%x FIFO=0x%x\n",
        i,s.bank_start[i],s.bank_status[i],s.bank_fifo[i]);
    puts("Cached only. No validation/MMIO/recovery or value write; controller transport is not rail/profile/calibration/unmute/Ready proof.");
    return 0;
}
static void on_signal(int n) { (void)n; interrupted = 1; }
static int status(io_connect_t c, PLJ110AudioControl *s) {
    size_t n = sizeof(*s);
    kern_return_t r = IOConnectCallStructMethod(c, PLJ110AudioStatus, NULL, 0, s, &n);
    if (r || n != sizeof(*s) || s->magic != PLJ110_AUDIO_MAGIC || s->version != PLJ110_AUDIO_VERSION) {
        fprintf(stderr, "status/ABI failed: 0x%x\n", r); return -1;
    }
    return 0;
}
static kern_return_t call(io_connect_t c, unsigned sel)
{ return IOConnectCallScalarMethod(c, sel, NULL, 0, NULL, NULL); }
static int dsp_status(io_connect_t c) {
    _Static_assert(sizeof(PLJ110AudioDSPStatus) == 128, "DSP status v2 size");
    const char *states[] = { "unconfigured", "offline", "booting", "online", "quarantined" };
    const char *guards[] = { "none", "boot", "poll", "send", "wait", "cleanup", "stop" };
    for (uint64_t core = 0; core < 2; core++) {
        PLJ110AudioDSPStatus s = {0}; size_t n = sizeof(s);
        kern_return_t r = IOConnectCallMethod(c, PLJ110AudioDSPStatusSelector, &core, 1,
            NULL, 0, NULL, NULL, &s, &n);
        if (r || n != sizeof(s) || s.version != PLJ110_AUDIO_DSP_STATUS_VERSION || s.core != core || s.state > PLJ110DSPQuarantined) {
            fprintf(stderr, "DSP status/ABI failed: 0x%x\n", r); return 1;
        }
        printf("ADSP%llu %s errno=%u reset-generation=%u pending=%u last-ipi=%u last-message=%u\n"
               "  tx=%llu rx=%llu ready=%llu ack=%llu stray=%llu malformed=%llu\n"
               "  timeout=%llu wake-error=%llu event-overflow=%llu\n"
               "  primary=%u cleanup=%u lease=%u guard=%s(%u) lease-checks=%llu\n",
               (unsigned long long)core, states[s.state], s.error, s.generation, s.event_pending,
               s.last_ipi, s.last_message, (unsigned long long)s.sent, (unsigned long long)s.received,
               (unsigned long long)s.ready_count, (unsigned long long)s.matched_acks,
               (unsigned long long)s.stray_acks, (unsigned long long)s.malformed,
               (unsigned long long)s.timeouts, (unsigned long long)s.wake_errors,
               (unsigned long long)s.event_overflows,s.primary_error,s.cleanup_error,s.lease_error,
               s.guard_stage < sizeof(guards)/sizeof(guards[0]) ? guards[s.guard_stage] : "unknown",
               s.guard_stage,(unsigned long long)s.lease_checks);
    }
    puts("DSP online is not speaker-ready; board boot/stop require root and plj110_audio=2.");
    return 0;
}
static int board_status(io_connect_t c) {
    _Static_assert(sizeof(PLJ110AudioBoardStatus) == 160, "board status v3 size");
    const char *spaces[] = { "lease", "HWV", "CFG" };
    PLJ110AudioBoardStatus s = {0}; size_t n = sizeof(s);
    kern_return_t r = IOConnectCallStructMethod(c, PLJ110AudioBoardStatusSelector, NULL, 0, &s, &n);
    if (r || n != sizeof(s) || s.version != PLJ110_AUDIO_BOARD_STATUS_VERSION) { fprintf(stderr,"board status/ABI failed: 0x%x\n",r); return 1; }
    printf("ADSP board flags=0x%x errno=%u restore=%u rollback=%u registers-valid=%u owned=0x%x AP=0x%x all=0x%x done=0x%x busy=0x%x\n"
           "  pending=0x%x sleep=0x%x DPSW=%x/%x vlogic=%x sram=%x\n"
           "  SMC op=%u a0=%llx a1=%llx a2=%llx a3=%llx calls=%llu resets=%llu timeouts=%llu\n"
           "  lease=%u guard-space=%s(%u) reg=0x%08x expected=0x%08x actual=0x%08x checks=%llu\n",
           s.flags,s.error,s.restore_error,s.rollback_error,!!(s.flags&PLJ110BoardRegistersValid),
           s.owned_vote,s.ap_vote,s.all_vote,s.pd_done,s.pd_busy,
           s.pending,s.sleep,s.dpsw_req,s.dpsw_ack,s.vlogic_ack,s.sram_ack,s.smc_op,
           (unsigned long long)s.smc_result[0],(unsigned long long)s.smc_result[1],
           (unsigned long long)s.smc_result[2],(unsigned long long)s.smc_result[3],
           (unsigned long long)s.smc_calls,(unsigned long long)s.resets,(unsigned long long)s.timeouts,
           s.lease_error,s.guard_space < sizeof(spaces)/sizeof(spaces[0]) ? spaces[s.guard_space] : "unknown",
           s.guard_space,s.guard_reg,s.guard_expected,s.guard_actual,(unsigned long long)s.lease_checks);
    puts("Cached snapshot only. Owned AO may remain pinned; no PA unmute or speaker-ready implied.");
    return 0;
}
static int afe_status(io_connect_t c) {
    _Static_assert(sizeof(struct plj110_speaker_afe_status) == 192, "AFE status v6 size");
    const char *stages[] = { "none", "prepare", "start", "copy", "poll", "disable", "restore" };
    struct plj110_speaker_afe_status s = {0}; size_t n = sizeof(s);
    kern_return_t r = IOConnectCallStructMethod(c, PLJ110AudioAFEStatusSelector, NULL, 0, &s, &n);
    if (r || n != sizeof(s) || s.version != PLJ110_SPEAKER_AFE_STATUS_VERSION) {
        fprintf(stderr,"AFE status/ABI failed: 0x%x\n",r); return 1;
    }
    printf("AFE registered=%u leased=%u prepared=%u running=%u poisoned=%u errno=%u restore=%u producer=%u generation=%u\n"
           "  dirty=0x%x uncertain=0x%x partial-copy=%u mute=%u disable=%u quiesce=%u\n"
           "  played=%llu submitted/committed=%llu cursor=%u memif=%u cached-CON0=%x cached-OUT4=%x\n"
           "  low-water-stops=%llu late-polls=%llu\n"
           "  lease-errno=%u config-errno=%u guard=%s(%u) reg=0x%08x expected=0x%08x actual=0x%08x\n"
           "  lease-checks=%llu config-checks=%llu\n"
           "  journal-index=%u prior-valid=%u prior=0x%08x saved=0x%08x\n"
           "  prior-observations=%llu no-write-reconciliations=%llu\n",
           s.registered,s.leased,s.prepared,s.running,s.poisoned,s.error,s.restore_error,s.producer,s.generation,
           s.dirty_mask,s.uncertain_mask,s.copy_pending,s.mute_error,s.disable_error,s.quiesce_error,
           (unsigned long long)s.played,(unsigned long long)s.submitted,s.cursor,s.memif,s.dl24,s.out4,
           (unsigned long long)s.low_water_stops,(unsigned long long)s.late_polls,
           s.lease_error,s.config_error,s.guard_stage < sizeof(stages)/sizeof(stages[0]) ? stages[s.guard_stage] : "unknown",
           s.guard_stage,s.guard_reg,s.guard_expected,s.guard_actual,
           (unsigned long long)s.lease_checks,(unsigned long long)s.config_checks,
           s.guard_index,s.guard_prior_valid,s.guard_prior,s.guard_saved,
           (unsigned long long)s.prior_observations,(unsigned long long)s.no_write_reconciliations);
    puts("Prior is the immediate prewrite value only when prior-valid=1; saved is the lease baseline, not an extra accepted value.");
    puts("Guard is the first failure in this lease; reg=0xffffffff means no AFE register was read for that failure.");
    puts("Cached only; absent provider is expected. Watchdog scheduling is not a hardware no-replay guarantee.");
    return 0;
}
static int stream_status(io_connect_t c) {
    _Static_assert(sizeof(PLJ110AudioStreamStatus) == 48, "stream status v2 size");
    PLJ110AudioStreamStatus s = {0}; size_t n = sizeof(s);
    kern_return_t r = IOConnectCallStructMethod(c, PLJ110AudioStreamStatusSelector, NULL, 0, &s, &n);
    if (r || n != sizeof(s) || s.version != PLJ110_AUDIO_STREAM_STATUS_VERSION) { fprintf(stderr,"stream status/ABI failed: 0x%x\n",r); return 1; }
    printf("Physical backend lease=%u last-stop-errno=%u (Running=0 alone does not prove DMA/PA stopped)\n",
           s.backend_held,s.stop_error);
    printf("  physical prefill=%u committed=%u played=%llu queued=%llu anchor=%llu cursor-retries=%u\n",
           s.prefill_frames,s.prefill_committed,(unsigned long long)s.physical_played,
           (unsigned long long)s.physical_queued,(unsigned long long)s.physical_anchor,s.position_retries);
    puts("Raw cursor includes hidden prefill; PCM played/queued exclude it. Prefill is not audible-output proof.");
    return 0;
}
static int resource_status(io_connect_t c) {
    _Static_assert(sizeof(PLJ110AudioResourceStatus) == 64, "resource status v1 size");
    PLJ110AudioResourceStatus s = {0}; size_t n = sizeof(s);
    kern_return_t r = IOConnectCallStructMethod(c, PLJ110AudioResourceStatusSelector, NULL, 0, &s, &n);
    if (r || n != sizeof(s) || s.version != PLJ110_AUDIO_RESOURCE_STATUS_VERSION ||
        s.owner > PLJ110AudioResourceSpeaker || s.last_owner > PLJ110AudioResourceSpeaker) {
        fprintf(stderr,"resource status/ABI failed: 0x%x\n",r); return 1;
    }
    const char *owners[] = { "none", "ADSP", "microphone", "speaker AFE" };
    printf("AP audio resource owner=%s ticket=%llu retained-errno=%u last-owner=%s last-errno=%u release-errno=%u\n"
           "  claims=%llu releases=%llu refusals=%u rejected-releases=%llu\n",
           owners[s.owner],(unsigned long long)s.ticket,s.held_error,owners[s.last_owner],s.last_error,s.release_error,
           (unsigned long long)s.claims,(unsigned long long)s.releases,s.refusals,(unsigned long long)s.rejected_releases);
    puts("Software AP transition lease only; not a clock/rail/DMA readiness proof. No user claim/release or MMIO.");
    return 0;
}
static int amp_status(io_connect_t c) {
    PLJ110AudioAmpStatus s = {0}; size_t n = sizeof(s);
    kern_return_t r = IOConnectCallStructMethod(c, PLJ110AudioAmpStatusSelector, NULL, 0, &s, &n);
    if (r || n != sizeof(s) || s.version != PLJ110_TFA_BOARD_STATUS_VERSION) {
        fprintf(stderr,"PA status/ABI failed: 0x%x\n",r); return 1;
    }
    printf("PA cached flags=0x%x stage=%u errno=%u restore=%u dirty=0x%x\n"
           "  reg03 left=%04x right=%04x read-mask=%x known-family-mask=%x\n"
           "  PMIF=%x reset-before DIR/DO/DI/MODE/SW/AD=%x/%x/%x/%x/%x/%x\n"
           "  LEFT supply-before selector/EN/DA/HW=%x/%x/%x/%x\n"
           "  reset-after=%x/%x/%x/%x/%x/%x LEFT supply-after=%x/%x/%x/%x\n"
           "  gate=%x DMA-gate=%x DMA-EN=%x pins=%x/%x parent=%u con1=%x nominal-Hz=%u probe-Hz=%u\n"
           "  DMA-parent=%u con1=%x last-slave=%x request STAT/START/FIFO=%x/%x/%x\n",
           s.flags,s.stage,s.error,s.restore_error,s.dirty_mask,
           s.revision[0],s.revision[1],s.revision_read,s.known_family,
           s.pmif_status,s.reset[0],s.reset[1],s.reset[2],s.reset[3],s.reset[4],s.reset[5],
           s.supply[0],s.supply[1],s.supply[2],s.supply[3],
           s.reset_after[0],s.reset_after[1],s.reset_after[2],s.reset_after[3],s.reset_after[4],s.reset_after[5],
           s.supply_after[0],s.supply_after[1],s.supply_after[2],s.supply_after[3],
           s.gate,s.dma_gate,s.dma_enable,s.pin[0],s.pin[1],s.parent,s.pll_con1,s.nominal_parent_hz,s.timing_hz,
           s.dma_parent,s.dma_pll_con1,s.last_slave,s.request_status,s.request_start,s.request_fifo);
    for(unsigned i=0;i<2;i++) printf("  bank%u START/MASK/STAT/FIFO=%x/%x/%x/%x\n",i,
        s.bank_start[i],s.bank_mask[i],s.bank_status[i],s.bank_fifo[i]);
    puts("Cached observations only; right supply unknown, no PA value writes/mute/reset/calibration or speaker-ready proof.");
    return 0;
}
static int inspect_container(const char *path,const char *profile) {
    FILE *f=fopen(path,"rb");if(!f){perror(path);return 1;}
    if(fseek(f,0,SEEK_END)){fclose(f);return 1;}
    long length=ftell(f);
    if(length<54 || length>PLJ110_TFA_CONTAINER_MAX || fseek(f,0,SEEK_SET)){fclose(f);return 1;}
    void *data=malloc((size_t)length);if(!data){fclose(f);return 1;}
    size_t n=fread(data,1,(size_t)length,f);int read_error=ferror(f);fclose(f);
    struct plj110_tfa_profile p;int e=n==(size_t)length && !read_error?
        plj110_tfa_select_profile(data,(uint32_t)length,profile,&p):1;
    if(e)fprintf(stderr,"container rejected: errno=%d (requires exact dual-I2C-kind/bus0 profile, size, CRC)\n",e);
    else {
        for(unsigned i=0;i<2;i++)printf("PA6-%02x %s profile=%s CRC=%08x register-prefix=%u opaque=%u\n",
            0x34+i,p.device_name[i],p.profile_name[i],p.crc,p.prefix_items[i],p.opaque_items[i]);
        struct plj110_tfa_prefix_check guard;
        e=plj110_tfa_check_register_prefix(data,(uint32_t)length,profile,&guard);
        printf("Prefix exclusions checked left=%u right=%u errno=%u\n",
            guard.checked[0],guard.checked[1],guard.error);
        if(e && guard.device!=UINT32_MAX)
            fprintf(stderr,"prefix denied: PA6-%02x %s descriptor=%u reg=%02x mask=%04x value=%04x errno=%d\n",
                0x34+guard.device,guard.profile?"profile":"device",guard.descriptor,
                guard.reg,guard.mask,guard.value,e);
        else if(e)fprintf(stderr,"prefix container rejected: errno=%d\n",e);
    }
    memset(data,0,(size_t)length);free(data);
    puts("Local parser/exclusion guard only; not a revision-specific allowlist, chip/loaded-profile or Ready proof. No hardware writes.");
    return e?1:0;
}
static int inspect_multimsg(const char *path,const char *format) {
    uint32_t packing=!strcmp(format,"be24")?PLJ110TFABE24:
                     !strcmp(format,"le32")?PLJ110TFALE32:0;
    if(!packing){fprintf(stderr,"packing must be be24 or le32\n");return 2;}
    FILE *f=fopen(path,"rb");if(!f){perror(path);return 1;}
    if(fseek(f,0,SEEK_END)){fclose(f);return 1;}
    long length=ftell(f);
    uint32_t max=packing==PLJ110TFABE24?PLJ110_TFA_MULTIMSG_BE24_MAX:PLJ110_TFA_MULTIMSG_LE32_MAX;
    if(length<=0 || length>(long)max || fseek(f,0,SEEK_SET)) {
        fprintf(stderr,"multimessage length rejected\n");fclose(f);return 1;
    }
    void *data=malloc((size_t)length);if(!data){fclose(f);return 1;}
    size_t n=fread(data,1,(size_t)length,f);int read_error=ferror(f);fclose(f);
    struct plj110_tfa_multimsg_info info;
    int e=n==(size_t)length && !read_error?
        plj110_tfa_multimsg_scan(data,(uint32_t)length,packing,&info):1;
    if(!e) {
        printf("TFA %s multimessage bytes=%u messages=%u payload-words=%u max-message-words=%u be24-bytes=%u le32-bytes=%u\n",
            format,info.bytes,info.messages,info.payload_words,info.max_message_words,
            info.be24_bytes,info.le32_bytes);
        for(uint32_t i=0;i<info.messages;i++) {
            struct plj110_tfa_multimsg_message m;
            e=plj110_tfa_multimsg_get(data,(uint32_t)length,packing,i,&m);if(e)break;
            printf("  message=%u offset=%u bytes=%u words=%u opaque-command=%06x\n",
                i,m.offset,m.bytes,m.words,m.command);
        }
    }
    if(e)fprintf(stderr,"multimessage rejected: errno=%d\n",e);
    memset(data,0,(size_t)length);free(data);
    puts("Offline framing only. No container CRC/profile, route, calibration or unmute/Ready authority; no service connection, bus or mailbox write.");
    return e?1:0;
}
/* Offline caller-supplied limits are numeric filters, never board authority. */
static int re25_bound(const char *text,uint32_t *out) {
    if(!text || !*text)return -1;
    uint32_t value=0;
    for(const char *p=text;*p;p++) {
        if(*p<'0' || *p>'9' || value>6553u)return -1;
        value=value*10u+(uint32_t)(*p-'0');
        if(value>65534u)return -1;
    }
    if(!value)return -1;
    *out=value;return 0;
}
static int inspect_re25(const char *path,const char *format,char **bounds) {
    uint32_t packing=!strcmp(format,"be24")?PLJ110TFABE24:
                     !strcmp(format,"le32")?PLJ110TFALE32:0;
    struct plj110_tfa_re25_limits limits={0};
    if(!packing || re25_bound(bounds[0],&limits.minimum_mohm[0]) ||
       re25_bound(bounds[1],&limits.maximum_mohm[0]) ||
       re25_bound(bounds[2],&limits.minimum_mohm[1]) ||
       re25_bound(bounds[3],&limits.maximum_mohm[1]) ||
       limits.minimum_mohm[0]>limits.maximum_mohm[0] ||
       limits.minimum_mohm[1]>limits.maximum_mohm[1]) {
        fprintf(stderr,"Re25 requires be24/le32 and two ordered decimal bounds in 1..65534 mOhm\n");return 2;
    }
    FILE *f=fopen(path,"rb");if(!f){perror(path);return 1;}
    uint8_t data[9]={0}; /* Read one extra byte to reject extended replies. */
    size_t n=fread(data,1,sizeof(data),f);int read_error=ferror(f);
    int close_error=fclose(f);
    uint32_t expected=packing==PLJ110TFABE24?6u:8u;
    if(read_error || close_error || n!=expected) {
        fprintf(stderr,"Re25 requires exactly %u raw reply bytes\n",expected);return 1;
    }
    struct plj110_tfa_re25_pair pair;
    int e=plj110_tfa_re25_decode(data,(uint32_t)n,packing,&limits,&pair);
    if(e)fprintf(stderr,"Re25 rejected: errno=%d\n",e);
    else for(unsigned i=0;i<2;i++)printf("reply-word%u Q16=0x%06x floor-mOhm=%u local-bounds=%u..%u\n",
        i,pair.q16[i],pair.mohm[i],limits.minimum_mohm[i],limits.maximum_mohm[i]);
    puts("Offline numbers and untrusted local bounds only. Quantized Q16 bounds may print one mOhm below the source; word order is not LEFT/RIGHT proof. No response identity, calibration-done, profile, SetRe25, service connection or hardware/Ready authority.");
    return e?1:0;
}
static void print_status(const PLJ110AudioControl *s) {
    printf("PLJ110 audio ABI=%u state=0x%x blockers=0x%x errno=%u rate=%u channels=%u\n"
           "PCM played=%llu queued=%llu underruns=%llu bad_producer=%llu generation=%u\n",
           s->version, s->state, s->blockers, s->error, s->rate, s->channels,
           (unsigned long long)s->out_frames, (unsigned long long)s->out_queued,
           (unsigned long long)s->underruns, (unsigned long long)s->bad_producer, s->generation);
    const char *names[] = { "power/clocks", "ADSP firmware/READY", "mailbox/IPI", "EMI/cache/shared DMA",
                           "AFE", "physical amplifier+calibration", "speaker routing", "physical backend" };
    for (unsigned i = 0; i < 8; i++) if (s->blockers & (1u << i)) printf("pending: %s\n", names[i]);
}
static int play(io_connect_t c, FILE *f) {
    mach_vm_address_t maps[3] = {0}; mach_vm_size_t sizes[3] = {0};
    const uint64_t min[] = { sizeof(PLJ110AudioControl), sizeof(PLJ110AudioProducer), PLJ110_AUDIO_RING_BYTES };
    int rc = 1, started = 0;
    for (unsigned i = 0; i < 3; i++) {
        kern_return_t r = IOConnectMapMemory64(c, i, mach_task_self(), &maps[i], &sizes[i],
                                              kIOMapAnywhere | (i == 0 ? kIOMapReadOnly : 0));
        if (r || sizes[i] < min[i]) { fprintf(stderr, "map %u failed: 0x%x\n", i, r); goto done; }
    }
    kern_return_t r = call(c, PLJ110AudioStart);
    if (r) { fprintf(stderr, "physical playback not started: 0x%x\n", r); goto done; }
    started = 1;
    PLJ110AudioProducer *p = (void *)(uintptr_t)maps[1]; int16_t *ring = (void *)(uintptr_t)maps[2];
    uint64_t end = 0, content_end = 0, tail_left = PLJ110_AUDIO_PREFILL_MIN;
    uint64_t last_played = 0, last_progress = mach_absolute_time();
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    int eof = 0;
    while (!interrupted) {
        PLJ110AudioControl s;
        if (status(c, &s) || !(s.state & PLJ110AudioRunning)) goto done;
        if (s.out_frames != last_played) { last_played = s.out_frames; last_progress = mach_absolute_time(); }
        if ((mach_absolute_time() - last_progress) * tb.numer / tb.denom > 5000000000ULL) {
            fprintf(stderr, "no hardware cursor progress for 5s; stop\n"); goto done;
        }
        /* Stop once REAL content is played, not after exhausting the DMA
         * queue: AFE must mute at its 480-frame low-water margin. Keep two
         * zero periods behind EOF so the last data is not cut off early. */
        if (eof && s.out_frames >= content_end) { print_status(&s); rc = 0; break; }
        if ((!eof || tail_left) && end >= s.out_queued && end - s.out_queued <= PLJ110_AUDIO_RING - PLJ110_AUDIO_PERIOD) {
            int16_t pcm[PLJ110_AUDIO_PERIOD * PLJ110_AUDIO_CHANNELS] = {0};
            if (!eof) {
                size_t n = fread(pcm, 1, sizeof(pcm), f);
                if (ferror(f) || n % 4) { fprintf(stderr, "read error or partial stereo frame\n"); goto done; }
                if (!n) { eof = 1; continue; }
                if (end > UINT64_MAX - PLJ110_AUDIO_PERIOD) { fprintf(stderr, "PCM timeline overflow\n"); goto done; }
                content_end = end + n / 4;
                if (n < sizeof(pcm)) eof = 1;
            } else tail_left -= PLJ110_AUDIO_PERIOD;
            if (end > UINT64_MAX - PLJ110_AUDIO_PREFILL_MAX - PLJ110_AUDIO_PERIOD) {
                fprintf(stderr, "physical timeline overflow\n"); goto done;
            }
            for (unsigned i = 0; i < PLJ110_AUDIO_PERIOD; i++) {
                unsigned slot = (unsigned)((end + i) % PLJ110_AUDIO_RING) * 2;
                ring[slot] = pcm[i * 2]; ring[slot + 1] = pcm[i * 2 + 1];
            }
            end += PLJ110_AUDIO_PERIOD; __atomic_store_n(&p->written, end, __ATOMIC_RELEASE);
        } else usleep(2000);
    }
done:
    if (started) {
        kern_return_t stopped = call(c, PLJ110AudioStop);
        if (stopped) { fprintf(stderr, "stop failed: 0x%x\n", stopped); rc = 1; }
    }
    for (unsigned i = 0; i < 3; i++) if (maps[i]) IOConnectUnmapMemory64(c, i, mach_task_self(), maps[i]);
    return rc;
}
static int clock_status(io_connect_t c) {
    _Static_assert(sizeof(PLJ110AudioClockStatus) == 216, "clock status v1 size");
    PLJ110AudioClockStatus s; size_t n = sizeof(s);
    kern_return_t r = IOConnectCallStructMethod(c, PLJ110AudioClockStatusSelector, NULL, 0, &s, &n);
    if (r || n != sizeof(s) || s.version != PLJ110_AUDIO_CLOCK_STATUS_VERSION) {
        fprintf(stderr,"clock status/ABI failed: 0x%x\n",r); return 1;
    }
    printf("cold register-clock flags=%x stage=%u errno=%u restore-errno=%u held=%u ticket=%llu\n"
           "  votes owned/borrowed/parked=%x/%x/%x dirty/uncertain=%x/%x last=%x:%x\n"
           "  AP before/after=%x/%x aggregate=%x/%x ack=%x/%x done=%x foreign=%x/%x\n"
           "  VLP before/after=%x/%x FENC=%x/%x TOP before/configured/after=%x/%x/%x\n",
           s.flags,s.stage,s.error,s.restore_error,(s.flags&PLJ110ClockHeld)!=0,(unsigned long long)s.ticket,
           s.owned_vote,s.borrowed_vote,s.parked_vote,s.dirty_mask,s.uncertain_mask,s.last_register,s.last_value,
           s.ap_before,s.ap_after,s.all_before,s.all_after,s.ack_before,s.ack_after,s.done,
           s.foreign_before,s.foreign_after,s.vlp_before,s.vlp_after,s.fenc_before,s.fenc_after,
           s.top_before,s.top_configured,s.top_after);
    for (unsigned i=0;i<4;i++)printf("  OUT4[%u] before/configured/after=%x/%x/%x\n",
        i,s.out_before[i],s.out_configured[i],s.out_after[i]);
    printf("  APLL2 AO-only CON0/CON1/CON3/FENC/TUNER/PCW0/PCW1=%x/%x/%x/%x/%x/%x/%x\n"
           "  AUDIO SMC INIT/SIDEBANDS=%llx/%llx; FENC/nominal profile is NOT PLL lock or speaker Ready\n",
           s.apll[0],s.apll[1],s.apll[2],s.apll[3],s.apll[4],s.apll[5],s.apll[6],
           (unsigned long long)s.smc_result[0],(unsigned long long)s.smc_result[1]);
    return 0;
}
static int pll_status(io_connect_t c) {
    _Static_assert(sizeof(PLJ110AudioPLLStatus) == 264, "PLL status v1 size");
    PLJ110AudioPLLStatus s; size_t n = sizeof(s);
    kern_return_t r = IOConnectCallStructMethod(c, PLJ110AudioPLLStatusSelector, NULL, 0, &s, &n);
    if (r || n != sizeof(s) || s.version != PLJ110_AUDIO_PLL_STATUS_VERSION) {
        fprintf(stderr,"PLL status/ABI failed: 0x%x\n",r); return 1;
    }
    printf("APLL2 reference-relative cycle flags=%x stage=%u errno=%u restore-errno=%u held=%u ticket=%llu\n"
           "  dirty/uncertain=%x/%x mux-owned=%x last=%x:%x meter-HW=%x\n",
           s.flags,s.stage,s.error,s.restore_error,(s.flags&PLJ110PLLHeld)!=0,(unsigned long long)s.ticket,
           s.dirty_mask,s.uncertain_mask,s.mux_owned,s.last_register,s.last_value,s.meter_hw);
    const char *regs[]={"CON0","CON1","CON3","FENC","TUNER","PCW0","PCW1"};
    for(unsigned i=0;i<7;i++)printf("  APLL2 %s before/measured/after=%x/%x/%x\n",regs[i],
        s.pll_before[i],s.pll_active[i],s.pll_after[i]);
    printf("  consumers VLP-CFG7/FENC0=%x/%x TOP-CFG9/FENC1=%x/%x MM-CFG3/FENC0=%x/%x\n",
        s.consumers[0],s.consumers[1],s.consumers[2],s.consumers[3],s.consumers[4],s.consumers[5]);
    for(unsigned i=0;i<4;i++)printf("  meter %s before/after=%x/%x\n",
        i==0?"VLP-selector":i==1?"CON0":i==2?"CON1":"CON2",s.meter_before[i],s.meter_after[i]);
    const unsigned ids[]={33,34,30,34,30,34,30,34};
    for(unsigned i=0;i<8;i++)printf("  sample[%u] VLP-id=%u count=%u nominal-reference-Hz=%u\n",
        i,ids[i],s.counts[i],s.hz[i]);
    puts("Cached only. Rates use unmeasured nominal 26MHz reference; 1% sanity/2-count spread is not ppm accuracy, PLL lock, I2S waveform or speaker Ready.");
    return 0;
}
static int path_status(io_connect_t c) {
    _Static_assert(sizeof(PLJ110AudioPathStatus) == 272, "path status v1 size");
    PLJ110AudioPathStatus s; size_t n = sizeof(s);
    kern_return_t r = IOConnectCallStructMethod(c, PLJ110AudioPathStatusSelector, NULL, 0, &s, &n);
    if (r || n != sizeof(s) || s.version != PLJ110_AUDIO_PATH_STATUS_VERSION) {
        fprintf(stderr,"path status/ABI failed: 0x%x\n",r); return 1;
    }
    printf("disabled DL24->OUT4 flags=%x stage=%u errno=%u restore-errno=%u held=%u ticket=%llu\n"
           "  dirty/uncertain=%x/%x last=%x:%x\n",
           s.flags,s.stage,s.error,s.restore_error,(s.flags&PLJ110PathHeld)!=0,(unsigned long long)s.ticket,
           s.dirty_mask,s.uncertain_mask,s.last_register,s.last_value);
    const char *names[]={"OUT4 cowork","DL24 CON0","CONN116_2","CONN117_2"};
    for(unsigned i=0;i<4;i++)printf("  %s before/configured/after=%x/%x/%x\n",
        names[i],s.before[i],s.configured[i],s.after[i]);
    const unsigned words[]={0,1,2,4,5,6,7};
    for(unsigned ch=0;ch<2;ch++)for(unsigned i=0;i<7;i++)printf("  CONN%u_%u before/after=%x/%x\n",
        116+ch,words[i],s.routes_before[ch*7+i],s.routes_after[ch*7+i]);
    const char *dma[]={"BASE_MSB","BASE","END_MSB","END"};
    for(unsigned i=0;i<4;i++)printf("  unchanged DL24 %s before/after=%x/%x\n",dma[i],s.dma_before[i],s.dma_after[i]);
    const char *control[]={"MEM_UP_MSB","MEM_UP","PAD_TOP"};
    for(unsigned i=0;i<3;i++)printf("  unchanged %s before/after=%x/%x\n",control[i],s.control_before[i],s.control_after[i]);
    puts("Cached only. Disabled register-route roundtrip, no DMA address/CUR/MEM_UP/pad/PA writes or engine enable; not DMA quiesce, actual I2S waveform or speaker Ready.");
    return 0;
}
int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "amp-inspect")) return inspect_container(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "amp-msg-inspect")) return inspect_multimsg(argv[2], argv[3]);
    if (argc == 8 && !strcmp(argv[1], "amp-re25-inspect")) return inspect_re25(argv[2], argv[3], &argv[4]);
    int amp = argc == 2 && !strcmp(argv[1], "amp-status");
    int i2c6 = argc == 2 && !strcmp(argv[1], "i2c6-status");
    int left_vdd = argc == 2 && !strcmp(argv[1], "left-vdd-status");
    int probing = argc == 2 && !strcmp(argv[1], "amp-probe");
    int booting = argc == 2 && !strcmp(argv[1], "dsp-boot");
    int stopping = argc == 2 && !strcmp(argv[1], "dsp-stop");
    int board = argc == 2 && !strcmp(argv[1], "board-status");
    int afe = argc == 2 && !strcmp(argv[1], "afe-status");
    int resources = argc == 2 && !strcmp(argv[1], "resource-status");
    int clocks = argc == 2 && !strcmp(argv[1], "clock-status");
    int clock_probe = argc == 2 && !strcmp(argv[1], "clock-probe");
    int pll = argc == 2 && !strcmp(argv[1], "pll-status");
    int pll_probe = argc == 2 && !strcmp(argv[1], "pll-probe");
    int path = argc == 2 && !strcmp(argv[1], "path-status");
    int path_probe = argc == 2 && !strcmp(argv[1], "path-probe");
    int stream = argc == 2 && !strcmp(argv[1], "stream-status");
    int stream_stop = argc == 2 && !strcmp(argv[1], "stream-stop");
    int playing = argc == 3 && !strcmp(argv[1], "play");
    int dsp = argc == 2 && !strcmp(argv[1], "dsp-status");
    if (!left_vdd && !i2c6 && !amp && !probing && !playing && !dsp && !board && !afe && !resources && !clocks && !clock_probe && !pll && !pll_probe && !path && !path_probe && !stream && !stream_stop && !booting && !stopping && !(argc == 2 && !strcmp(argv[1], "status"))) {
        fprintf(stderr, "usage: audioctl left-vdd-status | i2c6-status | amp-status | amp-probe | status | resource-status | clock-status | clock-probe | pll-status | pll-probe | path-status | path-probe | stream-status | stream-stop | afe-status | dsp-status | board-status | dsp-boot | dsp-stop |\n  play <S16LE stereo 48000Hz raw PCM> | amp-inspect <local.cnt> <exact-profile> | amp-msg-inspect <local.bin> <be24|le32> |\n  amp-re25-inspect <local.bin> <be24|le32> <word0-min> <word0-max> <word1-min> <word1-max>\n"); return 2;
    }
    FILE *f = playing ? fopen(argv[2], "rb") : NULL;
    if (playing && !f) { perror(argv[2]); return 1; }
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PLJ110_AUDIO_CLASS));
    if (!service) { fprintf(stderr, "PLJ110Audio absent (requires plj110_audio=1 or 2)\n"); if (f) fclose(f); return 1; }
    io_connect_t c = 0; kern_return_t r = IOServiceOpen(service, mach_task_self(), (probing || clock_probe || pll_probe || path_probe || booting || stopping || stream_stop) ? 2 : playing ? 1 : 0, &c);
    IOObjectRelease(service);
    if (r) { fprintf(stderr, "open failed: 0x%x\n", r); if (f) fclose(f); return 1; }
    PLJ110AudioControl s; int rc = status(c, &s);
    if (!rc) {
        print_status(&s);
        if (i2c6) rc = i2c6_status(c);
        if (left_vdd) rc = left_vdd_status(c);
        if (amp) rc = amp_status(c);
        if (probing) {
            kern_return_t op = call(c, PLJ110AudioAmpProbeSelector);
            if (op) fprintf(stderr,"PA read-only probe failed: 0x%x; once per boot, no retry/reset loop\n",op);
            int ar = amp_status(c); rc = op || ar;
        }
        if (dsp) rc = dsp_status(c);
        if (board) rc = board_status(c);
        if (afe) rc = afe_status(c);
        if (resources) rc = resource_status(c);
        if (clocks) rc = clock_status(c);
        if (clock_probe) {
            kern_return_t op = call(c, PLJ110AudioClockProbeSelector);
            if (op) fprintf(stderr,"cold register-clock cycle failed: 0x%x; no retry/reset loop\n",op);
            int cr = clock_status(c); rc = op || cr;
        }
        if (pll) rc = pll_status(c);
        if (pll_probe) {
            kern_return_t op = call(c, PLJ110AudioPLLProbeSelector);
            if (op) fprintf(stderr,"APLL2/meter cycle failed: 0x%x; shared clock-probe attempt, no retry/reset loop\n",op);
            int pr = pll_status(c), cr = clock_status(c); rc = op || pr || cr;
        }
        if (path) rc = path_status(c);
        if (path_probe) {
            kern_return_t op = call(c, PLJ110AudioPathProbeSelector);
            if (op) fprintf(stderr,"disabled DL24/OUT4 cycle failed: 0x%x; shared clock/pll attempt, no retry/reset loop\n",op);
            int ar = path_status(c), pr = pll_status(c), cr = clock_status(c); rc = op || ar || pr || cr;
        }
        if (stream) rc = stream_status(c);
        if (stream_stop) {
            kern_return_t op = call(c, PLJ110AudioStop);
            if (op) fprintf(stderr,"physical stop still failed: 0x%x; resources retained\n",op);
            int sr = stream_status(c); rc = op || sr;
        }
        if (booting || stopping) {
            kern_return_t op=call(c,booting?PLJ110AudioDSPBootSelector:PLJ110AudioDSPStopSelector);
            if(op)fprintf(stderr,"board operation failed: 0x%x; no retry/reset loop\n",op);
            int br=board_status(c), dr=dsp_status(c);rc=op || br || dr;
        }
        if (playing) {
            signal(SIGINT, on_signal); signal(SIGTERM, on_signal);
            rc = play(c, f);
        }
    }
    IOServiceClose(c); if (f) fclose(f); return rc ? 1 : 0;
}

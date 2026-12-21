/* MT6993 normal MM TCU, included by plj110_mm_smmu_owner.c.
 * One cold window per boot. The MM parent excludes camera/VCP writers
 * before MMUP initialization. Core0 remains reset and both VDEs off.
 * Only our own zeroed pages may ever become hardware-visible. See OPPO
 * 6.12 arm_smmu_device_reset and mtk_smmu_device_reset for ordering.
 * No GBPA update, secure table access, inherited queue or MSI. */
enum {
    TCU_CR0 = 0x20, TCU_ACK = 0x24, TCU_CR1 = 0x28, TCU_CR2 = 0x2c,
    TCU_GBPA = 0x44, TCU_IRQ = 0x50, TCU_IRQACK = 0x54,
    TCU_GE = 0x60, TCU_GEN = 0x64, TCU_ST = 0x80, TCU_CFG = 0x88,
    TCU_CQ = 0x90, TCU_CP = 0x98, TCU_CC = 0x9c, TCU_EQ = 0xa0,
    TCU_EP = 0x100a8, TCU_EC = 0x100ac,
    TCU_CMD = 8, TCU_EVT = 4, TCU_ON = 13,
    TCU_QSHIFT = 8, TCU_SH = (3u << 10) | (3u << 4), TCU_PTM_REC = 6
};
static struct {
    struct plj110_mm_smmu_owner_adoption a;
    struct plj110_mm_smmu_owner *owner;
    vm_offset_t io;
    uint32_t cr1, cr2, gbpa, id0, id1, id5, prod, held, asid_sid[2];
    bool used, lost, enabled, opened, dual;
} tcu;

static bool tcu_power(void)
{
    if (!tcu.lost && plj110_mm_power_smmu_live()) return true;
    tcu.lost = true;
    return false;
}
static uint32_t tcu_read(unsigned off)
{
    if (!tcu_power()) return UINT32_MAX;
    uint32_t v = *(volatile uint32_t *)(tcu.io + off);
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}
static uint64_t tcu_base(unsigned off)
{
    if (!tcu_power()) return UINT64_MAX;
    uint64_t v = *(volatile uint64_t *)(tcu.io + off);
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}
static int tcu_endpoint_ok(void)
{
    /* Codec window: exclusive VDEC parent, core0 held. Dual window: VCP
     * parent ticket; cores were halted by the cold owner before grant and
     * stay halted until boot_start, camera attach runs with cores up. */
    return tcu.dual ? plj110_mm_power_validate(tcu.a.power_token,
                          PLJ110_MM_POWER_VCP)
                    : plj110_mm_vdec_stopped(tcu.a.power_token);
}
static int tcu_write(unsigned off, uint64_t value, bool wide)
{
    int e = tcu_endpoint_ok();
    if (e || !tcu_power()) return e ? e : ENXIO;
    if (wide) *(volatile uint64_t *)(tcu.io + off) = value;
    else *(volatile uint32_t *)(tcu.io + off) = (uint32_t)value;
    __asm__ volatile("dsb sy" ::: "memory");
    /* Cursor reset is write-only until the first CMD_SYNC is submitted. */
    if (off == TCU_CP || off == TCU_CC || off == TCU_EP || off == TCU_EC) return 0;
    uint64_t got = wide ? tcu_base(off) : tcu_read(off);
    if (!tcu.lost && got == value) return 0;
    printf("PLJ110 SMMU: write +%x want=%llx got=%llx lost=%u\n", off,
        (unsigned long long)value, (unsigned long long)got, tcu.lost);
    return EIO;
}
static int tcu_wait(unsigned off, uint32_t want)
{
    uint32_t got = 0, ge = 0, gen = 0;
    uint64_t until = owner_io_clock(NULL) + 100000000ull;
    for (unsigned n = 0; n < 10000; n++) {
        got = tcu_read(off);
        ge = tcu_read(TCU_GE);
        gen = tcu_read(TCU_GEN);
        if (tcu.lost || ge != gen || (off == TCU_CC && (got & ~511u))) break;
        if (got == want) return 0;
        if (owner_io_clock(NULL) >= until) break;
        delay(1);
    }
    printf("PLJ110 SMMU: wait +%x want=%x got=%x GE=%x/%x lost=%u\n",
        off, want, got, ge, gen, tcu.lost);
    return tcu.lost || ge != gen || (off == TCU_CC && (got & ~511u)) ? EIO : ETIMEDOUT;
}
static int tcu_enable(unsigned mask)
{
    int e = tcu_write(TCU_CR0, mask, false);
    return e ? e : tcu_wait(TCU_ACK, mask);
}
static int tcu_sync(uint64_t op, uint64_t arg)
{
    /* At most three pairs on this new queue before owner adoption. */
    struct plj110_mm_smmu_owner_region *q = &tcu.a.cmdq;
    if (tcu.prod > 4 || tcu_base(TCU_CQ) != (q->pa | TCU_QSHIFT) ||
        tcu_read(TCU_ACK) != TCU_CMD) return ESTALE;
    uint64_t *p = (uint64_t *)(q->va + tcu.prod * 16);
    p[0] = op; p[1] = arg; p[2] = 0x46; p[3] = 0; /* CS_NONE */
    clean_dcache64(q->pa + tcu.prod * 16, 32, TRUE);
    __asm__ volatile("dsb sy" ::: "memory");
    tcu.prod += 2;
    int e = tcu_write(TCU_CP, tcu.prod, false);
    if (!e) e = tcu_wait(TCU_CC, tcu.prod);
    if (!e && tcu_read(TCU_CP) != tcu.prod) e = ESTALE;
    if (e) printf("PLJ110 SMMU: cold op=%x prod=%u errno=%d\n", (unsigned)op, tcu.prod, e);
    return e;
}
static int tcu_empty(void)
{
    if (tcu_read(TCU_CR0) || tcu_read(TCU_ACK) || tcu_read(TCU_IRQ) ||
        tcu_read(TCU_IRQACK) || tcu_read(TCU_CFG) || tcu_base(TCU_ST) ||
        tcu_base(TCU_CQ) || tcu_base(TCU_EQ) || tcu_read(TCU_CP) ||
        tcu_read(TCU_CC) || tcu_read(TCU_EP) || tcu_read(TCU_EC) ||
        tcu_read(TCU_GE) != tcu_read(TCU_GEN) || tcu_read(TCU_GBPA) != tcu.gbpa ||
        tcu_read(TCU_CR1) != tcu.cr1 || tcu_read(TCU_CR2) != tcu.cr2 ||
        tcu_read(0) != tcu.id0 || tcu_read(4) != tcu.id1 || tcu_read(0x14) != tcu.id5)
        return EBUSY;
    return tcu.lost ? ENXIO : 0;
}
static int tcu_storage(void)
{
    struct plj110_mm_smmu_owner_region *r[] = {&tcu.a.strtab, &tcu.a.cmdq, &tcu.a.evtq};
    static const unsigned widths[] = {32,36,40,42,44,48,52,56}; /* IDR5.OAS */
    for (unsigned i = 0; i < 3; i++) {
        vm_offset_t va = 0;
        if (kmem_alloc(kernel_map, &va, OWNER_PAGE, KMA_DATA | KMA_ZERO,
            VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) return ENOMEM;
        r[i]->va = va;
        r[i]->bytes = OWNER_PAGE;
        r[i]->pa = ptoa_64(pmap_find_phys(kernel_pmap, va));
        int e = owner_region(r[i], OWNER_PAGE);
        if (e) return e;
        unsigned w = widths[tcu.id5 & 7];
        if (w > 48) w = 48; /* owner_region PA ceiling */
        if (r[i]->pa >= (UINT64_C(1) << w) ||
            OWNER_PAGE > (UINT64_C(1) << w) - r[i]->pa) return ERANGE;
        for (unsigned j = 0; j < i; j++) if (r[j]->pa == r[i]->pa) return EFAULT;
    }
    /* Preserve disabled-bank abort vs incoming passthrough for other
     * masters. Never create a bypass or translated STE for protected b1. */
    uint64_t *ste = (uint64_t *)tcu.a.strtab.va;
    for (unsigned sid = 0; sid < 256; sid++) {
        /* 160 HFRP / 176 codec / 177 protected abort until lease install;
         * display 0x90 and other masters keep incoming bypass. */
        bool abort = (tcu.gbpa & (1u << 20)) || sid == PLJ110_MM_SMMU_HFRP_SID ||
            sid == PLJ110_MM_SMMU_CODEC_SID || sid == 177;
        ste[8 * sid] = abort ? 1 : 9;
        if (!abort && (tcu.id1 & (1u << 27))) ste[8 * sid + 1] = UINT64_C(1) << 44;
    }
    for (unsigned i = 0; i < 3; i++) flush_dcache64(r[i]->pa, OWNER_PAGE, TRUE);
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
static int tcu_evtq_drain(void)
{
    if (!tcu.enabled) return 0;
    uint32_t ep = tcu_read(TCU_EP), ec = tcu_read(TCU_EC);
    if (tcu.lost || (ep & ~511u) || (ec & ~511u)) return EIO;
    unsigned n = (ep - ec) & 511u;
    if (n > 256u) return EIO; /* overflow/corrupt: do not guess */
    for (unsigned i = 0; i < n; i++) {
        uint64_t *rec = (uint64_t *)(tcu.a.evtq.va + ((ec + i) & 255u) * 32u);
        flush_dcache64(tcu.a.evtq.pa + ((ec + i) & 255u) * 32u, 32, TRUE);
        if (i < 4)
            printf("PLJ110 SMMU: evt type=%llx sid=%llu w1=%llx\n",
                (unsigned long long)(rec[0] & 0xffu),
                (unsigned long long)(rec[0] >> 32),
                (unsigned long long)rec[1]);
    }
    if (n) {
        int e = tcu_write(TCU_EC, ep, false); /* consume all seen events */
        if (e) return e;
        printf("PLJ110 SMMU: evtq drained=%u ep=%u\n", n, ep);
    }
    uint32_t ge = tcu_read(TCU_GE), gen = tcu_read(TCU_GEN);
    if (ge != gen) { /* ack: write GERROR back to GERRORN */
        printf("PLJ110 SMMU: gerror=%x ack\n", ge);
        return tcu_write(TCU_GEN, ge, false);
    }
    return tcu.lost ? ENXIO : 0;
}
static int tcu_identity(void)
{
    int e = tcu_endpoint_ok();
    if (e) return e;
    if (!tcu.enabled || tcu_read(TCU_CR0) != TCU_ON || tcu_read(TCU_ACK) != TCU_ON ||
        tcu_read(TCU_CFG) != 8 || tcu_read(TCU_CR1) != TCU_SH ||
        tcu_read(TCU_CR2) != TCU_PTM_REC || tcu_read(TCU_GBPA) != tcu.gbpa ||
        tcu_base(TCU_ST) != tcu.a.strtab.pa ||
        tcu_base(TCU_CQ) != (tcu.a.cmdq.pa | TCU_QSHIFT) ||
        tcu_base(TCU_EQ) != (tcu.a.evtq.pa | TCU_QSHIFT) ||
        tcu_read(0) != tcu.id0 || tcu_read(4) != tcu.id1 || tcu_read(0x14) != tcu.id5)
        return ESTALE;
    return 0;
}
/* All calls under mm_owner_lock. The exclusive power parent spans all
 * operations. The DMA adapter validates the private pmap and backing, and
 * owner_live checks the entire STE ledger and queue progress on each guard. */
static int tcu_guard(void *cookie, uint32_t op, uint32_t sid, uint32_t asid,
    uint64_t epoch, const struct plj110_mm_smmu_private_mapping *m,
    const struct plj110_camera_smmu_export *cam)
{
    if (cookie != &tcu || cold_reservation != &tcu.a || !op || op != tcu.held ||
        epoch != tcu.a.epoch) return ESTALE;
    if (op == PLJ110_MM_OWNER_ADOPT) {
        if (sid || asid || m || cam || owner_namespace) return EACCES;
    } else if (op >= PLJ110_MM_OWNER_CAMERA_INSTALL &&
               op <= PLJ110_MM_OWNER_CAMERA_RETIRE) {
        /* Camera80/ASID1 through the same singleton; only the dual window
         * may host it. Endpoint drain is the camera lane's proof. */
        if (!tcu.dual || sid != 0x80 || asid != 1 || m || !cam ||
            !owner_namespace) return EACCES;
    } else {
        unsigned idx = sid == PLJ110_MM_SMMU_HFRP_SID ? 0u : 1u;
        if (cam || asid < 2 || !owner_namespace ||
            (sid != PLJ110_MM_SMMU_HFRP_SID &&
             sid != PLJ110_MM_SMMU_CODEC_SID) ||
            (sid == PLJ110_MM_SMMU_HFRP_SID && !tcu.dual))
            return EACCES;
        if (op == PLJ110_MM_OWNER_LEASE) {
            if (m) return EINVAL;
            if (tcu.asid_sid[idx] && tcu.asid_sid[idx] != asid) return EACCES;
            tcu.asid_sid[idx] = asid; /* record owner allocation */
        } else if (asid != tcu.asid_sid[idx] ||
            (op != PLJ110_MM_OWNER_INSTALL && op != PLJ110_MM_OWNER_RETIRE) ||
            !m || m->query.sid != sid || m->context.request.epoch != epoch ||
            m->context.request.asid != asid) return EACCES;
    }
    int e = tcu_evtq_drain(); /* owner_live requires ep==ec; drain first */
    return e ? e : tcu_identity();
}
static int tcu_enter(void *cookie, uint32_t op, uint32_t sid, uint32_t asid,
    uint64_t epoch, const struct plj110_mm_smmu_private_mapping *m,
    const struct plj110_camera_smmu_export *cam)
{
    if (tcu.held) return EBUSY;
    tcu.held = op;
    int e = tcu_guard(cookie, op, sid, asid, epoch, m, cam);
    if (e) tcu.held = 0;
    return e;
}
static void tcu_leave(void *cookie, uint32_t op, uint32_t sid, uint32_t asid,
    uint64_t epoch, uint32_t state)
{
    (void)sid; (void)asid;
    if (cookie != &tcu || op != tcu.held || epoch != tcu.a.epoch ||
        state == PLJ110_MM_SMMU_QUARANTINED) tcu.lost = true;
    tcu.held = 0;
}

int plj110_mm_vdec_open(struct plj110_mm_smmu_owner **out,
    struct plj110_mm_smmu_regs *regs, uint64_t *epoch, uint64_t *parent)
{
    uint32_t a0 = 0;
    int e;
    if (!out || *out || !regs || !epoch || *epoch || !parent || *parent)
        return EINVAL;
    lck_mtx_lock(&mm_owner_lock);
    bool busy = tcu.used || owner_namespace;
    lck_mtx_unlock(&mm_owner_lock);
    if (busy) return EBUSY; /* once per boot, tombstone never revives */

    plj110_mm_vdec_snapshot(); /* probe: VDE power + NS IDR/CR0/GBPA (RO) */
    uint64_t token = 0;
    e = plj110_mm_power_acquire(PLJ110_MM_POWER_VDEC, &token, &a0);
    if (e) { /* camera/VCP holds window or core0 up: skip, no preempt */
        printf("PLJ110 SMMU: codec window busy errno=%d ready=0\n", e);
        return e;
    }
    e = plj110_mm_vdec_wrapper(token); /* wp cfg + smmu_live */
    if (!e && !tcu.io) tcu.io = ml_io_map(0x30800000, 0x20000);
    if (!e && !tcu.io) e = ENOMEM;
    if (e) goto release; /* no TCU writes yet, window safely released */

    tcu.a.power_token = token;
    tcu.a.power_client = PLJ110_MM_POWER_VDEC;
    tcu.a.epoch = token; /* epoch: parent token, boot-unique, never reused */
    tcu.id0 = tcu_read(0); tcu.id1 = tcu_read(4); tcu.id5 = tcu_read(0x14);
    tcu.cr1 = tcu_read(TCU_CR1); tcu.cr2 = tcu_read(TCU_CR2);
    tcu.gbpa = tcu_read(TCU_GBPA);
    printf("PLJ110 SMMU: probe IDR0=%x IDR1=%x IDR5=%x CR0=%x ACK=%x GBPA=%x "
           "CR1=%x CR2=%x epoch=%llu\n", tcu.id0, tcu.id1, tcu.id5,
        tcu_read(TCU_CR0), tcu_read(TCU_ACK), tcu.gbpa, tcu.cr1, tcu.cr2,
        (unsigned long long)token);
    if (tcu.lost || !tcu.id0 || tcu.id0 == UINT32_MAX ||
        !(tcu.id5 & 16u) /* 4K SMMU granule inside 16K XNU pages */ ||
        ((tcu.id1 >> 21) & 31u) < TCU_QSHIFT ||
        ((tcu.id1 >> 16) & 31u) < TCU_QSHIFT) { e = ENOTSUP; goto release; }
    e = tcu_empty(); /* bank already set up by LK/camera: EBUSY, no takeover */
    if (e) {
        printf("PLJ110 SMMU: bank not empty errno=%d CR0=%x ST=%llx CQ=%llx "
               "EQ=%llx; no takeover ready=0\n", e, tcu_read(TCU_CR0),
            (unsigned long long)tcu_base(TCU_ST),
            (unsigned long long)tcu_base(TCU_CQ),
            (unsigned long long)tcu_base(TCU_EQ));
        goto release;
    }
    /* Storage before the first TCU write (and before used): ENOMEM/ERANGE
     * still releases the exclusive window instead of quarantining it. */
    e = tcu_storage();
    if (e) goto release;
    /* ---- TCU writes begin: failure quarantines the window, no retry ---- */
    tcu.used = true;
    e = tcu_write(TCU_CR1, TCU_SH, false);
    if (!e) e = tcu_write(TCU_CR2, TCU_PTM_REC, false);
    if (!e) e = tcu_write(TCU_ST, tcu.a.strtab.pa, true);
    if (!e) e = tcu_write(TCU_CFG, 8, false); /* linear, LOG2SIZE=8 */
    if (!e) e = tcu_write(TCU_CQ, tcu.a.cmdq.pa | TCU_QSHIFT, true);
    if (!e) e = tcu_write(TCU_EQ, tcu.a.evtq.pa | TCU_QSHIFT, true);
    if (!e) e = tcu_write(TCU_CP, 0, false);
    if (!e) e = tcu_write(TCU_CC, 0, false);
    if (!e) e = tcu_write(TCU_EP, 0, false);
    if (!e) e = tcu_write(TCU_EC, 0, false);
    if (!e) e = tcu_enable(TCU_CMD);                 /* CMDQ only first */
    if (!e) e = tcu_sync(0x04, 31);                  /* CFGI_ALL range=31 */
    if (!e) e = tcu_sync(0x10, 0);                   /* TLBI_NH_ALL */
    if (!e) e = tcu_enable(TCU_ON);                  /* CMDQ|EVTQ|SMMUEN=13 */
    if (!e) { tcu.enabled = true; e = tcu_evtq_drain(); }
    if (!e) e = tcu_identity();
    if (e) goto quarantine;
    tcu.a.authority = (struct plj110_mm_smmu_owner_authority){
        .context = &tcu, .enter = tcu_enter, .guard = tcu_guard,
        .leave = tcu_leave };
    cold_reservation = &tcu.a; /* adopt accepts only this window */
    e = plj110_mm_smmu_owner_adopt(&tcu.a, &tcu.owner);
    if (e) goto quarantine;
    *regs = (struct plj110_mm_smmu_regs){
        .idr0 = tcu.id0, .idr1 = tcu.id1, .idr5 = tcu.id5,
        .cr0 = TCU_ON, .cr0ack = TCU_ON, .strtab_cfg = 8,
        .cmdq_prod = tcu.prod, .cmdq_cons = tcu.prod,
        .gerror = tcu_read(TCU_GE), .gerrorn = tcu_read(TCU_GEN),
        .strtab_base = tcu.a.strtab.pa,
        .cmdq_base = tcu.a.cmdq.pa | TCU_QSHIFT };
    *out = tcu.owner; *epoch = token; *parent = token;
    tcu.opened = true;
    printf("PLJ110 SMMU: codec window open SID=176 epoch=%llu CR0/ACK=%x/%x "
           "GBPA=%x (unchanged) ready=0\n", (unsigned long long)token,
        tcu_read(TCU_CR0), tcu_read(TCU_ACK), tcu_read(TCU_GBPA));
    return 0;
quarantine:
    tcu.lost = true;
    printf("PLJ110 SMMU: open failed errno=%d after TCU writes; window "
           "quarantined this boot ready=0\n", e);
    return e;
release:
    (void)plj110_mm_power_release(&token, PLJ110_MM_POWER_VDEC, &a0);
    tcu.a.power_token = 0;
    return e;
}


/* Unified cold-owner grant: identical TCU programming to the codec window,
 * under the VCP parent ticket and the reserved bus epoch. Cores are halted
 * by the caller; this neither adopts nor boots nor sets ready. */
int plj110_mm_vdec_dual_grant(uint64_t epoch, uint64_t token,
    struct plj110_mm_smmu_owner_adoption *out, struct plj110_mm_smmu_regs *regs)
{
    int e;
    if (!epoch || !token || !out || !regs) return EINVAL;
    lck_mtx_lock(&mm_owner_lock);
    bool busy = tcu.used || owner_namespace;
    lck_mtx_unlock(&mm_owner_lock);
    if (busy) return EBUSY; /* once per boot; proof and dual are exclusive */
    e = plj110_mm_power_validate(token, PLJ110_MM_POWER_VCP);
    if (e) return e;
    if (!plj110_mm_power_smmu_live()) return ENXIO;
    if (!tcu.io) tcu.io = ml_io_map(0x30800000, 0x20000);
    if (!tcu.io) return ENOMEM;
    tcu.dual = true;
    tcu.a.power_token = token;
    tcu.a.power_client = PLJ110_MM_POWER_VCP;
    tcu.a.epoch = epoch; /* reserved bus epoch, retained across grant */
    tcu.id0 = tcu_read(0); tcu.id1 = tcu_read(4); tcu.id5 = tcu_read(0x14);
    tcu.cr1 = tcu_read(TCU_CR1); tcu.cr2 = tcu_read(TCU_CR2);
    tcu.gbpa = tcu_read(TCU_GBPA);
    printf("PLJ110 SMMU DUAL GRANT: probe IDR0=%x IDR1=%x IDR5=%x CR0=%x ACK=%x "
           "GBPA=%x CR1=%x CR2=%x epoch=%llu\n", tcu.id0, tcu.id1, tcu.id5,
        tcu_read(TCU_CR0), tcu_read(TCU_ACK), tcu.gbpa, tcu.cr1, tcu.cr2,
        (unsigned long long)epoch);
    if (tcu.lost || !tcu.id0 || tcu.id0 == UINT32_MAX ||
        !(tcu.id5 & 16u) ||
        ((tcu.id1 >> 21) & 31u) < TCU_QSHIFT ||
        ((tcu.id1 >> 16) & 31u) < TCU_QSHIFT) { e = ENOTSUP; goto release; }
    e = tcu_empty(); /* camera/other owner got here first: no takeover */
    if (e) {
        printf("PLJ110 SMMU DUAL GRANT: bank not empty errno=%d CR0=%x ST=%llx "
               "CQ=%llx EQ=%llx; no takeover ready=0\n", e, tcu_read(TCU_CR0),
            (unsigned long long)tcu_base(TCU_ST),
            (unsigned long long)tcu_base(TCU_CQ),
            (unsigned long long)tcu_base(TCU_EQ));
        goto release;
    }
    e = tcu_storage(); /* template STE 160/176/177 abort, cfg=8 below */
    if (e) goto release;
    tcu.used = true; /* TCU writes begin: failure quarantines, no retry */
    e = tcu_write(TCU_CR1, TCU_SH, false);
    if (!e) e = tcu_write(TCU_CR2, TCU_PTM_REC, false);
    if (!e) e = tcu_write(TCU_ST, tcu.a.strtab.pa, true);
    if (!e) e = tcu_write(TCU_CFG, 8, false);
    if (!e) e = tcu_write(TCU_CQ, tcu.a.cmdq.pa | TCU_QSHIFT, true);
    if (!e) e = tcu_write(TCU_EQ, tcu.a.evtq.pa | TCU_QSHIFT, true);
    if (!e) e = tcu_write(TCU_CP, 0, false);
    if (!e) e = tcu_write(TCU_CC, 0, false);
    if (!e) e = tcu_write(TCU_EP, 0, false);
    if (!e) e = tcu_write(TCU_EC, 0, false);
    if (!e) e = tcu_enable(TCU_CMD);
    if (!e) e = tcu_sync(0x04, 31);   /* CFGI_ALL */
    if (!e) e = tcu_sync(0x10, 0);    /* TLBI_NH_ALL */
    if (!e) e = tcu_enable(TCU_ON);   /* CMDQ|EVTQ|SMMUEN */
    if (!e) { tcu.enabled = true; e = tcu_evtq_drain(); }
    if (!e) e = tcu_identity();
    if (e) goto quarantine;
    tcu.a.authority = (struct plj110_mm_smmu_owner_authority){
        .context = &tcu, .enter = tcu_enter, .guard = tcu_guard,
        .leave = tcu_leave };
    cold_reservation = &tcu.a;
    *out = tcu.a;
    *regs = (struct plj110_mm_smmu_regs){
        .idr0 = tcu.id0, .idr1 = tcu.id1, .idr5 = tcu.id5,
        .cr0 = TCU_ON, .cr0ack = TCU_ON, .strtab_cfg = 8,
        .cmdq_prod = tcu.prod, .cmdq_cons = tcu.prod,
        .gerror = tcu_read(TCU_GE), .gerrorn = tcu_read(TCU_GEN),
        .strtab_base = tcu.a.strtab.pa,
        .cmdq_base = tcu.a.cmdq.pa | TCU_QSHIFT };
    tcu.opened = true;
    printf("PLJ110 SMMU DUAL GRANT: a0/b0 template abort cfg=8 epoch=%llu "
           "CR0/ACK=%x/%x GBPA=%x ready=0\n", (unsigned long long)epoch,
        tcu_read(TCU_CR0), tcu_read(TCU_ACK), tcu_read(TCU_GBPA));
    return 0;
quarantine:
    tcu.lost = true;
    printf("PLJ110 SMMU DUAL GRANT: failed errno=%d after TCU writes; "
           "quarantined this boot ready=0\n", e);
    return e;
release:
    tcu.dual = false; tcu.a.power_token = 0; tcu.a.epoch = 0;
    return e;
}

int plj110_mm_vdec_close(struct plj110_mm_smmu_owner *o)
{
    uint32_t a0 = 0;
    int e = 0;
    if (!o || o != tcu.owner || !tcu.opened || tcu.dual) return EINVAL;
    if (tcu.lost || o->fault) return EIO;
    /* No lease, or fully retired and released. */
    for (unsigned i = 0; i < 2; i++)
        if (o->leases[i].mapping || (o->leases[i].token && !o->leases[i].released))
            return EBUSY;
    e = tcu_evtq_drain();
    if (!e) e = tcu_enable(TCU_CMD | TCU_EVT); /* SMMUEN off */
    if (!e) e = tcu_evtq_drain();
    if (!e) e = tcu_enable(TCU_CMD);           /* EVTQEN off */
    if (!e) e = tcu_enable(0);                 /* CMDQEN off */
    if (!e) tcu.enabled = false;
    if (!e) e = tcu_write(TCU_ST, 0, true);
    if (!e) e = tcu_write(TCU_CFG, 0, false);
    if (!e) e = tcu_write(TCU_CQ, 0, true);
    if (!e) e = tcu_write(TCU_EQ, 0, true);
    if (!e) e = tcu_write(TCU_CP, 0, false);
    if (!e) e = tcu_write(TCU_CC, 0, false);
    if (!e) e = tcu_write(TCU_EP, 0, false);
    if (!e) e = tcu_write(TCU_EC, 0, false);
    if (!e) e = tcu_write(TCU_CR1, tcu.cr1, false); /* restore probe value */
    if (!e) e = tcu_write(TCU_CR2, tcu.cr2, false);
    if (!e) e = tcu_empty(); /* same criterion as before open */
    if (e) {
        tcu.lost = true;
        printf("PLJ110 SMMU: close failed errno=%d; window retained "
               "ready=0\n", e);
        return e;
    }
    /* Unpin the owner child before releasing the parent (exclusive-window
     * handover to camera/VCP depends on this step). */
    lck_mtx_lock(&mm_owner_lock);
    e = plj110_mm_power_unpin(tcu.a.power_token, &o->power_child,
                              PLJ110_MM_POWER_VDEC);
    if (!e) o->fault = ENXIO; /* owner tombstone: later guards all refuse */
    lck_mtx_unlock(&mm_owner_lock);
    if (e) return e;
    e = plj110_mm_power_release(&tcu.a.power_token, PLJ110_MM_POWER_VDEC, &a0);
    tcu.opened = false;
    printf("PLJ110 SMMU: codec window closed errno=%d; camera/VCP may "
           "acquire ready=0\n", e);
    return e;
}

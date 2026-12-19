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
    vm_offset_t io;
    uint32_t cr1, cr2, gbpa, id0, id1, id5, prod, held;
    bool used, lost, enabled;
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
static int tcu_write(unsigned off, uint64_t value, bool wide)
{
    int e = plj110_mm_vdec_stopped(tcu.a.power_token);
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
    static const unsigned widths[] = {32,36,40,42,44,48,48};
    for (unsigned i = 0; i < 3; i++) {
        vm_offset_t va = 0;
        if (kmem_alloc(kernel_map, &va, OWNER_PAGE, KMA_DATA | KMA_ZERO,
            VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) return ENOMEM;
        r[i]->va = va;
        r[i]->bytes = OWNER_PAGE;
        r[i]->pa = ptoa_64(pmap_find_phys(kernel_pmap, va));
        int e = owner_region(r[i], OWNER_PAGE);
        if (e) return e;
        if (r[i]->pa >= (UINT64_C(1) << widths[tcu.id5 & 7])) return ERANGE;
        for (unsigned j = 0; j < i; j++) if (r[j]->pa == r[i]->pa) return EFAULT;
    }
    /* Preserve disabled-bank abort vs incoming passthrough for other
     * masters. Never create a bypass or translated STE for protected b1. */
    uint64_t *ste = (uint64_t *)tcu.a.strtab.va;
    for (unsigned sid = 0; sid < 256; sid++) {
        bool abort = (tcu.gbpa & (1u << 20)) || sid == PLJ110_MM_SMMU_CODEC_SID || sid == 177;
        ste[8 * sid] = abort ? 1 : 9;
        if (!abort && (tcu.id1 & (1u << 27))) ste[8 * sid + 1] = UINT64_C(1) << 44;
    }
    for (unsigned i = 0; i < 3; i++) flush_dcache64(r[i]->pa, OWNER_PAGE, TRUE);
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
static int tcu_identity(void)
{
    int e = plj110_mm_vdec_stopped(tcu.a.power_token);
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
        epoch != tcu.a.epoch || cam) return ESTALE;
    if (op == PLJ110_MM_OWNER_ADOPT) {
        if (sid || asid || m || owner_namespace) return EACCES;
    } else {
        if (sid != PLJ110_MM_SMMU_CODEC_SID || asid != 2 || !owner_namespace) return EACCES;
        if (op == PLJ110_MM_OWNER_LEASE) {
            if (m) return EINVAL;
        } else if ((op != PLJ110_MM_OWNER_INSTALL && op != PLJ110_MM_OWNER_RETIRE) ||
            !m || m->query.sid != sid || m->context.request.epoch != epoch ||
            m->context.request.asid != asid) return EACCES;
    }
    return tcu_identity();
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

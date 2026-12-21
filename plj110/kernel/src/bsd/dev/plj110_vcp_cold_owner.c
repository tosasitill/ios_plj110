/* Cold-start VCP/MMUP bootstrap owner. See plj110_vcp_cold_owner.h for the
 * Android/LK evidence and the owned sequence. The reset-release SMC and
 * GPR publication are native bus code (plj110_vcp_bus.c); this owner supplies
 * the physical prerequisites the bus cannot prove for itself: MM power
 * parent, exclusive singleton ownership, residency classification,
 * RESET_SET before release, and the guard/halt/retired callbacks. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <pexpert/device_tree.h>
#include "plj110_vcp_bus.h"
#include "plj110_vcp_handoff.h"
#include "plj110_mm_power.h"
#include "plj110_vcp_cold_owner.h"

extern int plj110_early_is(void);
extern int plj110_arg(const char *, int);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern void IOSleep(unsigned int);

/* Register classes follow plj110_vcp_probe.c (proven access): HWV is AP/AO;
 * cfg/mbox are read only while HWV proves MM_INFRA ON and idle. Early
 * ml_io_map windows are boot-permanent and never unmapped (boots 494/495). */
#define MM_INFRA_BITS ((1u << 31) | (1u << 29))
#define MM_SMMU_BACKUP_BIT (1u << 3)
#define VCP_SMC_CONTROL 0xc200052cu
#define VCP_OP_RESET_SET 2u
#define MMUP_OP_RESET_SET 5u

LCK_GRP_DECLARE(vcp_boot_group, "plj110-vcp-boot");
LCK_MTX_DECLARE(vcp_boot_lock, &vcp_boot_group);

static struct {
    uint32_t state, residency, last_errno;
    uint32_t halt_sample[2], gpr[2][3], mbox_ready;
    uint64_t power_token, epoch;
    struct plj110_vcp_bus *bus;
    struct plj110_vcp_handoff layout;
    int have_layout;
    struct plj110_vcp_shm_region shared, logger;
    int retiring, bound, hfrp_reserved, hfrp_published;
    /* Resources the integrator installed against our epoch. The ledger is
     * deliberately explicit: resources_retired only returns 0 when the
     * integrator has reported every installed extent retired through
     * plj110_vcp_boot_resources_retired(), or when nothing was ever bound. */
    int resources_installed, resources_retired;
    vm_offset_t cfg_map[2];
} boot;

static uint32_t rd(vm_offset_t map, uint32_t off)
{
    uint32_t v = *(volatile uint32_t *)(map + off);
    __asm__ volatile("dmb oshld" : : : "memory");
    return v;
}
static int core_halted(uint32_t a, uint32_t z, unsigned twohart)
{
    uint32_t need = twohart ? 7u : 3u;
    return (a & (need | 16u)) == need && (z & (need | 16u)) == need;
}
static int core_running(uint32_t a, uint32_t z, unsigned twohart)
{
    uint32_t halt = twohart ? 6u : 2u;
    return !(a & halt) && !(z & halt);
}
static int mm_infra_on(void)
{
    vm_offset_t m = ml_io_map(0x31c00000, 0x22000);
    uint32_t ack[2], sta[2], backup[2];
    if (!m) return 0;
    ack[0] = rd(m, 0x12900); sta[0] = rd(m, 0x1131c); backup[0] = rd(m, 0x1135c);
    __asm__ volatile("dsb sy" : : : "memory");
    ack[1] = rd(m, 0x12900); sta[1] = rd(m, 0x1131c); backup[1] = rd(m, 0x1135c);
    return !((ack[0] ^ ack[1]) & MM_INFRA_BITS) &&
        !((sta[0] | sta[1]) & MM_INFRA_BITS) &&
        (ack[0] & MM_INFRA_BITS) == MM_INFRA_BITS &&
        !((backup[0] | backup[1]) & MM_SMMU_BACKUP_BIT);
}
static int copy_layout(void)
{
    DTEntry chosen; const void *p = NULL; unsigned int bytes = 0;
    if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "plj110-vcp-handoff", &p, &bytes) != kSuccess ||
        !p || bytes != sizeof(boot.layout)) return ENXIO;
    memcpy(&boot.layout, p, sizeof(boot.layout));
    return plj110_vcp_handoff_valid(&boot.layout) ? 0 : ENXIO;
}
static vm_offset_t cfg_map(unsigned core)
{
    if (!boot.cfg_map[core])
        boot.cfg_map[core] = ml_io_map(boot.layout.cfg_base[core], 0x1000);
    return boot.cfg_map[core];
}
/* Read-only residency classification. Caller holds vcp_boot_lock and the
 * MM power parent. Never writes a register. */
static void classify(void)
{
    boot.residency = PLJ110_VCP_RESIDENCY_UNKNOWN;
    if (!boot.have_layout || !mm_infra_on()) return;
    uint32_t halt[2][2];
    for (unsigned core = 0; core < 2; core++) {
        vm_offset_t m = cfg_map(core);
        if (!m) return;
        halt[core][0] = rd(m, 0x70);
        for (unsigned i = 0; i < 3; i++) boot.gpr[core][i] = rd(m, 0x44 + i * 4);
        __asm__ volatile("dsb sy" : : : "memory");
        halt[core][1] = rd(m, 0x70);
        boot.halt_sample[core] = halt[core][0];
        if (halt[core][0] == 0xffffffffu || halt[core][1] == 0xffffffffu) return;
    }
    boot.mbox_ready = 0;
    for (unsigned i = 0; i < PLJ110_VCP_MBOX_COUNT; i++) {
        vm_offset_t m = ml_io_map(boot.layout.mbox[i].base, 0x200);
        if (m && (rd(m, 0x10c) & (1u << 7))) boot.mbox_ready |= 1u << i;
    }
    if (core_halted(halt[0][0], halt[0][1], boot.layout.twohart[0]) &&
        core_halted(halt[1][0], halt[1][1], boot.layout.twohart[1]))
        boot.residency = PLJ110_VCP_RESIDENCY_HALTED;
    else if (core_running(halt[0][0], halt[0][1], boot.layout.twohart[0]) ||
             core_running(halt[1][0], halt[1][1], boot.layout.twohart[1]))
        boot.residency = PLJ110_VCP_RESIDENCY_RUNNING;
    else
        boot.residency = PLJ110_VCP_RESIDENCY_INDETERMINATE;
}
static uint64_t vcp_smc(uint64_t op)
{
    register uint64_t x0 __asm__("x0") = VCP_SMC_CONTROL;
    register uint64_t x1 __asm__("x1") = op;
    register uint64_t x2 __asm__("x2") = 1, x3 __asm__("x3") = 0;
    register uint64_t x4 __asm__("x4") = 0, x5 __asm__("x5") = 0;
    register uint64_t x6 __asm__("x6") = 0, x7 __asm__("x7") = 0;
    __asm__ volatile("dsb sy; smc #0; dsb sy; isb"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4),
          "+r"(x5), "+r"(x6), "+r"(x7) : : "memory");
    return x0;
}
/* Android driver-init order (vcp_helper.c init): RESET_SET core0 (op2),
 * then core1 (op5), arg2=1. Bounded halt verification via cfg+70. */
static int assert_reset(void)
{
    if (!boot.have_layout || !mm_infra_on()) return ENXIO;
    uint64_t a0 = vcp_smc(VCP_OP_RESET_SET);
    if ((uint32_t)a0) return EIO;
    a0 = vcp_smc(MMUP_OP_RESET_SET);
    if ((uint32_t)a0) return EIO;
    for (unsigned tries = 0; tries < 100; tries++) {
        int halted = 1;
        for (unsigned core = 0; core < 2 && halted; core++) {
            vm_offset_t m = cfg_map(core);
            if (!m) return ENXIO;
            uint32_t a = rd(m, 0x70);
            __asm__ volatile("dsb sy" : : : "memory");
            uint32_t z = rd(m, 0x70);
            halted = core_halted(a, z, boot.layout.twohart[core]);
        }
        if (halted) { boot.residency = PLJ110_VCP_RESIDENCY_HALTED; return 0; }
        IOSleep(1);
    }
    return ETIMEDOUT;
}

/* guard: proves, for this cold session, exclusive ownership (singleton
 * latch + bus singleton), the live MM power parent, a classified
 * residency that was halted before release, and that the bound
 * shared/logger extents are exactly the ones the integrator published.
 * Runs under bus_lock; must not wait or reenter the bus. */
static int boot_guard(void *cookie, uint64_t epoch, uint32_t phase)
{
    (void)cookie; (void)phase;
    if (epoch != boot.epoch || !boot.power_token) return EINVAL;
    if (boot.state == PLJ110_VCP_BOOT_UNAVAILABLE) return ENXIO;
    if (boot.residency != PLJ110_VCP_RESIDENCY_HALTED &&
        boot.state != PLJ110_VCP_BOOT_RUNNING) return ENXIO;
    return plj110_mm_power_validate(boot.power_token, PLJ110_MM_POWER_VCP);
}
/* halt_and_drain: assert RESET_SET on both cores (the evidenced Android
 * stop primitive) and verify cfg+70 halted. Upper-layer DMA/worker drain
 * is the integrator's half, reported through the resources ledger; the
 * bus additionally samples cfg+70 itself before releasing anything. */
static int boot_halt_and_drain(void *cookie, uint64_t epoch)
{
    (void)cookie;
    if (epoch != boot.epoch) return EINVAL;
    int e = assert_reset();
    if (!e && boot.state == PLJ110_VCP_BOOT_RUNNING)
        boot.state = PLJ110_VCP_BOOT_RESERVED;
    return e;
}
static int boot_resources_retired(void *cookie, uint64_t epoch)
{
    (void)cookie;
    if (epoch != boot.epoch) return EINVAL;
    if (!boot.resources_installed) return 0;
    return boot.resources_retired ? 0 : EBUSY;
}

void plj110_vcp_boot_init(void)
{
    if (!plj110_early_is()) return;
    /* Defer early-boot VCP MM power acquire by default: booting MMUP/VCP0 at
     * ~0.3 s (inside UFS init) hits HWCCF IRQ vote timeout (err 19) and
     * asserts MMUP, wedging MM_2 bit 3 for Camera. The integrator thread
     * calls plj110_vcp_boot_init_late() after root publication instead.
     * Opt in to the old early path with plj110_vcp_boot_early=1. */
    if (plj110_arg("plj110_vcp_boot_early", 0) != 1) {
        printf("PLJ110 VCP BOOT: deferred to late integrator (early acquire wedges MM_2)\n");
        return;
    }
    plj110_vcp_boot_init_late();
}
void plj110_vcp_boot_init_late(void)
{
    if (!plj110_early_is()) return;
    lck_mtx_lock(&vcp_boot_lock);
    if (boot.state != PLJ110_VCP_BOOT_UNINIT) { lck_mtx_unlock(&vcp_boot_lock); return; }
    uint32_t smc_a0 = 0;
    int e = plj110_mm_power_acquire(PLJ110_MM_POWER_VCP, &boot.power_token, &smc_a0);
    if (e) {
        boot.state = PLJ110_VCP_BOOT_UNAVAILABLE; boot.last_errno = (uint32_t)e;
        printf("PLJ110 VCP BOOT: MM power acquire failed errno=%d; unavailable\n", e);
        lck_mtx_unlock(&vcp_boot_lock);
        return;
    }
    boot.have_layout = copy_layout() == 0;
    classify();
    boot.state = PLJ110_VCP_BOOT_CLASSIFIED;
    printf("PLJ110 VCP BOOT: residency=%u halt=%x/%x gpr0=%x,%x,%x gpr1=%x,%x,%x "
           "mbox_ready=%x handoff=%d (firmware presence proven only by READY)\n",
        boot.residency, boot.halt_sample[0], boot.halt_sample[1],
        boot.gpr[0][0], boot.gpr[0][1], boot.gpr[0][2],
        boot.gpr[1][0], boot.gpr[1][1], boot.gpr[1][2],
        boot.mbox_ready, boot.have_layout);
    lck_mtx_unlock(&vcp_boot_lock);
}
int plj110_vcp_boot_halt(void)
{
    lck_mtx_lock(&vcp_boot_lock);
    if (boot.state != PLJ110_VCP_BOOT_CLASSIFIED &&
        boot.state != PLJ110_VCP_BOOT_RESERVED) {
        lck_mtx_unlock(&vcp_boot_lock);
        return ENXIO;
    }
    int e = assert_reset();
    if (!e) {
        classify();
        if (boot.residency != PLJ110_VCP_RESIDENCY_HALTED) e = EBUSY;
    }
    printf("PLJ110 VCP BOOT: halt errno=%d residency=%u halt=%x/%x\n",
        e, boot.residency, boot.halt_sample[0], boot.halt_sample[1]);
    lck_mtx_unlock(&vcp_boot_lock);
    return e;
}
int plj110_vcp_boot_create(void)
{
    lck_mtx_lock(&vcp_boot_lock);
    if (boot.state == PLJ110_VCP_BOOT_RESERVED || boot.state == PLJ110_VCP_BOOT_RUNNING) {
        lck_mtx_unlock(&vcp_boot_lock);
        return EBUSY;
    }
    if (boot.state != PLJ110_VCP_BOOT_CLASSIFIED) {
        lck_mtx_unlock(&vcp_boot_lock);
        return ENXIO;
    }
    struct plj110_vcp_bus_owner owner = {
        .cookie = NULL,
        .power_token = boot.power_token,
        .guard = boot_guard,
        .halt_and_drain = boot_halt_and_drain,
        .resources_retired = boot_resources_retired,
    };
    int e = plj110_vcp_bus_create(&owner, &boot.bus);
    if (!e || boot.bus) {
        struct plj110_vcp_bus_status st;
        if (boot.bus && plj110_vcp_bus_get_status(boot.bus, &st) == 0)
            boot.epoch = st.epoch;
    }
    if (e) {
        boot.state = PLJ110_VCP_BOOT_UNAVAILABLE; boot.last_errno = (uint32_t)e;
        printf("PLJ110 VCP BOOT: bus_create failed errno=%d; unavailable\n", e);
    } else {
        boot.state = PLJ110_VCP_BOOT_RESERVED;
        printf("PLJ110 VCP BOOT: bus reserved epoch=%llu\n",
            (unsigned long long)boot.epoch);
    }
    lck_mtx_unlock(&vcp_boot_lock);
    return e;
}
/* No takeover of a running MMUP. Serialize reservation against boot_start.
 * The SMMU authority must separately guard every mapping transaction. */
int plj110_vcp_hfrp_begin(uint64_t epoch, uint64_t power_token)
{
    lck_mtx_lock(&vcp_boot_lock);
    int e = !epoch || !power_token || epoch != boot.epoch ||
        power_token != boot.power_token ? ESTALE :
        boot.state != PLJ110_VCP_BOOT_RESERVED || !boot.bus ||
        boot.bound || boot.hfrp_reserved ? EBUSY :
        plj110_mm_power_validate(power_token, PLJ110_MM_POWER_VCP);
    if (!e) {
        classify();
        if (boot.residency != PLJ110_VCP_RESIDENCY_HALTED) e = EBUSY;
    }
    if (!e) {
        boot.hfrp_reserved = 1;
        boot.resources_installed = 1;
        boot.resources_retired = 0;
    }
    lck_mtx_unlock(&vcp_boot_lock);
    return e;
}
int plj110_vcp_hfrp_commit(uint64_t epoch, const struct plj110_vcp_shm_region *shared,
    const struct plj110_vcp_shm_region *logger)
{
    if (!shared || !logger || !shared->bytes || !logger->bytes) return EINVAL;
    lck_mtx_lock(&vcp_boot_lock);
    int e = epoch != boot.epoch ? ESTALE :
        boot.state != PLJ110_VCP_BOOT_RESERVED || !boot.hfrp_reserved ||
        boot.hfrp_published || boot.resources_retired ? EBUSY :
        plj110_mm_power_validate(boot.power_token, PLJ110_MM_POWER_VCP);
    if (!e) {
        boot.shared = *shared;
        boot.logger = *logger;
        boot.hfrp_published = 1;
    }
    lck_mtx_unlock(&vcp_boot_lock);
    return e;
}

int plj110_vcp_boot_start(const struct plj110_vcp_shm_region *shared,
                      const struct plj110_vcp_shm_region *logger,
                      uint32_t timeout_ms)
{
    if (!shared || !logger) return EINVAL;
    lck_mtx_lock(&vcp_boot_lock);
    if (boot.state != PLJ110_VCP_BOOT_RESERVED || !boot.bus) {
        lck_mtx_unlock(&vcp_boot_lock);
        return ENXIO;
    }
    if (boot.retiring || !boot.hfrp_published || boot.resources_retired || boot.bound ||
        shared->iova != boot.shared.iova || shared->bytes != boot.shared.bytes ||
        logger->iova != boot.logger.iova || logger->bytes != boot.logger.bytes) {
        lck_mtx_unlock(&vcp_boot_lock);
        return ESTALE;
    }
    /* Cold sequence: assert reset first (Android init), so release below
     * is a genuine cold start whether LK left the cores running or
     * halted. Firmware was loaded by LK/secure side or not at all; the
     * READY handshake in bus_start is the presence proof. */
    int e = assert_reset();
    if (!e) e = plj110_vcp_bus_bind(boot.bus, boot.epoch, &boot.shared, &boot.logger);
    if (!e) boot.bound = 1;
    if (!e) e = plj110_vcp_bus_start(boot.bus, timeout_ms ? timeout_ms : 3000);
    if (e) {
        /* Stop while the power guard is still valid. Never infer a DMA
         * fence from reset or from an absent READY. No session exists yet. */
        struct plj110_vcp_bus_status st = {0};
        int status = plj110_vcp_bus_get_status(boot.bus, &st);
        int stop = (status || st.released_bitmap) ? plj110_vcp_bus_stop(boot.bus) : 0;
        boot.state = PLJ110_VCP_BOOT_UNAVAILABLE;
        boot.last_errno = (uint32_t)e;
        printf("PLJ110 VCP BOOT: start errno=%d status=%d phase=%u released=%x "
               "ready=%x smc_a0=%llx/%llx stop=%d bound=%d ready_codec=0\n",
               e, status, st.phase, st.released_bitmap, st.ready_bitmap,
               (unsigned long long)st.reset_smc_a0[0],
               (unsigned long long)st.reset_smc_a0[1], stop, boot.bound);
    } else {
        boot.state = PLJ110_VCP_BOOT_RUNNING;
        printf("PLJ110 VCP BOOT: both cores READY, transport RUNNING epoch=%llu "
               "(codec READY still requires QUERY_CAP + real decode)\n",
            (unsigned long long)boot.epoch);
    }
    lck_mtx_unlock(&vcp_boot_lock);
    return e;
}
/* Integrator reports every epoch-dependent extent retired (after bus
 * stop/drain). Only then may resources_retired return 0. */
/* Serialize rollback against bind/start. Bound resources stay pinned
 * until there is a physical codec drain authority in addition to VCP halt. */
int plj110_vcp_boot_begin_retire(uint64_t epoch)
{
    lck_mtx_lock(&vcp_boot_lock);
    int e = !epoch || epoch != boot.epoch ? ESTALE :
        !boot.hfrp_reserved || boot.bound || boot.retiring || boot.resources_retired ||
        boot.state == PLJ110_VCP_BOOT_RUNNING ? EBUSY :
        plj110_mm_power_validate(boot.power_token, PLJ110_MM_POWER_VCP);
    if (!e) {
        classify();
        if (boot.residency != PLJ110_VCP_RESIDENCY_HALTED) e = EBUSY;
        else boot.retiring = 1;
    }
    lck_mtx_unlock(&vcp_boot_lock);
    return e;
}
int plj110_vcp_boot_resources_retired(void)
{
    lck_mtx_lock(&vcp_boot_lock);
    if (!boot.retiring || boot.bound || boot.resources_retired) {
        lck_mtx_unlock(&vcp_boot_lock);
        return EBUSY;
    }
    boot.resources_retired = 1;
    lck_mtx_unlock(&vcp_boot_lock);
    return 0;
}
struct plj110_vcp_bus *plj110_vcp_boot_bus(void)
{
    return boot.state == PLJ110_VCP_BOOT_RUNNING ? boot.bus : NULL;
}
uint64_t plj110_vcp_boot_epoch(void) { return boot.epoch; }
uint64_t plj110_vcp_boot_power_token(void) { return boot.power_token; }
void plj110_vcp_boot_get_status(struct plj110_vcp_boot_status *out)
{
    if (!out) return;
    lck_mtx_lock(&vcp_boot_lock);
    memset(out, 0, sizeof(*out));
    out->state = boot.state; out->residency = boot.residency;
    out->last_errno = boot.last_errno; out->epoch = boot.epoch;
    for (unsigned core = 0; core < 2; core++) {
        out->halt_sample[core] = boot.halt_sample[core];
        for (unsigned i = 0; i < 3; i++) out->gpr[core][i] = boot.gpr[core][i];
    }
    lck_mtx_unlock(&vcp_boot_lock);
}

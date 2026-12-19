/* Shared MT6993 MMINFRA reference authority.
 * Live DT mminfra-type0-pwr=MM_2, voter55/bit3; mminfra_ctrl() and
 * mtk_smi_mt6993_disp_resource_ctrl() both use this MM_2 reference.
 * hwccf_api.c v1: MMUP dummy read, STA idle, AP SET/CLR + EN readback,
 * global EN on take, STA idle on both take/drop (DONE is NOT polled).
 * The old smmu_secure PM_GET SMC c2000514/803 is unsupported in log350.
 * Only our added AP BACKUP1 bit3 is removed; inherited AP/other-XPU votes
 * remain intact. This powers MM; it grants no SMMU table/queue ownership. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <mach/clock_types.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <kern/cpu_data.h>
#include <pexpert/pexpert.h>
#include "plj110_mm_power.h"
extern int plj110_early_is(void);
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern boolean_t pmap_valid_page(ppnum_t);
extern ppnum_t pmap_find_phys(pmap_t, addr64_t);
LCK_GRP_DECLARE(mm_power_group, "plj110-mm-power");
LCK_MTX_DECLARE(mm_power_lock, &mm_power_group);
#define MM_POWER_PARENTS 32u
#define MM_POWER_CHILDREN 256u
#define MM_INFRA_BITS ((1u << 31) | (1u << 29))
#define MM_POWER_BIT (1u << 3)
#define MM_POWER_SET 0x20724u
#define MM_POWER_CLR 0x20728u
#define MM_POWER_EN 0x2072cu
#define MM_POWER_GLOBAL 0x11358u
#define MM_POWER_STA 0x1135cu
#define MM_POWER_DONE 0x1136cu
#define MM_POWER_ALL_STA 0x13704u
#define MM_POWER_FSM 0x10000u
#define MM_POWER_REG_EN6 0x152cu
#define MM_POWER_INT_STATUS 0x50u
#define MM_POWER_INT_BACKUP1_TIMEOUT (1u << 5)
#define MM_POWER_VOTE_IRQ_HIS_POINTER 0x124ccu
#define MM_POWER_VOTE_IRQ_HIS_ADDR 0x124d0u
#define MM_POWER_VOTE_IRQ_HIS_DATA 0x12508u
#define MM_POWER_VOTE_IRQ_HIS_SLOTS 14u
#define MM_POWER_ACK 0xa8u
#define MM_POWER_ACK_MASK 0xc0000000u
#define MM_IRQ_PREPARE_TIMEOUT_US 10000u
#define MM_IRQ_VOTE_TIMEOUT_US 1250u
#define MM_IRQ_DONE_TIMEOUT_US 10000u
#define MM_IRQ_GLOBAL_MAX_RETRIES 10000u

/* Android rv_v2 vcp_helper.c + mmup.c + vcp_logger.c boot parameters. */
#define VCP_SIP_CONTROL 0xc200052cu
#define VCP_OP_RESET_SET 2u
#define VCP_OP_RESET_RELEASE 3u
#define MMUP_OP_RESET_SET 5u
#define MMUP_OP_RESET_RELEASE 6u
#define VCP_DRAM_RESV_ADDR_OFF 0x44u
#define VCP_DRAM_RESV_SIZE_OFF 0x48u
#define VCP_DRAM_RESV_LOGGER_OFF 0x4cu
#define VCP_CORE_STATUS_OFF 0x70u
#define VCP_CORE_MON_PC_OFF 0x80u
#define VCP_CORE_RSTN_CLR_OFF 0x00u
/* READY pin layout from live.dts send/recv tables + mbox_setup_pin_table()
 * (rv_v2 vcp_helper.c:2781 / mmup.c:268, is64d=1). Send pins of the same
 * mbox are laid out BEFORE recv pins: vcp mbox2 (0x31ba0000) sends
 * 0x16(6),0x02(2),0x03(3),0x20(2) -> recv 0x05 IPI_IN_VCP_READY_0 gets
 * pin 7, slot offset 14 (byte 0x38); mmup mbox1 (0x31bc0000) sends
 * 0x1e(6),0x14(2),0x15(3),0x17(2) -> recv 0x1a IPI_IN_VCP_READY_1 also
 * pin 7 / byte 0x38. Confirmed on device: log 369 clr_irq_reg=0x80 after
 * MMUP started (the old pin-0 assumption ignored the send pins). Status is
 * clr_irq_reg (+0x10c), cleared by writing the same bit. */
#define VCP_MBOX_READY_MSG_OFF 0x38u
#define VCP_MBOX_CLR_OFF 0x10cu
#define VCP_MBOX_READY_BIT (1u << 7)
#define VCP_READY_TIMEOUT_MS 3000u
#define VCP_MEM_TOTAL_SIZE 0x20e000u
#define VCP_MEM_ALLOC_BYTES ((VCP_MEM_TOTAL_SIZE + PAGE_MASK) & ~(vm_size_t)PAGE_MASK)
#define VCP_MEM_LOGGER_OFFSET 0x08d000u
#define VCP_MEM_LOGGER_SIZE 0x180000u
#define VCP_MEM_WIN_BASE 0x140000000ULL /* mm_hfrp / MMUP & VCP remap window [0x140000000, 0x1c0000000) */
#define VCP_MEM_WIN_END  0x1c0000000ULL
#define VCP_MEM_REMAP_BLOCK 0x08000000ULL /* 128 MiB remap granularity */
/* Keep in sync with plj110/shim/plj110_ram_ranges.h: shim-reserved, never in the XNU map. */
#define PLJ110_VCP_DRAM_LO 0x15FC00000ULL
#define PLJ110_VCP_DRAM_HI 0x160000000ULL
#define VCP_PLT_LOG_ENABLE 0x504C5402u
#define VCP_DRAM_LOG_BUF_LEN 0x100000u
#define VCP_PACK_IOVA(addr) ((uint32_t)(((addr) & 0xffffffffull) | (((addr) >> 32) & 0xfull)))

struct vcp_log_ctrl {
    uint32_t base, size, enable, info_ofs, buff_ofs, buff_size;
};
struct vcp_log_buf_info {
    uint32_t r_pos, w_pos;
};

static struct { uint64_t token; uint32_t client, children; } parents[MM_POWER_PARENTS];
static struct { uint64_t token, parent; } children[MM_POWER_CHILDREN];
static uint64_t next_token = 1;
static vm_offset_t hwv, mmup, power_ack, vcp_cfg_core0, vcp_cfg_core1, vcp_mbox2, mmup_mbox4;
static vm_offset_t vcp_diag_pwr, vcp_diag_clk, vcp_diag_slp, vcp_diag_sec, vcp_diag_ap, vcp_diag_sram;
static vm_offset_t vcp_diag_intc1, vcp_diag_busdbg;
static vm_offset_t vcp_mem_va;
static uint64_t vcp_mem_pa;
static bool power_fault, vote_owned, vote_held;
/* MMUP (core1) and VCP (core0) boot latches are separate: MMUP services
 * HWCCF votes, core0 is the VCP client core. A core0 READY timeout must
 * not poison MM power/camera (2026-12-17 log: stage=6, mmup READY ok,
 * core0 timeout, camera then got EIO from the shared latch). */
static bool mmup_booted, mmup_fault, core0_booted, core0_fault;
static uint32_t holders;
struct vcp_core_snap {
    uint32_t status, pc, lr, sp, pc_latch, lr_latch, sp_latch, wptr, sys, rstn_clr, rstn_set;
};
struct mm_irq_timeout {
    unsigned offset;
    uint32_t value;
};

static uint32_t mm_read(vm_offset_t base, unsigned off)
{
    uint32_t value = *(volatile uint32_t *)(base + off);
    __asm__ volatile("dsb sy" : : : "memory");
    return value;
}
static void mm_write_reg(vm_offset_t base, unsigned off, uint32_t value)
{
    *(volatile uint32_t *)(base + off) = value;
    __asm__ volatile("dsb sy" : : : "memory");
}
static void mm_write(unsigned off, uint32_t value)
{
    mm_write_reg(hwv, off, value);
}
static int mm_wait(vm_offset_t base, unsigned off, uint32_t mask,
                   uint32_t target, unsigned count, unsigned step_us)
{
    for (unsigned n = 0; n <= count; n++) {
        if ((mm_read(base, off) & mask) == target) return 0;
        if (n != count) delay(step_us);
    }
    return ETIMEDOUT;
}
/* MM SMMU power domains (clk-mt6993-pd.c + mtk-pd-chk-mt6993.c). */
#define MM_DOM_SET0 0x20700u /* CLR +4, EN +8 */
#define MM_DOM_GLOBAL0 0x11318u
#define MM_DOM_STA0 0x1131cu
#define MM_DOM_ACK0 0x12900u
#define MM_DOM_SET1 0x2070cu
#define MM_DOM_GLOBAL1 0x11330u
#define MM_DOM_STA1 0x11334u
#define MM_DOM_ACK1 0x12904u
#define MM_DOM_INFRA1 (1u << 30)
#define MM_DOM_INFRA2 (1u << 0)
#define MM_DOM_ACK0_ALL ((1u << 31) | (1u << 30) | (1u << 29))
static const unsigned mm_dom_pmack[4] = { 0xa4, 0x9c, 0xa0, 0xa8 }; /* AO, INFRA0, INFRA1, INFRA2 */
static uint32_t smmu_refs, smmu_owned0, smmu_owned1;
static bool smmu_fault;
static bool mm_smmu_domains_on(uint32_t v[6])
{
    uint32_t t[6];
    if (!v) v = t;
    if (!hwv || !power_ack) return false;
    for (unsigned pass = 0; pass < 2; pass++) {
        for (unsigned i = 0; i < 4; i++) v[i] = mm_read(power_ack, mm_dom_pmack[i]);
        v[4] = mm_read(hwv, MM_DOM_ACK0);
        v[5] = mm_read(hwv, MM_DOM_ACK1);
        for (unsigned i = 0; i < 4; i++)
            if ((v[i] & MM_POWER_ACK_MASK) != MM_POWER_ACK_MASK) return false;
        if ((v[4] & MM_DOM_ACK0_ALL) != MM_DOM_ACK0_ALL || !(v[5] & MM_DOM_INFRA2)) return false;
    }
    return true;
}
bool plj110_mm_power_smmu_live(void)
{
    return vote_held && !power_fault && mm_smmu_domains_on(NULL);
}
/* live DT mminfra-debug: mmpc-src-ctrl-v2 base 31b51000, fsm/hw per
 * resource (DDRSRC, EMI, BUSPLL, INFRA, CK26M, PMIC, VCORE, +2), and
 * mm-proc-mtcmos 1c00d04c bit31. Android mminfra_power_mon reads the same
 * words. AO/MMPC pages only; observation, never a gate or a write. */
static const unsigned mmpc_src_fsm[9] = {0x18,0x38,0x58,0x78,0x98,0xb8,0xd8,0x1d8,0x1f8};
static const unsigned mmpc_src_hw[9] = {0x1c,0x3c,0x5c,0x7c,0x9c,0xbc,0xdc,0x1dc,0x1fc};
static void mm_mmpc_src_dump(const char *tag)
{
    static vm_offset_t src, proc;
    uint32_t f[9], h[9];
    if (!src) src = ml_io_map(0x31b51000, 0x1000);
    if (!proc) proc = ml_io_map(0x1c00d000, 0x1000);
    if (!src || !proc) return;
    for (unsigned i = 0; i < 9; i++) { f[i] = mm_read(src, mmpc_src_fsm[i]); h[i] = mm_read(src, mmpc_src_hw[i]); }
    printf("PLJ110 MM SRC %s: fsm=%x/%x/%x/%x/%x/%x/%x/%x/%x hw=%x/%x/%x/%x/%x/%x/%x/%x/%x mm_proc=%x\n",
        tag, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8],
        h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], mm_read(proc, 0x4c));
}
void plj110_mm_power_smmu_dump(const char *tag)
{
    uint32_t v[6] = {0};
    bool on = mm_smmu_domains_on(v);
    mm_mmpc_src_dump(tag);
    printf("PLJ110 MM SMMU POWER %s: on=%u ao=%x infra0=%x infra1=%x infra2=%x ack0=%x ack1=%x "
        "mm2_en=%x mm2_sta=%x ap_en0=%x ap_en1=%x refs=%u owned=%x/%x held=%u fault=%u/%u\n",
        tag, on, v[0], v[1], v[2], v[3], v[4], v[5],
        hwv ? mm_read(hwv, MM_POWER_EN) : 0, hwv ? mm_read(hwv, MM_POWER_STA) : 0,
        hwv ? mm_read(hwv, MM_DOM_SET0 + 8) : 0, hwv ? mm_read(hwv, MM_DOM_SET1 + 8) : 0,
        smmu_refs, smmu_owned0, smmu_owned1, vote_held, power_fault, smmu_fault);
}
static uint64_t vcp_smc(uint32_t op, uint32_t val)
{
    register uint64_t x0 __asm__("x0") = VCP_SIP_CONTROL;
    register uint64_t x1 __asm__("x1") = op;
    register uint64_t x2 __asm__("x2") = val;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x4 __asm__("x4") = 0;
    register uint64_t x5 __asm__("x5") = 0;
    register uint64_t x6 __asm__("x6") = 0;
    register uint64_t x7 __asm__("x7") = 0;
    __asm__ volatile("dsb sy\nsmc #0\ndsb sy\nisb"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
          "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
        : : "memory", "cc", "x8", "x9", "x10", "x11",
            "x12", "x13", "x14", "x15", "x16", "x17");
    return x0;
}
/* Runs by default in mmup_boot_ensure (plj110_mmup_smmu_init=0 opts out).
 * Android arm-smmu-v3.c smmu_hw_sec_init(): MTK_IOMMU_SECURE_CONTROL
 * (0xC2000514) cmd INIT(0), MM_SMMU, sec bit 11. ATF 0x33c54->0x47c9c builds
 * the secure STEs whose stage-2 table (domain 1) holds the MMUP loader map at
 * IOVA 0x1_06c00000; MMUP stage0 (mmup.dis 0x370-0x3bc) copies its 0x46c00
 * byte main image from IOVA 0x1_06c39000 before running. */
#define MM_SMMU_SIP_CONTROL 0xc2000514u
#define MM_SMMU_SECURE_INIT_ARG 0x800u
static uint64_t mm_smmu_smc(uint32_t arg)
{
    register uint64_t x0 __asm__("x0") = MM_SMMU_SIP_CONTROL;
    register uint64_t x1 __asm__("x1") = arg;
    register uint64_t x2 __asm__("x2") = 0;
    register uint64_t x3 __asm__("x3") = 0;
    register uint64_t x4 __asm__("x4") = 0;
    register uint64_t x5 __asm__("x5") = 0;
    register uint64_t x6 __asm__("x6") = 0;
    register uint64_t x7 __asm__("x7") = 0;
    __asm__ volatile("dsb sy\nsmc #0\ndsb sy\nisb"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
          "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
        : : "memory", "cc", "x8", "x9", "x10", "x11",
            "x12", "x13", "x14", "x15", "x16", "x17");
    return x0;
}
/* NS-readable HWCCF/MM_2 voter state that ATF's PM_GET (voter55 bit3) moves. */
static void mm_smmu_hwv_snap(const char *tag)
{
    printf("PLJ110 MM VCP SMMU HWV %s: en=%x glob=%x sta=%x done=%x set/clr=%x/%x int=%x fsm=%x all=%x ack=%x infra=%x\n",
        tag, mm_read(hwv, MM_POWER_EN), mm_read(hwv, MM_POWER_GLOBAL),
        mm_read(hwv, MM_POWER_STA), mm_read(hwv, MM_POWER_DONE),
        mm_read(hwv, MM_POWER_SET), mm_read(hwv, MM_POWER_CLR),
        mm_read(hwv, MM_POWER_INT_STATUS), mm_read(hwv, MM_POWER_FSM),
        mm_read(hwv, MM_POWER_ALL_STA), mm_read(power_ack, MM_POWER_ACK),
        mm_read(hwv, 0x12900));
}
/* NS MM SMMU (0x30800000) state + no-op GBPA.UPDATE handshake (rewrite the
 * same GBPA value with UPDATE=bit31, time until hardware clears it). With
 * SMMUEN=0 this changes nothing; it only shows whether the SMMU core processes
 * register updates at all. Secure-bank words (+0x80xx) are read for info. */
static void mm_smmu_ns_probe(const char *tag)
{
    static vm_offset_t nsm;
    uint32_t gbpa, after = 0, cr0, ack, i;
    uint64_t t0, ns = 0;
    if (!nsm) nsm = ml_io_map(0x30800000, 0x20000);
    if (!nsm) { printf("PLJ110 MM VCP SMMU NS %s: map failed\n", tag); return; }
    if (!mm_smmu_domains_on(NULL)) { plj110_mm_power_smmu_dump(tag); return; }
    cr0 = mm_read(nsm, 0x20); ack = mm_read(nsm, 0x24);
    printf("PLJ110 MM VCP SMMU NS %s: cr0=%x ack=%x gbpa=%x irq=%x/%x gerr=%x/%x s_idr0=%x s_cr0=%x s_ack=%x s_init=%x s_gbpa=%x\n",
        tag, cr0, ack, mm_read(nsm, 0x44), mm_read(nsm, 0x50), mm_read(nsm, 0x54),
        mm_read(nsm, 0x60), mm_read(nsm, 0x64), mm_read(nsm, 0x8004),
        mm_read(nsm, 0x8020), mm_read(nsm, 0x8024), mm_read(nsm, 0x803c),
        mm_read(nsm, 0x8044));
    if (cr0 & 1u) { printf("PLJ110 MM VCP SMMU NS %s: SMMUEN set, skip GBPA test\n", tag); return; }
    gbpa = mm_read(nsm, 0x44) & 0x7fffffffu;
    t0 = mach_absolute_time();
    mm_write_reg(nsm, 0x44, gbpa | 0x80000000u);
    for (i = 0; i < 20000; i++) {
        after = mm_read(nsm, 0x44);
        if (!(after & 0x80000000u)) break;
        delay(1);
    }
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    printf("PLJ110 MM VCP SMMU NS %s: gbpa_update wrote=%x final=%x iters=%u us=%llu (%s)\n",
        tag, gbpa | 0x80000000u, after, i, ns / 1000ull,
        (after & 0x80000000u) ? "UPDATE STUCK" : "cleared");
}
static uint64_t mm_smmu_smc_timed(const char *name, uint32_t arg)
{
    uint64_t t0 = mach_absolute_time(), t1, ns = 0, r;
    r = mm_smmu_smc(arg);
    t1 = mach_absolute_time();
    absolutetime_to_nanoseconds(t1 - t0, &ns);
    printf("PLJ110 MM VCP SMMU SMC %s: arg=%x ret=%llx elapsed_us=%llu\n",
        name, arg, r, ns / 1000ull);
    return r;
}
static int vcp_smc_ok(uint32_t op, uint32_t val, uint64_t *raw)
{
    uint64_t r = vcp_smc(op, val);
    *raw = r;
    if (!r) return 0;
    return ((int64_t)r == -1 || r == 0xffffffffULL) ? ENOTSUP : EIO;
}
static void vcp_snap_core1(struct vcp_core_snap *s)
{
    s->status   = mm_read(vcp_cfg_core1, 0x70);
    s->pc       = mm_read(vcp_cfg_core1, 0x80);
    s->lr       = mm_read(vcp_cfg_core1, 0x84);
    s->sp       = mm_read(vcp_cfg_core1, 0x88);
    s->wptr     = mm_read(vcp_cfg_core1, 0x8c);
    s->pc_latch = mm_read(vcp_cfg_core1, 0xd0);
    s->lr_latch = mm_read(vcp_cfg_core1, 0xd4);
    s->sp_latch = mm_read(vcp_cfg_core1, 0xd8);
    s->rstn_clr = mm_read(vcp_cfg_core1, 0x00);
    s->rstn_set = mm_read(vcp_cfg_core1, 0x04);
    s->sys      = mm_read(mmup, 0x00);
}
static int vcp_poll_ready(vm_offset_t mbox, uint32_t *img_size, uint32_t *clr_seen,
                          struct vcp_core_snap *early_snap, bool *early_taken)
{
    uint64_t deadline;
    unsigned polls = 0;
    clock_interval_to_deadline(VCP_READY_TIMEOUT_MS, NSEC_PER_MSEC, &deadline);
    for (;;) {
        uint32_t clr = mm_read(mbox, VCP_MBOX_CLR_OFF);
        if (clr & VCP_MBOX_READY_BIT) {
            *clr_seen = clr;
            *img_size = mm_read(mbox, VCP_MBOX_READY_MSG_OFF);
            mm_write_reg(mbox, VCP_MBOX_CLR_OFF, VCP_MBOX_READY_BIT);
            return 0;
        }
        if (early_snap && early_taken && !*early_taken && polls == 10u) {
            vcp_snap_core1(early_snap);
            *early_taken = true;
        }
        if (mach_absolute_time() >= deadline) {
            *clr_seen = mm_read(mbox, VCP_MBOX_CLR_OFF);
            return ETIMEDOUT;
        }
        delay_for_interval(100, NSEC_PER_USEC);
        polls++;
    }
}
static bool vcp_pa_in_remap_window(uint64_t pa)
{
    uint64_t last = pa + VCP_MEM_TOTAL_SIZE - 1ULL;
    if (pa < VCP_MEM_WIN_BASE || pa + VCP_MEM_ALLOC_BYTES > VCP_MEM_WIN_END)
        return false;
    return (pa & ~(VCP_MEM_REMAP_BLOCK - 1ULL)) == (last & ~(VCP_MEM_REMAP_BLOCK - 1ULL));
}
static int vcp_alloc_reserved(void)
{
    /* The shim removes [PLJ110_VCP_DRAM_LO, PLJ110_VCP_DRAM_HI) from the XNU map, so no
     * runtime contiguous allocation (it failed when fragmented, 364). */
    struct vcp_log_ctrl *ctl;
    uint32_t info_ofs, buff_ofs;
    vm_offset_t va;
    if (vcp_mem_va) return 0;
    if (PLJ110_VCP_DRAM_HI - PLJ110_VCP_DRAM_LO < VCP_MEM_ALLOC_BYTES ||
        !vcp_pa_in_remap_window(PLJ110_VCP_DRAM_LO) ||
        pmap_valid_page((ppnum_t)(PLJ110_VCP_DRAM_LO >> PAGE_SHIFT)))
        return ENXIO;
    printf("PLJ110 MM VCP MEM: mapping carve-out pa=%llx\n", (unsigned long long)PLJ110_VCP_DRAM_LO);
    va = ml_io_map((vm_offset_t)PLJ110_VCP_DRAM_LO, VCP_MEM_ALLOC_BYTES);
    if (!va) return ENOMEM;
    /* Device mapping: bzero (dc zva / unaligned stp) faults here; use 32-bit stores. */
    for (vm_size_t o = 0; o < VCP_MEM_ALLOC_BYTES; o += 4)
        *(volatile uint32_t *)(va + o) = 0;
    ctl = (struct vcp_log_ctrl *)(va + VCP_MEM_LOGGER_OFFSET);
    info_ofs = sizeof(*ctl);
    buff_ofs = (info_ofs + sizeof(struct vcp_log_buf_info) + 3u) & ~3u;
    *(volatile uint32_t *)&ctl->base = VCP_PLT_LOG_ENABLE;
    *(volatile uint32_t *)&ctl->size = sizeof(*ctl);
    *(volatile uint32_t *)&ctl->enable = 0;
    *(volatile uint32_t *)&ctl->info_ofs = info_ofs;
    *(volatile uint32_t *)&ctl->buff_ofs = buff_ofs;
    *(volatile uint32_t *)&ctl->buff_size = VCP_DRAM_LOG_BUF_LEN;
    __asm__ volatile("dsb sy" ::: "memory");
    vcp_mem_va = va;
    vcp_mem_pa = PLJ110_VCP_DRAM_LO;
    printf("PLJ110 MM VCP MEM: carve-out pa=%llx size=%x mapped\n",
        (unsigned long long)vcp_mem_pa, (unsigned)VCP_MEM_ALLOC_BYTES);
    return 0;
}
static void vcp_print_snap(const char *tag, const struct vcp_core_snap *s)
{
    printf("PLJ110 MM VCP SNAP %s: st=%x pc=%x lr=%x sp=%x latch=%x/%x/%x wptr=%x rstn=%x/%x sys=%x\n",
        tag, s->status, s->pc, s->lr, s->sp, s->pc_latch, s->lr_latch, s->sp_latch,
        s->wptr, s->rstn_clr, s->rstn_set, s->sys);
}
/* Read-only MM SMMU (0x30800000) snapshot. Offsets follow
 * plj110_camera_native_smmu.inc (OPPO arm-smmu-v3): IDR0/1/5=0/4/14,
 * CR0/ACK=20/24, GBPA=44, STRTAB_BASE=80(64), STRTAB_BASE_CFG=88,
 * CMDQ_BASE=90(64)/PROD=98/CONS=9c, EVTQ_BASE=a0(64). STE layout per
 * plj110_camera_smmu_attach.inc: fmt=(cfg>>16)&3; linear STE@strtab+sid*64;
 * 2-level L1[sid>>8] (span9) -> L2+(sid&255)*64. Dumps full 8-word STE
 * (Config/S1Fmt/S1ContextPtr/S1CDMax/S2) for SID 80/90/a0/a1 plus queue
 * geometry, so one boot fixes every path-b attach fact (NS access,
 * enable, STRTAB fmt, CMDQ base/shift via IDR1, STE default). No write.
 * Called from both VCP-boot failure and MM_2 vote stage-4 timeout so the
 * snapshot is captured regardless of which path fails first (356 failed
 * in the vote path with VCP boot already succeeded). */
static void vcp_smmu_snapshot(void)
{
    static vm_offset_t smmu_mmio, smmu_stb, smmu_l2;
    if (!smmu_mmio) smmu_mmio = ml_io_map(0x30800000, 0x20000);
    if (smmu_mmio && !mm_smmu_domains_on(NULL)) { plj110_mm_power_smmu_dump("vcp-snapshot"); return; }
    if (smmu_mmio) {
        uint32_t idr0 = mm_read(smmu_mmio, 0x00);
        uint32_t idr1 = mm_read(smmu_mmio, 0x04);
        uint32_t idr5 = mm_read(smmu_mmio, 0x14);
        uint32_t cr0 = mm_read(smmu_mmio, 0x20);
        uint32_t ack = mm_read(smmu_mmio, 0x24);
        uint32_t gbpa = mm_read(smmu_mmio, 0x44);
        uint32_t cfg = mm_read(smmu_mmio, 0x88);
        uint64_t stb = (uint64_t)mm_read(smmu_mmio, 0x80) |
            ((uint64_t)mm_read(smmu_mmio, 0x84) << 32);
        uint64_t cmdq = (uint64_t)mm_read(smmu_mmio, 0x90) |
            ((uint64_t)mm_read(smmu_mmio, 0x94) << 32);
        uint32_t cprod = mm_read(smmu_mmio, 0x98);
        uint32_t ccons = mm_read(smmu_mmio, 0x9c);
        uint64_t evtq = (uint64_t)mm_read(smmu_mmio, 0xa0) |
            ((uint64_t)mm_read(smmu_mmio, 0xa4) << 32);
        printf("PLJ110 MM VCP SMMU: idr0=%x idr1=%x idr5=%x cr0=%x ack=%x gbpa=%x stb=%llx cfg=%x\n",
            idr0, idr1, idr5, cr0, ack, gbpa, stb, cfg);
        printf("PLJ110 MM VCP SMMUQ: cmdq=%llx prod=%x cons=%x evtq=%llx\n",
            cmdq, cprod, ccons, evtq);
        if (idr0 != 0 && idr0 != 0xffffffffu) {
            uint64_t stb_pa = stb & 0x000fffffffffffc0ull;
            unsigned fmt = (cfg >> 16) & 3u;
            const unsigned sids[4] = {0x80u, 0x90u, 0xa0u, 0xa1u};
            if (stb_pa && !smmu_stb) smmu_stb = ml_io_map(stb_pa, 0x10000);
            for (unsigned i = 0; i < 4u; i++) {
                unsigned sid = sids[i];
                vm_offset_t sv = 0; unsigned soff = 0;
                if (fmt == 0 && smmu_stb) {
                    sv = smmu_stb; soff = sid * 64u;
                } else if (fmt == 1 && smmu_stb) {
                    unsigned lo = (sid >> 8) * 8;
                    uint64_t desc = (uint64_t)mm_read(smmu_stb, lo) |
                        ((uint64_t)mm_read(smmu_stb, lo + 4) << 32);
                    uint64_t l2_pa = desc & 0x000fffffffffffc0ull;
                    if ((desc & 31u) == 9u && l2_pa) {
                        if (!smmu_l2) smmu_l2 = ml_io_map(l2_pa, 0x10000);
                        if (smmu_l2) { sv = smmu_l2; soff = (sid & 255u) * 64u; }
                    }
                }
                if (sv)
                    printf("PLJ110 MM VCP STE %x: %x %x %x %x %x %x %x %x (fmt=%x)\n", sid,
                        mm_read(sv, soff), mm_read(sv, soff + 4),
                        mm_read(sv, soff + 8), mm_read(sv, soff + 12),
                        mm_read(sv, soff + 16), mm_read(sv, soff + 20),
                        mm_read(sv, soff + 24), mm_read(sv, soff + 28), fmt);
                else
                    printf("PLJ110 MM VCP STE %x: unresolved fmt=%x stb=%llx\n",
                        sid, fmt, stb);
            }
        }
    }
}

/* Android mtk-smmu-v3.c smmu_init_wpcfg() for MM_SMMU (mt6993_data_mm:
 * EXTRA_DCM_EN; DT mediatek,axslc, mtk,slc-gid=8, mtk,tcu-qos=5,
 * mtk,stash-mode=3). Android runs it from mtk_smmu_hw_init() right after the
 * secure WPCFG SMC, before arm_smmu_device_reset() and smmu_hw_sec_init()
 * (INIT), i.e. before any master traffic reaches the TCU. wp_base is DT
 * reg[1] = 0x309e0000 (arm-smmu-v3.c:4209). plj110 used to leave these at reset
 * value while MMUP fetched through the secure STEs. Same values as
 * cam_native_wp_init (whose RMW then becomes a no-op). */
static vm_offset_t mm_smmu_wp;
static void mm_smmu_wp_init(void)
{
    static const struct { uint16_t off; uint32_t mask, val; } st[] = {
        { 0x000, 1u << 2, 1u << 2 },             /* DCM_EN */
        { 0x000, 1u << 11, 1u << 11 },           /* CFG_TAB_DCM_EN */
        { 0x000, 7u << 18, 7u << 18 },           /* TCU2SLC/APB/DVM DCM */
        { 0x000, 1u, 1u },                       /* STD_AXI_MODE_DIS (MM read overtaking) */
        { 0x204, 0x1f0u, 0xe0u },                /* TCU_CTL1 AXSLC */
        { 0x204, 2u, 2u },                       /* SLC_SB_ONLY_EN */
        { 0x228, 0x7fu, 8u },                    /* TCU_CTL10 SLC gid */
        { 0x200, 0xfu, 5u },                     /* TCU_CTL0 QoS ultra */
        { 0x000, (1u << 10) | (1u << 13), (1u << 10) | (1u << 13) }, /* stash mode 3 */
    };
    static const unsigned shown[4] = { 0x000, 0x200, 0x204, 0x228 };
    uint32_t before[4], after[4];
    unsigned writes = 0;
    if (!mm_smmu_wp) mm_smmu_wp = ml_io_map(0x309e0000, 0x1000);
    if (!mm_smmu_wp || !mm_smmu_domains_on(NULL)) {
        printf("PLJ110 MM SMMU WP INIT: skipped (map=%d power)\n", mm_smmu_wp != 0);
        return;
    }
    for (unsigned i = 0; i < 4; i++) before[i] = mm_read(mm_smmu_wp, shown[i]);
    for (unsigned i = 0; i < sizeof(st) / sizeof(st[0]); i++) {
        uint32_t v = mm_read(mm_smmu_wp, st[i].off), n = (v & ~st[i].mask) | st[i].val;
        if (n != v) { mm_write_reg(mm_smmu_wp, st[i].off, n); writes++; }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0; i < 4; i++) after[i] = mm_read(mm_smmu_wp, shown[i]);
    printf("PLJ110 MM SMMU WP INIT: glb0 %x->%x tcu0 %x->%x tcu1 %x->%x tcu10 %x->%x writes=%u (Android smmu_init_wpcfg, pre-INIT)\n",
        before[0], after[0], before[1], after[1], before[2], after[2], before[3], after[3], writes);
}

/* Camera watchdog stall dump, run from the watchdog thread while the camera
 * thread is stuck on an MM SMMU read. Ordered by risk: AO/MMPC power first,
 * then topckgen mm_mminfra_sel, then MMUP core regs and its SRAM log ring
 * (MM-side, may themselves stall; done last). Never touches 0x30800000 or
 * the wrapper. */
void plj110_mm_power_stall_dump(void);
void plj110_mm_power_stall_dump(void)
{
    static vm_offset_t topck;
    plj110_mm_power_smmu_dump("stall");
    if (!topck) topck = ml_io_map(0x10040000, 0x1000);
    if (topck) {
        uint32_t c = mm_read(topck, 0x10);
        printf("PLJ110 MM STALL CLK: top+10=%x mm_mminfra_sel=%x\n", c, (c >> 16) & 0xffu);
    }
    if (!(mmup_booted || mmup_fault) || !vcp_cfg_core1) {
        printf("PLJ110 MM STALL MMUP: not released\n");
        return;
    }
    {
        struct vcp_core_snap s;
        vcp_snap_core1(&s);
        printf("PLJ110 MM STALL MMUP: status=%x pc=%x lr=%x sp=%x latch pc=%x lr=%x sp=%x\n",
            s.status, s.pc, s.lr, s.sp, s.pc_latch, s.lr_latch, s.sp_latch);
    }
    if (!vcp_diag_sram) vcp_diag_sram = ml_io_map(0x31800000, 0x80000);
    if (vcp_diag_sram) {
        const unsigned ring_off = 0x37000u + 0x44314u, ring_len = 0x3000u;
        uint32_t wpos = mm_read(vcp_diag_sram, 0x37000u + 0x4430cu);
        unsigned end = (wpos > 0 && wpos <= ring_len) ? wpos : ring_len;
        unsigned start = (end > 1024u ? end - 1024u : 0u) & ~3u;
        char line[97];
        unsigned col = 0, emitted = 0;
        printf("PLJ110 MM STALL MMUP LOG: wpos=%x\n", wpos);
        for (unsigned off = start; off < end && emitted < 16u; off += 4u) {
            uint32_t word = mm_read(vcp_diag_sram, ring_off + off);
            for (unsigned b = 0; b < 4u && off + b < end; b++) {
                unsigned char ch = (unsigned char)(word >> (b * 8u));
                if (ch == '\r' || ch == '\0') continue;
                if (ch == '\n' || col == 96u) {
                    if (col) { line[col] = '\0'; printf("PLJ110 MM STALL MMUP LOG: %s\n", line); col = 0; emitted++; }
                    if (ch == '\n') continue;
                }
                line[col++] = (ch >= 0x20u && ch <= 0x7eu) ? (char)ch : '.';
            }
        }
        if (col && emitted < 16u) { line[col] = '\0'; printf("PLJ110 MM STALL MMUP LOG: %s\n", line); }
    }
}
static void vcp_boot_diag_log(const struct vcp_core_snap *pre, const struct vcp_core_snap *rst,
                              const struct vcp_core_snap *early, bool early_taken)
{
    struct vcp_core_snap end;
    if (!vcp_diag_pwr) vcp_diag_pwr = ml_io_map(0x1c00d000, 0x1000);
    if (!vcp_diag_clk) vcp_diag_clk = ml_io_map(0x10040000, 0x1000);
    if (!vcp_diag_slp) vcp_diag_slp = ml_io_map(0x31aa0000, 0x1000);
    if (!vcp_diag_sec) vcp_diag_sec = ml_io_map(0x31a70000, 0x1000);
    if (!vcp_diag_ap)  vcp_diag_ap  = ml_io_map(0x31bd0000, 0x1000);
    if (!vcp_diag_sram) vcp_diag_sram = ml_io_map(0x31800000, 0x80000);
    if (!vcp_diag_intc1) vcp_diag_intc1 = ml_io_map(0x31a0e000, 0x1000);
    if (!vcp_diag_busdbg) vcp_diag_busdbg = ml_io_map(0x31a22000, 0x1000);
    vcp_snap_core1(&end);
    printf("PLJ110 MM VCP DIAG1: pwr_ack=%x pdn=%x fenc=%x slp=%x/%x sys=%x sec=%x/%x wdt=%x/%x\n",
        vcp_diag_pwr ? mm_read(vcp_diag_pwr, 0x4c) : 0xdeadbeefu,
        vcp_diag_clk ? mm_read(vcp_diag_clk, 0x10) : 0xdeadbeefu,
        vcp_diag_clk ? mm_read(vcp_diag_clk, 0x270) : 0xdeadbeefu,
        vcp_diag_slp ? mm_read(vcp_diag_slp, 0x00) : 0xdeadbeefu,
        vcp_diag_slp ? mm_read(vcp_diag_slp, 0x68) : 0xdeadbeefu,
        mm_read(mmup, 0x00),
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0x48) : 0xdeadbeefu,
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0x4c) : 0xdeadbeefu,
        vcp_diag_ap  ? mm_read(vcp_diag_ap, 0x50) : 0xdeadbeefu,
        vcp_diag_ap  ? mm_read(vcp_diag_ap, 0x54) : 0xdeadbeefu);
    printf("PLJ110 MM VCP DIAG2: c1_latch=%x lr=%x sp=%x gpr5=%x c0_latch=%x gpr5=%x sram=%x/%x exc=%x/%x/%x\n",
        mm_read(vcp_cfg_core1, 0xd0), mm_read(vcp_cfg_core1, 0x84),
        mm_read(vcp_cfg_core1, 0x88), mm_read(vcp_cfg_core1, 0x54),
        mm_read(vcp_cfg_core0, 0xd0), mm_read(vcp_cfg_core0, 0x54),
        vcp_diag_sram ? mm_read(vcp_diag_sram, 0x00000) : 0xdeadbeefu,
        vcp_diag_sram ? mm_read(vcp_diag_sram, 0x37000) : 0xdeadbeefu,
        vcp_diag_sram ? mm_read(vcp_diag_sram, 0x37000 + 0x29b0c) : 0xdeadbeefu,
        vcp_diag_sram ? mm_read(vcp_diag_sram, 0x37000 + 0x29b14) : 0xdeadbeefu,
        vcp_diag_sram ? mm_read(vcp_diag_sram, 0x37000 + 0x29b1c) : 0xdeadbeefu);
    printf("PLJ110 MM VCP DIAG3: mbox4=%x/%x/%x/%x msg=%x init=%x exc2=%x/%x/%x sram_w=%x r=%x\n",
        mm_read(mmup_mbox4, 0x100), mm_read(mmup_mbox4, 0x104),
        mm_read(mmup_mbox4, 0x108), mm_read(mmup_mbox4, 0x10c),
        mm_read(mmup_mbox4, VCP_MBOX_READY_MSG_OFF),
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0x30) : 0xdeadbeefu,
        vcp_diag_sram ? mm_read(vcp_diag_sram, 0x37000 + 0x29b00) : 0xdeadbeefu,
        vcp_diag_sram ? mm_read(vcp_diag_sram, 0x37000 + 0x29b04) : 0xdeadbeefu,
        vcp_diag_sram ? mm_read(vcp_diag_sram, 0x37000 + 0x29b24) : 0xdeadbeefu,
        vcp_diag_sram ? mm_read(vcp_diag_sram, 0x37000 + 0x4430c) : 0xdeadbeefu,
        vcp_diag_sram ? mm_read(vcp_diag_sram, 0x37000 + 0x44310) : 0xdeadbeefu);
    if (pre) vcp_print_snap("pre", pre);
    if (rst) vcp_print_snap("rst", rst);
    if (early && early_taken) vcp_print_snap("1ms", early);
    vcp_print_snap("end", &end);
    printf("PLJ110 MM VCP DIAG4: gpr=%x/%x/%x/%x/%x/%x/%x/%x wdt_cfg=%x dbg=%x\n",
        mm_read(vcp_cfg_core1, 0x40), mm_read(vcp_cfg_core1, 0x44),
        mm_read(vcp_cfg_core1, 0x48), mm_read(vcp_cfg_core1, 0x4c),
        mm_read(vcp_cfg_core1, 0x50), mm_read(vcp_cfg_core1, 0x54),
        mm_read(vcp_cfg_core1, 0x58), mm_read(vcp_cfg_core1, 0x5c),
        mm_read(vcp_cfg_core1, 0x34), mm_read(vcp_cfg_core1, 0x10));
    printf("PLJ110 MM VCP DIAG5: remap=%x/%x/%x tcm_bnd=%x/%x/%x/%x tcm_p=%x/%x/%x slp4=%x/%x/%x hint=%x/%x bus=%x/%x\n",
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0x490) : 0xdeadbeefu,
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0x4a8) : 0xdeadbeefu,
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0x4c8) : 0xdeadbeefu,
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0xa0) : 0xdeadbeefu,
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0xa4) : 0xdeadbeefu,
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0xa8) : 0xdeadbeefu,
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0xac) : 0xdeadbeefu,
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0x90) : 0xdeadbeefu,
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0x94) : 0xdeadbeefu,
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0x98) : 0xdeadbeefu,
        vcp_diag_slp ? mm_read(vcp_diag_slp, 0x04) : 0xdeadbeefu,
        vcp_diag_slp ? mm_read(vcp_diag_slp, 0x28) : 0xdeadbeefu,
        vcp_diag_slp ? mm_read(vcp_diag_slp, 0x34) : 0xdeadbeefu,
        mm_read(mmup, 0x140), mm_read(mmup, 0x150),
        vcp_diag_busdbg ? mm_read(vcp_diag_busdbg, 0x00) : 0xdeadbeefu,
        vcp_diag_sec ? mm_read(vcp_diag_sec, 0x450) : 0xdeadbeefu);
    if (vcp_diag_intc1)
        printf("PLJ110 MM VCP INTC1: sta=%x/%x/%x/%x en=%x/%x/%x/%x\n",
            mm_read(vcp_diag_intc1, 0x00), mm_read(vcp_diag_intc1, 0x04),
            mm_read(vcp_diag_intc1, 0x08), mm_read(vcp_diag_intc1, 0x0c),
            mm_read(vcp_diag_intc1, 0x20), mm_read(vcp_diag_intc1, 0x24),
            mm_read(vcp_diag_intc1, 0x28), mm_read(vcp_diag_intc1, 0x2c));
    {
        /* Android mmup.c mmup_do_tbufdump_RV33(): 16-entry hardware PC trace. */
        uint32_t wptr = mm_read(vcp_cfg_core1, 0x8c);
        uint32_t orig_dbg = mm_read(vcp_cfg_core1, 0x10);
        uint32_t base_dbg = orig_dbg & ~(7u << 4);
        for (unsigned row = 0; row < 16u; row += 4u) {
            uint32_t f[4], t[4];
            for (unsigned k = 0; k < 4u; k++) {
                unsigned idx = ((wptr + row + k) >> 1) & 7u;
                unsigned off = ((wptr + row + k) & 1u) * 8u;
                mm_write_reg(vcp_cfg_core1, 0x10, base_dbg | (idx << 4));
                f[k] = mm_read(vcp_cfg_core1, 0xe0u + off);
                t[k] = mm_read(vcp_cfg_core1, 0xe4u + off);
            }
            printf("PLJ110 MMUP TBUF %02u: %x->%x %x->%x %x->%x %x->%x\n",
                row, f[0], t[0], f[1], t[1], f[2], t[2], f[3], t[3]);
        }
        mm_write_reg(vcp_cfg_core1, 0x10, orig_dbg);
    }
    if (vcp_diag_sram) {
        printf("PLJ110 MMUP HDR: %x %x %x %x %x %x %x %x\n",
            mm_read(vcp_diag_sram, 0x37000 + 0x00), mm_read(vcp_diag_sram, 0x37000 + 0x04),
            mm_read(vcp_diag_sram, 0x37000 + 0x08), mm_read(vcp_diag_sram, 0x37000 + 0x0c),
            mm_read(vcp_diag_sram, 0x37000 + 0x10), mm_read(vcp_diag_sram, 0x37000 + 0x14),
            mm_read(vcp_diag_sram, 0x37000 + 0x18), mm_read(vcp_diag_sram, 0x37000 + 0x1c));
        printf("PLJ110 MMUP PROG: nest=%x/%x fpga=%x tpu=%x mask=%x mpu10=%x..%x mpu11=%x..%x\n",
            mm_read(vcp_diag_sram, 0x37000 + 0x21ffc), mm_read(vcp_diag_sram, 0x37000 + 0x24e68),
            mm_read(vcp_diag_sram, 0x37000 + 0x230bc), mm_read(vcp_diag_sram, 0x37000 + 0x2bc24),
            mm_read(vcp_diag_sram, 0x37000 + 0x231e4),
            mm_read(vcp_diag_sram, 0x37000 + 0x23168), mm_read(vcp_diag_sram, 0x37000 + 0x2316c),
            mm_read(vcp_diag_sram, 0x37000 + 0x23178), mm_read(vcp_diag_sram, 0x37000 + 0x2317c));
        for (unsigned off = 0x21f68u; off <= 0x21fe8u; off += 32u) {
            printf("PLJ110 MMUP STK %x: %x %x %x %x %x %x %x %x\n", off,
                mm_read(vcp_diag_sram, 0x37000 + off + 0x00), mm_read(vcp_diag_sram, 0x37000 + off + 0x04),
                mm_read(vcp_diag_sram, 0x37000 + off + 0x08), mm_read(vcp_diag_sram, 0x37000 + off + 0x0c),
                mm_read(vcp_diag_sram, 0x37000 + off + 0x10), mm_read(vcp_diag_sram, 0x37000 + off + 0x14),
                mm_read(vcp_diag_sram, 0x37000 + off + 0x18), mm_read(vcp_diag_sram, 0x37000 + off + 0x1c));
        }
    }
    if (vcp_diag_sram) {
        const unsigned ring_off = 0x37000u + 0x44314u;
        const unsigned ring_len = 0x3000u;
        uint32_t wpos = mm_read(vcp_diag_sram, 0x37000u + 0x4430cu);
        unsigned dump_len = (wpos > 0 && wpos <= ring_len) ? wpos : 2048u;
        unsigned start = (dump_len > 2048u) ? (dump_len - 2048u) : 0u;
        char line[97];
        unsigned col = 0, emitted = 0;
        start &= ~3u;
        for (unsigned off = start; off < dump_len && emitted < 24u; off += 4u) {
            uint32_t word = mm_read(vcp_diag_sram, ring_off + (off % ring_len));
            for (unsigned b = 0; b < 4u && off + b < dump_len; b++) {
                unsigned char ch = (unsigned char)((word >> (b * 8u)) & 0xffu);
                if (ch == '\r' || ch == '\0') continue;
                if (ch == '\n' || col == 96u) {
                    if (col) {
                        line[col] = '\0';
                        printf("PLJ110 MMUP LOG: %s\n", line);
                        col = 0;
                        emitted++;
                        if (emitted >= 24u) break;
                    }
                    if (ch == '\n') continue;
                }
                line[col++] = (ch >= 0x20u && ch <= 0x7eu) ? (char)ch : '.';
            }
        }
        if (col && emitted < 24u) {
            line[col] = '\0';
            printf("PLJ110 MMUP LOG: %s\n", line);
        }
    }
    vcp_smmu_snapshot();
}

/* MMUP (core1) phase: MM SMMU secure INIT, RESET_SET both cores (Android
 * order; core0 stays held), release core1, wait real READY_1. This is the
 * only firmware phase MM power needs: MMUP runs the HWCCF voter
 * (hwvoter_dbg_init / _v1_hwccf_irq_voter in its log; mm_vote_take dummy-
 * reads mmup+0x1ec and polls STA/DONE it services). */
static int mmup_boot_ensure(uint32_t client)
{
    int e;
    uint32_t init_c0, init_c1;
    uint64_t smc_s0 = 0, smc_s1 = 0, smc_r1 = 0;
    uint32_t mmup_sz = 0, mmup_clr = 0;
    struct vcp_core_snap snap_pre = {0}, snap_rst = {0}, snap_1ms = {0};
    bool snap_1ms_ok = false;
    unsigned stage = 1;
    if (mmup_booted) return 0;
    if (mmup_fault) return EIO;
    e = vcp_alloc_reserved();
    if (e) return e;
    init_c0 = mm_read(vcp_cfg_core0, VCP_CORE_STATUS_OFF);
    init_c1 = mm_read(vcp_cfg_core1, VCP_CORE_STATUS_OFF);
    vcp_snap_core1(&snap_pre);
    {
        /* Android smmu_hw_sec_init order, required before reset release:
         * PM_GET first, then WPCFG + smmu_init_wpcfg, then INIT, with
         * NS-visible HWCCF voter snapshots around each ATF call. INIT makes
         * ATF build the secure STEs whose stage-2 table lets MMUP stage0
         * fetch its main image (IOVA 0x1_06c39000); without it stage0 runs
         * but READY never posts and the stage-4 poll times out (log 369
         * proved this sequence; production boots never ran it because it
         * was gated behind this boot-arg). Default on; plj110_mmup_smmu_init=0
         * is the A/B opt-out. No PM_PUT: a successful PM_GET reference is
         * kept so MM stays up. */
        uint32_t want_smmu_init = 1;
        (void)PE_parse_boot_argn("plj110_mmup_smmu_init", &want_smmu_init, sizeof(want_smmu_init));
        if (want_smmu_init) {
            uint64_t rg, ri, rw = ~0ull;
            mm_smmu_hwv_snap("pre");
            rg = mm_smmu_smc_timed("PM_GET", 0x803u);
            mm_smmu_hwv_snap("after-get");
            if (client != PLJ110_MM_POWER_VDEC) mm_smmu_ns_probe("after-get");
            if (rg == 0) {
                rw = mm_smmu_smc_timed("WPCFG", 0x80cu);
                if (client != PLJ110_MM_POWER_VDEC) mm_smmu_ns_probe("after-wpcfg");
                if (client != PLJ110_MM_POWER_VDEC) mm_smmu_wp_init();
            }
            ri = mm_smmu_smc_timed("INIT", MM_SMMU_SECURE_INIT_ARG);
            mm_smmu_hwv_snap("after-init");
            if (client != PLJ110_MM_POWER_VDEC) mm_smmu_ns_probe("after-init");
            printf("PLJ110 MM VCP SMMU INIT: get=%llx wpcfg=%llx init=%llx (0=ok, 2=fail, c2000514=not handled; ref %s)\n",
                rg, rw, ri, rg == 0 ? "held" : "not taken");
        }
    }
    e = vcp_smc_ok(VCP_OP_RESET_SET, 1, &smc_s0);
    if (!e) { stage = 2; e = vcp_smc_ok(MMUP_OP_RESET_SET, 1, &smc_s1); }
    if (!e) {
        vcp_snap_core1(&snap_rst);
        stage = 3;
        mmup_fault = true; /* Never free or re-release after first release attempt */
        mm_write_reg(vcp_cfg_core1, VCP_DRAM_RESV_ADDR_OFF, VCP_PACK_IOVA(vcp_mem_pa));
        mm_write_reg(vcp_cfg_core1, VCP_DRAM_RESV_SIZE_OFF, VCP_MEM_TOTAL_SIZE);
        mm_write_reg(vcp_cfg_core1, VCP_DRAM_RESV_LOGGER_OFF,
            VCP_PACK_IOVA(vcp_mem_pa + VCP_MEM_LOGGER_OFFSET));
        e = vcp_smc_ok(MMUP_OP_RESET_RELEASE, 1, &smc_r1);
        if (!e) { stage = 4; e = vcp_poll_ready(mmup_mbox4, &mmup_sz, &mmup_clr, &snap_1ms, &snap_1ms_ok); }
    }
    if (!e) {
        mmup_fault = false;
        mmup_booted = true;
    }
    printf("PLJ110 MM VCP BOOT: stage=%u pa=%llx init=%x/%x end=%x/%x pc=%x/%x rstn=%x/%x "
        "smc=%llx/%llx/%llx/0 mmup=%x/%x vcp=0/0 errno=%d core=mmup\n",
        stage, (unsigned long long)vcp_mem_pa, init_c0, init_c1,
        mm_read(vcp_cfg_core0, VCP_CORE_STATUS_OFF), mm_read(vcp_cfg_core1, VCP_CORE_STATUS_OFF),
        mm_read(vcp_cfg_core0, VCP_CORE_MON_PC_OFF), mm_read(vcp_cfg_core1, VCP_CORE_MON_PC_OFF),
        mm_read(vcp_cfg_core0, VCP_CORE_RSTN_CLR_OFF), mm_read(vcp_cfg_core1, VCP_CORE_RSTN_CLR_OFF),
        (unsigned long long)smc_s0, (unsigned long long)smc_s1,
        (unsigned long long)smc_r1,
        mmup_clr, mmup_sz, e);
    if (e) vcp_boot_diag_log(&snap_pre, &snap_rst, &snap_1ms, snap_1ms_ok);
    return e;
}
/* VCP (core0) phase: GPR publication, release, wait real READY_0. Only
 * VCP clients need this; failure latches core0 alone (never re-release,
 * READY is never faked) and leaves MMUP/MM power usable. */
static int core0_boot_ensure(void)
{
    int e;
    uint64_t smc_r0 = 0;
    uint32_t vcp_sz = 0, vcp_clr = 0;
    unsigned stage = 5;
    if (core0_booted) return 0;
    if (core0_fault) return EIO;
    if (!mmup_booted) return EIO;
    core0_fault = true; /* Never re-release after first release attempt */
    mm_write_reg(vcp_cfg_core0, VCP_DRAM_RESV_ADDR_OFF, VCP_PACK_IOVA(vcp_mem_pa));
    mm_write_reg(vcp_cfg_core0, VCP_DRAM_RESV_SIZE_OFF, VCP_MEM_TOTAL_SIZE);
    mm_write_reg(vcp_cfg_core0, VCP_DRAM_RESV_LOGGER_OFF,
        VCP_PACK_IOVA(vcp_mem_pa + VCP_MEM_LOGGER_OFFSET + VCP_MEM_LOGGER_SIZE));
    e = vcp_smc_ok(VCP_OP_RESET_RELEASE, 1, &smc_r0);
    if (!e) { stage = 6; e = vcp_poll_ready(vcp_mbox2, &vcp_sz, &vcp_clr, NULL, NULL); }
    if (!e) {
        core0_fault = false;
        core0_booted = true;
    }
    printf("PLJ110 MM VCP BOOT: stage=%u pa=%llx init=0/0 end=%x/%x pc=%x/%x rstn=%x/%x "
        "smc=0/0/0/%llx mmup=0/0 vcp=%x/%x errno=%d core=vcp0\n",
        stage, (unsigned long long)vcp_mem_pa,
        mm_read(vcp_cfg_core0, VCP_CORE_STATUS_OFF), mm_read(vcp_cfg_core1, VCP_CORE_STATUS_OFF),
        mm_read(vcp_cfg_core0, VCP_CORE_MON_PC_OFF), mm_read(vcp_cfg_core1, VCP_CORE_MON_PC_OFF),
        mm_read(vcp_cfg_core0, VCP_CORE_RSTN_CLR_OFF), mm_read(vcp_cfg_core1, VCP_CORE_RSTN_CLR_OFF),
        (unsigned long long)smc_r0, vcp_clr, vcp_sz, e);
    if (e) vcp_boot_diag_log(NULL, NULL, NULL, false);
    return e;
}
static int vcp_boot_ensure(uint32_t client)
{
    int e = mmup_boot_ensure(client);
    if (e) return e;
    if (client == PLJ110_MM_POWER_VDEC) return 0;
    if (client == PLJ110_MM_POWER_CAMERA) {
        /* Camera MM vote/CSI/SMMU need MM_2 + MM_INFRA ACKs only; no
         * camera path uses core0 or READY_0. Bypass core0 by default so
         * its READY timeout cannot lock out the sensor; boot-arg
         * plj110_mm_camera_core0=1 restores the old coupling for A/B. */
        uint32_t need_core0 = 0;
        (void)PE_parse_boot_argn("plj110_mm_camera_core0", &need_core0,
            sizeof(need_core0));
        if (!need_core0) return 0;
    }
    return core0_boot_ensure();
}
/* Android regmap_read_poll_timeout_atomic uses an elapsed-time budget and
 * takes one final sample when the deadline has passed. */
static int mm_irq_poll(unsigned off, uint32_t target, unsigned step_us,
                       unsigned timeout_us, struct mm_irq_timeout *timeout)
{
    uint64_t deadline;
    clock_interval_to_deadline(timeout_us, NSEC_PER_USEC, &deadline);
    for (;;) {
        if ((mm_read(hwv, off) & MM_POWER_BIT) == target) return 0;
        if (mach_absolute_time() > deadline) {
            uint32_t value = mm_read(hwv, off);
            if ((value & MM_POWER_BIT) == target) return 0;
            *timeout = (struct mm_irq_timeout){ .offset = off, .value = value };
            return ETIMEDOUT;
        }
        delay(step_us);
    }
}
/* v1 HWCCF wait_done delays after every global EN read, including the
 * sample that succeeds or exhausts the retry count. */
static int mm_irq_wait_global(struct mm_irq_timeout *timeout)
{
    for (unsigned retry = 0;; retry++) {
        uint32_t global = mm_read(hwv, MM_POWER_GLOBAL);
        delay(1);
        if (global & MM_POWER_BIT) return 0;
        if (retry == MM_IRQ_GLOBAL_MAX_RETRIES) {
            *timeout = (struct mm_irq_timeout){ .offset = MM_POWER_GLOBAL, .value = global };
            return ETIMEDOUT;
        }
    }
}
/* MT6993 clkchk lists parallel IRQ address and data history registers.
 * Read in slot order. Firmware may update the ring during the snapshot. */
struct mm_irq_history {
    uint32_t first_pointer, last_pointer;
    uint32_t address[MM_POWER_VOTE_IRQ_HIS_SLOTS];
    uint32_t data[MM_POWER_VOTE_IRQ_HIS_SLOTS];
};

static void mm_irq_history_read(struct mm_irq_history *history)
{
    history->first_pointer = mm_read(hwv, MM_POWER_VOTE_IRQ_HIS_POINTER);
    for (unsigned i = 0; i < MM_POWER_VOTE_IRQ_HIS_SLOTS; i++) {
        history->address[i] = mm_read(hwv, MM_POWER_VOTE_IRQ_HIS_ADDR + 4 * i);
        history->data[i] = mm_read(hwv, MM_POWER_VOTE_IRQ_HIS_DATA + 4 * i);
    }
    history->last_pointer = mm_read(hwv, MM_POWER_VOTE_IRQ_HIS_POINTER);
}

static void mm_irq_history_log(const struct mm_irq_history *history)
{
    printf("PLJ110 MM POWER IRQ HISTORY: pointer_before=%x pointer_after=%x\n",
        history->first_pointer, history->last_pointer);
    for (unsigned i = 0; i < MM_POWER_VOTE_IRQ_HIS_SLOTS; i++)
        printf("PLJ110 MM POWER IRQ HISTORY: slot=%u addr=%08x data=%08x\n",
            i, history->address[i], history->data[i]);
}

static void mm_log(const char *op, uint32_t client, unsigned stage, int error,
                   struct mm_irq_timeout timeout, uint32_t int_before, uint32_t int_status)
{
    printf("PLJ110 MM POWER %s: client=%u backend=hwccf MM_2 bit=3 stage=%u "
        "owned=%u held=%u ap=%x global=%x sta=%x done=%x ack2=%x "
        "infra=%x all_sta=%x fsm=%x mt0sta=%x mt1sta=%x en6=%x int=%x "
        "int_raw=%x irqhis=%x errno=%d timeout_off=%x timeout_raw=%x int_before=%x\n",
        op, client, stage, vote_owned, vote_held,
        mm_read(hwv, MM_POWER_EN), mm_read(hwv, MM_POWER_GLOBAL),
        mm_read(hwv, MM_POWER_STA), mm_read(hwv, MM_POWER_DONE),
        mm_read(power_ack, MM_POWER_ACK), mm_read(hwv, 0x12900),
        mm_read(hwv, MM_POWER_ALL_STA), mm_read(hwv, MM_POWER_FSM),
        mm_read(hwv, 0x1131c), mm_read(hwv, 0x11334),
        mm_read(hwv, MM_POWER_REG_EN6),
        int_status & MM_POWER_INT_BACKUP1_TIMEOUT, int_status,
        mm_read(hwv, MM_POWER_VOTE_IRQ_HIS_POINTER), error, timeout.offset, timeout.value,
        int_before);
}
static int mm_vote_take(uint32_t client)
{
    struct mm_irq_timeout timeout = {0};
    struct mm_irq_history history;
    bool log_history;
    uint32_t int_before, int_status;
    unsigned stage = 1;
    int e;
    /* v1 nowait checks for a repeat after waking the voter bus.
     * Even a borrowed vote goes through the outer wait_done. */
    (void)mm_read(mmup, 0x1ec);
    int_before = mm_read(hwv, MM_POWER_INT_STATUS);
    if (!(mm_read(hwv, MM_POWER_EN) & MM_POWER_BIT)) {
        e = mm_irq_poll(MM_POWER_STA, 0, 1, MM_IRQ_PREPARE_TIMEOUT_US, &timeout);
        if (e) goto out;
        if (!(mm_read(hwv, MM_POWER_EN) & MM_POWER_BIT)) {
            vote_owned = true; /* BEFORE the one potentially ambiguous SET */
            mm_write(MM_POWER_SET, MM_POWER_BIT);
            stage = 2;
            e = mm_irq_poll(MM_POWER_EN, MM_POWER_BIT, 2, MM_IRQ_VOTE_TIMEOUT_US, &timeout);
            if (e) goto out;
        }
    }
    stage = 3;
    e = mm_irq_wait_global(&timeout);
    if (e) goto out;
    stage = 4;
    e = mm_irq_poll(MM_POWER_STA, 0, 1, MM_IRQ_DONE_TIMEOUT_US, &timeout);
    if (e) goto out;
    /* Android samples the MM_2 ACK once after HWCCF completes.
     * Native additionally gates token admission on MM_2 and infra0/AO ACK. */
    stage = 5;
    e = mm_wait(power_ack, MM_POWER_ACK, MM_POWER_ACK_MASK,
        MM_POWER_ACK_MASK, 10000, 1);
    if (e) goto out;
    stage = 6;
    e = mm_wait(hwv, 0x12900, MM_INFRA_BITS, MM_INFRA_BITS, 10000, 1);
    if (!e) vote_held = true;
out:
    /* A failed issued vote stays in the journal; do not compensate/replay. */
    if (e && vote_owned) power_fault = true;
    int_status = mm_read(hwv, MM_POWER_INT_STATUS);
    log_history = stage == 4 && e == ETIMEDOUT;
    if (log_history) mm_irq_history_read(&history);
    mm_log("GET", client, stage, e, timeout, int_before, int_status);
    if (log_history) {
        /* Keep both samples on a short separate line: concurrent console
         * output can truncate the longer GET line. VIP route and ACK are
         * observations only; no interrupt status or pending vote is cleared. */
        printf("PLJ110 MM POWER IRQ SAMPLE: before=%x after=%x output=%x req_ack=%x\n",
            int_before, int_status, mm_read(hwv, 0x10004), mm_read(hwv, 0x10008));
        /* RV_v2 maps core0 status at cfg_core0+0x70 and core1 (MMUP) at
         * cfg_core1+0x70. GPR1/2/3 are the reset-time MMUP reserved-memory
         * address/size/logger words. These are observations only. */
        if (vcp_cfg_core0 && vcp_cfg_core1)
            printf("PLJ110 MM POWER VCP STATE: core0=%x core1=%x mmup_gpr=%x/%x/%x\n",
                mm_read(vcp_cfg_core0, 0x70), mm_read(vcp_cfg_core1, 0x70),
                mm_read(vcp_cfg_core1, 0x44), mm_read(vcp_cfg_core1, 0x48),
                mm_read(vcp_cfg_core1, 0x4c));
        /* MM_2 vote stage-4 timeout (356 baseline): VCP boot may have
         * succeeded, so the VCP-boot failure snapshot would not run. Capture
         * the MM SMMU state here too (read-only) to fix path-b geometry. */
        vcp_smmu_snapshot();
        mm_irq_history_log(&history);
    }
    return e;
}
static int mm_vote_drop(uint32_t client)
{
    struct mm_irq_timeout timeout = {0};
    uint32_t int_before;
    unsigned stage = 1;
    int e = 0;
    (void)mm_read(mmup, 0x1ec);
    int_before = mm_read(hwv, MM_POWER_INT_STATUS);
    e = mm_irq_poll(MM_POWER_STA, 0, 1, MM_IRQ_PREPARE_TIMEOUT_US, &timeout);
    if (e) goto out;
    if (!(mm_read(hwv, MM_POWER_EN) & MM_POWER_BIT)) {
        e = ESTALE; goto out;
    }
    if (vote_owned) {
        stage = 2;
        mm_write(MM_POWER_CLR, MM_POWER_BIT); /* Only the AP bit we added */
        e = mm_irq_poll(MM_POWER_EN, 0, 2, MM_IRQ_VOTE_TIMEOUT_US, &timeout);
        if (e) goto out;
        delay(100); /* _v1_hwccf_irq_voter_wait_done UNVOTE settling */
        stage = 3;
        e = mm_irq_poll(MM_POWER_STA, 0, 1, MM_IRQ_DONE_TIMEOUT_US, &timeout);
        if (e) goto out;
        /* Other XPUs may still need MM_2: do not require global/ACK OFF. */
    }
    vote_owned = vote_held = false;
out:
    if (e) power_fault = true; /* An attempted drop is never retried */
    mm_log("PUT", client, stage, e, timeout, int_before, mm_read(hwv, MM_POWER_INT_STATUS));
    return e;
}
static bool mm_client(uint32_t client)
{ return client == PLJ110_MM_POWER_CAMERA || client == PLJ110_MM_POWER_VCP || client == PLJ110_MM_POWER_VDEC; }
static int mm_parent(uint64_t token, uint32_t client, unsigned *index)
{
    if (!token || !mm_client(client)) return EINVAL;
    for (unsigned i = 0; i < MM_POWER_PARENTS; i++)
        if (parents[i].token == token) {
            if (parents[i].client != client) return EACCES;
            *index = i;
            return 0;
        }
    return ESTALE;
}
static int mm_child(uint64_t parent, uint64_t token, unsigned *index)
{
    if (!token) return EINVAL;
    for (unsigned i = 0; i < MM_POWER_CHILDREN; i++)
        if (children[i].token == token) {
            if (children[i].parent != parent) return EACCES;
            *index = i;
            return 0;
        }
    return ESTALE;
}
static int mm_vote_live(void)
{
    for (unsigned pass = 0; pass < 2; pass++) {
        if (mm_read(hwv, MM_POWER_STA) & MM_POWER_BIT) return EBUSY;
        if (!(mm_read(hwv, MM_POWER_EN) & MM_POWER_BIT) ||
            !(mm_read(hwv, MM_POWER_GLOBAL) & MM_POWER_BIT) ||
            (mm_read(power_ack, MM_POWER_ACK) & MM_POWER_ACK_MASK) !=
                MM_POWER_ACK_MASK) return ENXIO;
        if (mm_read(hwv, 0x1131c) & MM_INFRA_BITS) return EBUSY;
        if ((mm_read(hwv, 0x12900) & MM_INFRA_BITS) != MM_INFRA_BITS) return ENXIO;
        if (mm_read(hwv, MM_POWER_STA) & MM_POWER_BIT) return EBUSY;
    }
    return 0;
}
static int mm_live(uint64_t token, uint32_t client, unsigned *index)
{
    int e = mm_parent(token, client, index);
    if (e) return e;
    if (power_fault || !hwv || !power_ack || !vote_held || !holders) return EIO;
    return mm_vote_live();
}
static bool mm_output_overlap(const void *a, size_t an, const void *b, size_t bn)
{
    uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
    return x > UINTPTR_MAX - an || y > UINTPTR_MAX - bn ||
        (x < y + bn && y < x + an);
}

/* MT6993 clk-mt6993-vcodec HWV status + mtk-pd-chk MMPC. These
 * are AO voter observations, not proof that a VDEC gate is clocked. */
void plj110_mm_vdec_snapshot(void)
{
    lck_mtx_lock(&mm_power_lock);
    if (!hwv) hwv = ml_io_map(0x31c00000, 0x22000);
    if (!power_ack) power_ack = ml_io_map(0x31b50000, 0x1000);
    if (hwv && power_ack) {
        printf("PLJ110 SMMU: VDEC power-in-vcp=1 MMPC VDE0=%x VDE1=%x VCORE=%x HWV LAT=%x CKEN0=%x CKEN1=%x\n",
            mm_read(power_ack,0x20), mm_read(power_ack,0x24), mm_read(power_ack,0x28),
            mm_read(hwv,0x12600), mm_read(hwv,0x12604), mm_read(hwv,0x12608));
        if (!mm_smmu_domains_on(NULL) || (mm_read(hwv,MM_DOM_STA0) & MM_DOM_ACK0_ALL) ||
            (mm_read(hwv,MM_DOM_STA1) & MM_DOM_INFRA2) || (mm_read(hwv,MM_POWER_STA) & MM_POWER_BIT)) {
            printf("PLJ110 SMMU: NS skipped MM_INFRA ACK=%x/%x/%x/%x HWV=%x/%x\n",
                mm_read(power_ack,0xa4), mm_read(power_ack,0x9c), mm_read(power_ack,0xa0),
                mm_read(power_ack,0xa8), mm_read(hwv,0x12900), mm_read(hwv,0x12904));
        } else {
            static vm_offset_t bank;
            if (!bank) bank = ml_io_map(0x30800000, 0x1000);
            if (bank && mm_smmu_domains_on(NULL))
                printf("PLJ110 SMMU: NS IDR0=%x IDR1=%x IDR5=%x CR0=%x ACK=%x GBPA=%x\n",
                    mm_read(bank,0),mm_read(bank,4),mm_read(bank,0x14),
                    mm_read(bank,0x20),mm_read(bank,0x24),mm_read(bank,0x44));
        }
    } else printf("PLJ110 SMMU: AO map failed\n");
    lck_mtx_unlock(&mm_power_lock);
}

/* MMUP startup asserted RESET_SET on core0 and only released core1.
 * No VDEC power transition, active endpoint or other AP client allowed. */
int plj110_mm_vdec_stopped(uint64_t token)
{
    unsigned i = 0;
    lck_mtx_lock(&mm_power_lock);
    int e = mm_live(token, PLJ110_MM_POWER_VDEC, &i);
    if (!e && (holders != 1 || !mmup_booted || mmup_fault || core0_booted ||
               core0_fault || !mm_smmu_domains_on(NULL))) e = ENXIO;
    for (unsigned pass = 0; !e && pass < 2; pass++) {
        if ((mm_read(power_ack,0x20) | mm_read(power_ack,0x24) |
             mm_read(power_ack,0x28)) & MM_POWER_ACK_MASK ||
            ((mm_read(hwv,MM_DOM_STA0) | mm_read(hwv,MM_DOM_ACK0)) & 7u)) e = EBUSY;
    }
    lck_mtx_unlock(&mm_power_lock);
    return e;
}
int plj110_mm_vdec_wrapper(uint64_t token)
{
    int e = plj110_mm_vdec_stopped(token);
    if (e) return e;
    mm_smmu_wp_init();
    return mm_smmu_wp && plj110_mm_power_smmu_live() ? 0 : ENXIO;
}
int plj110_mm_power_acquire(uint32_t client, uint64_t *token, uint32_t *a0)
{
    unsigned slot;
    int e = 0;
    if (!token || !a0 || *token || !mm_client(client) ||
        mm_output_overlap(token, sizeof(*token), a0, sizeof(*a0))) return EINVAL;
    *a0 = 0;
    if (!plj110_early_is()) return ENXIO;
    lck_mtx_lock(&mm_power_lock);
    if (power_fault) { e = EIO; goto out; }
    /* Camera still has its own CMDQ producer. Exclude it BEFORE any
     * MMUP/reset activity and until the normal bank has been retired. */
    for (unsigned j = 0; j < MM_POWER_PARENTS; j++)
        if (parents[j].token && (client == PLJ110_MM_POWER_VDEC ||
            parents[j].client == PLJ110_MM_POWER_VDEC)) { e = EBUSY; goto out; }
    if (client == PLJ110_MM_POWER_VDEC && (core0_booted || core0_fault || smmu_refs)) {
        e = EBUSY; goto out;
    }
    if (!next_token || next_token == UINT64_MAX) { e = EOVERFLOW; goto out; }
    for (slot = 0; slot < MM_POWER_PARENTS; slot++) if (!parents[slot].token) break;
    if (slot == MM_POWER_PARENTS) { e = ENOSPC; goto out; }
    if (!hwv) hwv = ml_io_map(0x31c00000, 0x22000);
    if (!mmup) mmup = ml_io_map(0x31a04000, 0x1000);
    if (!power_ack) power_ack = ml_io_map(0x31b50000, 0x1000);
    /* Live DT vcp@31800000 + mmup@31a00000: core0/1 cfg + mbox2/4 READY. */
    if (!vcp_cfg_core0) vcp_cfg_core0 = ml_io_map(0x31a0a000, 0x1000);
    if (!vcp_cfg_core1) vcp_cfg_core1 = ml_io_map(0x31a0d000, 0x1000);
    if (!vcp_mbox2) vcp_mbox2 = ml_io_map(0x31ba0000, 0x1000);
    if (!mmup_mbox4) mmup_mbox4 = ml_io_map(0x31bc0000, 0x1000);
    if (!hwv || !mmup || !power_ack || !vcp_cfg_core0 || !vcp_cfg_core1 ||
        !vcp_mbox2 || !mmup_mbox4) { e = ENOMEM; goto out; }
    /* Only bootstrap MMUP from an idle, powered infra and stopped VDE.
     * Do not let its RESET_SET sequence disturb another running decoder. */
    if (client == PLJ110_MM_POWER_VDEC &&
        (((mm_read(hwv, MM_DOM_ACK0) & (MM_INFRA_BITS | 7u)) != MM_INFRA_BITS) ||
         (mm_read(hwv, MM_DOM_STA0) & (MM_INFRA_BITS | 7u)) ||
         (mm_read(hwv, MM_POWER_STA) & MM_POWER_BIT) ||
         ((mm_read(power_ack,0x20) | mm_read(power_ack,0x24) |
           mm_read(power_ack,0x28)) & MM_POWER_ACK_MASK))) { e = EBUSY; goto out; }
    e = vcp_boot_ensure(client);
    if (e) goto out;
    if (!holders) {
        if (vote_held || vote_owned) { e = EIO; goto out; }
        e = mm_vote_take(client);
        if (e && !vote_owned) goto out; /* No physical mutation to retain */
    } else {
        if (!vote_held) { e = EIO; goto out; }
        e = mm_vote_live();
        if (e) goto out;
    }
    parents[slot].token = next_token++;
    parents[slot].client = client;
    parents[slot].children = 0;
    holders++;
    *token = parents[slot].token;
out:
    lck_mtx_unlock(&mm_power_lock);
    return e;
}
int plj110_mm_power_smmu_get(uint64_t token, uint32_t client)
{
    unsigned i = 0;
    int e;
    lck_mtx_lock(&mm_power_lock);
    e = mm_live(token, client, &i);
    if (!e && smmu_fault) e = EIO;
    /* Log 385: adding AP votes for mm_infra1/mm_infra2 was followed by a
     * hang on the very first SMMU read (which passed in 384 without them).
     * Android never AP-votes these domains (mtk_smi_mminfra_get_if_in_use
     * only checks): MM_2 is the all-on vote, so only verify the ACKs. */
    if (!e) {
        for (unsigned n = 0; n < 10000 && !mm_smmu_domains_on(NULL); n++) delay(1);
        if (!mm_smmu_domains_on(NULL)) e = ENXIO;
    }
    if (!e) smmu_refs++;
    lck_mtx_unlock(&mm_power_lock);
    plj110_mm_power_smmu_dump(e ? "GET-FAIL" : "GET");
    if (e) printf("PLJ110 MM SMMU POWER GET: client=%u errno=%d\n", client, e);
    return e;
}
int plj110_mm_power_smmu_put(uint64_t token, uint32_t client)
{
    unsigned i = 0;
    int e;
    lck_mtx_lock(&mm_power_lock);
    e = mm_parent(token, client, &i);
    if (!e && !smmu_refs) e = EINVAL;
    if (!e && --smmu_refs == 0) {
        /* Only our added AP bits; other voters keep their domains. */
        if (smmu_owned1) mm_write_reg(hwv, MM_DOM_SET1 + 4, smmu_owned1);
        if (smmu_owned0) mm_write_reg(hwv, MM_DOM_SET0 + 4, smmu_owned0);
        smmu_owned0 = smmu_owned1 = 0;
    }
    lck_mtx_unlock(&mm_power_lock);
    plj110_mm_power_smmu_dump("PUT");
    return e;
}
int plj110_mm_power_validate(uint64_t token, uint32_t client)
{
    unsigned i = 0;
    int e;
    lck_mtx_lock(&mm_power_lock);
    e = mm_live(token, client, &i);
    lck_mtx_unlock(&mm_power_lock);
    return e;
}
int plj110_mm_power_pin(uint64_t parent, uint32_t client, uint64_t *child)
{
    unsigned i = 0, slot;
    int e;
    if (!child || *child) return EINVAL;
    lck_mtx_lock(&mm_power_lock);
    e = mm_live(parent, client, &i);
    if (e) goto out;
    if (!next_token || next_token == UINT64_MAX) { e = EOVERFLOW; goto out; }
    for (slot = 0; slot < MM_POWER_CHILDREN; slot++) if (!children[slot].token) break;
    if (slot == MM_POWER_CHILDREN) { e = ENOSPC; goto out; }
    children[slot].token = next_token++;
    children[slot].parent = parent;
    parents[i].children++;
    *child = children[slot].token;
out:
    lck_mtx_unlock(&mm_power_lock);
    return e;
}
int plj110_mm_power_validate_pin(uint64_t parent, uint64_t child, uint32_t client)
{
    unsigned i = 0, c = 0;
    int e;
    lck_mtx_lock(&mm_power_lock);
    e = mm_parent(parent, client, &i);
    if (!e) e = mm_child(parent, child, &c);
    if (!e) e = mm_live(parent, client, &i);
    lck_mtx_unlock(&mm_power_lock);
    return e;
}
int plj110_mm_power_unpin(uint64_t parent, uint64_t *child, uint32_t client)
{
    unsigned i = 0, c = 0;
    int e;
    if (!child) return EINVAL;
    lck_mtx_lock(&mm_power_lock);
    e = mm_parent(parent, client, &i);
    if (!e) e = mm_child(parent, *child, &c);
    /* No MMIO is needed to retire an already-drained software child.
     * This cannot release a faulted parent's physical reference. */
    if (!e && !parents[i].children) e = EFAULT;
    if (!e) {
        children[c].token = 0; children[c].parent = 0;
        parents[i].children--; *child = 0;
    }
    lck_mtx_unlock(&mm_power_lock);
    return e;
}
int plj110_mm_power_release(uint64_t *token, uint32_t client, uint32_t *a0)
{
    unsigned i = 0;
    int e;
    if (!token || !a0 || mm_output_overlap(token, sizeof(*token), a0, sizeof(*a0)))
        return EINVAL;
    *a0 = 0;
    lck_mtx_lock(&mm_power_lock);
    e = mm_parent(*token, client, &i);
    if (!e && (power_fault || !vote_held || !holders)) e = EIO;
    if (!e && parents[i].children) e = EBUSY;
    if (!e) e = mm_vote_live();
    if (!e) {
        /* Keep the physical vote through every live parent/child. */
        if (holders == 1) e = mm_vote_drop(client);
        if (!e) {
            parents[i].token = 0; parents[i].client = 0;
            holders--;
            *token = 0;
        }
    }
    lck_mtx_unlock(&mm_power_lock);
    return e;
}

/* Cold-start VCP/MMUP bootstrap owner + firmware-boot orchestration.
 *
 * Android evidence (oppo-modules-dt-mt6993 rv_v2/vcp_helper.c): the AP
 * kernel never loads VCP firmware. LK loads TCM+DRAM payloads through the
 * secure monitor (SMC 0xc2000413, load cmds 6/2/0, captured in
 * plj110/tools/vcp_artifacts.py) before the kernel starts; the kernel driver
 * init asserts RESET_SET on both cores (SMC 0xc200052c op2 VCP / op5
 * MMUP), and the first feature registration writes DRAM_RESV GPR1/2/3 and
 * releases MMUP (op6) then VCP (op3), waiting for each READY IPI.
 * AP access to the VCP DRAM carveout aborts (EMI MPU, boot 496), so this
 * owner cannot load firmware itself; firmware presence is proven only by
 * the bus READY handshake (READY pin + SRAM-size parse) during start.
 * A start timeout latches the boot unavailable for this boot: no retry,
 * no guessed load SMC.
 *
 * Sequence owned here (default on, no boot argument):
 *   plj110_vcp_boot_init()     power acquire + residency classify + log
 *   plj110_vcp_boot_create()         bus_create with the real owner callbacks
 *   ... integrator installs SMMU arenas + shared/logger using epoch/token
 *   plj110_vcp_boot_start(shared, logger)
 *                                RESET_SET both cores, bus_bind, bus_start
 * After a successful start the bus is RUNNING and plj110_vcp_boot_bus() /
 * plj110_vcp_boot_epoch() / plj110_vcp_boot_power_token() hand the transport to
 * the IPI/session/provider lanes. This layer does not register a decoder
 * and does not claim codec READY: that still requires QUERY_CAP and a
 * real completed hardware decode in the provider lane.
 */
#ifndef PLJ110_VCP_COLD_OWNER_H
#define PLJ110_VCP_COLD_OWNER_H
#ifdef KERNEL
#include <stdint.h>
struct plj110_vcp_bus;
struct plj110_vcp_shm_region;

enum plj110_vcp_residency {
    PLJ110_VCP_RESIDENCY_UNKNOWN = 0, /* bus not readable / MM not proven on */
    PLJ110_VCP_RESIDENCY_RUNNING,     /* a core is not halted (LK released it) */
    PLJ110_VCP_RESIDENCY_HALTED,      /* both cores halted/in-reset */
    PLJ110_VCP_RESIDENCY_INDETERMINATE
};
enum plj110_vcp_boot_state {
    PLJ110_VCP_BOOT_UNINIT = 0,
    PLJ110_VCP_BOOT_CLASSIFIED,  /* power held, residency known, no bus yet */
    PLJ110_VCP_BOOT_RESERVED,    /* bus created, epoch reserved */
    PLJ110_VCP_BOOT_RUNNING,     /* both cores READY, transport live */
    PLJ110_VCP_BOOT_UNAVAILABLE  /* latched failure this boot, never retried */
};
struct plj110_vcp_boot_status {
    uint32_t state, residency, last_errno;
    uint32_t halt_sample[2]; /* cfg+70 per core at classification */
    uint32_t gpr[2][3];      /* cfg+44/48/4c per core at classification */
    uint64_t epoch;
};

/* Default-on init: acquire the MM VCP power parent, classify residency
 * read-only (HWV gate, cfg+70/GPR, mbox READY latches), log one line.
 * Issues no SMC, no reset, no register write. Safe to call once from the
 * late-init list; later calls are no-ops. */
void plj110_vcp_boot_init(void);
/* Late entry: same acquire+classify, run from the integrator kernel thread
 * after root publication (early acquire wedges MM_2 via HWCCF). Idempotent. */
void plj110_vcp_boot_init_late(void);
/* Assert RESET_SET on both cores and re-classify; grant/bringup require
 * HALTED. acquire(VCP) itself boots both cores, so this must run after
 * boot_create and before the dual-domain SMMU grant. */
int plj110_vcp_boot_halt(void);
/* Reserve the singleton bus + epoch. Requires classified state. The
 * integrator then installs SMMU arenas and the shared/logger extents
 * against plj110_vcp_boot_epoch() / plj110_vcp_boot_power_token(). */
int plj110_vcp_boot_create(void);
/* Reserve halted HFRP once, before any SID installation. Commit only the
 * two extents returned by shared_publish. A failed transaction cannot boot. */
int plj110_vcp_hfrp_begin(uint64_t epoch, uint64_t power_token);
int plj110_vcp_hfrp_commit(uint64_t epoch, const struct plj110_vcp_shm_region *shared,
    const struct plj110_vcp_shm_region *logger);
/* Assert RESET_SET on both cores (Android driver-init order: VCP op2,
 * then MMUP op5), verify cfg+70 halted, bind the published shared/logger
 * extents, then bus_start (GPR publish + MMUP op6/READY + VCP op3/READY).
 * Any failure latches UNAVAILABLE; the bus handle is retained for
 * quarantine, never retried. */
int plj110_vcp_boot_start(const struct plj110_vcp_shm_region *shared,
                      const struct plj110_vcp_shm_region *logger,
                      uint32_t timeout_ms);
struct plj110_vcp_bus *plj110_vcp_boot_bus(void);
uint64_t plj110_vcp_boot_epoch(void);
uint64_t plj110_vcp_boot_power_token(void);
void plj110_vcp_boot_get_status(struct plj110_vcp_boot_status *);
/* Integrator: every epoch-dependent extent retired after bus stop. */
int plj110_vcp_boot_begin_retire(uint64_t epoch);
int plj110_vcp_boot_resources_retired(void);
#endif
#endif

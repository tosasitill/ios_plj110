/* Kernel-only singleton normal MM controller, not an NS ownership oracle.
 * Actual native bootstrap must first own/delegate controller/storage/writers.
 * No SMC/HVC result, saved Android mapping or user-supplied PA is a grant. */
#ifndef PLJ110_MM_SMMU_OWNER_H
#define PLJ110_MM_SMMU_OWNER_H
#ifdef KERNEL
#include "plj110_mm_smmu.h"
#include "plj110_camera_smmu.h"

struct plj110_mm_smmu_owner;
struct plj110_mm_smmu_owner_region {
    uintptr_t va;
    uint64_t pa;
    uint32_t bytes, reserved; /* resident contiguous normal WB, 16K aligned */
};
enum plj110_mm_smmu_owner_op {
    PLJ110_MM_OWNER_ADOPT=1, PLJ110_MM_OWNER_LEASE, PLJ110_MM_OWNER_INSTALL,
    PLJ110_MM_OWNER_RETIRE, PLJ110_MM_OWNER_CAMERA_INSTALL,
    PLJ110_MM_OWNER_CAMERA_CHECK, PLJ110_MM_OWNER_CAMERA_RETIRE
};
struct plj110_mm_smmu_owner_authority {
    void *context;
    /* enter acquires ALL non-owner CPU/firmware table/queue writers, and
     * proves current NS delegation/storage lifetime/cache-line exclusion.
     * guard independently rechecks this grant plus epoch/stopped endpoint.
     * RETIRE additionally requires source/AXI/IRQ/worker retirement.
     * LEASE proves fresh reset epoch and no live reference to reserved
     * SID/ASID. INSTALL proves exclusive fresh CD/tree/backing; the vdec
     * DMA wrapper independently verifies their real PA<->VA correspondence.
     * Camera arguments come only from the camera exported private object.
     * All calls bounded positive errno, no reentry; enter unwinds on error.
     * ADOPT/LEASE have no mapping; neither function manufactures authority.
     * leave releases serialization only, NEVER storage/power/delegation. */
    int (*enter)(void *, uint32_t op, uint32_t sid, uint32_t asid,
        uint64_t epoch, const struct plj110_mm_smmu_private_mapping *,
        const struct plj110_camera_smmu_export *);
    int (*guard)(void *, uint32_t op, uint32_t sid, uint32_t asid,
        uint64_t epoch, const struct plj110_mm_smmu_private_mapping *,
        const struct plj110_camera_smmu_export *);
    void (*leave)(void *, uint32_t op, uint32_t sid, uint32_t asid,
        uint64_t epoch, uint32_t state);
};
struct plj110_mm_smmu_owner_adoption {
    uint64_t epoch, power_token;
    uint32_t power_client, reserved;
    struct plj110_mm_smmu_owner_region strtab, strtab_l2, cmdq, evtq;
    struct plj110_mm_smmu_owner_authority authority;
};
/* Codec-only cold window, once per boot: acquires the exclusive VDEC power
 * parent (camera/VCP excluded, core0 stays reset), probes IDR/CR0/GBPA,
 * refuses a non-empty bank (no takeover), programs our own strtab/cmdq/evtq,
 * CFGI_ALL+TLBI+SYNC, enables CR0=13, adopts the singleton owner.
 * epoch == power parent token (boot-unique, never reused).
 * Failure before the first TCU write releases the window (retryable);
 * failure after quarantines it for this boot. Never sets decoder READY. */
int plj110_mm_vdec_open(struct plj110_mm_smmu_owner **, struct plj110_mm_smmu_regs *,
    uint64_t *epoch, uint64_t *parent);
/* After lease retire+release: drains EVTQ, disables CR0 stepwise, zeroes
 * bases/cfg/cursors, restores CR1/CR2, unpins and releases the exclusive
 * parent so camera/VCP can acquire. Owner stays a tombstone; no reopen. */
int plj110_mm_vdec_close(struct plj110_mm_smmu_owner *);
/* Unified cold-owner grant (route 1): same TCU programming as the codec
 * window but under the VCP parent ticket + bus epoch, template STE
 * 160/176/177 abort (display 0x90 and other masters keep bypass), cfg=8.
 * Caller must have halted both cores (plj110_vcp_boot_halt) and reserved
 * the bus (boot_create) so epoch/token match plj110_vdec_smmu_start.
 * Fills the adoption for smmu_start/probe grant; does NOT adopt itself.
 * Once per boot, mutually exclusive with the codec-only proof window;
 * failure after TCU writes quarantines the bank, no retry, ready stays 0. */
int plj110_mm_vdec_dual_grant(uint64_t epoch, uint64_t power_token,
    struct plj110_mm_smmu_owner_adoption *, struct plj110_mm_smmu_regs *);
/* Camera80 host from the adopted unified owner, for
 * plj110_camera_smmu_attach. ENXIO when no owner is adopted yet. */
int plj110_mm_smmu_owner_camera_host_current(struct plj110_camera_smmu_host *,
    uint64_t *epoch);
/* Once per boot; imports only REAL installed storage, independently pmap
 * checks every resident16K page, snapshots all L1 plus SID0..255, pins power.
 * No global register writes, new queues, table replacement or takeover.
 * Supports linear LOG2SIZE8 or two-level SPLIT8/LOG2SIZE8..20 with actual
 * existing complete first L2. No other L2 is guessed/mapped. Failure never
 * grants a lease. Successful owner retained through this boot; no destroy.
 * Must wire every camera host/other native producer through this singleton;
 * a competing legacy private-controller owner makes admission invalid. */
int plj110_mm_smmu_owner_adopt(const struct plj110_mm_smmu_owner_adoption *,
    struct plj110_mm_smmu_owner **);
/* Only a0/b0; ASID1 stays reserved for camera. Token boot-unique. Nonzero
 * ASID allocated from actual IDR support, scanned against earlier leases;
 * controller authority must exclude external ASID/CD references. These two
 * whole-domain leases are once per boot, NOT per VT session/frame. Retired
 * cookies remain tombstoned; release never regrants them to a new epoch. */
int plj110_mm_smmu_owner_lease(struct plj110_mm_smmu_owner *, uint32_t sid,
    uint64_t epoch, uint64_t *token, uint32_t *asid);
/* Stable owner-resident cookie; use with plj110_vdec_dma_install/retire, NOT
 * directly with caller-selected mapping/backing. No private PA interface. */
int plj110_mm_smmu_owner_install_io(struct plj110_mm_smmu_owner *, uint64_t token,
    struct plj110_mm_smmu_install_io *);
int plj110_mm_smmu_owner_release_lease(struct plj110_mm_smmu_owner *, uint64_t *token);
/* Camera80/ASID1 enters the SAME singleton/authority/queue lock. Storage
 * mappings match the actual imported controller. Caller still uses camera's
 * own targeted BBM and command engine, never its private whole-table template.
 * Camera's optional stream guard checks foreign STEs against this owner's
 * current ledger and adopts empty completed queue history only at a fresh
 * operation boundary. The legacy sole-producer policy remains unchanged
 * for a host without that callback. This adapter does not install itself
 * into the camera or establish cold NS ownership. */
int plj110_mm_smmu_owner_camera_host(struct plj110_mm_smmu_owner *, uint64_t epoch,
    struct plj110_camera_smmu_host *);
/* For camera's future owner-aware foreign-STE guard: exact retained current
 * descriptor only; caller already holds camera host acquisition. */
int plj110_mm_smmu_owner_stream_guard(void *, uint64_t lease, uint32_t sid,
    const uint64_t words[8]);
#endif
#endif

/* VDEC MM-SMMU bring-up glue: lease HFRP/codec SIDs from the singleton
 * owner, build+install both DMA arenas, and create the reverse-allocation
 * memory ledger. This is the missing caller between the owner/DMA/memory
 * layers; it does not adopt the controller, boot VCP, or register a
 * decoder. The platform bootstrap (route 1/2) supplies an adopted owner,
 * current controller IDRs, a fresh reset epoch and the native VCP parent
 * power token. No userspace PA/IOVA interface. */
#ifndef PLJ110_VDEC_SMMU_H
#define PLJ110_VDEC_SMMU_H
#ifdef KERNEL
#include "plj110_vdec_memory.h"
#include "plj110_mm_smmu_owner.h"

struct plj110_vdec_smmu;
/* Single cold diagnostic, kernel thread only. Platform owns resident context
 * through reboot. All callbacks bounded. Registration clears stale events,
 * unwinds on failure and delivers only acknowledged HW tags. Unregister masks
 * and synchronizes handlers. Submit publishes every slice via dma_slice_publish
 * before ringing. Fence blocks new producers, joins workers and samples BOTH
 * AXI paths after the tagged final write. No frame or release permission. */
struct plj110_vdec_probe_ops {
    void *ctx;
    int (*grant)(void *, uint32_t, uint32_t, struct plj110_mm_smmu_owner_adoption *,
        struct plj110_mm_smmu_regs *);
    int (*subscribe)(void *, void (*)(uint64_t, uint64_t));
    int (*unsubscribe)(void *);
    int (*submit)(void *, struct plj110_vdec_smmu *, uint64_t, uint64_t);
    int (*fence)(void *, uint64_t, uint64_t, uint32_t *, uint32_t *);
};
int plj110_vdec_probe_once(const struct plj110_vdec_probe_ops *, uint64_t tag,
    uint32_t hfrp, uint32_t codec);
/* Requires reserved VCP bus and platform-owned inherited controller. */
int plj110_vdec_smmu_start(const struct plj110_mm_smmu_owner_adoption *,
    const struct plj110_mm_smmu_regs *, uint32_t, uint32_t, struct plj110_vdec_smmu **);
struct plj110_vdec_shared;
struct plj110_vcp_shm_region;
/* Borrow the actual published bootstrap allocation and boot_start extents.
 * Caller serializes with teardown and stops/drains both cores first. */
struct plj110_vdec_shared *plj110_vdec_smmu_shared(struct plj110_vdec_smmu *,
    struct plj110_vcp_shm_region *global, struct plj110_vcp_shm_region *logger);
/* Arena IOVA bases, inside the captured PLJ110 apertures enforced by
 * plj110_mm_smmu aperture(): HFRP a0 [0x140000000,0x1c0000000), codec b0 low
 * aperture end 0xfc910000. Sizes are caller-chosen, each <=512MiB. */
#define PLJ110_VDEC_SMMU_HFRP_IOVA UINT64_C(0x140000000)
#define PLJ110_VDEC_SMMU_CODEC_IOVA UINT64_C(0x40000000)
/* Firmware reads/writes its buffers; UNPRIV is deliberately not granted
 * until the VCP transport proves it runs unprivileged. */
#define PLJ110_VDEC_SMMU_ACCESS (PLJ110_MM_SMMU_READ | PLJ110_MM_SMMU_WRITE)

/* hfrp_bytes=0 selects the exclusive VDEC parent and only SID176.
 * Otherwise on success *out owns both leases and installed arenas; the provider
 * route creates the memory ledger from plj110_vdec_smmu_arena() (exactly one
 * ledger per arena pair). On failure everything safely releasable is
 * unwound; anything installed-but-unretired is retained in a quarantine
 * list for the rest of the boot (never freed, never re-leased). */
int plj110_vdec_smmu_bringup(struct plj110_mm_smmu_owner *owner,
    const struct plj110_mm_smmu_regs *regs, uint64_t epoch, uint64_t power_token,
    uint32_t hfrp_bytes, uint32_t codec_bytes,
    uint32_t deadline_ms, struct plj110_vdec_smmu **out);
/* index 0=HFRP a0, 1=codec b0; installed arenas for memory_create. */
struct plj110_vdec_dma *plj110_vdec_smmu_arena(struct plj110_vdec_smmu *, unsigned index);
/* Caller must have stopped/drained firmware first. Retires both domains
 * (TLBI/SYNC via owner io), discards arenas, releases leases. Any failure
 * retains the object quarantined and returns the error; *smmu is cleared
 * only on full success. */
int plj110_vdec_smmu_teardown(struct plj110_vdec_smmu **smmu, uint32_t deadline_ms);
#endif
#endif

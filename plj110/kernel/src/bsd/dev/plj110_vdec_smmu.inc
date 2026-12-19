/* Included after plj110_vdec_memory.inc in plj110_vdec.c. */
#include "plj110_vdec_smmu.h"
#define VSMMU_MAGIC UINT64_C(0x583956534d4d5531)
struct plj110_vdec_smmu {
    uint64_t magic, epoch;
    struct plj110_mm_smmu_owner *owner;
    uint64_t lease[2];
    uint32_t asid[2];
    struct plj110_vdec_dma *arena[2];
    bool installed[2];
    struct plj110_vdec_smmu *quarantine_next;
};
static struct plj110_vdec_smmu *vsmmu_quarantine;
static const uint32_t vsmmu_sid[2] = { PLJ110_MM_SMMU_HFRP_SID, PLJ110_MM_SMMU_CODEC_SID };
static const uint64_t vsmmu_iova[2] = { PLJ110_VDEC_SMMU_HFRP_IOVA, PLJ110_VDEC_SMMU_CODEC_IOVA };

static void vsmmu_quarantine_retain(struct plj110_vdec_smmu *s)
{
    s->quarantine_next = vsmmu_quarantine;
    vsmmu_quarantine = s;
    printf("PLJ110 VDEC SMMU: quarantined epoch=%llu installed=%d/%d\n",
           (unsigned long long)s->epoch, s->installed[0], s->installed[1]);
}
/* Unwind in reverse order. Returns 0 only if every lease was released;
 * otherwise the object is retained quarantined and the error returned. */
static int vsmmu_unwind(struct plj110_vdec_smmu *s, uint32_t deadline_ms)
{
    int e = 0, r;
    for (int i = 1; i >= 0; i--) {
        if (s->installed[i]) {
            struct plj110_mm_smmu_install_io io;
            r = plj110_mm_smmu_owner_install_io(s->owner, s->lease[i], &io);
            if (!r) r = plj110_vdec_dma_retire(s->arena[i], &io, deadline_ms);
            if (r) { if (!e) e = r; continue; }
            s->installed[i] = false;
        }
        if (s->arena[i]) {
            r = plj110_vdec_dma_discard(&s->arena[i]);
            if (r && !e) e = r;
        }
        if (s->lease[i] && !s->arena[i]) {
            r = plj110_mm_smmu_owner_release_lease(s->owner, &s->lease[i]);
            if (r && !e) e = r;
        }
    }
    if (e) vsmmu_quarantine_retain(s);
    else kfree_type(struct plj110_vdec_smmu, s);
    return e;
}
int plj110_vdec_smmu_bringup(struct plj110_mm_smmu_owner *owner,
    const struct plj110_mm_smmu_regs *regs, uint64_t epoch, uint64_t power_token,
    uint32_t hfrp_bytes, uint32_t codec_bytes,
    uint32_t deadline_ms, struct plj110_vdec_smmu **out)
{
    uint32_t bytes[2] = { hfrp_bytes, codec_bytes };
    struct plj110_vdec_smmu *s;
    int e = 0;
    if (!owner || !regs || !epoch || !power_token || !out || *out ||
        !deadline_ms || deadline_ms > 1000)
        return EINVAL;
    /* A running MMUP owns HFRP. Zero requests codec-only operation. */
    unsigned first = hfrp_bytes ? 0 : 1;
    for (unsigned i = first; i < 2; i++)
        if (!bytes[i] || bytes[i] > PLJ110_MM_SMMU_MAX_CHECK_BYTES)
            return EINVAL;
    s = kalloc_type(struct plj110_vdec_smmu, Z_WAITOK | Z_ZERO);
    if (!s) return ENOMEM;
    s->magic = VSMMU_MAGIC; s->epoch = epoch; s->owner = owner;
    for (unsigned i = first; i < 2 && !e; i++)
        e = plj110_mm_smmu_owner_lease(owner, vsmmu_sid[i], epoch,
                                   &s->lease[i], &s->asid[i]);
    for (unsigned i = first; i < 2 && !e; i++) {
        struct plj110_vdec_dma_request req = {
            .power_client = first ? PLJ110_MM_POWER_VDEC : PLJ110_MM_POWER_VCP,
            .regs = *regs, .epoch = epoch, .iova = vsmmu_iova[i],
            .power_token = power_token, .sid = vsmmu_sid[i],
            .asid = s->asid[i], .bytes = bytes[i],
            .access = PLJ110_VDEC_SMMU_ACCESS,
        };
        e = plj110_vdec_dma_create(&req, &s->arena[i]);
    }
    for (unsigned i = first; i < 2 && !e; i++) {
        struct plj110_mm_smmu_install_io io;
        e = plj110_mm_smmu_owner_install_io(owner, s->lease[i], &io);
        if (!e) e = plj110_vdec_dma_install(s->arena[i], &io, deadline_ms);
        if (!e) s->installed[i] = true;
    }
    if (e) {
        int r = vsmmu_unwind(s, deadline_ms);
        printf("PLJ110 VDEC SMMU: bringup failed e=%d unwind=%d\n", e, r);
        return e;
    }
    if (first) printf("PLJ110 SMMU: SID=176 mapped asid=%u bytes=%u IOVA=%llx SYNC complete\n",
        s->asid[1], bytes[1], (unsigned long long)vsmmu_iova[1]);
    else printf("PLJ110 VDEC SMMU: installed a0 asid=%u %uMiB b0 asid=%u %uMiB epoch=%llu\n",
           s->asid[0], bytes[0] >> 20, s->asid[1], bytes[1] >> 20,
           (unsigned long long)epoch);
    *out = s;
    return 0;
}
struct plj110_vdec_dma *plj110_vdec_smmu_arena(struct plj110_vdec_smmu *s, unsigned index)
{
    return s && s->magic == VSMMU_MAGIC && index < 2 && s->installed[index]
        ? s->arena[index] : NULL;
}
int plj110_vdec_smmu_teardown(struct plj110_vdec_smmu **smmu, uint32_t deadline_ms)
{
    if (!smmu || !*smmu || (*smmu)->magic != VSMMU_MAGIC ||
        !deadline_ms || deadline_ms > 1000)
        return EINVAL;
    struct plj110_vdec_smmu *s = *smmu;
    int e = vsmmu_unwind(s, deadline_ms);
    if (!e) *smmu = NULL;
    return e;
}

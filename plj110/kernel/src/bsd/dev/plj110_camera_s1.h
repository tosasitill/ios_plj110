/* Kernel-private normal-camera Stage-1 preparation. Not an ioctl or lease.
 * Geometry/attributes follow MT6993's ARM_64_LPAE_S1 path, not the 4K
 * UniXNU/SMMUv2 kit. The native SMMUv3 controller owns SID/ASID allocation,
 * publication, command queue/TLBI, DMA stop and worker drain separately.
 */
#ifndef PLJ110_CAMERA_S1_H
#define PLJ110_CAMERA_S1_H
#ifdef KERNEL
#include <stdint.h>

struct plj110_camera_s1;
/* An export pins ALL allocations before returning any hardware address.
 * The CPU pointer and IOVA are deliberately distinct. This record proves
 * only a prepared software translation; it NEVER proves attach or DMA.
 * No map may be freed after export until native controller retirement is
 * implemented. There is intentionally no caller-supplied 'drained' bool.
 */
struct plj110_camera_s1_export {
    /* Opaque permanently retained backing for CAMSV's concrete per-frame
     * cache/CPU pin path. This pointer is not controller/route authority. */
    struct plj110_camera_s1 *backing;
    const void *raw;
    uint64_t iova, root_pa, cd_pa;
    uint32_t bytes, mapped_bytes, pages, oas;
};
/* Thread context. Caller must serialize handle lifetime, including create
 * and discard, and pin the handle across each call. In-object operations
 * additionally use the component mutex. IDR5 is a capability input,
 * NOT authority to use the shared MM SMMU. Normal IAS34, 16K, OAS <=48 only.
 * IOVA must be reserved by the future controller before hardware attach.
 * *out must be NULL; rejection leaves it unchanged and does no MMIO.
 */
int plj110_camera_s1_create(uint32_t idr5, uint64_t iova, uint32_t bytes,
    struct plj110_camera_s1 **out);
/* Re-walk every PTE and every wired CPU mapping. Does not read RAW pixels,
 * attach a stream, consult a queue, touch MMIO or qualify a frame.
 */
int plj110_camera_s1_validate(struct plj110_camera_s1 *);
/* Build one SSID0 AArch64 context descriptor for controller-reserved ASID
 * 1..255, clean tables to PoC and irrevocably pin them. Stall/ATS/dirty
 * update disabled; no HVC donation, fake lease or SID89 substitution.
 * Export is once-only; no repeated publication/rebuild after uncertainty.
 */
int plj110_camera_s1_export(struct plj110_camera_s1 *, uint32_t asid,
    struct plj110_camera_s1_export *);
/* Only unpublished maps can be discarded. EBUSY after export, including
 * failed attach. The pointer stays valid on failure; no retry/unmap/free
 * based on an adapter return code. Successful discard sets *map=NULL.
 */
int plj110_camera_s1_discard(struct plj110_camera_s1 **map);

/* Identity Stage-1 for an EXTERNAL physical range (path-b VCP carve-out).
 * Same software-only contract as above: no MMIO/queue/attach/READY. Leaf
 * PTEs map iova+off -> caller PA pa+off (identity when pa==iova); only the
 * root/leaf/CD table pages are kernel-allocated, the data pages are not.
 * export.backing/raw are NULL (data is not kernel-owned WB memory). IDR5 is
 * a capability gate only; the future host adapter reserves SID/ASID and
 * installs the STE. ASID 1..255, once-only export, same discard rules.
 */
struct plj110_camera_s1_id;
int plj110_camera_s1_id_create(uint32_t idr5, uint64_t iova, uint64_t pa,
    uint32_t bytes, struct plj110_camera_s1_id **out);
int plj110_camera_s1_id_validate(struct plj110_camera_s1_id *);
int plj110_camera_s1_id_export(struct plj110_camera_s1_id *, uint32_t asid,
    struct plj110_camera_s1_export *);
int plj110_camera_s1_id_discard(struct plj110_camera_s1_id **map);
#endif
#endif

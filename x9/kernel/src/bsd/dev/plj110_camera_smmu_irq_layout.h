/* This-boot MM SMMU combined interrupt topology; not an IRQ ownership grant. */
#ifndef PLJ110_CAMERA_SMMU_IRQ_LAYOUT_H
#define PLJ110_CAMERA_SMMU_IRQ_LAYOUT_H
#include <stdint.h>
#define PLJ110_CAM_SMMU_IRQ_LAYOUT_BYTES 32u
#define PLJ110_CAM_SMMU_IRQ_LK_TOPOLOGY 1u
struct plj110_camera_smmu_irq_layout {
    uint32_t version,flags,gicd_base,gicd_bytes;
    uint32_t intid,trigger,irq_cells,reserved;
};
static inline int plj110_camera_smmu_irq_layout_valid(const struct plj110_camera_smmu_irq_layout *q)
{
    return q && q->version==1 && q->flags==PLJ110_CAM_SMMU_IRQ_LK_TOPOLOGY &&
        q->gicd_base==0x06800000 && q->gicd_bytes==0x40000 &&
        q->intid==0x1df+32 && q->trigger==1 && q->irq_cells==4 && !q->reserved;
}
#endif

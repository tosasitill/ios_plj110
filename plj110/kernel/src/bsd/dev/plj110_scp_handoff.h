/* Shared shim/XNU PLJ110 SCP layout contract. Native LE32, no pointers.
 * flags describes FDT qualification ONLY, never firmware/power readiness.
 * OPPO rv/scp_helper.c allocates NUMS_MEM_ID=30; DT id30 is skipped.
 * This is not the old CM4 layout and does not authorize MMIO or FIFO access. */
#ifndef PLJ110_SCP_HANDOFF_H
#define PLJ110_SCP_HANDOFF_H
#include <stdint.h>
#define PLJ110_SCP_HANDOFF_BYTES 512u
#define PLJ110_SCP_MEM_COUNT 30u
#define PLJ110_SCP_LAYOUT_VERIFIED 1u
#define PLJ110_SCP_BOOT_VERIFIED 2u
struct plj110_scp_mem_region { uint32_t offset, size; };
struct plj110_scp_pin { uint32_t channel, offset_bytes, message_bytes, pin_index; };
struct plj110_scp_handoff {
 uint32_t version, flags;
 uint32_t reserve_base, reserve_size, dump_size, allocated_size;
 struct plj110_scp_mem_region memory[PLJ110_SCP_MEM_COUNT];
 /* OUT29 control, IN30 ACK, OUT31 notify, IN32 notify. */
 struct plj110_scp_pin sensor_pin[4];
 uint32_t mbox_base, mbox_set, mbox_clear, mbox_init;
 uint32_t sram_base, sram_size, region_info_op;
 uint32_t reserved[7];
 /* v2: separately qualified startup prerequisites. READY_0 (channel 9)
  * is absent on PLJ110; READY_1 (22) is present. Never assume a CM4 pin. */
 struct plj110_scp_pin ready_pin;
 uint32_t mbox0_base, mbox0_set, mbox0_clear, mbox0_init;
 uint32_t core0_base, core1_base, scpsys_base, vlp_base;
 uint32_t firmware_base, firmware_size;
 uint32_t boot_reserved[18];
};
#endif

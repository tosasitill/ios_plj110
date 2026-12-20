/* LK metadata only. None of these fields grants power, firmware or EMI ownership.
 * MT6993 uses CONNSYS_EMI_FW/soc721a, not gps@.../emi-addr (legacy). */
#ifndef PLJ110_GPS_HANDOFF_H
#define PLJ110_GPS_HANDOFF_H
#include <stdint.h>
#define PLJ110_GPS_HANDOFF_BYTES 64u
#define PLJ110_GPS_LAYOUT_VERIFIED 1u
/* Optional topology proof only: SID3 LNC0_8 / PMIF-P / CONN parent.
 * Does not prove regulator, clock, secure EMI or DMA ownership. */
#define PLJ110_GPS_POWER_LAYOUT_VERIFIED 2u
/* Optional native D-die register topology, still NOT a power/DMA lease. */
#define PLJ110_GPS_POS_LAYOUT_VERIFIED 4u
/* Optional WT_SLP/AFE topology only, NOT RF/clock/exclusive ownership. */
#define PLJ110_GPS_RF_LAYOUT_VERIFIED 8u
/* Optional native low-power/RC bank topology, never a live power lease. */
#define PLJ110_GPS_LP_LAYOUT_VERIFIED 16u
/* Optional CKSYS_TOP selector/HWV topology; not PLL or clock ownership. */
#define PLJ110_GPS_CLOCK_LAYOUT_VERIFIED 32u
/* Optional current NSMPU SR/AID geometry and LK region assignments only.
 * Neither this flag nor a register snapshot grants secure/DMA ownership. */
#define PLJ110_GPS_SMPU_LAYOUT_VERIFIED 64u
struct plj110_gps_handoff {
 uint32_t version, flags, reserve_base, reserve_size;
 uint32_t layout_size, legacy_offset, legacy_size, ap2mcu_offset;
 uint32_t mcu2ap_offset, region_size, data_offset, data_size;
 uint32_t mcu_bus_base, ccif_base, ccif_size, reserved;
};
/* Failure reason carried in `reserved` when the shim could not qualify the
 * layout (version=1, flags without PLJ110_GPS_LAYOUT_VERIFIED). Shim logs
 * are truncated before the GPS lines on USB, so this is the only channel
 * that tells the kernel which qualify step refused. When LAYOUT_VERIFIED
 * is set, reserved must still be 0; a nonzero value there is an invalid
 * handoff and the kernel rejects it exactly as before. */
#define PLJ110_GPS_FAIL_NONE        0u
#define PLJ110_GPS_FAIL_COLLECT     1u /* fdt_collect not PRESENT */
#define PLJ110_GPS_FAIL_PLACEHOLDER 2u /* ADT walk / matches!=1 / no record */
#define PLJ110_GPS_FAIL_CELLS       3u /* #address-cells/#size-cells */
#define PLJ110_GPS_FAIL_RANGES      4u /* non-empty ranges */
#define PLJ110_GPS_FAIL_IDENTITY    5u /* node identities and EMI reservations */
#define PLJ110_GPS_FAIL_REGION      6u /* region index or size */
#define PLJ110_GPS_FAIL_RESERVE     7u /* reserve length */
#define PLJ110_GPS_FAIL_OFFSETS     8u /* CONNSYS offsets */
#define PLJ110_GPS_FAIL_LEGACY      9u /* legacy GPS address */
#define PLJ110_GPS_FAIL_HIF         10u /* HIF bounds */
#define PLJ110_GPS_FAIL_CCIF        11u /* CCIF register */
/* Reason to log when the layout was not accepted. A version!=1 record is
 * the untouched mkadt placeholder (shim walk failed or never ran), and a
 * version=1 record with no reason recorded is classified the same way:
 * in both cases no qualify verdict reached the ADT. */
static inline uint32_t plj110_gps_fail_reason(uint32_t version,
    uint32_t flags, uint32_t reserved)
{
 if (version != 1)
  return PLJ110_GPS_FAIL_PLACEHOLDER;
 if (flags & PLJ110_GPS_LAYOUT_VERIFIED)
  return reserved;
 return reserved ? reserved : PLJ110_GPS_FAIL_PLACEHOLDER;
}
#endif

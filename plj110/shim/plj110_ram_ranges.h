/* Captured PLJ110 iomem + fdt.dtb, 16 KiB pages. End is exclusive.
 * Only this explicit 8+ GiB mode may use these discontiguous ranges.
 * 2026-11-09 (user asked for ~10 GiB): base lowered to 4 GiB and top raised to
 * mblock-22. Not lower: XNU's physmap maps the whole span cacheable, holes
 * included, and below 4 GiB the holes hold TEE/GZ/pvmfw secure carve-outs.
 * The shim still subtracts every live mblock reservation at boot. */
#define PLJ110_RAM_LO 0x100000000ULL
#define PLJ110_RAM_HI 0x37FA00000ULL
#define PLJ110_RAM_SPAN (PLJ110_RAM_HI-PLJ110_RAM_LO)
/* Boot-time carve-out for the MMUP/VCP DRAM (VCP_MEM_TOTAL_SIZE 0x20e000). Runtime
 * contiguous allocation inside the remap window fails once memory is fragmented (364),
 * so the shim removes it from the XNU map and the kernel maps it with ml_io_map. */
#define PLJ110_VCP_DRAM_LO 0x15FC00000ULL
#define PLJ110_VCP_DRAM_HI 0x160000000ULL
#define PLJ110_RAM_USABLE 0x26F740000ULL
static const unsigned long long plj110_ram_ranges[][2] = {
 {0x100000000ULL,0x13CC00000ULL}, /* 159: no mblock below mtksmmu_mpool */
 {0x140000000ULL,0x160000000ULL},
 {0x160DA0000ULL,0x1E03F0000ULL},
 {0x1E3270000ULL,0x1E33F0000ULL},
 {0x1E3540000ULL,0x1E43F0000ULL},
 {0x1EC150000ULL,0x1EC1F0000ULL},
 {0x1EC9D0000ULL,0x1FD9F0000ULL},
 {0x1FE3F0000ULL,0x1FFFF0000ULL},
 {0x200000000ULL,0x33FE00000ULL},
 {0x340000000ULL,0x37FA00000ULL}, /* up to mblock-22 me_gpu_reserved */
};
#define PLJ110_RAM_NR (sizeof(plj110_ram_ranges)/sizeof(plj110_ram_ranges[0]))

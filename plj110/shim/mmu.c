/* Identity-mapped 1:1 MMU + D-cache for the PLJ110 shim (4 KiB granule, 39-bit VA).
 * Device-nGnRnE for 0..2 GiB MMIO, Normal Write-Back for DRAM, and Normal
 * Non-Cacheable (Write-Combining) for the LK framebuffer window. */
#include <stdint.h>
#include "hw.h"

#define DESC_BLOCK 1UL
#define DESC_TABLE 3UL
#define ATTR_INDX(n) ((uint64_t)(n) << 2)
#define AP_RW_EL1 (0UL << 6)
#define SH_IS (3UL << 8)
#define AF (1UL << 10)
#define PXN (1UL << 53)
#define UXN (1UL << 54)

#define BLOCK_DEV  (DESC_BLOCK | ATTR_INDX(0) | AF | AP_RW_EL1 | PXN | UXN)
#define BLOCK_WB   (DESC_BLOCK | ATTR_INDX(1) | SH_IS | AF | AP_RW_EL1)
#define BLOCK_WB_X (BLOCK_WB | PXN | UXN)
#define BLOCK_NC   (DESC_BLOCK | ATTR_INDX(2) | SH_IS | AF | AP_RW_EL1 | PXN | UXN)

static uint64_t l1_table[512] __attribute__((aligned(4096)));
static uint64_t l2_fb_table[512] __attribute__((aligned(4096)));

void shim_mmu_init(void)
{
	/* 0x0000_0000 .. 0x7FFF_FFFF: Device-nGnRnE (TOPRGU, GIC, UFS, USB, DSI, etc.) */
	l1_table[0] = 0x00000000UL | BLOCK_DEV;
	l1_table[1] = 0x40000000UL | BLOCK_DEV;

	/* 0x8000_0000 .. 0xBFFF_FFFF: Normal WB DRAM (shim, payload, pstore). */
	l1_table[2] = 0x80000000UL | BLOCK_WB;

	/* 0xC000_0000 .. 0xFFFF_FFFF: 2 MiB blocks; 0xFC80_0000..0xFFFF_FFFF (FB_BASE) is NC. */
	for (unsigned i = 0; i < 512; i++) {
		uint64_t pa = 0xC0000000UL + ((uint64_t)i << 21);
		l2_fb_table[i] = pa | (pa >= 0xFC800000UL ? BLOCK_NC : BLOCK_WB_X);
	}
	l1_table[3] = (uintptr_t)l2_fb_table | DESC_TABLE;

	/* 0x1_0000_0000 .. 0x3_FFFF_FFFF: Normal WB System RAM (4..16 GiB). */
	for (unsigned i = 4; i < 16; i++)
		l1_table[i] = ((uint64_t)i << 30) | BLOCK_WB_X;

	for (unsigned i = 16; i < 512; i++)
		l1_table[i] = 0;

	/* Attr0=0x00 (Device-nGnRnE), Attr1=0xFF (Normal WB WA), Attr2=0x44 (Normal NC). */
	uint64_t mair = 0x000000000044FF00UL;
	uint64_t ips = rsr("id_aa64mmfr0_el1") & 0xfUL;
	if (ips > 5UL)
		ips = 5UL;
	uint64_t tcr = 25UL | (1UL << 8) | (1UL << 10) | (3UL << 12) | (ips << 32);

	__asm__ volatile(
		"dsb sy\n"
		"msr mair_el1, %0\n"
		"msr tcr_el1, %1\n"
		"msr ttbr0_el1, %2\n"
		"isb\n"
		"tlbi vmalle1\n"
		"dsb sy\n"
		"isb\n"
		"mrs x9, sctlr_el1\n"
		"orr x9, x9, #1\n"
		"orr x9, x9, #4\n"
		"msr sctlr_el1, x9\n"
		"isb\n"
		:
		: "r"(mair), "r"(tcr), "r"((uintptr_t)l1_table)
		: "x9", "memory"
	);
}

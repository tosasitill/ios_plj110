/* Direct LK -> PLJ110XNU payload -> XNU; no firmware-volume or EFI dependency. */
#include <stddef.h>
#include "display_lk.h"
#include "fbconsole.h"
#include "hw.h"
#include "loader.h"
#include "plog.h"
#if PLJ110_USB_RECEIVER
#include "resident.h"
#endif

extern char _head[], _payload_start[], _payload_end[];
#if PLJ110_UFS_ROOT
const char *plj110_ufs_root_boot(uintptr_t,const void *,size_t);
const char *plj110_ufs_native_boot(uintptr_t,const void *,size_t);
#endif
#if PLJ110_UFS_PROBE
int plj110_ufs_probe(uintptr_t);
int plj110_ufs_dma_pending(void);
#endif

extern void plj110_shim_usb_start(void);
extern void shim_mmu_init(void);
void shim_main(uint64_t dtb, uint64_t boot_el)
{
	uint64_t start = rsr("cntpct_el0");
	plog_init();
	plj110_shim_usb_start();
	plog_str("plj110 shim: direct XNU loader\n");
	plog_previous_boot();
	plog_hex("boot EL", boot_el);
	plog_hex("load", (uintptr_t)_head);
	plog_hex("dtb", dtb);
	plog_hex("cntfrq", rsr("cntfrq_el0"));
	plog_hex("shim start ticks", start);
	plog_hex("mpidr", rsr("mpidr_el1"));
	plog_hex("midr", rsr("midr_el1"));
	plog_hex("sctlr", rsr("sctlr_el1"));
	plog_hex("mmfr0", rsr("id_aa64mmfr0_el1"));
	plog_hex("t0", rsr("cntpct_el0"));
	wdt_kick();
	shim_mmu_init();

	/* Preserve LK scanout; legacy diagnostics stay in display.c, unlinked. */
	if (display_lk_console_init((uintptr_t)dtb)) {
		fbconsole_init();
		plog_attach_console(fbconsole_putc, fbconsole_flush);
		plog_str("pan131: S3910 LBP bringup; no-auto-dim; live RAM; reset OFF\n");
		plog_stage("PLJ110: starting loader\n");
	}
	plog_hex("shim display ready ticks", rsr("cntpct_el0"));

#if PLJ110_UFS_PROBE && !PLJ110_UFS_ROOT
    int storage_result=plj110_ufs_probe((uintptr_t)dtb);
    plog_hex("UFS qualification result",(uint64_t)(int64_t)storage_result);
    if(plj110_ufs_dma_pending()) {
        plog_str("UFS: DMA still pending; retaining buffer, XNU handoff blocked\n");
        plog_flush();
        for(;;) {wdt_kick();__asm__ volatile("yield");}
    }
#endif
	const char *why;
	unsigned granule = (rsr("id_aa64mmfr0_el1") >> 20) & 0xf;
	if (granule != 1 && granule != 2)
		why = "CPU does not support the kernel's 16K granule";
	else
#if PLJ110_UFS_NATIVE
        why = plj110_ufs_native_boot((uintptr_t)dtb,_payload_start,(size_t)(_payload_end-_payload_start));
#elif PLJ110_UFS_ROOT
        why = plj110_ufs_root_boot((uintptr_t)dtb,_payload_start,(size_t)(_payload_end-_payload_start));
#elif PLJ110_USB_RECEIVER
		why = usb_receiver_boot((uintptr_t)dtb, _payload_start,
				 (size_t)(_payload_end - _payload_start));
#else
		why = loader_boot((uintptr_t)dtb, _payload_start,
				 (size_t)(_payload_end - _payload_start));

#endif
	plog_stage("PLJ110: loader stopped; details in USB log\n");
	plog_str("loader: ");
	plog_str(why);
#if PLJ110_USB_RECEIVER || PLJ110_UFS_ROOT
    plog_str("\nresident root stopped; keeping screen/log visible\n");
    plog_flush();
    for (;;) { wdt_kick(); __asm__ volatile("yield"); }
#else
	plog_str("\nreset\n");
	plog_flush();
	/* Long enough for the pstore mirror to settle before the warm reset that
	 * exposes it, short enough that a failed attempt is not a long wait. */
	wait_ms(8000);
	reboot();
#endif
}

void shim_exception(uint64_t esr, uint64_t elr, uint64_t far)
{
	plog_stage("plj110 shim EXCEPTION\n");
	plog_hex("esr", esr);
	plog_hex("elr", elr);
	plog_hex("far", far);
	plog_flush();
	/* No MMIO probes or exception skipping on the recovery path. */
	reboot();
}

/* Reached only if the EL2 setup in start.S traps before the ERET to EL1. */
void shim_el2_exception(uint64_t esr, uint64_t elr, uint64_t far)
{
	plog_stage("plj110 shim EL2 EXCEPTION\n");
	plog_hex("esr", esr);
	plog_hex("elr", elr);
	plog_hex("far", far);
	plog_flush();
	reboot();
}

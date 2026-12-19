/*
 * PLJ110 diagnostic, called with DAIF masked from the plain-arm64 kernel.
 * Same-value key writes test access without changing firmware key state.
 * Only synchronous instruction faults within this leaf may use recovery.
 */
	.text
	.p2align 2
	.arch armv8.3-a
	.globl _plj110_pac_probe_el1
_plj110_pac_probe_el1:
	mrs	x8, SCTLR_EL1
	mov	x9, #0x101
	.globl _plj110_pac_probe_begin
_plj110_pac_probe_begin:
	.macro PLJ110_PAC_CHECK_KEY reg
	mrs	x10, \reg
	msr	\reg, x10
	mov	x10, xzr
	.endm
	PLJ110_PAC_CHECK_KEY APIAKeyLo_EL1
	PLJ110_PAC_CHECK_KEY APIAKeyHi_EL1
	PLJ110_PAC_CHECK_KEY APIBKeyLo_EL1
	PLJ110_PAC_CHECK_KEY APIBKeyHi_EL1
	PLJ110_PAC_CHECK_KEY APDAKeyLo_EL1
	PLJ110_PAC_CHECK_KEY APDAKeyHi_EL1
	PLJ110_PAC_CHECK_KEY APDBKeyLo_EL1
	PLJ110_PAC_CHECK_KEY APDBKeyHi_EL1
	PLJ110_PAC_CHECK_KEY APGAKeyLo_EL1
	PLJ110_PAC_CHECK_KEY APGAKeyHi_EL1
	mov	x9, #0x102
	orr	x10, x8, #(1 << 31)	/* EnIA */
	msr	SCTLR_EL1, x10
	isb
	adr	x10, _plj110_pac_probe_begin
	mov	x11, #1
	mov	x12, #2
	mov	x13, x10
	pacia	x13, x11
	mov	x14, x10
	pacia	x14, x12
	cmp	x13, x10
	ccmp	x14, x10, #0, eq
	b.eq	Lplj110_pac_unchanged
	autia	x13, x11
	cmp	x13, x10
	b.ne	Lplj110_pac_bad_auth
	autia	x14, x12
	cmp	x14, x10
	b.ne	Lplj110_pac_bad_auth
	mov	x9, #0x103
	pacga	x13, x10, x11
	pacga	x14, x10, x11
	cmp	x13, x14
	b.ne	Lplj110_pac_bad_generic
	pacga	x14, x10, x12
	cmp	x13, x14
	b.eq	Lplj110_pac_bad_generic
	mov	x9, #0
	.globl _plj110_pac_probe_end
_plj110_pac_probe_end:
	b	Lplj110_pac_restore
Lplj110_pac_unchanged:
	mov	x9, #2
	b	Lplj110_pac_restore
Lplj110_pac_bad_auth:
	mov	x9, #3
	b	Lplj110_pac_restore
Lplj110_pac_bad_generic:
	mov	x9, #4
	.globl _plj110_pac_probe_fault
_plj110_pac_probe_fault:
Lplj110_pac_restore:
	msr	SCTLR_EL1, x8
	isb
	mov	x10, xzr
	mov	x13, xzr
	mov	x14, xzr
	mov	x0, x9
	ret

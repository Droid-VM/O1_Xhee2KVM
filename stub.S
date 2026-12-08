/* SPDX-License-Identifier: GPL-2.0 */
/*
 * xhee-kvm: guest boot stub.
 *
 * XHEE forwards a guest's device access to the host only for pages the guest
 * itself has registered with the pKVM "MMIO guard" hypercall; an access to any
 * other unmapped address gets a data abort injected straight back into the
 * guest.  Guests built with pKVM guest support register their devices as they
 * ioremap them.  Everything else -- firmware, older kernels, other operating
 * systems -- would die on its first UART write.
 *
 * So the first code a vCPU runs is this stub, placed by the host in a few pages
 * of guest physical memory that no guest OS is told about.  It walks a table of
 * MMIO ranges, registers every page, puts the interrupts into Group 1, loads
 * the registers the VMM asked for and jumps to the VMM's entry point.  It runs
 * at EL1 with the MMU off, uses no stack, and is position independent.
 *
 * About the interrupt groups.  XHEE's interrupt controller starts with every
 * interrupt in Group 0 and delivers Group 1 only.  It also does not set
 * GICD_CTLR.DS, so firmware written to the GIC specification concludes that
 * somebody more privileged has sorted the groups out already and leaves them
 * alone.  Here that somebody is this stub: the boot vCPU's SGIs and PPIs, and
 * every SPI the distributor says it has.  An operating system that starts
 * further vCPUs has to do the same for their SGIs and PPIs, as Linux and the
 * BSDs do; the stub only ever runs on the boot vCPU.
 *
 * For a guest whose interrupt controller is answered by the host (sgic.c) the
 * stub is the only thing that will ever write XHEE's own, which that guest is
 * not shown.  It then also gives every interrupt one priority, enables every
 * SPI and the SGIs and PPIs it is told to, and switches the distributor on:
 * in that order, since an interrupt that is enabled and still in Group 0
 * stops the core.
 *
 * Layout of the stub region (see xk.h):
 *   +0x0000  this code
 *   +0x0800  register block: x0, x1, x2, x3, entry, GICD base, GICR base,
 *            what to set up beyond the groups (0: nothing; bits 0 to 4 for
 *            the vCPU's own priorities, the SPIs', the vCPU's own enables,
 *            the SPIs', the distributor; the priority in bits 8-15), the
 *            vCPU's own interrupts to enable
 *   +0x1000  device tree shown to XHEE
 *   +0x2000  table of { base, pages }, terminated by pages == 0
 *
 * Each range is walked downwards and the table is ordered coldest first: XHEE
 * keeps registered pages on a list it searches newest first.
 */
#include <linux/linkage.h>

	.section .rodata, "a"
	.balign	8
SYM_DATA_START(xk_stub_begin)
	adr	x9, xk_stub_begin + 0x2000
1:	ldp	x10, x11, [x9], #16
	cbz	x11, 3f
	add	x10, x10, x11, lsl #12
2:	sub	x10, x10, #0x1000
	movz	w0, #0x0007			/* MMIO_GUARD_MAP */
	movk	w0, #0xc600, lsl #16
	mov	x1, x10
	mov	x2, xzr
	mov	x3, xzr
	hvc	#0
	subs	x11, x11, #1
	b.ne	2b
	b	1b
3:	adr	x9, xk_stub_begin + 0x800
	ldp	x12, x13, [x9, #40]		/* GICD, this vCPU's GICR; 0 = leave alone */
	cbz	x12, 5f
	mov	w14, #0xffffffff
	add	x15, x13, #0x10, lsl #12	/* SGI and PPI frame */
	str	w14, [x15, #0x80]		/* GICR_IGROUPR0 */
	ldr	w15, [x12, #4]			/* GICD_TYPER: 32 * (n + 1) interrupt ids */
	and	x15, x15, #0x1f
4:	cbz	x15, 6f
	add	x16, x12, x15, lsl #2
	str	w14, [x16, #0x80]		/* GICD_IGROUPR<n>, n = 1 and up */
	sub	x15, x15, #1
	b	4b
6:	ldp	x17, x10, [x9, #56]		/* what else to set up, the vCPU's own enables */
	cbz	x17, 5f
	ubfx	w16, w17, #8, #8		/* the priority, in each byte of a word */
	orr	w16, w16, w16, lsl #8
	orr	w16, w16, w16, lsl #16
	tbz	w17, #0, 12f
	add	x15, x13, #0x10, lsl #12
	add	x15, x15, #0x400		/* GICR_IPRIORITYR0-7 */
	mov	x11, #8
7:	str	w16, [x15]			/* no writeback: XHEE is told nothing about such a store */
	add	x15, x15, #4
	subs	x11, x11, #1
	b.ne	7b
12:	ldr	w11, [x12, #4]
	and	x11, x11, #0x1f			/* SPI words 1 to n, as above */
	tbz	w17, #1, 9f
	add	x15, x12, #0x420		/* GICD_IPRIORITYR8 and up: eight to a word of interrupts */
	lsl	x4, x11, #3
8:	cbz	x4, 9f
	str	w16, [x15]
	add	x15, x15, #4
	sub	x4, x4, #1
	b	8b
9:	tbz	w17, #2, 13f
	add	x15, x13, #0x10, lsl #12
	str	w10, [x15, #0x100]		/* GICR_ISENABLER0 */
13:	tbz	w17, #3, 11f
10:	cbz	x11, 11f
	add	x16, x12, x11, lsl #2
	str	w14, [x16, #0x100]		/* GICD_ISENABLER<n> */
	sub	x11, x11, #1
	b	10b
11:	tbz	w17, #4, 5f
	mov	w16, #0x12			/* affinity routing, Group 1 */
	str	w16, [x12]			/* GICD_CTLR */
5:	ldp	x0, x1, [x9]
	ldp	x2, x3, [x9, #16]
	ldr	x4, [x9, #32]
	mov	x17, xzr
	mov	x9, xzr
	mov	x10, xzr
	mov	x11, xzr
	mov	x12, xzr
	mov	x13, xzr
	mov	x14, xzr
	mov	x15, xzr
	mov	x16, xzr
	br	x4
SYM_DATA_END_LABEL(xk_stub_begin, SYM_L_GLOBAL, xk_stub_end)

/* SPDX-License-Identifier: GPL-2.0 */
/*
 * xhee-kvm: SVE predicate state.
 *
 * XHEE switches the 128-bit FP/SIMD registers between Android and a guest and
 * nothing else.  On hardware whose only vector length is 128 bits that covers
 * the Z registers, but not P0-P15 and FFR, which a guest using SVE needs to
 * keep across an exit just as much.  These two routines carry them.
 *
 * The instructions are emitted through the kernel's own macros, which encode
 * them by hand, so no assembler support for SVE is needed.
 */
#include <linux/linkage.h>
#include <asm/assembler.h>
#include <asm/fpsimdmacros.h>

/* void xk_sve_save_preds(void *buf) */
SYM_FUNC_START(xk_sve_save_preds)
 _for n, 0, 15,	_sve_str_p	\n, 0, \n
		_sve_rdffr	0
		_sve_str_p	0, 0, 16
		_sve_ldr_p	0, 0, 0
	ret
SYM_FUNC_END(xk_sve_save_preds)

/* void xk_sve_load_preds(const void *buf) */
SYM_FUNC_START(xk_sve_load_preds)
		_sve_ldr_p	0, 0, 16
		_sve_wrffr	0
 _for n, 0, 15,	_sve_ldr_p	\n, 0, \n
	ret
SYM_FUNC_END(xk_sve_load_preds)

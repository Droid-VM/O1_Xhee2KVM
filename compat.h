/* SPDX-License-Identifier: GPL-2.0 */
/*
 * xhee2kvm: what is not the same in every kernel the module is built for.
 *
 * The module is written against android17-6.18, the kernel of the XRING O1 on
 * HyperOS 4, and is also built for android15-6.6, which the same phones run on
 * the systems before that.  Whatever the older kernel names or shapes
 * differently is put right here, so that the rest of the source reads the way
 * it does for the newer one.  Two things are more than a name and are said
 * where they happen: how long the floating-point registers are held (vcpu.c),
 * and that the older kernel knows nothing of the instruction counter (pmu.c).
 */
#ifndef _XK_COMPAT_H
#define _XK_COMPAT_H

#include <linux/version.h>
#include <linux/eventfd.h>
#include <linux/file.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <asm/neon.h>

/* get_unaligned_*() and put_unaligned_*(): moved out of asm/ in 6.12. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>
#endif

/*
 * struct kvm_run's immediate_exit.  Inside the kernel the field has had
 * another name since 6.9, to keep KVM's own code off it.
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
#define xk_immediate_exit(run)	READ_ONCE((run)->immediate_exit__unsafe)
#else
#define xk_immediate_exit(run)	READ_ONCE((run)->immediate_exit)
#endif

/*
 * The floating-point registers, for as long as a guest may have left its own
 * in them.  From 6.18 the caller gives the kernel somewhere to keep them should
 * the thread lose its CPU meanwhile; before that there is nothing to give.
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 18, 0)
#define xk_fp_begin(buf)	kernel_neon_begin(buf)
#define xk_fp_end(buf)		kernel_neon_end(buf)
#else
#define xk_fp_begin(buf)	kernel_neon_begin()
#define xk_fp_end(buf)		kernel_neon_end()
#endif

/*
 * Before 6.8, kernel_neon_begin() keeps softirqs off until kernel_neon_end():
 * that was how the kernel kept the registers from being used under it.  A trip
 * into a guest lies between the two, so on such a kernel whatever softirq a
 * hardware interrupt raised during the trip waits for the trip's end.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
#define xk_fp_holds_softirqs()	true
#else
#define xk_fp_holds_softirqs()	false
#endif

/* hrtimer_setup() and its sleeper: 6.13.  Before, init and then the function. */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 13, 0)
static inline void xk_hrtimer_setup(struct hrtimer *timer,
				    enum hrtimer_restart (*fn)(struct hrtimer *),
				    clockid_t clock, enum hrtimer_mode mode)
{
	hrtimer_init(timer, clock, mode);
	timer->function = fn;
}
#define hrtimer_setup(timer, fn, clock, mode)	xk_hrtimer_setup(timer, fn, clock, mode)
#define hrtimer_setup_sleeper_on_stack(sl, clock, mode)	\
	hrtimer_init_sleeper_on_stack(sl, clock, mode)
#endif

/* eventfd_signal() counted until 6.8; the count was always one. */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 8, 0)
#define xk_eventfd_signal(ctx)	eventfd_signal(ctx, 1)
#else
#define xk_eventfd_signal(ctx)	eventfd_signal(ctx)
#endif

/* A struct fd's file by accessor: 6.12. */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
#define fd_file(f)	((f).file)
#define fd_empty(f)	(!(f).file)
#endif

#endif /* _XK_COMPAT_H */

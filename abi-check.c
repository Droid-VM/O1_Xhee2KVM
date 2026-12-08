// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: refuse to build against the wrong kernel.
 *
 * The phone's kernel checks the symbols a module imports and nothing else.
 * This module also reads and writes kernel structures directly, through
 * inline functions such as current->mm or mmgrab(); if the tree it is built
 * against lays one of them out differently, the result loads fine and then
 * corrupts memory.  That is not hypothetical: one configuration option of
 * difference (CONFIG_SCHED_CLASS_EXT) moved every field of task_struct that
 * this module uses.
 *
 * The header is generated from a running kernel's own type information
 * (/sys/kernel/btf/vmlinux) and states where every member of every structure
 * of interest really is.  If this file compiles, the tree agrees with that
 * phone.  The build names the header (XK_ABI, see Kbuild); without one this
 * file is not compiled.
 */
#include <linux/arm-smccc.h>
#include <linux/cpumask.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/ioport.h>
#include <linux/kref.h>
#include <linux/kvm.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/mm_types.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/poll.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/stddef.h>
#include <linux/timer.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <asm/processor.h>
#include <asm/ptrace.h>
#include <asm/thread_info.h>

#define XK_ABI_CHECK
#define XK_ABI_SIZE(type, size)						\
	static_assert(sizeof(type) == (size),				\
		      #type " has a different size on the target kernel")
#define XK_ABI_OFF(type, member, off)					\
	static_assert(offsetof(type, member) == (off),			\
		      #type "." #member " is at a different offset on the target kernel")

#include XK_ABI_HEADER

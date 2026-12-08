// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: what a guest did with the time it was given.
 *
 * XHEE does not trap WFI and tells the host nothing about a guest that is
 * waiting, so from here a vCPU that idles looks exactly like one that
 * computes: both stay in the guest until the next tick kicks them out.  The
 * activity monitors tell them apart.  Two of the four architected counters
 * are used:
 *
 *   - the constant-frequency cycle counter, which stops while the core sits in
 *     WFI or WFE.  Against the system counter, which never stops, it gives the
 *     share of a trip into the guest that was spent executing;
 *
 *   - instructions retired.
 *
 * Both count XHEE's own entry and exit work as well, which is the same every
 * time and so only moves the floor.
 *
 * What is done with it
 * --------------------
 *
 * A guest that idles is woken by every tick for nothing: it comes out of WFI
 * because the physical interrupt that ends the trip is a wake-up event, goes
 * once round its idle loop, and waits again.  Measured on this hypervisor
 * with a Linux 6.18 guest, XHEE's own round trip retires about 2700
 * instructions and the guest's turn of the idle loop another 430 to 850,
 * depending on whether its tick is stopped; taking a timer interrupt on top
 * costs 4000 more.  A Linux 7.0 guest (Ubuntu 26.04) goes round its idle loop
 * in anything from 600 to 1300, and the cheapest trip of all that it makes
 * with an interrupt retires 3100 more than its cheapest without.  None of
 * these numbers is built in but the margin between the two, idle_insns.  What
 * is kept, per vCPU, is the fewest instructions any quiet trip has retired
 * (the floor), and a trip is an idle one if
 *
 *   - the tick ended it and no interrupt was queued for it,
 *   - the core spent most of it waiting, and
 *   - it retired no more than the floor plus idle_insns.
 *
 * The third is what tells a guest that only went round its idle loop from one
 * that also took an interrupt nobody out here knew of, which can only have
 * come from a sibling.  A guest that is alone in its VM has no sibling: the
 * first two say that it waits and that nothing is on its way, and that is all
 * there is to know (idle_alone).  It matters for a guest whose idle loop is
 * long.  Windows 11 goes round its own in 11,800 instructions, the same every
 * time; a trip that a kick ends half-way round leaves the rest to the next
 * one, which is then the cheapest quiet trip seen and the floor, and every
 * whole round after it is 1500 too many for a long while.  Measured on one
 * vCPU of an idle Windows desktop: 8700 trips a second with the third
 * condition, the core executing for a third of the time and the thread asleep
 * for a fifth; some 400 trips a second without, executing for a twelfth
 * (Windows' own Task Manager put its load at 11 %) and asleep for nine tenths.
 *
 * A vCPU thread whose guest is seen to idle sleeps in the host instead of going
 * back in, until
 *
 *   - its guest's own timer is due (the registers were saved on the way out);
 *   - an interrupt is queued for it;
 *   - a sibling may have sent it one (below);
 *   - or, failing all of those, a while has passed: a millisecond the first
 *     time, idle_poll_us from then on (see the last section).
 *
 * Everything errs towards running.  A trip that cannot be shown to be idle
 * counts as activity.
 *
 * What one vCPU sends another
 * ---------------------------
 *
 * XHEE queues an interrupt that one vCPU sends another and hands it over when
 * the target next goes in.  It does not interrupt the target and it says
 * nothing out here, so a target that is asleep in the host, or sitting in its
 * guest waiting, has to be sent in to look by somebody who cannot see what
 * there is to look for.
 *
 * What can be seen is that the sender asked.  A guest cannot reach a sibling
 * by itself: it writes ICC_SGI1R_EL1, or a register of the interrupt
 * controller, and both exist only as XHEE's emulation, so each is an exception
 * that XHEE takes from the guest and returns from.  The performance monitors
 * count exceptions by kind and by the level they come from, and Android's
 * kernel may use them under XHEE for EL0 and EL1, a guest's included.  Two
 * counters on each CPU a guest runs on are read on either side of a trip (and
 * a third, of instructions, for the question at the end of this comment):
 *
 *   - traps of an instruction that are not taken where it executes.  The
 *     system register write that sends an SGI is one; so is an SMC;
 *   - data aborts that are not taken where they happen.  An access to the
 *     distributor is one; so is the access to a device that ends a trip, which
 *     is taken off again.
 *
 * A trip during which neither moved had nothing to do with XHEE and cannot
 * have sent anybody anything, whatever else the guest did: a timer interrupt
 * taken and a task run on the same vCPU disturb no sibling.  After a trip
 * during which one did, every sibling is told (below).  Measured: sending one
 * SGI is one trap, taking one is none.
 *
 * The two events are not among those a core has to have, and nothing says
 * whether it has them.  A CPU's counters are therefore believed once each has
 * been seen to move during a trip there, which the interrupts a guest sends
 * while it starts see to, and not at all if the access that ended a trip was
 * ever not counted.  Until then, and where the counters cannot be had, every
 * trip that is not idle counts as one that may have sent something, which is
 * as much as the instruction count can say: the margin for an idle trip is
 * small enough that taking an interrupt exceeds it.
 *
 * How long a trip lasts
 * ---------------------
 *
 * Looking is what all of that costs, and what an interrupt between two vCPUs
 * waits for: XHEE hands such an interrupt over when the target next goes in,
 * and the sender's own trip has to end before anybody out here knows that
 * there may be one.  So a trip lasts no longer than it must.  Every trip ends
 * at a time of its own (timer.c), and this file says when:
 *
 *   - A guest that was waiting when it last came out is given a look: what an
 *     idle trip is known to cost, plus look_us, long enough to see it wait
 *     again if it has nothing to do.  That is, when there may be something for
 *     it: the thread slept, an interrupt was queued from here, or a sibling
 *     may have sent it one since.  With nothing of the kind it is left in
 *     until the grid; it only waits there, and is fetched out when a sibling
 *     does send something (below).
 *
 *   - A guest that was waiting and is found at work when a trip ends has just
 *     woken, and is the one most likely to wake another, which nobody learns
 *     of before its trip is over.  Its next trip is as long as the rest of its
 *     work is expected to take, going by how long it has worked between two
 *     waits lately; never more than twice the last, and exactly that once it
 *     has worked for longer than usual.  So after t microseconds of work, what
 *     it sent is known of within about t more, and where its work is always
 *     the same, as when two vCPUs hand something back and forth, soon after
 *     it is done.  At half a slice this stops, and trips run to the grid like
 *     those of any busy vCPU.
 *
 *   - A trip that starts with an interrupt queued from here, for a guest that
 *     was at work and not being kept short already, starts such a series a
 *     little longer.
 *
 * And when a trip ends that may have sent something, every sibling that is
 * asleep is woken to look, and every sibling that is in its guest and was
 * waiting when last seen is kicked out of it, to go straight back in and be
 * handed what may have been sent.
 *
 * A look that finds nothing makes the next sleep deaf to siblings for a while:
 * 50 microseconds, doubling with every further such look up to idle_gap_us,
 * and back to none when a look finds something.  An interrupt from a sibling
 * to a vCPU that has not been sent one lately can therefore be that late.
 * Interrupts from outside the guest, and its own timer, wake it at once
 * regardless.
 *
 * When to leave
 * -------------
 *
 * A guest that has just stopped work is looked in on once more, briefly, and
 * if that trip is an idle one the thread leaves.  Two sightings a look apart
 * are asked for because a guest that waits for a lock, or in udelay(), sits
 * in WFE or WFET for tens of microseconds and looks no different while it
 * does.
 *
 * Leaving has a price, the way down into a deep idle state and back.  So the
 * thread stays for some idle trips more where leaving has been seen not to
 * pay, the way KVM's halt polling does: a sleep that something cuts short
 * while it is young, with work for the guest, doubles their number (up to
 * idle_linger_us worth); any other sleep takes one off.  A sleep that ends
 * because the guest's own timer is due has not been cut short, however soon
 * that is: the time was known.
 *
 * Known, but the thread is not back by then.  A core that has gone into a
 * deep idle state is a millisecond late for a timer on this phone, several at
 * worst, and the task it wakes is charged for a core that has yet to reach
 * its speed.  Two things are done about it:
 *
 *   - A sleep that is to last less than idle_shallow_us keeps its core out of
 *     the deep states meanwhile, by a resume latency limit on the CPU device.
 *     Measured on the middle cores: back 100 microseconds late instead of
 *     1000, for a quarter of the cycles.  The two largest cores take no notice
 *     of the limit unless the other of them is awake.
 *
 *   - A sleep for the guest's timer ends early by as long as coming back has
 *     lately been taking, and what is left of the wait is spent in the guest,
 *     in a trip that ends when the timer is due.  A guest that sets a timer
 *     for less than that ahead is not left at all.
 *
 * What cannot be told apart is an idle guest from one that waits with a
 * timeout of its own (WFIT/WFET, or WFE on the event stream, as udelay() does
 * on these cores and a contended spinlock does everywhere): both sit still
 * with no interrupt due, and the second kind of wait only goes on when the
 * guest is run.  What does tell them apart, for a guest whose idle loop is
 * more than a few instructions, is that going round it shows.  The performance
 * monitors count the instructions the guest itself retires (below), and a
 * guest that a kick found waiting has retired a few dozen if it only went
 * back to waiting for its lock, and several hundred if it went round an idle
 * loop: Linux 6.18 at least 430, Linux 7.0 at least 350.  Fewer than 250 is
 * taken for the first kind, and a guest last seen like that is looked at again
 * after a millisecond, then two, four and so on up to ten, so a wait of that
 * kind is at worst so much longer than asked; never shorter.  A guest
 * last seen to go round its idle loop is idle, and with nothing due it is not
 * looked at again for idle_poll_us.  Where the count is not to be had, or the
 * idle loop is shorter than that, every wait is taken for the first kind.
 *
 * Android's kernel reads the same counters on every CPU that advertises them
 * (cpu_amu_enable), so a core whose ID register shows the extension can be
 * read from EL1 without trapping.  Whether the counters are enabled and what
 * rate the constant one runs at is checked here per CPU rather than assumed.
 */
#include <linux/cpumask.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/log2.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/moduleparam.h>
#include <linux/percpu.h>
#include <linux/perf_event.h>
#include <linux/pm_qos.h>
#include <linux/cpu.h>
#include <linux/seq_file.h>
#include <linux/smp.h>
#include <linux/wait.h>
#include <clocksource/arm_arch_timer.h>
#include <asm/cpufeature.h>
#include <asm/cputype.h>
#include <asm/processor.h>
#include <asm/sysreg.h>

#include "xk.h"

bool xk_amu_ok;

static bool xk_idle = true;
module_param_named(idle, xk_idle, bool, 0644);
MODULE_PARM_DESC(idle, "Let a vCPU thread sleep while its guest idles (needs the activity monitors)");

static unsigned int xk_idle_poll_us = 100000;
module_param_named(idle_poll_us, xk_idle_poll_us, uint, 0644);
MODULE_PARM_DESC(idle_poll_us, "Longest a sleeping vCPU thread stays away from its guest with nothing due");

static unsigned int xk_idle_spin_insns = 400;
module_param_named(idle_spin_insns, xk_idle_spin_insns, uint, 0644);
MODULE_PARM_DESC(idle_spin_insns, "A guest found waiting that has retired fewer instructions of its own than this is taken to wait for a lock or a delay, not to idle");

static unsigned int xk_idle_shallow_us = 10000;
module_param_named(idle_shallow_us, xk_idle_shallow_us, uint, 0644);
MODULE_PARM_DESC(idle_shallow_us, "A vCPU thread that sleeps for less than this keeps its core out of deep idle states meanwhile (0: never)");

static bool xk_idle_refused = true;
module_param_named(idle_refused, xk_idle_refused, bool, 0644);
MODULE_PARM_DESC(idle_refused, "A guest that keeps asking firmware for an idle state the phone does not have, and is turned down each time, is taken to wait (off: it runs flat out for as long as it has nothing to do)");
static bool xk_idle_alone = true;
module_param_named(idle_alone, xk_idle_alone, bool, 0644);
MODULE_PARM_DESC(idle_alone, "A guest with one vCPU idles when it waits with nothing on its way, however long its idle loop is (off: idle_insns holds for it too)");
static unsigned int xk_idle_insns = 1500;
module_param_named(idle_insns, xk_idle_insns, uint, 0644);
MODULE_PARM_DESC(idle_insns, "Instructions an idle trip may retire beyond the fewest seen");

static unsigned int xk_idle_linger_us = 4000;
module_param_named(idle_linger_us, xk_idle_linger_us, uint, 0644);
MODULE_PARM_DESC(idle_linger_us, "Longest a vCPU thread keeps an idle guest on its core where leaving has not paid; also how young a sleep must be cut short to count as that");

static bool xk_watch = true;
module_param_named(watch, xk_watch, bool, 0444);
MODULE_PARM_DESC(watch, "Tell from the performance monitors whether a guest sent its siblings anything (off: assume so after every trip that is not idle)");

static unsigned int xk_idle_share_us = 1000;
module_param_named(idle_share_us, xk_idle_share_us, uint, 0644);
MODULE_PARM_DESC(idle_share_us, "On a core two vCPUs share: how long an idle one stays away before it looks for what a sibling sent it");

static unsigned int xk_look_us = 28;
module_param_named(look_us, xk_look_us, uint, 0644);
MODULE_PARM_DESC(look_us, "How long a trip made to look in on an idle guest waits, beyond what an idle trip costs anyway");

static unsigned int xk_idle_gap_us = 2000;
module_param_named(idle_gap_us, xk_idle_gap_us, uint, 0644);
MODULE_PARM_DESC(idle_gap_us, "Longest an idle vCPU stays away from what its siblings do, once looks have kept finding nothing (0: never stays away)");

#define XK_IDLE_LEARN		8	/* quiet trips before the floor is believed */
#define XK_IDLE_POLL_MIN_US	1000
#define XK_IDLE_POLL_SPIN_US	10000	/* longest a guest that may only be waiting for a lock or a delay is left alone */
#define XK_IDLE_WAIT_MIN_US	16	/* least time waiting for a trip to count as quiet */
#define XK_IDLE_SLEEP_MIN_US	200	/* not worth leaving for less */
#define XK_IDLE_COST_US		40	/* what an idle trip costs, until it has been measured */
#define XK_IDLE_GAP_MIN_US	50	/* the first stay away after a look for nothing */
#define XK_IDLE_OWED_SLACK_US	10	/* a trip that came out this close to its time ran its course */
#define XK_IDLE_LEAD_MAX_US	2000	/* most a sleep for the guest's timer is ended early */
#define XK_IDLE_UNPAID		4	/* stays in a row that only the guest's own timer ended, before staying is cut back */
#define XK_IDLE_SHALLOW_US	100	/* the resume latency a core is held to: above WFI's, below any other state's */

/*
 * How long a trip lasts that only has to show whether the guest has anything
 * to do, in ticks: what an idle trip spends executing, going in and coming
 * out, and then long enough waiting for the wait to be told from noise.
 */
static u64 xk_idle_look(const struct xk_idle_state *id)
{
	return (id->cost ?: xk_us_to_ticks(XK_IDLE_COST_US)) +
	       xk_us_to_ticks(max_t(unsigned int, READ_ONCE(xk_look_us),
				    XK_IDLE_WAIT_MIN_US + 4));
}

/*
 * The least a trip of a guest at work is given.  Half a look was the rule, and
 * on a core that takes longer than that to go in and come out again (the
 * little ones here: 18 to 43 microseconds, by the clock they are run at) it
 * left the guest a few microseconds of each trip: work for one trip was done
 * in four.  So: what going in and out costs, and a little on top.
 */
static u64 xk_idle_least(const struct xk_idle_state *id)
{
	return max(xk_idle_look(id) / 2,
		   (id->cost ?: xk_us_to_ticks(XK_IDLE_COST_US)) +
		   xk_us_to_ticks(XK_IDLE_WAIT_MIN_US));
}

/* Constant-counter cycles per system-counter tick on this CPU, 16.16. */
static DEFINE_PER_CPU(u64, xk_amu_ratio);

/*
 * The exceptions XHEE takes from below it (see the top of the file).  These
 * are numbers of the common event space, "exception taken, ... not taken
 * locally"; Arm's cores have had them since the Cortex-A7x, but no register
 * says so.
 */
static const struct {
	u32 type;
	u64 config;
} xk_pmu_event[XK_PMU_KINDS] = {
	[XK_TRAP_OTHER] = { PERF_TYPE_RAW, 0x8d },	/* EXC_TRAP_OTHER */
	[XK_TRAP_ABORT] = { PERF_TYPE_RAW, 0x8c },	/* EXC_TRAP_DABORT */
	[XK_PMU_BELOW]  = { PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS },
};

struct xk_trap_cpu {
	struct perf_event *ev[XK_PMU_KINDS];
	bool seen[XK_TRAP_KINDS];	/* has counted during a trip on this CPU */
	bool bad;			/* did not count what it had to */
};
static DEFINE_PER_CPU(struct xk_trap_cpu, xk_trap_cpu);
static DEFINE_MUTEX(xk_watch_lock);
static unsigned int xk_watch_users;

/*
 * A core that vCPU threads sleep on for a short while is held to a resume
 * latency that only WFI meets.  One request per CPU, shared by whoever sleeps
 * there.
 */
struct xk_shallow {
	struct dev_pm_qos_request req;
	struct mutex lock;
	unsigned int users;
	bool added;
};
static DEFINE_PER_CPU(struct xk_shallow, xk_shallow);

static void xk_shallow_get(int cpu)
{
	struct xk_shallow *sh = per_cpu_ptr(&xk_shallow, cpu);

	mutex_lock(&sh->lock);
	if (!sh->users++ && sh->added)
		dev_pm_qos_update_request(&sh->req, XK_IDLE_SHALLOW_US);
	mutex_unlock(&sh->lock);
}

static void xk_shallow_put(int cpu)
{
	struct xk_shallow *sh = per_cpu_ptr(&xk_shallow, cpu);

	mutex_lock(&sh->lock);
	if (!--sh->users && sh->added)
		dev_pm_qos_update_request(&sh->req, PM_QOS_RESUME_LATENCY_NO_CONSTRAINT);
	mutex_unlock(&sh->lock);
}

static void xk_shallow_setup(void)
{
	int cpu;

	for_each_possible_cpu(cpu)
		mutex_init(&per_cpu_ptr(&xk_shallow, cpu)->lock);
	for_each_cpu(cpu, &xk_guest_cpus) {
		struct xk_shallow *sh = per_cpu_ptr(&xk_shallow, cpu);
		struct device *dev = get_cpu_device(cpu);

		sh->added = dev && dev_pm_qos_add_request(dev, &sh->req, DEV_PM_QOS_RESUME_LATENCY,
							  PM_QOS_RESUME_LATENCY_NO_CONSTRAINT) >= 0;
		if (!sh->added)
			xk_dbg(1, "cpu %d: no resume latency limit to be had\n", cpu);
	}
}

static void xk_shallow_release(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct xk_shallow *sh = per_cpu_ptr(&xk_shallow, cpu);

		if (sh->added)
			dev_pm_qos_remove_request(&sh->req);
		sh->added = false;
	}
}

/* With interrupts off.  False if this CPU's counters are not all running. */
bool xk_pmu_read(u64 *pmu)
{
	const struct xk_trap_cpu *tc = this_cpu_ptr(&xk_trap_cpu);
	unsigned int k;

	for (k = 0; k < XK_PMU_KINDS; k++) {
		struct perf_event *ev = READ_ONCE(tc->ev[k]);

		if (!ev || perf_event_read_local(ev, &pmu[k], NULL, NULL))
			return false;
	}
	return true;
}

/*
 * The counters are held for as long as a VM exists: three of each guest CPU's
 * ten are not to be kept from Android for nothing.
 */
void xk_watch_get(void)
{
	struct perf_event_attr attr = {
		.size = sizeof(attr),
		.pinned = 1,
		.exclude_hv = 1,
	};
	unsigned int k;
	int cpu;

	mutex_lock(&xk_watch_lock);
	if (xk_watch_users++ || !xk_amu_ok || !xk_watch)
		goto out;
	for_each_cpu(cpu, &xk_guest_cpus) {
		struct xk_trap_cpu *tc = per_cpu_ptr(&xk_trap_cpu, cpu);

		for (k = 0; k < XK_PMU_KINDS; k++) {
			struct perf_event *ev;

			attr.type = xk_pmu_event[k].type;
			attr.config = xk_pmu_event[k].config;
			ev = perf_event_create_kernel_counter(&attr, cpu, NULL, NULL, NULL);
			if (IS_ERR(ev)) {
				xk_dbg(1, "cpu %d: no counter for event %u:%#llx (%ld)\n",
				       cpu, attr.type, attr.config, PTR_ERR(ev));
				continue;
			}
			WRITE_ONCE(tc->ev[k], ev);
		}
	}
out:
	mutex_unlock(&xk_watch_lock);
}

static void xk_watch_release(void)
{
	unsigned int k;
	int cpu;

	for_each_possible_cpu(cpu) {
		struct xk_trap_cpu *tc = per_cpu_ptr(&xk_trap_cpu, cpu);

		for (k = 0; k < XK_PMU_KINDS; k++) {
			struct perf_event *ev = tc->ev[k];

			/* No guest is in a trip: the last VM is gone. */
			WRITE_ONCE(tc->ev[k], NULL);
			if (ev)
				perf_event_release_kernel(ev);
		}
	}
}

void xk_watch_put(void)
{
	mutex_lock(&xk_watch_lock);
	if (!WARN_ON(!xk_watch_users) && !--xk_watch_users)
		xk_watch_release();
	mutex_unlock(&xk_watch_lock);
}

void xk_idle_exit(void)
{
	mutex_lock(&xk_watch_lock);
	xk_watch_release();
	xk_watch_users = 0;
	mutex_unlock(&xk_watch_lock);
	xk_shallow_release();
}

/*
 * Is @cpu one on which a trip is known to have sent its siblings nothing when
 * it did not?  Callable from any context.
 */
bool xk_idle_cpu_watched(int cpu)
{
	const struct xk_trap_cpu *tc;

	if (cpu < 0 || cpu >= nr_cpu_ids || !xk_amu_ok || !xk_watch)
		return false;
	tc = per_cpu_ptr(&xk_trap_cpu, cpu);
	return READ_ONCE(tc->seen[XK_TRAP_OTHER]) && READ_ONCE(tc->seen[XK_TRAP_ABORT]) &&
	       !READ_ONCE(tc->bad);
}

void xk_idle_show_cpus(struct seq_file *m)
{
	cpumask_var_t ok;
	int cpu;

	if (!zalloc_cpumask_var(&ok, GFP_KERNEL))
		return;
	for_each_cpu(cpu, &xk_guest_cpus) {
		const struct xk_trap_cpu *tc = per_cpu_ptr(&xk_trap_cpu, cpu);

		if (tc->seen[XK_TRAP_OTHER] && tc->seen[XK_TRAP_ABORT] && !tc->bad)
			cpumask_set_cpu(cpu, ok);
	}
	seq_printf(m, "what a vCPU sends its siblings: %s; counters believed on cpus %*pbl\n",
		   !xk_amu_ok || !xk_watch ? "not watched" :
		   xk_watch_users ? "watched" : "watched while there is a VM",
		   cpumask_pr_args(ok));
	free_cpumask_var(ok);
	if (xk_debug < 1)
		return;
	for_each_cpu(cpu, &xk_guest_cpus) {
		const struct xk_trap_cpu *tc = per_cpu_ptr(&xk_trap_cpu, cpu);

		seq_printf(m, "  cpu %d: trap counter %s, seen to count %d; abort counter %s, seen to count %d; %s\n",
			   cpu, tc->ev[XK_TRAP_OTHER] ? "held" : "none", tc->seen[XK_TRAP_OTHER],
			   tc->ev[XK_TRAP_ABORT] ? "held" : "none", tc->seen[XK_TRAP_ABORT],
			   tc->bad ? "an access that ended a trip was not counted" : "nothing against them");
	}
}

struct xk_amu_probe {
	bool present;
	u32 enabled;
	u64 ticks, cycles, insns;
};

static void xk_amu_probe_cpu(void *arg)
{
	struct xk_amu_probe *p = arg;
	struct xk_amu_sample s0, s1;
	const u64 span = arch_timer_get_cntfrq() / 5000;	/* 200 us */

	p->present = cpuid_feature_extract_unsigned_field(read_cpuid(ID_AA64PFR0_EL1),
							  ID_AA64PFR0_EL1_AMU_SHIFT) != 0;
	if (!p->present || !IS_ENABLED(CONFIG_ARM64_AMU_EXTN))
		return;
	p->enabled = read_sysreg_s(SYS_AMCNTENSET0_EL0);

	/* A plain spin: udelay() itself waits in WFIT where the core has it,
	 * and the counter under test stops there. */
	xk_amu_read(&s0);
	do {
		cpu_relax();
		xk_amu_read(&s1);
	} while (s1.ticks - s0.ticks < span);
	p->ticks = s1.ticks - s0.ticks;
	p->cycles = s1.cycles - s0.cycles;
	p->insns = s1.insns - s0.insns;
}

/*
 * Every CPU a guest may run on has to pass, or none is used: a vCPU thread
 * moves between them.
 */
void xk_idle_init(void)
{
	struct xk_amu_probe p;
	u64 lo = U64_MAX, hi = 0;
	int cpu;

	xk_shallow_setup();
	xk_amu_ok = false;
	for_each_cpu(cpu, &xk_guest_cpus) {
		u64 ratio;

		memset(&p, 0, sizeof(p));
		if (smp_call_function_single(cpu, xk_amu_probe_cpu, &p, 1) ||
		    !p.present || (p.enabled & 0x6) != 0x6 ||
		    !p.ticks || !p.cycles || !p.insns) {
			xk_info("cpu %d: no usable activity monitors (present %d, enabled %#x); "
				"guest activity is not measured\n", cpu, p.present, p.enabled);
			return;
		}
		ratio = div64_u64(p.cycles << 16, p.ticks);
		if (!ratio) {
			xk_info("cpu %d: constant cycle counter too slow to use\n", cpu);
			return;
		}
		per_cpu(xk_amu_ratio, cpu) = ratio;
		lo = min(lo, ratio);
		hi = max(hi, ratio);
		xk_dbg(1, "cpu %d: amu enabled %#x, %llu cycles and %llu instructions in %llu ticks\n",
		       cpu, p.enabled, p.cycles, p.insns, p.ticks);
	}
	xk_amu_ok = true;
	xk_dbg(1, "activity monitors: constant counter at %llu.%03llu to %llu.%03llu cycles per tick\n",
	       lo >> 16, ((lo & 0xffff) * 1000) >> 16, hi >> 16, ((hi & 0xffff) * 1000) >> 16);
}

/* With interrupts off, on the CPU that made the trip. */
void xk_amu_slice(struct xk_vcpu *vcpu, const struct xk_amu_sample *from)
{
	struct xk_slice *s = &vcpu->slice;
	struct xk_amu_sample now;
	u64 ratio = __this_cpu_read(xk_amu_ratio);

	xk_amu_read(&now);
	s->parts = 1;
	s->ticks = now.ticks - from->ticks;
	s->insns = now.insns - from->insns;
	s->active = ratio ? div64_u64((now.cycles - from->cycles) << 16, ratio) : s->ticks;
	if (s->active > s->ticks)
		s->active = s->ticks;

	s->traps_ok = false;
	s->below_ok = false;
	if (from->pmu_ok) {
		struct xk_trap_cpu *tc = this_cpu_ptr(&xk_trap_cpu);
		u64 traps[XK_PMU_KINDS];
		unsigned int k;

		if (!xk_pmu_read(traps))
			return;
		s->below = traps[XK_PMU_BELOW] - from->pmu[XK_PMU_BELOW];
		s->below_ok = true;
		for (k = 0; k < XK_TRAP_KINDS; k++) {
			traps[k] -= from->pmu[k];
			if (traps[k])
				tc->seen[k] = true;
		}
		/* The access that ended the trip is the host's business. */
		if (vcpu->xrun->exit_reason == XHEE_EXIT_MMIO) {
			if (traps[XK_TRAP_ABORT])
				traps[XK_TRAP_ABORT]--;
			else
				tc->bad = true;
		}
		s->traps = min_t(u64, traps[XK_TRAP_OTHER] + traps[XK_TRAP_ABORT], U32_MAX - 1);
		s->traps_ok = tc->seen[XK_TRAP_OTHER] && tc->seen[XK_TRAP_ABORT] && !tc->bad;
	}
}

static void xk_idle_stats(struct xk_vcpu *vcpu, u32 reason)
{
	const struct xk_slice *s = &vcpu->slice;
	struct xk_idle_stats *st = &vcpu->idle;
	unsigned int b;

	b = s->insns ? min_t(unsigned int, ilog2(s->insns), XK_HIST_INSNS - 1) : 0;
	st->insns[reason == XHEE_EXIT_INTR][b]++;
	b = s->ticks ? (unsigned int)div64_u64(s->active * 10, s->ticks) : 0;
	st->busy[reason == XHEE_EXIT_INTR][min_t(unsigned int, b, 10)]++;

	st->ticks += s->ticks;
	st->active += s->active;
	st->total_insns += s->insns;
	if (reason == XHEE_EXIT_INTR && vcpu->trip_kicked && vcpu->trip_left >= vcpu->trip_end) {
		const u64 late = vcpu->trip_left - vcpu->trip_end;

		st->kicked++;
		st->kick_late += late;
		/* The least it takes, which follows a new least down at once
		 * and creeps back up: a microsecond in 64 trips. */
		vcpu->kick_takes = vcpu->kick_known ?
			min(vcpu->kick_takes + xk_us_to_ticks(1) / 64 + 1, late) : late;
		vcpu->kick_known = true;
	}

	st->last[st->last_at % XK_LAST_SLICES] = (struct xk_slice_log){
		.ticks = s->ticks, .active = s->active, .insns = s->insns,
		.traps = s->traps_ok ? s->traps : U32_MAX,
		.below = s->below_ok ? (u32)min_t(u64, s->below, U32_MAX - 1) : U32_MAX,
		.at = read_sysreg(cntvct_el0),
		.slept = vcpu->idle_state.woke ? vcpu->idle_state.slept : 0,
		.reason = reason, .queued = vcpu->trip_queued,
	};
	st->last_at++;
}

/*
 * A vCPU has done something, and may have sent any of the others an interrupt
 * that they are only handed when they next go in.
 */
static void xk_idle_tell_siblings(struct xk_vm *vm, const struct xk_vcpu *but)
{
	unsigned int i;

	for (i = 0; i < XK_MAX_VCPUS; i++) {
		struct xk_vcpu *v = READ_ONCE(vm->vcpus[i]);
		struct task_struct *p;

		/* One that is staying away looks for itself when that is over. */
		if (!v || v == but || READ_ONCE(v->idle_state.away))
			continue;
		wake_up_interruptible(&v->wq);
		/*
		 * Not asleep, then, and waiting when last seen: it is in its
		 * guest and will sit there until its trip ends.  End it.  (A
		 * thread that is anywhere else just reschedules.)
		 */
		if (!READ_ONCE(v->idle_state.resting))
			continue;
		rcu_read_lock();
		p = rcu_dereference(v->task);
		if (p)
			kick_process(p);
		rcu_read_unlock();
	}
}

/*
 * This vCPU may have sent its siblings something.  The barrier pairs with the
 * ones in xk_idle_sleep().
 */
static void xk_idle_tell(struct xk_vcpu *vcpu)
{
	struct xk_vm *vm = vcpu->vm;
	u64 seq;

	vcpu->idle.sends++;
	seq = atomic64_inc_return(&vm->event_seq);
	/* Its own doing is no news to itself. */
	if (seq == vcpu->seen_event + 1)
		vcpu->seen_event = seq;
	smp_mb__after_atomic();
	xk_idle_tell_siblings(vm, vcpu);
}

/*
 * Where the counters cannot say, the siblings are told after every trip that
 * was not idle.  On the CPU that kicks that goes round in a circle.  Its trips
 * are ended by every tick, which is to say for every sibling that went into
 * its guest with a time of its own; telling the siblings fetches the ones that
 * wait out of their guests, they go in again, each with a time of its own,
 * and that ends this vCPU's next trip in its turn.  Measured: 23000 trips a
 * second on every core, a vCPU here that got 18 microseconds at a time, and a
 * guest that came to a standstill.
 *
 * Two things stand against it.  Such a trip is not over: it goes on across a
 * tick that was for somebody else (vcpu.c, "carry"), and is only ended early
 * by something that concerns this vCPU.  And a trip of that CPU's that was
 * ended before its time all the same does not tell: what it may have sent is
 * owed until the time the vCPU would have come out by itself, a vCPU that
 * turns out to be waiting pays at once, and the trip until then is given no
 * longer than that -- unless that is less than a trip is worth making for
 * (xk_idle_enter()), in which case the siblings are told there and then.
 * True: put off.
 */
static bool xk_idle_put_off(struct xk_vcpu *vcpu, u32 reason)
{
	struct xk_idle_state *id = &vcpu->idle_state;

	if (reason != XHEE_EXIT_INTR || raw_smp_processor_id() != xk_kick_cpu ||
	    (s64)(vcpu->trip_left + xk_us_to_ticks(XK_IDLE_OWED_SLACK_US) - vcpu->trip_end) >= 0)
		return false;	/* it came out by itself, or ran its course */
	if (!id->owed) {
		id->owed = true;
		id->owed_by = vcpu->trip_end;
		vcpu->idle.put_off++;
		return true;
	}
	return (s64)(vcpu->trip_left - id->owed_by) < 0;
}

/*
 * After every trip, with interrupts on.  Returns true if the trip was an idle
 * one and the thread is to sleep.
 */
bool xk_idle_account(struct xk_vcpu *vcpu, u32 reason)
{
	const struct xk_slice *s = &vcpu->slice;
	struct xk_idle_state *id = &vcpu->idle_state;
	const u64 wait_min = xk_us_to_ticks(XK_IDLE_WAIT_MIN_US);
	const u64 look = xk_idle_look(id);
	/* A trip that was given less than a slice cannot have spent most of
	 * one waiting.  That it waited at all is what counts. */
	const bool cut = vcpu->leash || vcpu->trip_timed;
	const bool was_resting = id->resting;
	const u32 parts = max_t(u32, s->parts, 1);
	bool waited, quiet, light, idle, calm, refused;

	if (!xk_amu_ok)
		return false;
	xk_idle_stats(vcpu, reason);

	/*
	 * A kick ended it while the core sat waiting.  Nothing wakes a guest
	 * in the middle of a trip, so one that has waited is waiting still.
	 */
	waited = reason == XHEE_EXIT_INTR && s->ticks - s->active >= wait_min;
	/*
	 * Or it did not wait, but meant to: its firmware tables gave it an
	 * idle state that is a call to PSCI, the phone's firmware has no such
	 * state, and XHEE hands the guest the refusal as a success.  The
	 * guest's idle loop then runs flat out, one call after another, each
	 * of them a line in XHEE's log; and that is what it was doing when
	 * the trip ended.  It waits as surely as one that sits in WFI.
	 */
	refused = !waited && reason == XHEE_EXIT_INTR && READ_ONCE(xk_idle_refused) &&
		  xk_hyplog_refusals(vcpu->log_mark, vcpu->log_cpu);
	if (refused) {
		waited = true;
		vcpu->idle.refused++;
	}
	/* ... and nothing was delivered at the start, and it waited for most
	 * of the trip or the trip was a short one. */
	quiet = waited && !vcpu->trip_queued &&
		(cut || refused || s->ticks - s->active >= s->ticks / 2);
	/*
	 * What the counter shows for a trip in which the guest did nothing at
	 * all: the few instructions out here between its two readings.  A trip
	 * that a kick ends before the guest has run is seen sooner or later.
	 */
	/*
	 * A trip that was made in several entries (vcpu.c) has paid for going
	 * in and out that many times, and a guest that waits goes round its
	 * idle loop once for each: what one entry of a quiet trip costs is
	 * what the trip is measured by, as many times over.
	 */
	if (parts == 1 && s->below_ok && (!id->least_below || s->below < id->least_below))
		id->least_below = s->below;
	if (quiet) {
		const u64 once = DIV_ROUND_UP_ULL(s->insns, parts);
		const u64 below = (u64)parts * id->least_below;

		/*
		 * Round its idle loop, or only back to waiting for a lock or
		 * for a delay to run out?  The second takes next to nothing.
		 */
		id->under = !s->below_ok ||
			    (s->below > below ? s->below - below : 0) < READ_ONCE(xk_idle_spin_insns);
		/*
		 * The floor follows the cheapest quiet trip down at once and
		 * creeps back up, so that a guest which starts idling some
		 * dearer way is still recognised after a while.
		 */
		id->floor = id->quiet ? min(id->floor + 2, once) : once;
		if (id->quiet < XK_IDLE_LEARN)
			id->quiet++;
	}

	light = id->quiet >= XK_IDLE_LEARN && s->insns <= (u64)parts * id->floor + xk_idle_insns;
	/*
	 * How much it did before it waited only matters for what a sibling
	 * may have sent it, or it a sibling.  With none, waiting is idling.
	 */
	idle = quiet && (light || (id->quiet >= XK_IDLE_LEARN && READ_ONCE(xk_idle_alone) &&
				   READ_ONCE(vcpu->vm->nr_vcpus) == 1));
	/*
	 * Not shown to be idle, but too little was done to have sent anybody
	 * anything, by a guest that was waiting the time before: this trip was
	 * ended before it could be told, by a sibling's kick, an interrupt
	 * meant for Android or a time that fell very soon.  The next one will
	 * tell.  Once: two in a row are taken for work.
	 */
	calm = !idle && light && id->resting && !id->unsure &&
	       reason == XHEE_EXIT_INTR && !vcpu->trip_queued;

	vcpu->idle.last[(vcpu->idle.last_at - 1) % XK_LAST_SLICES].idle = idle;

	/*
	 * The siblings first.  Where the counters say how often XHEE was asked
	 * for something, that settles it.  Where they do not, anything but
	 * idling may have sent something.
	 */
	if (s->traps_ok) {
		if (s->traps || id->owed)
			xk_idle_tell(vcpu);
		id->owed = false;
	} else if (idle) {
		/* It waits, and may be put to sleep: nothing stays owing. */
		if (id->owed)
			xk_idle_tell(vcpu);
		id->owed = false;
	} else if (!calm && !xk_idle_put_off(vcpu, reason)) {
		xk_idle_tell(vcpu);
		id->owed = false;
	}

	if (id->woke && !calm) {
		/*
		 * The first trip after a sleep says whether leaving was the
		 * right call.  Work that turned up, and soon: staying would
		 * have been cheaper than the way to a sleeping core and back,
		 * so stay longer next time.  Work after a long sleep, work at
		 * a time that was known, or none after a look for nothing:
		 * leaving was right.
		 */
		const unsigned int most = max(xk_idle_linger_us / max(xk_tick_us, 1U), 1U);

		id->woke = false;
		if (!idle && id->cut && id->slept < xk_us_to_ticks(xk_idle_linger_us))
			id->linger = min(max(id->linger, 1U) * 2, most);
		else if (id->linger)
			id->linger--;

		if (id->looked) {
			/* It came back for what a sibling may have sent it. */
			const u64 gap_max = xk_us_to_ticks(READ_ONCE(xk_idle_gap_us));

			id->looked = false;
			vcpu->idle.looks++;
			if (idle) {
				vcpu->idle.looks_idle++;
				id->gap = min(max(id->gap * 2,
						  xk_us_to_ticks(XK_IDLE_GAP_MIN_US)), gap_max);
			} else {
				id->gap = 0;
			}
		}
	}

	if (calm) {
		id->unsure = true;
		return false;
	}
	id->unsure = false;
	WRITE_ONCE(id->resting, waited);

	if (idle) {
		/* What one entry of an idle trip spends executing; a trip may have been made in several (vcpu.c). */
		const u64 once = s->active / max_t(u32, s->parts, 1);

		/* A guest that was being turned down executed for all of the trip, however long: no measure. */
		if (!refused)
			id->cost = id->cost ? (id->cost * 3 + once) / 4 : once;
		if (id->idle < UINT_MAX)
			id->idle++;
		id->leash = 0;
		id->burst = 0;
	} else {
		/*
		 * Kept on its core in case something came for it.  If something
		 * did, staying paid.  If it was its own timer, at a time that
		 * was known, there was no reason to have stayed, and a few of
		 * those in a row say so.  (A thread that stays does not sleep,
		 * so nothing else would ever tell it.)
		 */
		if (id->idle && id->linger) {
			if (vcpu->trip_news || (vcpu->trip_queued && !vcpu->trip_timer)) {
				id->unpaid = 0;
			} else if (vcpu->trip_timer && ++id->unpaid >= XK_IDLE_UNPAID) {
				id->unpaid = 0;
				id->linger--;
			}
		}
		id->idle = 0;
		id->polls = 0;
		id->under = false;
		vcpu->idle.events++;
		id->burst += s->active;
		if (waited) {
			/* It waits again: that is how long it worked this time. */
			id->burst_usual = id->burst_usual ?
					  (id->burst_usual * 3 + id->burst) / 4 : id->burst;
			id->burst = 0;
			id->leash = 0;
		} else if (reason == XHEE_EXIT_INTR && (vcpu->leash || was_resting)) {
			/*
			 * Still at work when the kick came, in a trip that was
			 * kept short or that began with the guest waiting.  The
			 * next lasts as long as the rest of the work usually
			 * takes, and no more than twice this one; twice, once
			 * the work has outlasted the usual.  xk_idle_enter()
			 * lets go when that reaches half a slice.
			 */
			const u64 twice = 2 * max(vcpu->leash, look);

			id->leash = twice;
			if (id->burst_usual > id->burst)
				id->leash = min(twice, max(xk_idle_least(id),
						(id->burst_usual - id->burst) * 5 / 4 +
						xk_us_to_ticks(8)));
		} else if (!vcpu->leash) {
			/* A busy guest, or a trip the guest ended itself. */
			id->leash = 0;
		}
	}
	/*
	 * Seen to idle: leave, unless staying has been the better choice of
	 * late.  A core that another vCPU has been given as well is not going
	 * to sleep anyway; there, an idle guest only keeps the other one
	 * waiting.
	 */
	return idle && READ_ONCE(xk_idle) &&
	       (id->idle > id->linger || xk_vcpu_shares_core(vcpu));
}

/*
 * Before a trip, once it is known what it starts from: how long it may last.
 */
void xk_idle_enter(struct xk_vcpu *vcpu)
{
	struct xk_idle_state *id = &vcpu->idle_state;
	u64 leash;

	if (!xk_amu_ok || !READ_ONCE(xk_idle))
		return;
	if (id->resting) {
		/*
		 * It was waiting.  If something may have come for it, long
		 * enough to see whether it takes that up.  If it has only just
		 * been found waiting, and the thread would leave the moment it
		 * is seen to idle, long enough to see that.  Otherwise it only
		 * waits some more, and a sibling that does send it something
		 * fetches it out.
		 */
		leash = id->fresh || vcpu->trip_news || vcpu->trip_queued ||
			(!id->idle && !id->linger) ? xk_idle_look(id) : 0;
	} else {
		/*
		 * It was at work.  An interrupt for it, when it is not being
		 * kept short already: long enough to take it and act on it, a
		 * few times what its idle loop takes at the present clock
		 * rate.  What the handler does next is often to wake a task on
		 * another vCPU.
		 */
		if (vcpu->trip_queued && !id->leash)
			id->leash = max(id->cost * 4 + xk_us_to_ticks(20),
					xk_us_to_ticks(60));
		leash = id->leash;
	}
	id->fresh = false;

	/* What an earlier trip may have sent is owed by a certain time (xk_idle_put_off()). */
	if (id->owed) {
		const u64 now = read_sysreg(cntvct_el0);

		/* Due, or so nearly that a trip up to then would be all going in and coming out. */
		if ((s64)(id->owed_by - now) <= (s64)xk_idle_least(id)) {
			xk_idle_tell(vcpu);
			id->owed = false;
		} else if (!leash || id->owed_by - now < leash) {
			/* Out by then, however long the trip would have been otherwise. */
			xk_tick_soon(vcpu, id->owed_by - now);
			return;
		}
	}

	if (leash && leash < xk_us_to_ticks(xk_tick_us) / 2)
		xk_tick_soon(vcpu, leash);
	else
		id->leash = 0;
}

/*
 * Is there a reason for this vCPU to go back in?  With @siblings, what another
 * vCPU of the VM did counts as one: it may have sent this one an interrupt.
 */
static bool xk_idle_wanted(struct xk_vcpu *vcpu, bool siblings)
{
	struct xk_vm *vm = vcpu->vm;

	return atomic_read(&vcpu->irq_gen) != vcpu->irq_gen_seen ||
	       (siblings && (u64)atomic64_read(&vm->event_seq) != vcpu->seen_event) ||
	       READ_ONCE(vm->dead) || READ_ONCE(vm->failed) ||
	       xk_immediate_exit(vcpu->run);
}

/*
 * wait_event_interruptible_hrtimeout(), but with no slack: the task's own
 * timer slack is Android's to set, and it sets tens of milliseconds for
 * anything it considers background.
 */
static long xk_idle_wait(struct xk_vcpu *vcpu, u64 ns, bool siblings)
{
	struct hrtimer_sleeper t;
	long ret;

	hrtimer_setup_sleeper_on_stack(&t, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	hrtimer_set_expires_range_ns(&t.timer, ns_to_ktime(ns), 0);
	hrtimer_sleeper_start_expires(&t, HRTIMER_MODE_REL);

	ret = ___wait_event(vcpu->wq, xk_idle_wanted(vcpu, siblings) || !t.task,
			    TASK_INTERRUPTIBLE, 0, 0, schedule());
	if (!ret && !t.task && !xk_idle_wanted(vcpu, siblings))
		ret = -ETIME;

	hrtimer_cancel(&t.timer);
	destroy_hrtimer_on_stack(&t.timer);
	return ret;
}

/*
 * The guest is idle: stay out of it until something is due.  Called by the
 * vCPU thread between trips; the caller goes round its loop again afterwards
 * whatever woke it.  *ticking says whether the thread still holds the tick.
 */
int xk_idle_sleep(struct xk_vcpu *vcpu, bool *ticking)
{
	struct xk_idle_state *id = &vcpu->idle_state;
	struct xk_vm *vm = vcpu->vm;
	const u64 poll_max = xk_us_to_ticks(max(xk_idle_poll_us, XK_IDLE_POLL_MIN_US));
	/*
	 * How long to stay away whatever the siblings do.  On a core two vCPUs
	 * share each look takes the core from one that has work, so there it is
	 * always a while; on a core of its own, only once looking has found
	 * nothing (xk_idle_account()).  An interrupt from a sibling then waits
	 * that much longer.  Interrupts from outside the guest wake the thread
	 * at once either way.
	 */
	const u64 gap = max(xk_vcpu_shares_core(vcpu) ?
			    xk_us_to_ticks(READ_ONCE(xk_idle_share_us)) : 0, id->gap);
	const u64 sleep_min = xk_us_to_ticks(XK_IDLE_SLEEP_MIN_US);
	const u64 shallow_max = xk_us_to_ticks(READ_ONCE(xk_idle_shallow_us));
	u64 now = read_sysreg(cntvct_el0);
	u64 due, ticks, slept, ns, away;
	bool polling, shallow;
	long woken = -ETIME;
	int cpu = -1;

	/*
	 * With nothing due: a guest that went round its idle loop is left
	 * alone.  One that may be waiting for something only it can bring
	 * about is looked at again soon, and then less and less often.
	 */
	ticks = poll_max;
	if (id->under)
		ticks = min3(xk_us_to_ticks(XK_IDLE_POLL_MIN_US) << min(id->polls, 16U),
			     xk_us_to_ticks(XK_IDLE_POLL_SPIN_US), poll_max);

	due = xk_timer_idle_ticks(vcpu, now);
	polling = ticks <= due;
	shallow = min(ticks, due) < shallow_max;
	if (!polling) {
		/*
		 * For the guest's timer.  Set out as much earlier as coming
		 * back has been taking; and if that leaves too little, stay.
		 */
		const u64 lead = min(id->late[shallow], xk_us_to_ticks(XK_IDLE_LEAD_MAX_US));

		if (due < lead + sleep_min) {
			/*
			 * Not tried, so not measured either.  The figure has
			 * to fade, or a few slow wake-ups would keep the
			 * thread here for good; slowly, since every try that
			 * finds it still true makes the guest's timer late.
			 */
			id->late[shallow] -= DIV_ROUND_UP(id->late[shallow], 256);
			return 0;
		}
		ticks = due - lead;
	}
	if (ticks < sleep_min || xk_idle_wanted(vcpu, !gap))
		return 0;

	xk_tick_put();
	*ticking = false;
	if (shallow) {
		/* Where the thread is now is where it will be woken, pinned or
		 * not: a guess is all this has to be. */
		cpu = raw_smp_processor_id();
		xk_shallow_get(cpu);
	}

	atomic_inc(&vm->sleepers);
	smp_mb__after_atomic();
	ns = xk_ticks_to_ns(ticks);
	away = min(ns, xk_ticks_to_ns(gap));
	if (away) {
		WRITE_ONCE(id->away, true);
		woken = xk_idle_wait(vcpu, away, false);
		WRITE_ONCE(id->away, false);
		/* A sibling that found this set did not wake anybody: what it
		 * did is looked for below, before the thread sleeps again. */
		smp_mb();
	}
	if (woken == -ETIME && ns > away)
		woken = xk_idle_wait(vcpu, ns - away, true);
	atomic_dec(&vm->sleepers);
	if (cpu >= 0)
		xk_shallow_put(cpu);

	slept = read_sysreg(cntvct_el0) - now;
	vcpu->idle.sleeps++;
	vcpu->idle.slept += slept;
	vcpu->trip_slept += slept;
	if (woken == -ETIME) {
		/*
		 * Nothing but time brought the thread back: how late is it?
		 * The figure goes up to what is seen at once and comes down
		 * slowly; but one wake-up that took ten times what the others
		 * do says little about the next, so it counts for less.
		 */
		u64 late = slept > ticks ? slept - ticks : 0;
		u64 *usual = &id->late[shallow];

		if (*usual)
			late = min(late, 2 * *usual + xk_us_to_ticks(100));
		*usual = max(late, (*usual * 3 + late) / 4);
		if (polling) {
			/* Nothing was due and nothing happened. */
			vcpu->idle.polls++;
			if (id->polls < UINT_MAX)
				id->polls++;
		}
	}
	id->woke = true;
	id->slept = slept;
	id->cut = woken != -ETIME;
	/* Back for a sibling's sake alone?  xk_idle_account() wants to know
	 * whether that was worth it. */
	id->looked = atomic_read(&vcpu->irq_gen) == vcpu->irq_gen_seen &&
		     (u64)atomic64_read(&vm->event_seq) != vcpu->seen_event &&
		     xk_timer_idle_ticks(vcpu, now + slept) != 0;

	/*
	 * Back in, and out again soon: an idle guest needs only long enough to
	 * go once round its idle loop, and one with something to do is given
	 * more as it goes (xk_idle_enter(), xk_idle_account()).
	 */
	id->fresh = true;
	if (xk_tick_get())
		return -EIO;
	*ticking = true;
	return 0;
}

void xk_idle_show(struct seq_file *m, const struct xk_vcpu *vcpu)
{
	const struct xk_idle_stats *st = &vcpu->idle;
	const struct xk_idle_state *id = &vcpu->idle_state;
	const u64 hz = arch_timer_get_cntfrq();
	unsigned int i, k;

	if (!xk_amu_ok)
		return;
	seq_printf(m, "    in guest %llu ms, executing %llu ms, %llu M instructions; "
		   "asleep %llu ms in %llu sleeps (%llu looked in for nothing), %llu trips with activity, "
		   "siblings told after %llu (put off after %llu), idle trip from %llu instructions, lingers %u trips\n",
		   div64_u64(st->ticks * 1000, hz), div64_u64(st->active * 1000, hz),
		   st->total_insns / 1000000, div64_u64(st->slept * 1000, hz),
		   st->sleeps, st->polls, st->events, st->sends, st->put_off,
		   id->quiet >= XK_IDLE_LEARN ? id->floor : 0ULL, id->linger);
	seq_printf(m, "    looked in for a sibling %llu times (%llu for nothing), "
		   "stays away %llu us, an idle trip costs %llu us and a look lasts %llu us; "
		   "%llu trips ran to their time and were out %llu us after it on average, %llu at least; "
		   "%llu ms out here between trips, back from a sleep %llu us late (%llu from a short one)\n",
		   st->looks, st->looks_idle, div64_u64(id->gap * 1000000, hz),
		   div64_u64(id->cost * 1000000, hz),
		   div64_u64(xk_idle_look(id) * 1000000, hz), st->kicked,
		   st->kicked ? div64_u64(st->kick_late * 1000000, hz * st->kicked) : 0ULL,
		   div64_u64(vcpu->kick_takes * 1000000, hz),
		   div64_u64(st->host_ticks * 1000, hz),
		   div64_u64(id->late[0] * 1000000, hz),
		   div64_u64(id->late[1] * 1000000, hz));
	if (st->refused)
		seq_printf(m, "    %llu trips ended with the guest asking firmware for an idle state it was refused, over and over: taken for waiting\n",
			   st->refused);
	if (xk_debug < 1)
		return;
	for (k = 0; k < 2; k++) {
		seq_printf(m, "    %s instructions, by power of two:", k ? "tick-ended" : "other     ");
		for (i = 0; i < XK_HIST_INSNS; i++)
			if (st->insns[k][i])
				seq_printf(m, " 2^%u:%llu", i, st->insns[k][i]);
		seq_printf(m, "\n    %s share executing, by tenth:   ", k ? "tick-ended" : "other     ");
		for (i = 0; i <= 10; i++)
			seq_printf(m, " %llu", st->busy[k][i]);
		seq_putc(m, '\n');
	}
	seq_puts(m, "    last trips (end time us [after sleeping us] : us in guest / us executing / instructions "
		 "(of them the guest's own) [t times XHEE was asked for something, ? not known] / reason, "
		 "q = irq queued, i = idle):\n     ");
	for (i = 0; i < XK_LAST_SLICES; i++) {
		const struct xk_slice_log *l = &st->last[(st->last_at + i) % XK_LAST_SLICES];

		if (!l->ticks)
			continue;
		seq_printf(m, " %llu", div64_u64(l->at * 1000000, hz) % 100000000);
		if (l->slept)
			seq_printf(m, "[z%llu]", div64_u64(l->slept * 1000000, hz));
		seq_printf(m, ":%llu/%llu/%llu", div64_u64(l->ticks * 1000000, hz),
			   div64_u64(l->active * 1000000, hz), l->insns);
		if (l->below != U32_MAX)
			seq_printf(m, "(%llu)", l->below > id->least_below ?
				   l->below - id->least_below : 0ULL);
		if (l->traps == U32_MAX)
			seq_puts(m, "t?");
		else if (l->traps)
			seq_printf(m, "t%u", l->traps);
		seq_printf(m, "/%x%s%s", l->reason & 0xff,
			   l->queued ? "q" : "", l->idle ? "i" : "");
	}
	seq_putc(m, '\n');
}

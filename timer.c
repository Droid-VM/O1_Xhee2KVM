// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: interrupts and time around a guest run.
 *
 * Three facts about XHEE, all read out of the production image, decide
 * everything in this file.
 *
 * 1. While a guest vCPU runs, physical interrupts are taken at EL2.  SGIs, SPIs
 *    and LPIs end the run and are left pending for Android.  The GIC
 *    maintenance interrupt (PPI 25) is XHEE's own.  Every other PPI is routed
 *    to a handler that prints "can't handler ppi intr id" and panics, which
 *    takes the phone down.  XHEE does not mask them before entering the guest.
 *
 * 2. XHEE never touches the generic timers.  CNTVOFF_EL2 is zeroed once, EL1
 *    may use both timers, and no timer register is switched between Android
 *    and a guest.  Android's kernel booted at EL1, so it ticks on the virtual
 *    timer, the same one a guest kernel picks, and its PPI (27) is enabled.
 *
 * 3. A guest can program either timer, and the PMU, directly.  So a guest can
 *    raise a PPI whenever it likes.
 *
 * Put together: with nothing done about it, the first tick during a guest run
 * resets the phone.  Hence, with interrupts off around every run:
 *
 *   - Every PPI is disabled at this CPU's redistributor going in, and the
 *     enables are put back exactly as they were coming out.  A disabled PPI is
 *     not presented to the CPU, so it cannot reach EL2; it stays pending and is
 *     taken by Android afterwards if it is still asserted.
 *
 *   - Android's timer state is parked and the guest's loaded, and the reverse
 *     on the way out.  The timer interrupts are level triggered, so once
 *     Android's own values are back the lines show Android's own condition.
 *
 *   - With its timer PPI off the CPU has no tick while it is in the guest, and
 *     nothing of its own that could end the trip.  So every trip is given a
 *     time to end by as it starts, and one CPU keeps a timer for the earliest
 *     of them and sends that CPU a reschedule IPI (an SGI, which ends the
 *     run).  Only the CPU whose time has come is kicked.
 *
 *     What that one CPU keeps the time with decides whether it can run a guest
 *     itself.  With a kernel timer it cannot: its own timer would be lent out
 *     like everybody's.  With a spare timer of the SoC's, whose interrupt is a
 *     shared one and so ends a run like the kick does (hwtick.c), it can, and
 *     its own trips end when that timer says so.
 *
 *     A trip made for a reason of its own -- to look in on a guest that was
 *     idle, to let one take an interrupt -- ends when the thread asked
 *     (idle.c).  Any other ends at the next point of a grid one slice wide
 *     that all CPUs share and that is at least half a slice away, so vCPUs
 *     that run flat out are kicked together and none of them early.
 *
 * Nothing interrupts the guest when its own timer fires either.  The time a
 * trip ends by is therefore never later than that: the trip ends as the timer
 * comes due, the interrupt is queued, and the vCPU goes back in.
 *
 * A timer interrupt is level triggered: it stays pending for as long as the
 * timer condition holds and the guest has not masked it.  XHEE's injection is
 * a one-shot, and one that is silently discarded if the interrupt is disabled
 * at that moment -- which XHEE's GIC makes far more likely than it should be,
 * because a write to one vCPU's GICR_ICENABLER0 disables the interrupt for
 * every vCPU (every secondary Linux CPU does exactly that as it comes up).
 * So the level is rebuilt here: an expiry is injected once, and again with a
 * growing delay for as long as the guest's timer still shows the same,
 * unmasked, expired compare value.  A guest that did get the first one sees
 * at worst a spurious timer interrupt.  The guest's timer registers are saved
 * and restored and never altered.
 *
 * The debug control register rides along: XHEE does not switch MDSCR_EL1, and
 * a guest that leaves single-step enabled in it would otherwise step Android.
 * So does the register that says whether user space may read the activity
 * monitors (AMUSERENR_EL0), which XHEE does not switch either: a guest that
 * set it would leave Android's programs reading the core's counters.  (Windows
 * writes it while it starts, to clear it.)
 */
#include <linux/arch_topology.h>
#include <linux/cpuhotplug.h>
#include <linux/cpumask.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/irqchip/arm-gic-v3.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/percpu.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/smp.h>
#include <linux/workqueue.h>
#include <clocksource/arm_arch_timer.h>
#include <asm/barrier.h>
#include <asm/cputype.h>
#include <asm/sysreg.h>

#include "xk.h"

#define XK_PPI_MASK		0xffff0000U
#define XK_GICR_CTLR_DPG1NS	BIT(25)	/* this core is not picked for interrupts offered to several */
#define XK_TIMER_RETRIES	64	/* times one expiry is queued again */
#define XK_TIMER_CTL_SW		(XK_TIMER_CTL_ENABLE | XK_TIMER_CTL_IMASK)
#define XK_TIMER_CTL_ALL	(XK_TIMER_CTL_SW | XK_TIMER_CTL_ISTATUS)

static void __iomem *xk_gicr_base;
static resource_size_t xk_gicr_size;
static u64 xk_gicr_stride;
static int xk_cpuhp_state = -1;

/* This CPU's redistributor frame (RD_base); the SGI/PPI frame follows it. */
static DEFINE_PER_CPU(void __iomem *, xk_gicr_rd);
/* The vCPU thread this CPU is running a guest for, for the kicker. */
static DEFINE_PER_CPU(struct task_struct *, xk_guest_task);
/* ... and when it went in (jiffies).  A kick ends a visit within microseconds;
 * a core that is still inside XHEE seconds later is not coming back. */
static DEFINE_PER_CPU(unsigned long, xk_guest_since);
#define XK_LOST_SECS		2
static struct cpumask xk_lost_cpus, xk_lost_told;

/*
 * When each CPU's present trip is to end: a system-counter value, or 0 while
 * the CPU is not in a guest.  Written by the CPU itself as it goes in, with
 * interrupts off, and cleared as it comes out; claimed (set back to 0) by the
 * CPU that does the kicking when it sends the kick.
 */
static DEFINE_PER_CPU(u64, xk_trip_end);
/*
 * ... and the same time again, kept until the CPU is out.  A CPU that has been
 * sent its kick and is still in its guest long after does not hear kicks; it
 * is called out another way (hwtick.c), and what was wrong with it is seen to
 * as it comes out (gic.c).
 */
static DEFINE_PER_CPU(u64, xk_trip_due);
static DEFINE_PER_CPU(u64, xk_trip_called);	/* when it was last called */
static DEFINE_PER_CPU(u64, xk_trip_called_for);	/* ... and for which trip: its xk_trip_due */
#define XK_OVERDUE_US		2000	/* this far past its time a trip is not ending by itself */
#define XK_RECALL_US		5000	/* a core is not called more often than this */
static u64 xk_overdue, xk_recall;

#define XK_KICK_SLACK_US	5	/* kicks this close together go out as one */
#define XK_TRIP_MIN_US		20	/* no trip is asked to be shorter */

bool xk_kick_hw;

/*
 * The tick goes where it is wanted.
 *
 * With one CPU keeping the time for all, every trip that ends anywhere is an
 * interrupt on that CPU and another one, sent across, on the core concerned;
 * and a core whose trip is to end sooner than the timer is set for has to send
 * for the timer to be set again.  The CPU that kicks pays for all of it, and a
 * guest on it pays most: each of those interrupts takes it out of its guest and
 * costs it the way back in (20 to 40 microseconds on that little core), ten
 * thousand times a second and more when its siblings are busy.
 *
 * The SoC's timer can be sent to any core, and one that is in its guest is
 * taken out by it like by a kick.  So it is sent to the core whose trip is the
 * next to end.  That core's trip ends by the timer itself; it then looks
 * round, kicks whoever else is due (trips that end together, on the grid, are
 * still ended by one of them kicking the rest), and sets the timer for the
 * next and sends it there.  A core that goes in with a time earlier than the
 * timer is set for sets it for itself; one that comes out and had the timer
 * hands it on.  When no core is in a guest the timer goes to the CPU that
 * kicks, which is kept from sleeping deeply (hwtick.c).
 *
 * All of that is under one lock, so two cores never set the timer at once.
 * What stands behind the tick does not move: the guard and the last resort
 * call the CPU that kicks when nobody has looked round in time, wherever the
 * tick was meant to go off (a core that hears nothing does not hear the tick
 * either), and the look round from there calls that core out as before.
 *
 * One kind of core is left out.  XHEE's own interrupt happens where a guest
 * finishes with a shared interrupt, which is on the core of the vCPU its
 * devices interrupt (and of any vCPU while it is being sent shared interrupts
 * for its performance monitors), and XHEE's handler for it takes whatever arrives at
 * that moment in its place and leaves it unfinished (gic.c).  A kick that
 * goes that way costs that one core two milliseconds, until it is called out.
 * The tick going that way would cost every core as much: an interrupt that
 * was taken and not finished does not come again, anywhere, and nobody would
 * be looking round until the guard noticed.  (Seen once in five minutes of
 * load when every core was sent the tick.)  So such a core's time is kept
 * with the CPU that kicks, as all of them were before, and it gets a kick.
 */
static DEFINE_PER_CPU(bool, xk_trip_shy);	/* this core's trip is not to be ended by the tick itself */
static bool xk_tick_roam = true;
module_param_named(tick_roams, xk_tick_roam, bool, 0444);
MODULE_PARM_DESC(tick_roams, "Send the tick to the core whose trip ends next instead of always to kick_cpu (default on; needs the SoC's timers)");
static bool xk_roam;			/* ... and it is being done */
static DEFINE_RAW_SPINLOCK(xk_roam_lock);
static DEFINE_PER_CPU(u64, xk_roam_own);	/* times a core set the timer for itself */
static DEFINE_PER_CPU(u64, xk_roam_handed);	/* times a core that had it handed it on */

bool xk_tick_roams(void)
{
	return xk_roam;
}

static bool xk_stand_aside = true;
module_param_named(stand_aside, xk_stand_aside, bool, 0644);
MODULE_PARM_DESC(stand_aside, "A core in a guest takes no shared interrupt that is offered to several cores at once (default on)");
/* Trips put off because Android had an interrupt to take on this core first. */
static DEFINE_PER_CPU(u64, xk_trips_put_off);

/*
 * For trying out, with no guest running, what standing aside does on a given
 * interrupt controller: "N" has cpu N stand aside until "-N-1" is written
 * (so -1 for cpu 0).  /proc/interrupts then shows where its interrupts go.
 */
static void xk_aside_test_fn(void *on)
{
	void __iomem *rd = __this_cpu_read(xk_gicr_rd);
	u32 v;

	if (!rd)
		return;
	v = readl_relaxed(rd + GICR_CTLR);
	writel_relaxed(on ? v | XK_GICR_CTLR_DPG1NS : v & ~XK_GICR_CTLR_DPG1NS, rd + GICR_CTLR);
}

static int xk_aside_test_set(const char *val, const struct kernel_param *kp)
{
	int cpu, ret = kstrtoint(val, 0, &cpu);
	bool on = true;

	if (ret)
		return ret;
	if (cpu < 0) {
		on = false;
		cpu = -cpu - 1;
	}
	if (cpu >= nr_cpu_ids || !cpu_online(cpu) || !xk_gicr_base)
		return -EINVAL;
	return smp_call_function_single(cpu, xk_aside_test_fn, on ? (void *)1 : NULL, 1);
}

static const struct kernel_param_ops xk_aside_test_ops = { .set = xk_aside_test_set };
module_param_cb(aside_test, &xk_aside_test_ops, NULL, 0200);
MODULE_PARM_DESC(aside_test, "Have a core stand aside for interrupts offered to several cores, for trying it out (N: cpu N on, -N-1: off)");
static struct hrtimer xk_kick_timer;
/* One per CPU that may ask: a call_single_data may be on its way only once. */
/*
 * gap_test=<cpu>: for a tenth of a second with interrupts off on that CPU, how
 * often does time jump?  Nothing of Android's takes the CPU then, so whatever
 * does is above it: an interrupt that goes to the firmware.  Such a core is one
 * on which XHEE, looking for the interrupt that brought it out of a guest, can
 * find a different one a moment later (gic.c).
 */
struct xk_gap {
	u64 loops, n[4], worst, span;
};

static void xk_gap_test_fn(void *arg)
{
	const u64 lim[4] = { xk_us_to_ticks(2), xk_us_to_ticks(10),
			     xk_us_to_ticks(100), xk_us_to_ticks(1000) };
	struct xk_gap *g = arg;
	unsigned long flags;
	u64 start, end, last, now;

	local_irq_save(flags);
	start = last = read_sysreg(cntvct_el0);
	end = start + xk_us_to_ticks(100000);
	do {
		now = read_sysreg(cntvct_el0);
		if (unlikely(now - last >= lim[0])) {
			u64 d = now - last;

			g->n[d >= lim[3] ? 3 : d >= lim[2] ? 2 : d >= lim[1] ? 1 : 0]++;
			if (d > g->worst)
				g->worst = d;
		}
		last = now;
		g->loops++;
	} while (now < end);
	g->span = now - start;
	local_irq_restore(flags);
}

static int xk_gap_test_set(const char *val, const struct kernel_param *kp)
{
	struct xk_gap g = { 0 };
	int cpu, ret;

	ret = kstrtoint(val, 0, &cpu);
	if (ret)
		return ret;
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		return -EINVAL;
	ret = smp_call_function_single(cpu, xk_gap_test_fn, &g, 1);
	if (ret)
		return ret;
	xk_info("gap test on cpu %d: %llu looks in %llu us with interrupts off; time jumped %llu times by 2 to 10 us, %llu by 10 to 100 us, %llu by 0.1 to 1 ms, %llu by more; the longest %llu us\n",
		cpu, g.loops, div64_u64(xk_ticks_to_ns(g.span), NSEC_PER_USEC),
		g.n[0], g.n[1], g.n[2], g.n[3],
		div64_u64(xk_ticks_to_ns(g.worst), NSEC_PER_USEC));
	return 0;
}

static const struct kernel_param_ops xk_gap_test_ops = { .set = xk_gap_test_set };
module_param_cb(gap_test, &xk_gap_test_ops, NULL, 0200);
MODULE_PARM_DESC(gap_test, "Debug: write a CPU number to count how often something above Android takes that CPU in a tenth of a second (result in the kernel log)");

/* call_test=<cpu>[,1]: send that core a call now, or with ,1 the last resort, as if it were stuck in its guest. */
static int xk_call_test_set(const char *val, const struct kernel_param *kp)
{
	int cpu, again = 0;

	if (sscanf(val, "%d,%d", &cpu, &again) < 1)
		return -EINVAL;
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		return -EINVAL;
	return xk_hwtick_call(cpu, again) ? 0 : -EBUSY;
}

static const struct kernel_param_ops xk_call_test_ops = { .set = xk_call_test_set };
module_param_cb(call_test, &xk_call_test_ops, NULL, 0200);
MODULE_PARM_DESC(call_test, "Debug: write a CPU number to call that core out of its guest now; with ,1 by the last resort");

static DEFINE_PER_CPU(call_single_data_t, xk_poke_csd);
static atomic_t xk_kick_poked;		/* such a call is on its way */
static DEFINE_RAW_SPINLOCK(xk_kick_lock);
static unsigned int xk_kick_users;	/* vCPU threads that are running their guest */
static bool xk_kick_running;
static bool xk_kick_dying;
static u64 xk_kick_grid;		/* a slice, in counter ticks */
static u64 xk_kick_slack, xk_kick_min;
/* The counter value the timer is set for; 0 while that is being worked out. */
static atomic64_t xk_kick_next;
/* This CPU's frame of private interrupts in its redistributor, or NULL (gic.c). */
void __iomem *xk_gicr_sgi_this(void)
{
	void __iomem *rd = __this_cpu_read(xk_gicr_rd);

	return rd ? rd + SZ_64K : NULL;
}

/* ... and @cpu's, to read from. */
void __iomem *xk_gicr_sgi_of(int cpu)
{
	void __iomem *rd = per_cpu(xk_gicr_rd, cpu);

	return rd ? rd + SZ_64K : NULL;
}

/* How the kicking goes: kicks sent, by how much past their time in all and at worst. */
static atomic64_t xk_kick_sent, xk_kick_late, xk_kick_late_max, xk_kick_pokes, xk_kick_calls;

static int xk_gicr_cpu_online(unsigned int cpu)
{
	u64 mpidr = read_cpuid_mpidr();
	u32 aff = MPIDR_AFFINITY_LEVEL(mpidr, 3) << 24 |
		  MPIDR_AFFINITY_LEVEL(mpidr, 2) << 16 |
		  MPIDR_AFFINITY_LEVEL(mpidr, 1) << 8 |
		  MPIDR_AFFINITY_LEVEL(mpidr, 0);
	resource_size_t off = 0;

	this_cpu_write(xk_gicr_rd, NULL);
	while (off + 2 * SZ_64K <= xk_gicr_size) {
		u64 typer = readq_relaxed(xk_gicr_base + off + GICR_TYPER);
		u64 stride = xk_gicr_stride;

		if ((u32)(typer >> 32) == aff) {
			this_cpu_write(xk_gicr_rd, xk_gicr_base + off);
			return 0;
		}
		if (typer & GICR_TYPER_LAST)
			break;
		if (!stride)
			stride = (typer & GICR_TYPER_VLPIS) ? 4 * SZ_64K : 2 * SZ_64K;
		off += stride;
	}
	xk_warn("cpu %u: redistributor not found; no guest will run on it\n", cpu);
	return 0;
}

static int xk_gicr_cpu_offline(unsigned int cpu)
{
	this_cpu_write(xk_gicr_rd, NULL);
	xk_hwtick_unroute();	/* the kernel moves the tick's interrupt if it was coming here */
	return 0;
}

/*
 * XHEE stops the core it is running on when it meets something it cannot deal
 * with, and the phone restarts once the watchdog notices.  Nothing can be done
 * for the core, but XHEE has said why in its log, and that belongs in the
 * kernel log, where it survives the restart.
 */
static void xk_lost_report(struct work_struct *unused)
{
	int cpu;

	for_each_cpu(cpu, &xk_lost_cpus) {
		if (cpumask_test_and_set_cpu(cpu, &xk_lost_told))
			continue;
		xk_err("cpu %d went into XHEE to run a guest more than %d s ago and has not come back: "
		       "XHEE has stopped that core, and the device will restart when its watchdog expires\n",
		       cpu, XK_LOST_SECS);
	}
	xk_poison("a core was lost to XHEE");
	xk_hyplog_tail("a core did not come back");
}
static DECLARE_WORK(xk_lost_work, xk_lost_report);

/* The point of the grid that a trip starting now runs to. */
static u64 xk_grid_after(u64 now)
{
	return DIV64_U64_ROUND_UP(now + xk_kick_grid / 2, xk_kick_grid) * xk_kick_grid;
}

/* On the CPU that kicks, interrupts off: @cpu has had its kick.  Is it still in its guest long after? */
static void xk_trip_overdue(int cpu, u64 now)
{
	u64 due = READ_ONCE(per_cpu(xk_trip_due, cpu));
	u64 *called = per_cpu_ptr(&xk_trip_called, cpu);
	u64 *called_for = per_cpu_ptr(&xk_trip_called_for, cpu);

	if (likely(!due || now < due + xk_overdue) || cpu == smp_processor_id())
		return;
	if (now - READ_ONCE(*called) < xk_recall)
		return;
	/* Called for this very trip before, and still in there: what is more urgent than a call. */
	if (xk_hwtick_call(cpu, READ_ONCE(*called_for) == due)) {
		WRITE_ONCE(*called, now);
		WRITE_ONCE(*called_for, due);
		atomic64_inc(&xk_kick_calls);
	}
}

/*
 * On the CPU that kicks, interrupts off.  Sends every kick that is due and
 * returns the counter value of the earliest that is not, or 0, and whose it
 * is.
 */
static u64 xk_kick_scan(int *whose)
{
	u64 now = read_sysreg(cntvct_el0), next = 0;
	int cpu;

	*whose = -1;

	rcu_read_lock();
	for_each_online_cpu(cpu) {
		u64 *slot = per_cpu_ptr(&xk_trip_end, cpu);
		u64 at = READ_ONCE(*slot);
		struct task_struct *p;

		/* A kick ends a visit within microseconds; a core that is still
		 * inside XHEE seconds later is not coming back. */
		if (unlikely(READ_ONCE(per_cpu(xk_guest_task, cpu)) &&
			     time_after(jiffies, READ_ONCE(per_cpu(xk_guest_since, cpu)) +
						 XK_LOST_SECS * HZ)) &&
		    !cpumask_test_and_set_cpu(cpu, &xk_lost_cpus))
			schedule_work(&xk_lost_work);
		if (!at) {
			xk_trip_overdue(cpu, now);
			continue;
		}
		/*
		 * This CPU's own is never claimed.  It is set while the CPU is
		 * on its way in (xk_trip_ask(); out of a guest it has none),
		 * and may have come due while the CPU waited to get in here.
		 * A kick cannot be sent to oneself, and a trip nobody ends
		 * lasts until the core is called out: the timer is set for
		 * it, at once if need be.
		 */
		if (at > now + xk_kick_slack || cpu == smp_processor_id()) {
			if (!next || at < next) {
				next = at;
				*whose = READ_ONCE(per_cpu(xk_trip_shy, cpu)) ? -1 : cpu;
			}
			continue;
		}
		/* Due.  The CPU may be on its way out and have cleared this
		 * itself, or be in again already with another time. */
		if (cmpxchg64(slot, at, 0) != at)
			continue;
		p = READ_ONCE(per_cpu(xk_guest_task, cpu));
		if (p) {
			kick_process(p);
			if (now > at) {
				atomic64_add(now - at, &xk_kick_late);
				if (now - at > (u64)atomic64_read(&xk_kick_late_max))
					atomic64_set(&xk_kick_late_max, now - at);
			}
			atomic64_inc(&xk_kick_sent);
		}
	}
	rcu_read_unlock();
	return next;
}

/*
 * On the CPU that kicks, interrupts off: do what is due and say how long, in
 * nanoseconds, until the timer is wanted again.  0: not at all.
 *
 * xk_kick_next is cleared before the look round and set after it, and a CPU
 * that asks writes its own time before it reads xk_kick_next (xk_trip_ask()).
 * So either the look round sees that time, or the asker sees nothing set (or
 * something set too late for it) and sends for another look.
 */
static u64 xk_kick_service(int *whose)
{
	u64 next, now;
	bool idle;

	atomic64_set(&xk_kick_next, 0);
	smp_mb();
	next = xk_kick_scan(whose);

	raw_spin_lock(&xk_kick_lock);
	idle = !xk_kick_users && !next;
	xk_kick_running = !idle && !xk_kick_dying;
	raw_spin_unlock(&xk_kick_lock);
	if (idle || xk_kick_dying)
		return 0;

	/*
	 * Not later than the point of the grid a trip that starts now would
	 * run to: a CPU that has just been kicked there and goes straight back
	 * in then finds the timer set already and need not send for it.  It
	 * also means a look round every slice and a half at most, whatever
	 * else happens: a CPU that is not kicked stays in its guest.
	 */
	now = read_sysreg(cntvct_el0);
	if (!next || next > xk_grid_after(now)) {
		next = xk_grid_after(now);
		*whose = -1;	/* nobody's time: a look round */
	}
	atomic64_set(&xk_kick_next, next);
	return max_t(u64, xk_ticks_to_ns(next > now ? next - now : 0), NSEC_PER_USEC);
}

static enum hrtimer_restart xk_kick_fn(struct hrtimer *t)
{
	int whose;
	u64 ns = xk_kick_service(&whose);

	if (!ns)
		return HRTIMER_NORESTART;
	hrtimer_forward_now(t, ns_to_ktime(ns));
	return HRTIMER_RESTART;
}

static int xk_kick_poke(void);

/* Interrupts off, and xk_roam_lock held where the tick roams: look round and set the timer for what is next. */
static void xk_kick_hw_look(void)
{
	int whose;
	u64 ns = xk_kick_service(&whose);

	if (ns) {
		if (xk_roam)
			xk_hwtick_set_on(whose >= 0 ? whose : xk_kick_cpu, ns);
		else
			xk_hwtick_set(ns);
		/* Should nobody be heard from by then, something else calls the CPU that kicks. */
		xk_hwtick_guard(ns + XK_OVERDUE_US * NSEC_PER_USEC);
	} else {
		xk_hwtick_stop();
		xk_hwtick_guard(0);
	}
}

/* Interrupts off: the SoC's timer has gone off, here or behind it (hwtick.c), or the CPU was sent for. */
static void xk_kick_hw_fn(void)
{
	if (!xk_roam) {
		xk_kick_hw_look();
		return;
	}
	raw_spin_lock(&xk_roam_lock);
	xk_kick_hw_look();
	raw_spin_unlock(&xk_roam_lock);
}

static void xk_kick_arm(void *unused)
{
	int whose;
	u64 ns;

	/* Whoever finds this clear sends again, and wrote its time first. */
	atomic_set(&xk_kick_poked, 0);
	if (xk_kick_hw) {
		xk_kick_hw_fn();
		return;
	}
	ns = xk_kick_service(&whose);
	if (ns)
		hrtimer_start(&xk_kick_timer, ns_to_ktime(ns), HRTIMER_MODE_REL_PINNED_HARD);
}

/* Something may have stopped the timer behind our back (the phone has slept): look round again. */
void xk_kick_again(void)
{
	preempt_disable();
	xk_kick_poke();
	preempt_enable();
}

/* Before the CPUs are sorted out (cpu.c): is there a timer that lets the kicking CPU run guests? */
void xk_kick_hw_init(void)
{
	xk_kick_hw = xk_hwtick_init(xk_kick_cpu, xk_kick_hw_fn);
	/* Not without what stands behind it: a core that does not hear the tick has to be found by something. */
	xk_roam = xk_kick_hw && xk_tick_roam && xk_hwtick_guarded();
	xk_hwtick_roam(xk_roam);
}

/*
 * Have the CPU that kicks look round now.  Preemption off.  The CPU may be
 * asleep; nothing here waits for it.
 */
static int xk_kick_poke(void)
{
	int ret;

	if (atomic_xchg(&xk_kick_poked, 1))
		return 0;
	atomic64_inc(&xk_kick_pokes);
	ret = smp_call_function_single_async(xk_kick_cpu, this_cpu_ptr(&xk_poke_csd));
	if (ret)
		atomic_set(&xk_kick_poked, 0);
	return ret;
}

/*
 * A vCPU thread is about to start running guest code, and stays counted until
 * xk_tick_put(): the timer keeps going for as long as there is one.
 */
int xk_tick_get(void)
{
	unsigned long flags;
	bool start;
	int ret;

	raw_spin_lock_irqsave(&xk_kick_lock, flags);
	xk_kick_users++;
	start = !xk_kick_running;
	if (start)
		xk_kick_running = true;
	raw_spin_unlock_irqrestore(&xk_kick_lock, flags);
	if (!start)
		return 0;

	preempt_disable();
	ret = xk_kick_poke();
	preempt_enable();
	if (ret) {
		raw_spin_lock_irqsave(&xk_kick_lock, flags);
		xk_kick_users--;
		xk_kick_running = false;
		raw_spin_unlock_irqrestore(&xk_kick_lock, flags);
		xk_err("cpu %d is not available to end guest runs (%d)\n",
		       xk_kick_cpu, ret);
	}
	return ret;
}

/*
 * Have this vCPU's next trip ended @ticks after it starts, not at the next
 * point of the grid.  For a trip that has one thing to find out or to do: an
 * interrupt one vCPU sends another is only queued by XHEE, and nobody outside
 * the guest learns of it before the sender's trip ends.
 */
void xk_tick_soon(struct xk_vcpu *vcpu, u64 ticks)
{
	vcpu->soon = ticks;
}

void xk_tick_put(void)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&xk_kick_lock, flags);
	xk_kick_users--;	/* the timer notices and stops itself */
	raw_spin_unlock_irqrestore(&xk_kick_lock, flags);
}

/*
 * Interrupts off, the last thing before the trip: when it is to end.
 */
static u64 xk_trip_deadline(struct xk_vcpu *vcpu)
{
	u64 now = read_sysreg(cntvct_el0);
	u64 end, due;

	if (vcpu->soon) {
		vcpu->leash = max(vcpu->soon, xk_kick_min);
		end = now + vcpu->leash;
		vcpu->soon = 0;
	} else {
		vcpu->leash = 0;
		end = xk_grid_after(now);
	}
	/* A guest that samples with its performance monitors is not left in for long (pmu.c). */
	due = xk_gpmu_look(vcpu);
	if (due && now + due < end) {
		vcpu->leash = max(due, xk_kick_min);
		end = now + vcpu->leash;
	}
	/* The guest's own timer: its interrupt can only be queued from here. */
	due = xk_timer_idle_ticks(vcpu, now);
	vcpu->trip_timed = due != U64_MAX && now + due < end;
	if (vcpu->trip_timed)
		end = now + max(due, xk_kick_min);
	/*
	 * A kick that is sent at the time set has the vCPU out some
	 * microseconds later: the timer on another CPU, the interrupt across,
	 * XHEE's way out.  The least that has ever taken is how much earlier
	 * to ask, for a time that was chosen and not just the next of the
	 * grid; the trip is then never shorter than it was meant to be.
	 */
	if (vcpu->leash || vcpu->trip_timed)
		end -= min(vcpu->kick_takes, (end - now) / 2);
	vcpu->trip_end = end;
	/* What the way round from the last trip to this one cost out here. */
	if (vcpu->trip_left && now > vcpu->trip_left + vcpu->trip_slept)
		vcpu->idle.host_ticks += now - vcpu->trip_left - vcpu->trip_slept;
	vcpu->trip_slept = 0;
	return end;
}

void xk_timer_show(struct seq_file *m)
{
	const u64 hz = arch_timer_get_cntfrq();
	u64 sent = atomic64_read(&xk_kick_sent);

	seq_printf(m, "kicks: %llu sent from cpu %d, %llu us past their time on average, %llu at worst; asked for %llu times; %llu cores called out that did not hear theirs\n",
		   sent, xk_kick_cpu,
		   sent ? div64_u64((u64)atomic64_read(&xk_kick_late) * 1000000, hz * sent) : 0ULL,
		   div64_u64((u64)atomic64_read(&xk_kick_late_max) * 1000000, hz),
		   (u64)atomic64_read(&xk_kick_pokes), (u64)atomic64_read(&xk_kick_calls));
	if (xk_roam) {
		u64 own = 0, handed = 0;
		int cpu;

		for_each_possible_cpu(cpu) {
			own += per_cpu(xk_roam_own, cpu);
			handed += per_cpu(xk_roam_handed, cpu);
		}
		seq_printf(m, "the tick: set by a core for its own trip %llu times, handed on by a core that came out %llu times\n",
			   own, handed);
	}
	{
		u64 off = 0;
		int cpu;

		for_each_possible_cpu(cpu)
			off += per_cpu(xk_trips_put_off, cpu);
		seq_printf(m, "trips put off for an interrupt of Android's that was waiting: %llu; cores in a guest %s\n",
			   off, READ_ONCE(xk_stand_aside) ? "stand aside for interrupts offered to several cores" : "take interrupts offered to several cores (stand_aside=0)");
	}
}

static void xk_trip_ask(u64 at, bool shy)
{
	u64 next;

	__this_cpu_write(xk_trip_shy, shy);
	__this_cpu_write(xk_trip_due, at);
	__this_cpu_write(xk_trip_end, at);
	if (xk_roam) {
		u64 now;

		raw_spin_lock(&xk_roam_lock);
		next = atomic64_read(&xk_kick_next);
		now = read_sysreg(cntvct_el0);
		if (!next || next <= now) {
			/* Gone off and nobody has looked round yet, or not set: done here, this trip counted in. */
			xk_kick_hw_look();
		} else if (at + xk_kick_slack < next) {
			/* The first to end is this one: the timer is set for it and comes here. */
			const u64 ns = max_t(u64, xk_ticks_to_ns(at > now ? at - now : 0), NSEC_PER_USEC);

			atomic64_set(&xk_kick_next, at);
			xk_hwtick_set_on(shy ? xk_kick_cpu : smp_processor_id(), ns);
			xk_hwtick_guard(ns + XK_OVERDUE_US * NSEC_PER_USEC);
			__this_cpu_inc(xk_roam_own);
		}
		raw_spin_unlock(&xk_roam_lock);
		return;
	}
	smp_mb();	/* see xk_kick_service() */
	next = atomic64_read(&xk_kick_next);
	if (next && next <= at + xk_kick_slack)
		return;
	xk_kick_poke();
}

int xk_timer_init(void)
{
	struct device_node *np;
	struct resource res;
	int ret, cpu;

	np = of_find_compatible_node(NULL, NULL, "arm,gic-v3");
	if (!np) {
		xk_err("no arm,gic-v3 node\n");
		return -ENODEV;
	}
	ret = of_address_to_resource(np, 1, &res);
	if (!ret) {
		of_property_read_u64(np, "redistributor-stride", &xk_gicr_stride);
		xk_gicr_size = resource_size(&res);
		xk_gicr_base = of_iomap(np, 1);
	}
	of_node_put(np);
	if (ret || !xk_gicr_base) {
		xk_err("cannot map the GIC redistributors\n");
		return -ENODEV;
	}

	xk_kick_grid = xk_us_to_ticks(clamp(xk_tick_us, 100U, 20000U));
	xk_kick_slack = xk_us_to_ticks(XK_KICK_SLACK_US);
	xk_kick_min = xk_us_to_ticks(XK_TRIP_MIN_US);
	xk_overdue = xk_us_to_ticks(XK_OVERDUE_US);
	xk_recall = xk_us_to_ticks(XK_RECALL_US);
	hrtimer_setup(&xk_kick_timer, xk_kick_fn, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_PINNED_HARD);
	for_each_possible_cpu(cpu)
		INIT_CSD(per_cpu_ptr(&xk_poke_csd, cpu), xk_kick_arm, NULL);

	ret = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "xhee-kvm:gicr",
				xk_gicr_cpu_online, xk_gicr_cpu_offline);
	if (ret < 0)
		goto unmap;
	xk_cpuhp_state = ret;
	xk_gic_note_all();	/* each core's side of the interrupt controller while nothing is wrong */

	xk_dbg(1, "timer: redistributors %pR stride %#llx, tick %u us on cpu %d\n",
	       &res, xk_gicr_stride, xk_tick_us, xk_kick_cpu);
	return 0;
unmap:
	iounmap(xk_gicr_base);
	xk_gicr_base = NULL;
	return ret;
}

void xk_timer_exit(void)
{
	unsigned long flags;

	/* No VM is left, so nobody asks any more; a call that was on its way
	 * to the kicking CPU has been taken by the time every CPU has answered. */
	raw_spin_lock_irqsave(&xk_kick_lock, flags);
	xk_kick_dying = true;
	raw_spin_unlock_irqrestore(&xk_kick_lock, flags);
	kick_all_cpus_sync();
	hrtimer_cancel(&xk_kick_timer);
	xk_hwtick_exit();
	cancel_work_sync(&xk_lost_work);
	if (xk_cpuhp_state >= 0)
		cpuhp_remove_state(xk_cpuhp_state);
	if (xk_gicr_base)
		iounmap(xk_gicr_base);
}

static bool xk_timer_fired(u64 ctl)
{
	return (ctl & XK_TIMER_CTL_ALL) ==
	       (XK_TIMER_CTL_ENABLE | XK_TIMER_CTL_ISTATUS);
}

/*
 * Interrupts are off from here until xk_timer_leave() returns.  Returns
 * -EXDEV if no guest may run on this CPU, -EAGAIN if Android has an interrupt
 * of its own to take first; nothing has been changed in either case.
 */
int xk_timer_enter(struct xk_vcpu *vcpu, struct xk_host_timer *ht)
{
	void __iomem *rd = __this_cpu_read(xk_gicr_rd);
	void __iomem *sgi = rd + SZ_64K;
	unsigned int spin = 100000;
	int cpu = smp_processor_id();

	/* Not a core for guests, or not the kind of core this vCPU is. */
	if (unlikely(!rd || (cpu == xk_kick_cpu && !xk_kick_hw) ||
		     !cpumask_test_cpu(cpu, &xk_guest_cpus) ||
		     vcpu->kind != __this_cpu_read(xk_cpu_kind)))
		return -EXDEV;

	ht->cntv_ctl = read_sysreg(cntv_ctl_el0);
	/* Android's own tick is due: let it have it first. */
	if (xk_timer_fired(ht->cntv_ctl))
		return -EAGAIN;
	ht->cntv_cval = read_sysreg(cntv_cval_el0);
	ht->cntp_ctl = read_sysreg(cntp_ctl_el0);
	ht->cntp_cval = read_sysreg(cntp_cval_el0);
	ht->mdscr = read_sysreg(mdscr_el1);
	if (xk_amu_ok)
		ht->amuserenr = read_sysreg_s(SYS_AMUSERENR_EL0);

	/* No PPI may reach EL2.  XHEE enables the one it wants by itself. */
	ht->ppi = readl_relaxed(sgi + GICR_ISENABLER0) & XK_PPI_MASK;
	writel_relaxed(XK_PPI_MASK, sgi + GICR_ICENABLER0);
	/*
	 * Nor may a shared interrupt that is offered to several cores at once
	 * ("1 of N").  The core that takes such a one first has it, the offer
	 * to the others is withdrawn, and one that was on its way to XHEE for
	 * it arrives with nothing to find -- which XHEE answers by taking
	 * whatever has come since, and not finishing it (gic.c).  So for as
	 * long as it is in a guest this core stands aside: such interrupts go
	 * to the other cores they are offered to, or wait the fraction of a
	 * millisecond until this one is out.
	 */
	ht->ctlr = readl_relaxed(rd + GICR_CTLR);
	ht->aside = READ_ONCE(xk_stand_aside) && !(ht->ctlr & XK_GICR_CTLR_DPG1NS);
	if (ht->aside)
		writel_relaxed(ht->ctlr | XK_GICR_CTLR_DPG1NS, rd + GICR_CTLR);
	while ((readl_relaxed(rd + GICR_CTLR) & GICR_CTLR_RWP) && --spin)
		cpu_relax();
	/* What was offered to this core before that is Android's to take first. */
	if ((read_sysreg_s(SYS_ICC_HPPIR1_EL1) & 0xffffff) < 1020) {
		if (ht->aside)
			writel_relaxed(ht->ctlr, rd + GICR_CTLR);
		writel_relaxed(ht->ppi, sgi + GICR_ISENABLER0);
		__this_cpu_inc(xk_trips_put_off);
		return -EAGAIN;
	}

	write_sysreg(0, cntv_ctl_el0);
	write_sysreg(0, cntp_ctl_el0);
	write_sysreg(vcpu->vtimer.cval, cntv_cval_el0);
	write_sysreg(vcpu->ptimer.cval, cntp_cval_el0);
	write_sysreg(vcpu->vtimer.ctl & XK_TIMER_CTL_SW, cntv_ctl_el0);
	write_sysreg(vcpu->ptimer.ctl & XK_TIMER_CTL_SW, cntp_ctl_el0);
	write_sysreg(vcpu->mdscr, mdscr_el1);
	if (xk_amu_ok && vcpu->amuserenr != ht->amuserenr)
		write_sysreg_s(vcpu->amuserenr, SYS_AMUSERENR_EL0);
	isb();

	__this_cpu_write(xk_guest_since, jiffies);
	__this_cpu_write(xk_guest_task, current);
	/* The vCPU a guest's devices interrupt, and one that is being sent interrupts for its monitors. */
	xk_trip_ask(xk_trip_deadline(vcpu), !vcpu->id || xk_gpmu_busy(vcpu));
	return 0;
}

void xk_timer_leave(struct xk_vcpu *vcpu, struct xk_host_timer *ht)
{
	void __iomem *sgi = __this_cpu_read(xk_gicr_rd) + SZ_64K;

	/* Cleared already: the CPU that kicks has sent this trip its kick. */
	vcpu->trip_kicked = !__this_cpu_read(xk_trip_end);
	__this_cpu_write(xk_trip_end, 0);
	__this_cpu_write(xk_trip_due, 0);
	__this_cpu_write(xk_guest_task, NULL);
	vcpu->trip_left = read_sysreg(cntvct_el0);

	vcpu->vtimer.ctl = read_sysreg(cntv_ctl_el0) & XK_TIMER_CTL_SW;
	vcpu->ptimer.ctl = read_sysreg(cntp_ctl_el0) & XK_TIMER_CTL_SW;
	vcpu->vtimer.cval = read_sysreg(cntv_cval_el0);
	vcpu->ptimer.cval = read_sysreg(cntp_cval_el0);
	vcpu->mdscr = read_sysreg(mdscr_el1);
	if (xk_amu_ok) {
		vcpu->amuserenr = read_sysreg_s(SYS_AMUSERENR_EL0);
		if (vcpu->amuserenr != ht->amuserenr)
			write_sysreg_s(ht->amuserenr, SYS_AMUSERENR_EL0);
	}

	write_sysreg(0, cntv_ctl_el0);
	write_sysreg(0, cntp_ctl_el0);
	write_sysreg(ht->cntv_cval, cntv_cval_el0);
	write_sysreg(ht->cntp_cval, cntp_cval_el0);
	write_sysreg(ht->cntv_ctl & XK_TIMER_CTL_SW, cntv_ctl_el0);
	write_sysreg(ht->cntp_ctl & XK_TIMER_CTL_SW, cntp_ctl_el0);
	write_sysreg(ht->mdscr, mdscr_el1);
	isb();

	/* Android's own timer condition is back on the lines.  Put the PPI
	 * enables back exactly: XHEE left its maintenance interrupt enabled. */
	writel_relaxed(XK_PPI_MASK & ~ht->ppi, sgi + GICR_ICENABLER0);
	writel_relaxed(ht->ppi, sgi + GICR_ISENABLER0);
	if (ht->aside)
		writel_relaxed(ht->ctlr, sgi - SZ_64K + GICR_CTLR);

	/*
	 * The timer was coming here, for this trip or an earlier one of this
	 * core's.  It is handed on now: left as it is, it would call a core
	 * that may be asleep by then to do the looking round for the others.
	 * If it is what ended the trip, it is answered in the same go and its
	 * interrupt need not be taken at all.
	 */
	if (xk_roam) {
		/*
		 * Asked under the lock: a core that is looking round at this
		 * moment may have seen this trip's time before it was cleared
		 * above and be about to send the timer here.
		 */
		raw_spin_lock(&xk_roam_lock);
		if (xk_hwtick_route() == smp_processor_id()) {
			__this_cpu_inc(xk_roam_handed);
			xk_kick_hw_look();
		}
		raw_spin_unlock(&xk_roam_lock);
	}
}

/*
 * When an expiry that has been queued is due to be queued again.
 *
 * XHEE forgets an interrupt that is disabled when it gets round to delivering
 * it, so an expiry the guest has not dealt with is queued again from time to
 * time; and XHEE keeps every interrupt that is not disabled, a copy per call,
 * in a list register or behind them, and there are four list registers.  So
 * that had better be seldom: after a quarter of a second, a second, and then
 * every four seconds, XK_TIMER_RETRIES times at most.  The exception is the
 * two seconds after a vCPU was switched on.  An operating system that brings a
 * processor up disables and enables its private interrupts, XHEE applies that
 * to every vCPU, and what is queued in the meantime is forgotten; then it is
 * every 16 ms.
 */
static u64 xk_gtimer_due(const struct xk_vcpu *vcpu, const struct xk_gtimer *t)
{
	u64 soon = t->queued_at + arch_timer_get_cntfrq() / 64;

	if (time_before(jiffies, READ_ONCE(vcpu->vm->ppi_unsettled_until)) &&
	    (s64)(soon - t->retry_at) < 0)
		return soon;
	return t->retry_at;
}

/*
 * A guest sets its timer again from inside the handler of the expiry before,
 * a moment before it says that it has finished with that one.  An expiry that
 * is queued in that moment finds the last still in its list register; XHEE
 * then keeps it aside, tries again every time the vCPU goes in, and writes a
 * line to its log each time ("add lr failed. intr-27 hw repeat") -- which,
 * for a vCPU whose trips are short, takes longer than the trips.  So an
 * expiry that follows the last one this closely waits until that much time
 * has passed; the trip is ended then (xk_timer_idle_ticks()).
 */
#define XK_TIMER_APART_US	40

static u64 xk_gtimer_apart(const struct xk_gtimer *t)
{
	return t->queued_at ? t->queued_at + xk_us_to_ticks(XK_TIMER_APART_US) : 0;
}

static void xk_gtimer_poll(struct xk_vcpu *vcpu, struct xk_gtimer *t, u32 intid,
			   u64 now, u64 *stat)
{
	const u64 hz = arch_timer_get_cntfrq();

	if ((t->ctl & XK_TIMER_CTL_SW) != XK_TIMER_CTL_ENABLE ||
	    (s64)(now - t->cval) < 0) {
		t->injected = false;	/* not asserted: handled, re-armed or off */
		return;
	}
	if (xk_sgic_ppi_off(vcpu, intid)) {
		t->injected = false;	/* disabled where the guest's controller is answered (sgic.c) */
		return;
	}
	if (t->injected && t->injected_cval == t->cval) {
		bool lazy = t->retry_at == xk_gtimer_due(vcpu, t);

		if ((s64)(now - xk_gtimer_due(vcpu, t)) < 0 ||
		    (lazy && t->retries >= XK_TIMER_RETRIES))
			return;
		if (lazy) {
			t->backoff = min(t->backoff * 4, 4 * hz);
			t->retries++;
		}
		vcpu->stat_timer_retry++;
	} else {
		if (t->queued_at && (s64)(now - xk_gtimer_apart(t)) < 0) {
			t->held++;
			return;		/* too close behind the last one: see above */
		}
		t->backoff = max_t(u64, hz / 4, 1);
		t->retries = 0;
	}
	t->injected = true;
	t->injected_cval = t->cval;
	t->queued_at = now;
	t->retry_at = now + t->backoff;
	(*stat)++;
	xk_vcpu_irq_queued(vcpu);
	/* The call adds 32 in 32-bit arithmetic, so this wraps to the PPI. */
	xk_hvc(XHEE_VCPU_INJECT_IRQ, vcpu->vm->xhee_id, vcpu->id,
	       (u32)(intid - 32), 0, NULL);
}

/*
 * How long this vCPU's own timers leave it alone, in counter ticks: until the
 * earlier of them expires, or until an expiry that is already queued is due to
 * be queued again.  U64_MAX if neither is set to interrupt.
 */
u64 xk_timer_idle_ticks(const struct xk_vcpu *vcpu, u64 now)
{
	const struct xk_gtimer *timers[] = { &vcpu->vtimer, &vcpu->ptimer };
	u64 best = U64_MAX;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(timers); i++) {
		const struct xk_gtimer *t = timers[i];
		u64 at = t->cval;

		if ((t->ctl & XK_TIMER_CTL_SW) != XK_TIMER_CTL_ENABLE)
			continue;
		if (t->injected && t->injected_cval == t->cval)
			at = xk_gtimer_due(vcpu, t);
		else if (t->queued_at && (s64)(at - xk_gtimer_apart(t)) < 0)
			at = xk_gtimer_apart(t);	/* kept back that long (xk_gtimer_poll()) */
		best = min(best, (s64)(at - now) > 0 ? at - now : 0);
	}
	return best;
}

/*
 * Before a run, with interrupts on: queue the interrupt of a guest timer that
 * has expired.  CNTVOFF_EL2 is zero, so both timers compare against the same
 * count.
 */
void xk_timer_check(struct xk_vcpu *vcpu)
{
	u64 now = read_sysreg(cntvct_el0);

	xk_gtimer_poll(vcpu, &vcpu->vtimer, XK_VTIMER_INTID, now, &vcpu->stat_vtimer);
	xk_gtimer_poll(vcpu, &vcpu->ptimer, XK_PTIMER_INTID, now, &vcpu->stat_ptimer);
}

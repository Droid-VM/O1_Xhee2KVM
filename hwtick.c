// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: a timer that needs no CPU.
 *
 * A core that runs a guest has no timer of its own meanwhile (timer.c), so a
 * timer somewhere else has to end the trips.  Without this file that is an
 * ordinary kernel timer on one CPU, and that CPU can then never run a guest:
 * its timer would be gone like everybody else's, with nobody left to end
 * anything.  A guest on a phone with ten cores could have nine of them.
 *
 * The XRING O1 has four timers of the DesignWare kind in its peripheral block
 * (38.4 MHz, 32 bits) that the device tree describes in full and leaves
 * disabled: nothing in Android uses them.  Their interrupts are shared ones,
 * and a shared interrupt ends a guest's run on the core it is routed to
 * (timer.c, the first fact).  One of them is taken here to keep time for the
 * CPU that does the kicking.  That CPU still looks round and sends the kicks,
 * but what calls it to do so now reaches it inside a guest as well, so it may
 * run one like any other core.
 *
 * The timer is brought up the way the vendor's driver for these timers would
 * do it -- resets and clocks through the kernel's frameworks, as the node
 * names them -- and is not touched if it turns out to be running already.  It
 * is used in its repeating mode: a shot that is set again before it goes off
 * simply starts over, and one that for whatever reason nobody answers comes
 * again after the same time instead of in two minutes.  Before it is relied on
 * its rate is checked against the system counter and it has to deliver two
 * interrupts on trial.  Failing any of this, the module works as it did
 * without: a kernel timer, and one core less for guests.
 *
 * One thing a kernel timer does by itself has to be done by hand here.  A CPU
 * with a timer set is not put into a sleep that takes longer to leave than the
 * timer is away, because the kernel knows of the timer.  It knows nothing of
 * this one, and the deep sleep of an O1 core takes 240 to 600 microseconds to
 * come out of: every kick would be late by as much.  So for as long as shots
 * are being set, and a second beyond, the CPU is held to sleeps it leaves at
 * once (its device's resume latency limit, which the idle governor of this
 * phone was seen to keep to).  With no guest running nothing is held.
 *
 * Two more of the four are taken for the one case in which a core hears none
 * of Android's interrupts while it is in its guest (gic.c): no kick ends its
 * trip then, and if it is the core that carries the tick, nobody is kicked.
 *
 *   The guard is set by the CPU that kicks, each time it has looked round,
 *   for a couple of milliseconds past the time it means to look round again,
 *   and calls it then as the tick would.  A CPU that looks round on time keeps
 *   pushing it away and never hears it.
 *
 *   The call is sent by the CPU that kicks to a core that was kicked and is
 *   still in its guest a couple of milliseconds later.  It has one route at a
 *   time, so one core at a time.
 *
 * Their interrupts are given a priority above the one XHEE gives its own
 * interrupt while a guest runs.  The interrupt that was taken and not
 * finished can be that one of XHEE's, and then nothing less urgent reaches
 * the core any more: a guard that was only above Android's own did not, and
 * the phone's watchdog restarted it.
 *
 * That has a price, which is why the tick itself stays at Android's
 * priority.  XHEE's handler for its own interrupt takes whatever is most
 * urgent at that moment, so one of these that arrives in the few
 * instructions between XHEE deciding to look and looking is taken there and
 * not finished in its turn; a tick that was made that urgent met it twice in
 * a minute.  These two go off when a core is stuck, which is when XHEE has
 * nothing to handle on it, and otherwise next to never.  For the time it
 * happens all the same a third timer stands behind them, one step more
 * urgent again:
 *
 *   The last resort is set with the guard, for a little later, and does on
 *   the CPU that kicks what the guard does.  It is also what a core is sent
 *   that had a call and is still in its guest.
 *
 * Without the guard and the call the tick is still kept here, but the CPU
 * that kicks runs no guest (cpu.c): a trip of its own that nothing ends would
 * end everybody's.
 */
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/math64.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/pm_qos.h>
#include <linux/reset.h>
#include <linux/seq_file.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

#include "xk.h"

static bool xk_hw_tick = true;
module_param_named(hw_tick, xk_hw_tick, bool, 0444);
MODULE_PARM_DESC(hw_tick, "Keep the guest tick with a spare timer of the SoC, so that every core can run a guest (default on)");

#define XK_HWT_COMPATIBLE	"xring,dw-apb-timer"
#define XK_HWT_PCLK		"pclk_peri_timer_ns"	/* the block's bus clock, named in its first timer's node */

#define DWT_LOAD		0x00
#define DWT_VALUE		0x04
#define DWT_CTRL		0x08
#define DWT_EOI			0x0c	/* reading it takes the interrupt back */
#define DWT_STAT		0x10
#define DWT_CTRL_ENABLE		BIT(0)
#define DWT_CTRL_REPEAT		BIT(1)	/* start again from the load count, not from all ones */
#define DWT_CTRL_MASKED		BIT(2)

#define XK_HWT_MIN_US		20	/* no shot is set for less */
#define XK_HWT_XHEE_PRIORITY	0xa0	/* what XHEE gives its own interrupt while a guest runs (read in its image); lower is more urgent */
#define XK_HWT_CALL_GIVE_UP_US	1000	/* a call nobody has answered by then makes way for the next */
#define XK_HWT_LAST_AFTER_US	2000	/* the last resort follows the guard by this much */
#define XK_HWT_GUARD_US		3000	/* the guard goes off this long after it was set ... */
#define XK_HWT_GUARD_AGAIN_US	500	/* ... and is set again no sooner than this */
#define XK_HWT_WAKE_US		50	/* while shots are set, the CPU they call sleeps no deeper than this */
#define XK_HWT_LINGER		HZ	/* ... and for this long after the last of them */

static void __iomem *xk_hwt;
static struct clk *xk_hwt_pclk, *xk_hwt_clk;
static struct reset_control *xk_hwt_prst, *xk_hwt_rst;
static int xk_hwt_irq;
static u32 xk_hwt_rate, xk_hwt_min;
static char xk_hwt_name[48];
static bool xk_hwt_irq_held;
static struct device_node *xk_hwt_node;
static bool xk_hwt_keep_clocks;		/* found running: its clocks are somebody's, not ours to stop */
static void (*xk_hwt_fn)(void);
static int xk_hwt_cpu;

static struct completion xk_hwt_tried;
static bool xk_hwt_live;		/* proved, and what it calls is ready to be called */
static u64 xk_hwt_trial_at;

static struct dev_pm_qos_request xk_hwt_qos;
static bool xk_hwt_qos_held;
static bool xk_hwt_awake;		/* the limit on the CPU's sleep is in force */
static unsigned long xk_hwt_last;	/* jiffies when a shot was last set */

static u64 xk_hwt_stat_irqs, xk_hwt_stat_astray, xk_hwt_stat_awake, xk_hwt_stat_moves;
/*
 * Where the tick's interrupt goes.  With one CPU that kicks it never moves.
 * It may instead be sent to the core whose trip is the next to end (timer.c,
 * "the tick goes where it is wanted"); whoever sets the tick then says where
 * to, under a lock of timer.c's that also keeps this.  -1: not known, the
 * next shot says.
 */
static int xk_hwt_route = -1;
static bool xk_hwt_roams;

static void xk_hwt_awake_fn(struct work_struct *unused);
static DECLARE_DELAYED_WORK(xk_hwt_awake_work, xk_hwt_awake_fn);

/* Puts the limit on when shots are being set and takes it off when they have stopped for a while. */
static void xk_hwt_awake_fn(struct work_struct *unused)
{
	unsigned long last = READ_ONCE(xk_hwt_last);

	if (time_before(jiffies, last + XK_HWT_LINGER)) {
		if (!xk_hwt_awake) {
			dev_pm_qos_update_request(&xk_hwt_qos, XK_HWT_WAKE_US);
			WRITE_ONCE(xk_hwt_awake, true);
			xk_hwt_stat_awake++;
			wake_up_if_idle(xk_hwt_cpu);	/* it is asleep by the old rule: have it choose again */
		}
		schedule_delayed_work(&xk_hwt_awake_work, last + XK_HWT_LINGER - jiffies + 1);
		return;
	}
	if (xk_hwt_awake) {
		/* A shot set this instant finds the flag down and sends for us again. */
		WRITE_ONCE(xk_hwt_awake, false);
		dev_pm_qos_update_request(&xk_hwt_qos, PM_QOS_RESUME_LATENCY_NO_CONSTRAINT);
	}
}

/* On the CPU that kicks, interrupts off: once in @ns from now, and again every @ns until told otherwise. */
void xk_hwtick_set(u64 ns)
{
	u64 ticks = mul_u64_u32_div(ns, xk_hwt_rate, NSEC_PER_SEC);

	ticks = clamp_t(u64, ticks, xk_hwt_min, U32_MAX);
	WRITE_ONCE(xk_hwt_last, jiffies);
	if (unlikely(!READ_ONCE(xk_hwt_awake)) && xk_hwt_qos_held)
		mod_delayed_work(system_wq, &xk_hwt_awake_work, 0);
	writel_relaxed(DWT_CTRL_MASKED, xk_hwt + DWT_CTRL);
	readl_relaxed(xk_hwt + DWT_EOI);	/* a shot that went off this instant is not wanted now */
	writel_relaxed((u32)ticks, xk_hwt + DWT_LOAD);
	writel_relaxed(DWT_CTRL_ENABLE | DWT_CTRL_REPEAT, xk_hwt + DWT_CTRL);
}

/*
 * The same, with the shot going off on @cpu.  Interrupts off; timer.c lets one
 * CPU at a time in here.  Nothing of an earlier shot arrives on the new CPU:
 * the timer is stopped before its interrupt is moved.
 */
void xk_hwtick_set_on(int cpu, u64 ns)
{
	if (cpu != xk_hwt_route) {
		writel_relaxed(DWT_CTRL_MASKED, xk_hwt + DWT_CTRL);
		readl_relaxed(xk_hwt + DWT_EOI);
		if (!irq_force_affinity(xk_hwt_irq, cpumask_of(cpu))) {
			WRITE_ONCE(xk_hwt_route, cpu);
			xk_hwt_stat_moves++;
		}
		/* else it stays where it was, and whoever it reaches looks round */
	}
	xk_hwtick_set(ns);
}

int xk_hwtick_route(void)
{
	return READ_ONCE(xk_hwt_route);
}

/* The kernel may have moved the interrupt (a CPU went away): the next shot says where to again. */
void xk_hwtick_unroute(void)
{
	WRITE_ONCE(xk_hwt_route, -1);
}

void xk_hwtick_roam(bool on)
{
	xk_hwt_roams = on;
}

void xk_hwtick_stop(void)
{
	writel_relaxed(DWT_CTRL_MASKED, xk_hwt + DWT_CTRL);
	readl_relaxed(xk_hwt + DWT_EOI);
}

/*
 * One of the block's other timers.  It has a clock and a reset of its own; the
 * block's bus clock and reset are on for as long as the tick is kept.
 */
struct xk_hwt_aux {
	void __iomem *reg;
	struct clk *clk;
	struct reset_control *rst;
	u32 rate, min;
	int irq;
	bool irq_held;
	bool keep_clock;
	bool prio_set;
	u8 prio_was, prio;
	char name[48];
	struct completion tried;
	u64 tried_at;
	u64 shots, irqs, astray;
	bool busy;		/* the call: one is on its way */
	bool lent;		/* the last resort: sent to a core, not standing behind the guard */
	u64 shot_at;
	int last_cpu;
};

static struct xk_hwt_aux xk_hwt_guard, xk_hwt_call, xk_hwt_resort;
static DEFINE_RAW_SPINLOCK(xk_hwt_call_lock);
static bool xk_hwt_aux_live;		/* the guard and the call: both proved */
static bool xk_hwt_resort_live;		/* the last resort: there and proved */

static bool xk_rescue_above = true;
module_param_named(rescue_above, xk_rescue_above, bool, 0444);
MODULE_PARM_DESC(rescue_above, "Make the interrupts that fetch a stuck core out of its guest more urgent than XHEE's own (default), not only than Android's");

static void xk_hwt_aux_hush(struct xk_hwt_aux *t)
{
	writel_relaxed(DWT_CTRL_MASKED, t->reg + DWT_CTRL);
	readl_relaxed(t->reg + DWT_EOI);
}

/* Interrupts off: once in @ns from now, and again every @ns until hushed. */
static void xk_hwt_aux_set(struct xk_hwt_aux *t, u64 ns)
{
	u64 ticks = mul_u64_u32_div(ns, t->rate, NSEC_PER_SEC);

	xk_hwt_aux_hush(t);
	writel_relaxed((u32)clamp_t(u64, ticks, t->min, U32_MAX), t->reg + DWT_LOAD);
	writel_relaxed(DWT_CTRL_ENABLE | DWT_CTRL_REPEAT, t->reg + DWT_CTRL);
}

/* The guard and the call are there and proved. */
bool xk_hwtick_guarded(void)
{
	return READ_ONCE(xk_hwt_aux_live);
}

/* ... and get through to a core whatever XHEE has left unfinished on it: the CPU that kicks may run guests. */
bool xk_hwtick_above(void)
{
	return READ_ONCE(xk_hwt_aux_live) && xk_hwt_guard.prio < XK_HWT_XHEE_PRIORITY &&
	       xk_hwt_call.prio < XK_HWT_XHEE_PRIORITY;
}

/* Caller holds xk_hwt_call_lock.  The last resort that a core never answered goes back behind the guard. */
static void xk_hwt_resort_home(u64 now)
{
	struct xk_hwt_aux *t = &xk_hwt_resort;

	if (!t->lent || now - t->shot_at <= xk_us_to_ticks(XK_HWT_CALL_GIVE_UP_US))
		return;
	xk_hwt_aux_hush(t);
	t->lent = false;
	if (cpu_online(xk_kick_cpu))
		irq_force_affinity(t->irq, cpumask_of(xk_kick_cpu));
}

/*
 * On the CPU that kicks, interrupts off: unless this is said again within
 * @ns, call this CPU as the tick would.  0: not at all.
 */
void xk_hwtick_guard(u64 ns)
{
	static u64 set_at;	/* counter value when the two were last set; 0: they are not */
	static u64 set_for;	/* ... and for how many nanoseconds from then */
	const u64 now = read_sysreg(cntvct_el0);
	const u64 need = ns;	/* the caller's time is the tick's and what it allows on top */

	if (!READ_ONCE(xk_hwt_aux_live))
		return;
	/*
	 * Setting the two is eight register writes, and this is called for
	 * every tick that is set, thousands of times a second on a CPU that
	 * may be running a guest besides.  They are there for a CPU that does
	 * not come back at all, and whether that is seen two milliseconds
	 * after the tick it missed or three makes no difference.  So they are
	 * set for a fixed time from now, and not again until a part of it has
	 * run -- unless the tick they stand behind is set for longer than
	 * what is left of that.
	 */
	if (ns && set_at && now - set_at < xk_us_to_ticks(XK_HWT_GUARD_AGAIN_US) &&
	    xk_ticks_to_ns(now - set_at) + need <= set_for)
		return;
	set_at = ns ? now : 0;
	set_for = max((u64)XK_HWT_GUARD_US * NSEC_PER_USEC, need);
	if (ns)
		xk_hwt_aux_set(&xk_hwt_guard, set_for);
	else
		xk_hwt_aux_hush(&xk_hwt_guard);
	if (!READ_ONCE(xk_hwt_resort_live))
		return;
	raw_spin_lock(&xk_hwt_call_lock);
	xk_hwt_resort_home(now);
	if (!xk_hwt_resort.lent) {
		if (ns)
			xk_hwt_aux_set(&xk_hwt_resort,
				       set_for + (u64)XK_HWT_LAST_AFTER_US * NSEC_PER_USEC);
		else
			xk_hwt_aux_hush(&xk_hwt_resort);
	}
	raw_spin_unlock(&xk_hwt_call_lock);
}

/*
 * Any CPU, interrupts off: have @cpu called out of its guest by an interrupt
 * that nothing of Android's holds back, nor XHEE's own.  @again: it has had a
 * call for this trip and is still in there, so the call itself may be what
 * XHEE took; it is sent the last resort.  False if there is none to be had,
 * or one is on its way already.
 */
bool xk_hwtick_call(int cpu, bool again)
{
	struct xk_hwt_aux *t = &xk_hwt_call;
	unsigned long flags;
	bool sent = false;
	u64 now;

	if (!READ_ONCE(xk_hwt_aux_live) || !cpu_online(cpu))
		return false;
	raw_spin_lock_irqsave(&xk_hwt_call_lock, flags);
	now = read_sysreg(cntvct_el0);
	if (again && READ_ONCE(xk_hwt_resort_live) && cpu != xk_kick_cpu) {
		t = &xk_hwt_resort;
		xk_hwt_resort_home(now);
		if (!t->lent) {
			xk_hwt_aux_hush(t);
			if (!irq_force_affinity(t->irq, cpumask_of(cpu))) {
				xk_hwt_aux_set(t, (u64)XK_HWT_MIN_US * NSEC_PER_USEC);
				t->lent = true;
				t->shot_at = now;
				t->last_cpu = cpu;
				t->shots++;
				sent = true;
			} else if (cpu_online(xk_kick_cpu)) {
				irq_force_affinity(t->irq, cpumask_of(xk_kick_cpu));
			}
		}
	} else if (!t->busy || now - t->shot_at > xk_us_to_ticks(XK_HWT_CALL_GIVE_UP_US)) {
		xk_hwt_aux_hush(t);
		if (!irq_force_affinity(t->irq, cpumask_of(cpu))) {
			xk_hwt_aux_set(t, (u64)XK_HWT_MIN_US * NSEC_PER_USEC);
			t->busy = true;
			t->shot_at = now;
			t->last_cpu = cpu;
			t->shots++;
			sent = true;
		}
	}
	raw_spin_unlock_irqrestore(&xk_hwt_call_lock, flags);
	return sent;
}

static irqreturn_t xk_hwt_guard_interrupt(int irq, void *dev)
{
	struct xk_hwt_aux *t = dev;

	readl_relaxed(t->reg + DWT_EOI);
	if (unlikely(!READ_ONCE(xk_hwt_aux_live))) {
		t->tried_at = read_sysreg(cntvct_el0);
		xk_hwt_aux_hush(t);
		complete(&t->tried);
		return IRQ_HANDLED;
	}
	t->irqs++;
	if (unlikely(smp_processor_id() != xk_kick_cpu)) {
		t->astray++;
		xk_hwt_aux_hush(t);
		if (cpu_online(xk_kick_cpu))
			irq_force_affinity(irq, cpumask_of(xk_kick_cpu));
		xk_kick_again();
		return IRQ_HANDLED;
	}
	xk_hwt_fn();	/* looks round, and sets the tick and this again */
	return IRQ_HANDLED;
}

/* On the core that was called.  Coming out of the guest was the point; what was wrong is seen to there (gic.c). */
static irqreturn_t xk_hwt_call_interrupt(int irq, void *dev)
{
	struct xk_hwt_aux *t = dev;

	raw_spin_lock(&xk_hwt_call_lock);
	xk_hwt_aux_hush(t);
	t->busy = false;
	raw_spin_unlock(&xk_hwt_call_lock);
	if (unlikely(!READ_ONCE(xk_hwt_aux_live))) {
		t->tried_at = read_sysreg(cntvct_el0);
		complete(&t->tried);
		return IRQ_HANDLED;
	}
	t->irqs++;
	return IRQ_HANDLED;
}

/*
 * The last resort.  On the CPU that kicks it has gone off behind the guard,
 * and does what the guard does; on a core it was sent to, coming out of the
 * guest was the point, and it goes back behind the guard.
 */
static irqreturn_t xk_hwt_resort_interrupt(int irq, void *dev)
{
	struct xk_hwt_aux *t = dev;
	bool lent, here;

	readl_relaxed(t->reg + DWT_EOI);
	if (unlikely(!READ_ONCE(xk_hwt_resort_live))) {
		t->tried_at = read_sysreg(cntvct_el0);
		xk_hwt_aux_hush(t);
		complete(&t->tried);
		return IRQ_HANDLED;
	}
	t->irqs++;
	here = smp_processor_id() == xk_kick_cpu;
	raw_spin_lock(&xk_hwt_call_lock);
	lent = t->lent;
	if (lent || !here) {
		xk_hwt_aux_hush(t);
		t->lent = false;
	}
	raw_spin_unlock(&xk_hwt_call_lock);
	if (lent || !here) {
		if (!lent)
			t->astray++;
		if (cpu_online(xk_kick_cpu))
			irq_force_affinity(irq, cpumask_of(xk_kick_cpu));
		if (!lent)
			xk_kick_again();
		return IRQ_HANDLED;	/* set again when the guard next is */
	}
	xk_hwt_fn();	/* looks round, and sets the tick, the guard and this again */
	return IRQ_HANDLED;
}

/* One shot of @us at @cpu on trial; how late it was goes to @late.  0, or why not. */
static int xk_hwt_aux_try(struct xk_hwt_aux *t, int cpu, unsigned int us, long *late)
{
	unsigned long flags;
	u64 at;

	reinit_completion(&t->tried);
	if (irq_force_affinity(t->irq, cpumask_of(cpu)))
		return -EINVAL;
	local_irq_save(flags);
	at = read_sysreg(cntvct_el0);
	xk_hwt_aux_set(t, (u64)us * NSEC_PER_USEC);
	local_irq_restore(flags);
	if (!wait_for_completion_timeout(&t->tried, msecs_to_jiffies(100))) {
		local_irq_save(flags);
		xk_hwt_aux_hush(t);
		local_irq_restore(flags);
		return -ETIMEDOUT;
	}
	*late = (long)div64_u64(xk_ticks_to_ns(t->tried_at - at), NSEC_PER_USEC) - us;
	return 0;
}

/*
 * One step more urgent than @below, as far as the controller keeps steps
 * apart, and never less urgent than Android's own, which is what the
 * interrupt had.
 */
static void xk_hwt_aux_urgent(struct xk_hwt_aux *t, u8 below)
{
	unsigned int step;
	u8 was;
	int got;

	if (xk_gic_spi_priority_get(t->irq, &was))
		return;
	t->prio_was = t->prio = was;
	if (below > was)
		below = was;
	for (step = 8; step <= 32 && step <= below; step <<= 1) {
		got = xk_gic_spi_priority_set(t->irq, below - step);
		if (got >= 0 && got < below) {
			t->prio = got;
			t->prio_set = true;
			return;
		}
	}
	xk_gic_spi_priority_set(t->irq, was);
}

static void xk_hwt_aux_down(struct xk_hwt_aux *t)
{
	if (t->irq_held)
		free_irq(t->irq, t);
	t->irq_held = false;
	if (t->prio_set)
		xk_gic_spi_priority_set(t->irq, t->prio_was);
	t->prio_set = false;
	if (t->reg) {
		xk_hwt_aux_hush(t);
		iounmap(t->reg);
	}
	t->reg = NULL;
	if (!IS_ERR_OR_NULL(t->clk)) {
		if (!t->keep_clock)
			clk_disable_unprepare(t->clk);
		clk_put(t->clk);
	}
	t->clk = NULL;
	if (!IS_ERR_OR_NULL(t->rst))
		reset_control_put(t->rst);
	t->rst = NULL;
}

/* Brought up like the tick's timer.  NULL, or why it cannot be used. */
static const char *xk_hwt_aux_up(struct xk_hwt_aux *t, struct device_node *np,
				 irq_handler_t fn, const char *irqname, u8 below)
{
	snprintf(t->name, sizeof(t->name), "%pOFn", np);
	init_completion(&t->tried);
	t->rst = of_reset_control_get_exclusive(np, "rst");
	if (IS_ERR(t->rst))
		return "its reset is not to be had";
	if (reset_control_deassert(t->rst))
		return "its reset could not be taken off";
	t->clk = of_clk_get(np, 0);
	if (IS_ERR(t->clk))
		return "its clock is not to be had";
	if (clk_prepare_enable(t->clk)) {
		clk_put(t->clk);
		t->clk = NULL;
		return "its clock could not be switched on";
	}
	t->rate = clk_get_rate(t->clk);
	if (!t->rate)
		t->rate = xk_hwt_rate;
	t->min = max_t(u32, mul_u64_u32_div(XK_HWT_MIN_US, t->rate, USEC_PER_SEC), 16);
	t->reg = of_iomap(np, 0);
	t->irq = irq_of_parse_and_map(np, 0);
	if (!t->reg || !t->irq)
		return "its registers or its interrupt are not described";
	if (readl_relaxed(t->reg + DWT_CTRL) & DWT_CTRL_ENABLE) {
		/* Left exactly as found. */
		iounmap(t->reg);
		t->reg = NULL;
		t->keep_clock = true;
		return "it is running: somebody uses it";
	}
	xk_hwt_aux_hush(t);
	if (request_irq(t->irq, fn, IRQF_TIMER | IRQF_NOBALANCING, irqname, t))
		return "its interrupt is taken";
	t->irq_held = true;
	xk_hwt_aux_urgent(t, below);
	return NULL;
}

/*
 * The guard and the call, once the tick is kept.  Both or neither: with one
 * of them missing a core that stops hearing Android's interrupts in its guest
 * is not got out again, and the CPU that kicks had better not be such a core.
 */
static void xk_hwt_aux_init(int cpu)
{
	struct xk_hwt_aux *want[] = { &xk_hwt_guard, &xk_hwt_call, &xk_hwt_resort };
	static const irq_handler_t fn[] = { xk_hwt_guard_interrupt, xk_hwt_call_interrupt,
					    xk_hwt_resort_interrupt };
	static const char * const irqname[] = { "Ennea-xkvm-guard", "Ennea-xkvm-call", "Ennea-xkvm-last" };
	long late_guard = 0, late_call = 0, late_far = 0, late_last = 0;
	struct device_node *np;
	const char *why = NULL;
	char last[96] = "";
	unsigned int n = 0;
	int other, ret;

	for_each_compatible_node(np, NULL, XK_HWT_COMPATIBLE) {
		if (n >= ARRAY_SIZE(want)) {
			of_node_put(np);
			break;
		}
		if (np == xk_hwt_node || of_device_is_available(np))
			continue;
		/* The first two above XHEE's own (or, if asked, only above Android's), the third above them. */
		why = xk_hwt_aux_up(want[n], np, fn[n], irqname[n],
				    n == 2 ? xk_hwt_guard.prio :
				    xk_rescue_above ? XK_HWT_XHEE_PRIORITY : 0xff);
		if (why) {
			xk_info("tick: %s is not used (%s)\n", want[n]->name, why);
			xk_hwt_aux_down(want[n]);
			continue;
		}
		n++;
	}
	if (n < 2) {
		why = "there are not two more spare timers";
		goto fail;
	}
	if (!xk_hwt_guard.prio_set || !xk_hwt_call.prio_set) {
		why = "their interrupts cannot be made more urgent than Android's own";
		goto fail;
	}

	/* On trial: each at the CPU that kicks, and the call at another CPU as well, for its route. */
	other = cpumask_any_but(cpu_online_mask, cpu);
	ret = xk_hwt_aux_try(&xk_hwt_guard, cpu, 2000, &late_guard);
	if (!ret)
		ret = xk_hwt_aux_try(&xk_hwt_call, cpu, 2000, &late_call);
	if (!ret && other < nr_cpu_ids)
		ret = xk_hwt_aux_try(&xk_hwt_call, other, 2000, &late_far);
	if (ret || late_guard < -200 || late_guard > 500 || late_call < -200 || late_call > 500 ||
	    late_far < -200 || late_far > 5000) {
		xk_info("tick: %s and %s on trial (%d): 2 ms came %ld, %ld and on cpu %d %ld us late\n",
			xk_hwt_guard.name, xk_hwt_call.name, ret, late_guard, late_call, other, late_far);
		why = "their interrupts do not arrive when they should";
		goto fail;
	}
	if (irq_force_affinity(xk_hwt_guard.irq, cpumask_of(cpu))) {
		why = "the guard's interrupt cannot be sent to the CPU that kicks";
		goto fail;
	}
	/* The last resort, if there is a third timer: more urgent than the two, tried, and behind the guard. */
	if (n > 2) {
		if (!xk_hwt_resort.prio_set || xk_hwt_resort.prio >= xk_hwt_guard.prio)
			why = "its interrupt cannot be made more urgent than the guard's";
		else if (xk_hwt_aux_try(&xk_hwt_resort, cpu, 2000, &late_last) ||
			 late_last < -200 || late_last > 500)
			why = "its interrupt does not arrive when it should";
		else if (irq_force_affinity(xk_hwt_resort.irq, cpumask_of(cpu)))
			why = "its interrupt cannot be sent to the CPU that kicks";
		if (why) {
			xk_info("tick: %s is not used as the last resort (%s)\n", xk_hwt_resort.name, why);
			xk_hwt_aux_down(&xk_hwt_resort);
		} else {
			WRITE_ONCE(xk_hwt_resort_live, true);
			snprintf(last, sizeof(last), "; behind them %s (interrupt %d) at %#x, %ld us late on trial",
				 xk_hwt_resort.name, xk_hwt_resort.irq, xk_hwt_resort.prio, late_last);
		}
	}
	WRITE_ONCE(xk_hwt_aux_live, true);
	xk_info("tick: guarded by %s (interrupt %d) and calls by %s (interrupt %d), both at priority %#x where XHEE's own has %#x and Android's own have %#x%s; on trial 2 ms came %ld, %ld and on cpu %d %ld us late%s\n",
		xk_hwt_guard.name, xk_hwt_guard.irq, xk_hwt_call.name, xk_hwt_call.irq,
		xk_hwt_guard.prio, XK_HWT_XHEE_PRIORITY, xk_hwt_guard.prio_was,
		xk_hwt_guard.prio < XK_HWT_XHEE_PRIORITY ? "" : " (not above XHEE's own: a core on which XHEE has left its own unfinished is not reached)",
		late_guard, late_call, other, late_far, last);
	return;

fail:
	xk_info("tick: no guard and no calls (%s); cpu %d keeps the tick and runs no guest\n", why, cpu);
	xk_hwt_aux_down(&xk_hwt_guard);
	xk_hwt_aux_down(&xk_hwt_call);
	xk_hwt_aux_down(&xk_hwt_resort);
}


static irqreturn_t xk_hwt_interrupt(int irq, void *unused)
{
	readl_relaxed(xk_hwt + DWT_EOI);
	if (unlikely(!xk_hwt_live)) {
		/* On trial, or a straggler from it: nothing that is called from here is set up yet. */
		xk_hwt_trial_at = read_sysreg(cntvct_el0);
		xk_hwtick_stop();
		complete(&xk_hwt_tried);
		return IRQ_HANDLED;
	}
	xk_hwt_stat_irqs++;
	if (unlikely(smp_processor_id() != xk_kick_cpu) && !xk_hwt_roams) {
		/* Somebody moved the interrupt.  Send it back, and have the CPU whose job it is look round. */
		xk_hwt_stat_astray++;
		if (cpu_online(xk_kick_cpu))
			irq_force_affinity(irq, cpumask_of(xk_kick_cpu));
		xk_kick_again();
		return IRQ_HANDLED;
	}
	xk_hwt_fn();
	return IRQ_HANDLED;
}

/* One shot of @us on trial.  How late the interrupt was in microseconds, or negative if it never came. */
static long xk_hwt_try(unsigned int us)
{
	unsigned long flags;
	u64 at;

	reinit_completion(&xk_hwt_tried);
	local_irq_save(flags);
	at = read_sysreg(cntvct_el0);
	xk_hwtick_set((u64)us * NSEC_PER_USEC);
	local_irq_restore(flags);
	if (!wait_for_completion_timeout(&xk_hwt_tried, msecs_to_jiffies(100))) {
		local_irq_save(flags);
		xk_hwtick_stop();
		local_irq_restore(flags);
		return -ETIMEDOUT;
	}
	return (long)div64_u64(xk_ticks_to_ns(xk_hwt_trial_at - at), NSEC_PER_USEC) - us;
}

/* The rate the counter really runs at, against the system counter. */
static u32 xk_hwt_measure(void)
{
	u64 t0, t1;
	u32 v0, v1;

	writel_relaxed(DWT_CTRL_MASKED, xk_hwt + DWT_CTRL);
	writel_relaxed(U32_MAX, xk_hwt + DWT_LOAD);
	writel_relaxed(DWT_CTRL_ENABLE | DWT_CTRL_REPEAT | DWT_CTRL_MASKED, xk_hwt + DWT_CTRL);
	udelay(50);		/* the load count crosses into the timer's own clock */
	t0 = read_sysreg(cntvct_el0);
	v0 = readl_relaxed(xk_hwt + DWT_VALUE);
	usleep_range(2000, 2500);
	t1 = read_sysreg(cntvct_el0);
	v1 = readl_relaxed(xk_hwt + DWT_VALUE);
	writel_relaxed(DWT_CTRL_MASKED, xk_hwt + DWT_CTRL);
	readl_relaxed(xk_hwt + DWT_EOI);
	if (t1 == t0)
		return 0;
	return (u32)div64_u64((u64)(v0 - v1) * arch_timer_get_cntfrq(), t1 - t0);	/* it counts down */
}

static void xk_hwt_release(void)
{
	WRITE_ONCE(xk_hwt_aux_live, false);
	WRITE_ONCE(xk_hwt_resort_live, false);
	xk_hwt_aux_down(&xk_hwt_guard);
	xk_hwt_aux_down(&xk_hwt_call);
	xk_hwt_aux_down(&xk_hwt_resort);
	if (xk_hwt_irq_held)
		free_irq(xk_hwt_irq, &xk_hwt_irq);
	xk_hwt_irq_held = false;
	if (xk_hwt)
		iounmap(xk_hwt);
	xk_hwt = NULL;
	of_node_put(xk_hwt_node);
	xk_hwt_node = NULL;
	/*
	 * A timer that was found running has an owner the kernel does not know
	 * of, and its clocks were on before they were asked for here.  Giving
	 * them back would switch them off under that owner, so they are kept.
	 */
	if (!IS_ERR_OR_NULL(xk_hwt_clk)) {
		if (!xk_hwt_keep_clocks)
			clk_disable_unprepare(xk_hwt_clk);
		clk_put(xk_hwt_clk);
	}
	if (!IS_ERR_OR_NULL(xk_hwt_pclk)) {
		if (!xk_hwt_keep_clocks)
			clk_disable_unprepare(xk_hwt_pclk);
		clk_put(xk_hwt_pclk);
	}
	xk_hwt_clk = xk_hwt_pclk = NULL;
	/* The resets stay as they are: taken off, as for a timer that is switched off. */
	if (!IS_ERR_OR_NULL(xk_hwt_rst))
		reset_control_put(xk_hwt_rst);
	if (!IS_ERR_OR_NULL(xk_hwt_prst))
		reset_control_put(xk_hwt_prst);
	xk_hwt_rst = xk_hwt_prst = NULL;
}

static void xk_hwt_qos_drop(void)
{
	cancel_delayed_work_sync(&xk_hwt_awake_work);
	if (xk_hwt_qos_held)
		dev_pm_qos_remove_request(&xk_hwt_qos);
	xk_hwt_qos_held = false;
	xk_hwt_awake = false;
}

/* After a sleep the block may have been through reset.  Process context. */
static int xk_hwt_pm(struct notifier_block *nb, unsigned long event, void *unused)
{
	if (event != PM_POST_SUSPEND && event != PM_POST_HIBERNATION && event != PM_POST_RESTORE)
		return NOTIFY_DONE;
	if (!IS_ERR_OR_NULL(xk_hwt_prst))
		reset_control_deassert(xk_hwt_prst);
	if (!IS_ERR_OR_NULL(xk_hwt_rst))
		reset_control_deassert(xk_hwt_rst);
	if (READ_ONCE(xk_hwt_aux_live)) {
		reset_control_deassert(xk_hwt_guard.rst);
		reset_control_deassert(xk_hwt_call.rst);
		xk_gic_spi_priority_set(xk_hwt_guard.irq, xk_hwt_guard.prio);
		xk_gic_spi_priority_set(xk_hwt_call.irq, xk_hwt_call.prio);
	}
	if (READ_ONCE(xk_hwt_resort_live)) {
		reset_control_deassert(xk_hwt_resort.rst);
		xk_gic_spi_priority_set(xk_hwt_resort.irq, xk_hwt_resort.prio);
	}
	xk_kick_again();
	return NOTIFY_DONE;
}

static struct notifier_block xk_hwt_pm_nb = { .notifier_call = xk_hwt_pm };

/*
 * Find a spare timer and prove it.  @fn is then called on @cpu, in interrupt
 * context, whenever a shot goes off.  False: there is none to be had.
 */
bool xk_hwtick_init(int cpu, void (*fn)(void))
{
	struct device_node *np, *blk = NULL, *tmr = NULL;
	const char *why = NULL;
	long late, late_short;
	u32 dt_rate = 0, real;
	int ret, idx;

	if (!xk_hw_tick)
		return false;
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		return false;

	/* The node that names the block's bus clock is the one used: it has all that is needed in it. */
	for_each_compatible_node(np, NULL, XK_HWT_COMPATIBLE) {
		if (of_device_is_available(np))
			continue;	/* that one has an owner */
		if (of_property_match_string(np, "clock-names", XK_HWT_PCLK) >= 0) {
			blk = of_node_get(np);
			tmr = of_node_get(np);
			of_node_put(np);
			break;
		}
	}
	if (!tmr)
		return false;	/* another machine, or nothing spare: not worth a line in the log */
	snprintf(xk_hwt_name, sizeof(xk_hwt_name), "%pOFn", tmr);
	init_completion(&xk_hwt_tried);

	xk_hwt_prst = of_reset_control_get_exclusive(blk, "prst");
	xk_hwt_rst = of_reset_control_get_exclusive(tmr, "rst");
	if (IS_ERR(xk_hwt_prst) || IS_ERR(xk_hwt_rst)) {
		why = "its resets are not to be had";
		goto fail;
	}
	if (reset_control_deassert(xk_hwt_prst) || reset_control_deassert(xk_hwt_rst)) {
		why = "its resets could not be taken off";
		goto fail;
	}
	xk_hwt_pclk = of_clk_get_by_name(blk, XK_HWT_PCLK);
	idx = of_property_match_string(tmr, "clock-names", XK_HWT_PCLK) == 0 ? 1 : 0;
	xk_hwt_clk = of_clk_get(tmr, idx);
	if (IS_ERR(xk_hwt_pclk) || IS_ERR(xk_hwt_clk)) {
		why = "its clocks are not to be had";
		goto fail;
	}
	ret = clk_prepare_enable(xk_hwt_pclk);
	if (ret) {
		clk_put(xk_hwt_pclk);
		xk_hwt_pclk = NULL;
		why = "its bus clock could not be switched on";
		goto fail;
	}
	ret = clk_prepare_enable(xk_hwt_clk);
	if (ret) {
		clk_put(xk_hwt_clk);
		xk_hwt_clk = NULL;
		why = "its clock could not be switched on";
		goto fail;
	}
	xk_hwt_rate = clk_get_rate(xk_hwt_clk);
	of_property_read_u32(tmr, "clock-frequency", &dt_rate);
	if (!xk_hwt_rate)
		xk_hwt_rate = dt_rate;

	xk_hwt = of_iomap(tmr, 0);
	xk_hwt_irq = irq_of_parse_and_map(tmr, 0);
	if (!xk_hwt || !xk_hwt_irq) {
		why = "its registers or its interrupt are not described";
		goto fail;
	}
	if (readl_relaxed(xk_hwt + DWT_CTRL) & DWT_CTRL_ENABLE) {
		/* Left exactly as found. */
		iounmap(xk_hwt);
		xk_hwt = NULL;
		xk_hwt_keep_clocks = true;
		why = "it is running: somebody uses it";
		goto fail;
	}

	real = xk_hwt_measure();
	if (!real || !xk_hwt_rate || abs_diff(real, xk_hwt_rate) > xk_hwt_rate / 20) {
		xk_info("tick: %s counts at %u Hz by the system counter, %u Hz by its clock\n",
			xk_hwt_name, real, xk_hwt_rate);
		why = "it does not run at the rate its clock is said to have";
		goto fail;
	}
	xk_hwt_min = max_t(u32, mul_u64_u32_div(XK_HWT_MIN_US, xk_hwt_rate, USEC_PER_SEC), 16);

	xk_hwt_fn = fn;
	ret = request_irq(xk_hwt_irq, xk_hwt_interrupt, IRQF_TIMER | IRQF_NOBALANCING,
			  "Ennea-xkvm-tick", &xk_hwt_irq);
	if (ret) {
		why = "its interrupt is taken";
		goto fail;
	}
	xk_hwt_irq_held = true;
	ret = irq_force_affinity(xk_hwt_irq, cpumask_of(cpu));
	if (ret) {
		why = "its interrupt cannot be sent to the CPU that kicks";
		goto fail;
	}

	/* On trial as it will be used: with the CPU held to a sleep it leaves at once. */
	xk_hwt_cpu = cpu;
	xk_hwt_route = cpu;
	if (get_cpu_device(cpu) &&
	    dev_pm_qos_add_request(get_cpu_device(cpu), &xk_hwt_qos, DEV_PM_QOS_RESUME_LATENCY,
				   XK_HWT_WAKE_US) >= 0) {
		xk_hwt_qos_held = true;
		WRITE_ONCE(xk_hwt_awake, true);
		wake_up_if_idle(cpu);
		usleep_range(1000, 1500);
	}

	late = xk_hwt_try(2000);
	late_short = late < 0 ? late : xk_hwt_try(100);
	if (late < 0 || late_short < 0 || late > 500 || late_short > 500) {
		xk_info("tick: %s on trial: 2 ms came %ld us late, 100 us %ld us late (negative: never)\n",
			xk_hwt_name, late, late_short);
		why = "its interrupt does not arrive when it should";
		goto fail;
	}

	xk_hwt_node = of_node_get(tmr);
	xk_hwt_aux_init(cpu);
	register_pm_notifier(&xk_hwt_pm_nb);
	xk_hwt_live = true;
	/* The trials counted as shots: the limit goes when none has been set for a while. */
	if (xk_hwt_qos_held)
		schedule_delayed_work(&xk_hwt_awake_work, XK_HWT_LINGER);
	xk_info("tick: kept by %s (%u Hz, interrupt %d on cpu %d at Android's own priority; on trial 2 ms came %ld us late and 100 us %ld us late%s%s)\n",
		xk_hwt_name, xk_hwt_rate, xk_hwt_irq, cpu,
		late, late_short, xk_hwt_qos_held ? "" : ", its sleep not limited",
		xk_hwtick_guarded() ? "" : "; no guard and no calls");
	of_node_put(blk);
	of_node_put(tmr);
	return true;

fail:
	xk_info("tick: %s is not used (%s); cpu %d keeps the tick and runs no guest\n",
		xk_hwt_name, why, cpu);
	xk_hwt_release();
	xk_hwt_qos_drop();
	of_node_put(blk);
	of_node_put(tmr);
	return false;
}

void xk_hwtick_exit(void)
{
	unsigned long flags;

	if (!xk_hwt)
		return;
	unregister_pm_notifier(&xk_hwt_pm_nb);
	/*
	 * First the interrupt, so that nothing sends for a look round any
	 * more; then every CPU answers once, and a look round that was on its
	 * way has been taken (it would write to the timer); then the timer.
	 */
	if (xk_hwt_irq_held)
		free_irq(xk_hwt_irq, &xk_hwt_irq);
	xk_hwt_irq_held = false;
	if (xk_hwt_guard.irq_held)
		free_irq(xk_hwt_guard.irq, &xk_hwt_guard);
	xk_hwt_guard.irq_held = false;
	if (xk_hwt_call.irq_held)
		free_irq(xk_hwt_call.irq, &xk_hwt_call);
	xk_hwt_call.irq_held = false;
	if (xk_hwt_resort.irq_held)
		free_irq(xk_hwt_resort.irq, &xk_hwt_resort);
	xk_hwt_resort.irq_held = false;
	WRITE_ONCE(xk_hwt_aux_live, false);
	WRITE_ONCE(xk_hwt_resort_live, false);
	kick_all_cpus_sync();
	local_irq_save(flags);
	xk_hwtick_stop();
	local_irq_restore(flags);
	xk_hwt_live = false;
	xk_hwt_release();
	xk_hwt_qos_drop();
}

void xk_hwtick_show(struct seq_file *m)
{
	if (xk_hwt)
		seq_printf(m, "tick kept by %s: %llu interrupts, %llu of them on another cpu than %d; cpu %d %s (%llu times so far)\n",
			   xk_hwt_name, xk_hwt_stat_irqs, xk_hwt_stat_astray, xk_kick_cpu, xk_kick_cpu,
			   xk_hwt_awake ? "is held to light sleep" : "sleeps as it likes",
			   xk_hwt_stat_awake);
	if (xk_hwt && xk_hwt_roams)
		seq_printf(m, "the tick goes to the core whose trip ends next: now to cpu %d, moved %llu times\n",
			   READ_ONCE(xk_hwt_route), xk_hwt_stat_moves);
	if (READ_ONCE(xk_hwt_aux_live))
		seq_printf(m, "guard %s (priority %#x, XHEE's own %#x, Android's own %#x): called cpu %d %llu times, %llu on another cpu; calls by %s: %llu sent, %llu answered, the last to cpu %d\n",
			   xk_hwt_guard.name, xk_hwt_guard.prio, XK_HWT_XHEE_PRIORITY,
			   xk_hwt_guard.prio_was, xk_kick_cpu,
			   xk_hwt_guard.irqs, xk_hwt_guard.astray,
			   xk_hwt_call.name, xk_hwt_call.shots, xk_hwt_call.irqs, xk_hwt_call.last_cpu);
	if (READ_ONCE(xk_hwt_resort_live))
		seq_printf(m, "last resort %s (priority %#x): %llu interrupts in all, sent to a core %llu times, the last to cpu %d\n",
			   xk_hwt_resort.name, xk_hwt_resort.prio, xk_hwt_resort.irqs,
			   xk_hwt_resort.shots, xk_hwt_resort.last_cpu);
}

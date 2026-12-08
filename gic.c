// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: a core that hears no interrupts after a trip into a guest.
 *
 * While a guest runs, every interrupt of Android's goes to XHEE first.  For
 * the ordinary ones XHEE looks which is waiting without taking it, stops the
 * guest and goes back to Android with the interrupt still waiting, and Android
 * takes it as if nothing had been in between.  That is what ends a trip
 * (timer.c).
 *
 * In two places XHEE does take an interrupt -- acknowledges it, which makes it
 * the one "being handled" on that core -- and expects a particular one: its
 * own, or the "nothing there" that its look before sometimes returns.  What
 * it gets is whatever is most urgent at that instant.  If an interrupt of
 * Android's arrived in between, that is the one; XHEE does not finish it and
 * goes back into the guest.  The interrupt controller then holds back every
 * interrupt of the same or a lower priority on that core, and those are all of
 * Android's: no kick, no tick, no device.  The core stays in its guest until
 * the guest comes out by itself, and when it does the core hears nothing out
 * here either.  On the core that feeds the watchdog the phone restarts a
 * quarter of a minute later.
 *
 * Three things are done about it.
 *
 *   It shows in one register.  A thread that is not inside an interrupt
 *   handler runs at the idle priority; a running priority that is anything
 *   else when a trip has ended means the trip left an interrupt unfinished.
 *   This file looks, once per trip, and where that is so it says so in the
 *   log, finishes the interrupt the way its handler would have, and raises it
 *   again, because whoever sent it is still waiting for it to be handled:
 *
 *     - one of the calls cores send each other: sent again, to this core;
 *     - a private or a shared interrupt of a device that holds its line up
 *       until it is served: the line is still up, it comes again by itself;
 *     - a shared interrupt that is a single pulse: marked as waiting again.
 *
 *   A core in that state first has to come out of its guest.  Two spare
 *   timers of the SoC's see to that, with interrupts one step more urgent
 *   than Android's own, which nothing of Android's holds back (hwtick.c).
 *
 *   And nothing of ours is made more urgent than XHEE's own interrupt.  An
 *   interrupt above that one is taken in its place whenever the two meet,
 *   which for a tick is many times a minute.  (A version of this module
 *   raised the guest tick that far; the phone had to be restarted.)
 *
 * The run loop has one more look (xk_gic_unstick()) when an interrupt that is
 * due does not arrive although the running priority is idle: whatever of the
 * core's side of the interrupt controller is not as it was when the module
 * was loaded is put back, and the log says what it was.
 */
#include <linux/atomic.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/irqchip/arm-gic-v3.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/percpu.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/smp.h>
#include <asm/arch_gicv3.h>
#include <asm/barrier.h>
#include <asm/cputype.h>
#include <asm/sysreg.h>

#include "xk.h"

static bool xk_mend_irqs = true;
module_param_named(mend_irqs, xk_mend_irqs, bool, 0644);
MODULE_PARM_DESC(mend_irqs, "Finish and raise again an interrupt of Android's that a trip into a guest left taken and unfinished (default on)");

#define XK_GIC_IDLE_PRIORITY	0xffU
#define XK_GIC_SPI_WORDS	31	/* GICD words 1..31: interrupts 32..1023 */
#define XK_GIC_XHEE_INTID	25	/* XHEE's own interrupt while a guest runs */

static void __iomem *xk_gicd;
static struct irq_domain *xk_gic_domain;

#define XK_GICR_CLASSR		0x0028	/* which class of core this is, for interrupts offered to several */

struct xk_gic_stat {
	u64 found;		/* trips that came back with one unfinished */
	u64 calls, privates, shared;	/* what it was */
	u64 unknown;		/* ... or nothing to be found: the priority was dropped by hand */
	u64 unstuck;		/* times the core's side was put back with the running priority idle */
	u32 last_intid;
	u32 last_rpr;
};
static DEFINE_PER_CPU(struct xk_gic_stat, xk_gic_stat);
static atomic_t xk_gic_told;

/* What a core's side of the interrupt controller looked like when the module was loaded. */
struct xk_gic_want {
	bool known;
	u32 pmr, grpen, enabled;
};
static DEFINE_PER_CPU(struct xk_gic_want, xk_gic_want);

/* What a core's side of the interrupt controller looks like, for the log. */
struct xk_gic_look {
	u32 rpr, pmr, grpen, ctlr, hppir, ap1r0;
	u32 active, pending, enabled;
};

static void xk_gic_look(struct xk_gic_look *l, void __iomem *sgi)
{
	l->rpr = read_sysreg_s(SYS_ICC_RPR_EL1) & 0xff;
	l->pmr = read_sysreg_s(SYS_ICC_PMR_EL1) & 0xff;
	l->grpen = read_sysreg_s(SYS_ICC_IGRPEN1_EL1) & 1;
	l->ctlr = read_sysreg_s(SYS_ICC_CTLR_EL1);
	l->hppir = read_sysreg_s(SYS_ICC_HPPIR1_EL1) & 0xffffff;
	l->ap1r0 = read_sysreg_s(SYS_ICC_AP1R0_EL1);
	l->active = sgi ? readl_relaxed(sgi + GICR_ISACTIVER0) : 0;
	l->pending = sgi ? readl_relaxed(sgi + GICR_ISPENDR0) : 0;
	l->enabled = sgi ? readl_relaxed(sgi + GICR_ISENABLER0) : 0;
}

/* The handler's last word for @intid, said here in its place. */
static void xk_gic_end(u32 intid, bool drop_only)
{
	write_sysreg_s(intid, SYS_ICC_EOIR1_EL1);
	if (drop_only)
		write_sysreg_s(intid, SYS_ICC_DIR_EL1);
	isb();
}

/* One of the sixteen calls between cores, to this core. */
static void xk_gic_call_self(u32 intid)
{
	u64 mpidr = read_cpuid_mpidr();
	u64 aff0 = MPIDR_AFFINITY_LEVEL(mpidr, 0);
	/* Which cores: the upper three levels of the address, a range of sixteen at the lowest, one bit of it. */
	u64 val = ((u64)MPIDR_AFFINITY_LEVEL(mpidr, 3) << ICC_SGI1R_AFFINITY_3_SHIFT) |
		  ((u64)MPIDR_AFFINITY_LEVEL(mpidr, 2) << ICC_SGI1R_AFFINITY_2_SHIFT) |
		  ((u64)MPIDR_AFFINITY_LEVEL(mpidr, 1) << ICC_SGI1R_AFFINITY_1_SHIFT) |
		  ((aff0 >> 4) << ICC_SGI1R_RS_SHIFT) |
		  ((u64)intid << ICC_SGI1R_SGI_ID_SHIFT) |
		  BIT_ULL(aff0 & 0xf);

	gic_write_sgi1r(val);
	isb();
}

/* Is a core in Linux's handler for shared interrupt @intid right now?  True also where that cannot be told. */
static bool xk_gic_spi_busy(u32 intid)
{
	struct irq_data *d;
	unsigned int virq;

	if (!xk_gic_domain)
		return true;
	virq = irq_find_mapping(xk_gic_domain, intid);
	if (!virq)
		return false;	/* nobody has asked for it: nobody is handling it */
	d = irq_get_irq_data(virq);
	return !d || irqd_irq_inprogress(d);
}

/*
 * A shared interrupt that is marked as being handled with nobody handling it:
 * one routed to this core, or one of those offered to several cores ("1 of
 * N") that no core is in the handler of.  The second kind is the common one
 * on the XRING O1, where most devices' interrupts are offered to the two
 * little cores: the core that loses the race for one arrives at XHEE with
 * nothing to find, and XHEE's answer to that is to take whatever has come
 * since.  @end: ended the way a handler ends it, and if it is a pulse marked
 * as waiting again; otherwise only the mark is taken off.  Its number, or 0.
 */
static u32 xk_gic_shared(bool end, bool drop_only)
{
	u64 here = read_cpuid_mpidr() & MPIDR_HWID_BITMASK;
	unsigned int w;

	if (!xk_gicd)
		return 0;
	for (w = 1; w <= XK_GIC_SPI_WORDS; w++) {
		u32 act = readl_relaxed(xk_gicd + GICD_ISACTIVER + 4 * w);

		while (act) {
			unsigned int bit = __ffs(act);
			u32 intid = 32 * w + bit;
			u64 route;

			act &= act - 1;
			if (intid >= 1020)
				break;
			route = readq_relaxed(xk_gicd + GICD_IROUTER + 8ULL * intid);
			if (route & GICD_IROUTER_SPI_MODE_ANY) {
				if (xk_gic_spi_busy(intid))
					continue;
			} else if ((route & MPIDR_HWID_BITMASK) != here) {
				continue;
			}
			if (!end) {
				writel_relaxed(BIT(bit), xk_gicd + GICD_ICACTIVER + 4 * w);
				return intid;
			}
			xk_gic_end(intid, drop_only);
			/* Two bits each in the configuration words; the upper one says "a pulse". */
			if (readl_relaxed(xk_gicd + GICD_ICFGR + 4 * (intid / 16)) & BIT(2 * (intid % 16) + 1))
				writel_relaxed(BIT(bit), xk_gicd + GICD_ISPENDR + 4 * w);
			return intid;
		}
	}
	return 0;
}

/*
 * Interrupts off, not inside an interrupt handler: the core's running
 * priority is @rpr and should be idle.  @late: by how much the trip overran
 * its time, in microseconds, if that is known.
 */
static void xk_gic_mend(u32 rpr, const char *when, u64 late_us)
{
	struct xk_gic_stat *st = this_cpu_ptr(&xk_gic_stat);
	void __iomem *sgi = xk_gicr_sgi_this();
	struct xk_gic_look l, after;
	bool drop_only;
	u32 intid = 0;
	const char *what = "nothing that is marked as being handled";

	xk_gic_look(&l, sgi);
	drop_only = l.ctlr & ICC_CTLR_EL1_EOImode_drop;
	st->found++;
	st->last_rpr = rpr;

	if (!READ_ONCE(xk_mend_irqs)) {
		what = "left as it is (mend_irqs=0)";
	} else if (l.active) {
		unsigned int bit;
		u32 act = l.active;

		/* The one taken last has the highest priority; among equals it does not matter. */
		while (act) {
			bit = __fls(act);
			act &= ~BIT(bit);
			intid = bit;
			xk_gic_end(bit, drop_only);
			if (bit < 16) {
				xk_gic_call_self(bit);
				st->calls++;
				what = "a call between cores: ended here and sent again";
			} else {
				st->privates++;
				what = "a private interrupt: ended here; its line brings it again";
			}
		}
	} else {
		intid = xk_gic_shared(true, drop_only);
		if (intid) {
			st->shared++;
			what = "a shared interrupt: ended here and left to come again";
		}
	}
	if (READ_ONCE(xk_mend_irqs) && (read_sysreg_s(SYS_ICC_RPR_EL1) & 0xff) != XK_GIC_IDLE_PRIORITY) {
		/* Nothing was found that ending would help.  What a core does when it starts: forget them. */
		write_sysreg_s(0, SYS_ICC_AP1R0_EL1);
		isb();
		st->unknown++;
		if (!intid)
			what = "nothing found that was being handled: the core's active priorities were cleared";
	}
	st->last_intid = intid;
	xk_gic_look(&after, sgi);

	/* The first few in full, then one in a thousand: this is in every trip's way. */
	if (atomic_inc_return(&xk_gic_told) <= 12 || !(st->found % 1000))
		pr_warn(XK_TAG "cpu %d %s: XHEE took an interrupt of Android's and did not finish it "
			"(running priority %#x, interrupt %u: %s). Before: active %#x pending %#x enabled %#x, "
			"mask %#x group %u next %u priorities %#x; after: running %#x active %#x next %u. "
			"The trip was %llu us past its time; %llu such on this core so far\n",
			smp_processor_id(), when, rpr, intid, what,
			l.active, l.pending, l.enabled, l.pmr, l.grpen, l.hppir, l.ap1r0,
			after.rpr, after.active, after.hppir, late_us, st->found);
}

/*
 * The first thing after a trip, interrupts still off.  The running priority
 * says whether an interrupt was left unfinished; the mask and the group
 * switch are XHEE's to put back, and are looked at because a core on which
 * either is wrong is as deaf as one with an interrupt left unfinished.
 * True if anything was found wrong.
 */
bool xk_gic_after_trip(u64 late_us)
{
	const struct xk_gic_want *w = this_cpu_ptr(&xk_gic_want);
	u32 rpr = read_sysreg_s(SYS_ICC_RPR_EL1) & 0xff;
	u32 pmr, grpen;

	if (unlikely(rpr != XK_GIC_IDLE_PRIORITY)) {
		xk_gic_mend(rpr, "after a trip", late_us);
		return true;
	}
	if (unlikely(!w->known))
		return false;
	pmr = read_sysreg_s(SYS_ICC_PMR_EL1) & 0xff;
	grpen = read_sysreg_s(SYS_ICC_IGRPEN1_EL1) & 1;
	if (likely(pmr == w->pmr && grpen))
		return false;
	if (READ_ONCE(xk_mend_irqs)) {
		write_sysreg_s(w->pmr, SYS_ICC_PMR_EL1);
		write_sysreg_s(1, SYS_ICC_IGRPEN1_EL1);
		isb();
	}
	this_cpu_inc(xk_gic_stat.unstuck);
	if (atomic_inc_return(&xk_gic_told) <= 12)
		pr_warn(XK_TAG "cpu %d after a trip: the interrupt mask is %#x (was %#x when loaded) and the group is %s; %s\n",
			smp_processor_id(), pmr, w->pmr, grpen ? "on" : "off",
			READ_ONCE(xk_mend_irqs) ? "put back" : "left (mend_irqs=0)");
	return true;
}

/*
 * From the run loop, when an interrupt that is due does not arrive although
 * interrupts are on.  True if something was put right; either way the log says
 * what the core's side of the interrupt controller looked like.
 */
bool xk_gic_unstick(void)
{
	static atomic_t told;
	struct xk_gic_want *w = this_cpu_ptr(&xk_gic_want);
	void __iomem *sgi;
	struct xk_gic_look l;
	unsigned long flags;
	u32 stale = 0, shared = 0, missing = 0;
	bool grp = false, pmr = false, mended;

	local_irq_save(flags);
	sgi = xk_gicr_sgi_this();
	xk_gic_look(&l, sgi);
	if (l.rpr != XK_GIC_IDLE_PRIORITY) {
		xk_gic_mend(l.rpr, "is waiting for an interrupt that does not come", 0);
		local_irq_restore(flags);
		return true;
	}
	if (READ_ONCE(xk_mend_irqs)) {
		/* Nothing is being handled on this core, so nothing of its own may be marked as being handled. */
		if (sgi && l.active) {
			writel_relaxed(l.active, sgi + GICR_ICACTIVER0);
			stale = l.active;
		}
		shared = xk_gic_shared(false, false);
		if (!l.grpen) {
			write_sysreg_s(1, SYS_ICC_IGRPEN1_EL1);
			grp = true;
		}
		if (w->known && l.pmr != w->pmr) {
			write_sysreg_s(w->pmr, SYS_ICC_PMR_EL1);
			pmr = true;
		}
		if (w->known && sgi) {
			missing = w->enabled & ~l.enabled;
			if (missing)
				writel_relaxed(missing, sgi + GICR_ISENABLER0);
		}
		isb();
	}
	mended = stale || shared || grp || pmr || missing;
	if (mended)
		this_cpu_inc(xk_gic_stat.unstuck);
	if (atomic_inc_return(&told) <= 12)
		pr_warn(XK_TAG "cpu %d is waiting for an interrupt that does not come, and its running priority is idle: "
			"active %#x pending %#x enabled %#x (when loaded: %#x), mask %#x (%#x) group %u next %u priorities %#x, "
			"timer control %#llx. Put right: private interrupts marked as being handled %#x, shared one %u, "
			"enables %#x%s%s\n",
			smp_processor_id(), l.active, l.pending, l.enabled, w->known ? w->enabled : 0,
			l.pmr, w->known ? w->pmr : 0, l.grpen, l.hppir, l.ap1r0,
			read_sysreg(cntv_ctl_el0), stale, shared, missing,
			grp ? ", the group switched on" : "", pmr ? ", the mask" : "");
	local_irq_restore(flags);
	return mended;
}

/* On every core, once: what its side looks like while nothing is wrong. */
static void xk_gic_note(void *unused)
{
	struct xk_gic_want *w = this_cpu_ptr(&xk_gic_want);
	void __iomem *sgi = xk_gicr_sgi_this();

	w->pmr = read_sysreg_s(SYS_ICC_PMR_EL1) & 0xff;
	w->grpen = read_sysreg_s(SYS_ICC_IGRPEN1_EL1) & 1;
	w->enabled = sgi ? readl_relaxed(sgi + GICR_ISENABLER0) : 0;
	w->known = sgi && w->grpen;
}

void xk_gic_note_all(void)
{
	on_each_cpu(xk_gic_note, NULL, 1);
}

static int xk_gic_spi(unsigned int irq, unsigned long *hwirq)
{
	struct irq_data *d = irq_get_irq_data(irq);

	if (!xk_gicd || !d)
		return -ENODEV;
	*hwirq = irqd_to_hwirq(d);
	return *hwirq < 32 || *hwirq >= 1020 ? -EINVAL : 0;
}

/* The priority of the shared interrupt behind Linux interrupt @irq, as Android reads priorities: lower is more urgent. */
int xk_gic_spi_priority_get(unsigned int irq, u8 *prio)
{
	unsigned long hwirq;
	int ret = xk_gic_spi(irq, &hwirq);

	if (!ret)
		*prio = readb_relaxed(xk_gicd + GICD_IPRIORITYR + hwirq);
	return ret;
}

/* Give it @prio.  What the controller kept of that -- it does not keep every step -- or a negative error. */
int xk_gic_spi_priority_set(unsigned int irq, u8 prio)
{
	unsigned long hwirq;
	int ret = xk_gic_spi(irq, &hwirq);

	if (ret)
		return ret;
	writeb_relaxed(prio, xk_gicd + GICD_IPRIORITYR + hwirq);
	return readb_relaxed(xk_gicd + GICD_IPRIORITYR + hwirq);
}

void xk_gic_show(struct seq_file *m)
{
	u64 found = 0, calls = 0, privates = 0, shared = 0, unknown = 0, unstuck = 0;
	void __iomem *sgi;
	int cpu;

	/* Read where it is cheap to: the priorities a core gives Android's own interrupts, and XHEE's. */
	seq_puts(m, "interrupt priorities (lower is more urgent) by cpu, call between cores/timer/XHEE's own out here:");
	for_each_online_cpu(cpu) {
		sgi = xk_gicr_sgi_of(cpu);
		if (sgi)
			seq_printf(m, " %d: %#x/%#x/%#x", cpu, readb_relaxed(sgi + GICR_IPRIORITYR0),
				   readb_relaxed(sgi + GICR_IPRIORITYR0 + 27),
				   readb_relaxed(sgi + GICR_IPRIORITYR0 + XK_GIC_XHEE_INTID));
	}
	seq_printf(m, "; %u priority bits, distributor control %#x\n",
		   (unsigned int)((read_sysreg_s(SYS_ICC_CTLR_EL1) >> 8) & 7) + 1,
		   xk_gicd ? readl_relaxed(xk_gicd + GICD_CTLR) : 0);
	if (xk_gicd) {
		unsigned int on = 0, any = 0, listed = 0;
		u32 intid;

		seq_printf(m, "distributor %#x:", readl_relaxed(xk_gicd + GICD_IIDR));
		for (intid = 32; intid < 1020; intid++) {
			if (!(readl_relaxed(xk_gicd + GICD_ISENABLER + 4 * (intid / 32)) & BIT(intid % 32)))
				continue;
			on++;
			if (!(readq_relaxed(xk_gicd + GICD_IROUTER + 8ULL * intid) & GICD_IROUTER_SPI_MODE_ANY))
				continue;
			any++;
			if (listed++ < 8)
				seq_printf(m, " %u", intid);
		}
		seq_printf(m, "%s are among %u of %u shared interrupts in use that are offered to several cores at once (type %#x, interrupt 176: route %#llx class word %#x); redistributor control/type/class by cpu:",
			   any > 8 ? " ..." : "", any, on, readl_relaxed(xk_gicd + GICD_TYPER),
			   readq_relaxed(xk_gicd + GICD_IROUTER + 8ULL * 176),
			   readl_relaxed(xk_gicd + 0xe000 + 4 * (176 / 16)));
		for_each_online_cpu(cpu) {
			sgi = xk_gicr_sgi_of(cpu);
			if (sgi)
				seq_printf(m, " %d: %#x/%#x/%#x", cpu, readl_relaxed(sgi - SZ_64K + GICR_CTLR),
					   readl_relaxed(sgi - SZ_64K + GICR_TYPER),
					   readl_relaxed(sgi - SZ_64K + XK_GICR_CLASSR));
		}
		seq_putc(m, '\n');
	}

	for_each_possible_cpu(cpu) {
		const struct xk_gic_stat *st = per_cpu_ptr(&xk_gic_stat, cpu);

		found += st->found;
		calls += st->calls;
		privates += st->privates;
		shared += st->shared;
		unknown += st->unknown;
		unstuck += st->unstuck;
	}
	if (unstuck)
		seq_printf(m, "cores whose side of the interrupt controller had to be put back: %llu times\n", unstuck);
	if (!found) {
		seq_puts(m, "interrupts XHEE took from Android and did not finish: none\n");
		return;
	}
	seq_printf(m, "interrupts XHEE took from Android and did not finish: %llu (%llu calls between cores, %llu private, %llu shared, %llu not identified)%s; by cpu:",
		   found, calls, privates, shared, unknown,
		   READ_ONCE(xk_mend_irqs) ? ", each ended here and raised again" : ", left as they were (mend_irqs=0)");
	for_each_possible_cpu(cpu) {
		const struct xk_gic_stat *st = per_cpu_ptr(&xk_gic_stat, cpu);

		if (st->found)
			seq_printf(m, " %d: %llu (last: interrupt %u at priority %#x)", cpu, st->found,
				   st->last_intid, st->last_rpr);
	}
	seq_putc(m, '\n');
}

int xk_gic_init(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "arm,gic-v3");

	if (!np)
		return -ENODEV;
	xk_gicd = of_iomap(np, 0);
	xk_gic_domain = irq_find_host(np);
	of_node_put(np);
	if (!xk_gicd)
		xk_warn("the interrupt controller's distributor cannot be mapped: shared interrupts are not looked at\n");
	return 0;
}

void xk_gic_exit(void)
{
	if (xk_gicd)
		iounmap(xk_gicd);
	xk_gicd = NULL;
}

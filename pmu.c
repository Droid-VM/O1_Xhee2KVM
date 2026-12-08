// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: a guest's own use of the performance monitors.
 *
 * XHEE leaves the performance monitors to whoever runs below it.  It traps
 * none of their registers and gives a guest every counter the core has
 * (MDCR_EL2: HPMN is that number, TPM and TPMCR are clear); it only keeps its
 * own time out of them.  A guest that is told of a PMU therefore drives the
 * real one of the core it happens to be on, and what KVM does around a guest's
 * PMU is nobody's job.  This file does it, for a VMM that asks (the vCPU
 * feature KVM_ARM_VCPU_PMU_V3; DroidVM's "PMU" switch, off by default):
 *
 * The registers.  They are the guest's only while it is in a trip.  They are
 * exchanged on the way in and on the way out, with interrupts off, beside the
 * timers (timer.c).  Whatever Android was counting on that core stands still
 * for the length of the trip and goes on afterwards from where it was.
 *
 * The interrupt.  The monitors' interrupt is a private one, and no private
 * interrupt may be pending for a core while XHEE runs a guest on it (timer.c:
 * XHEE takes the phone down if one is), so they are all disabled for the trip
 * and an overflow ends nothing.  It is found when the trip is over, in the
 * registers that come out, and the guest is sent an interrupt for it then.
 * XHEE lets the host queue shared interrupts only, and for whichever vCPU the
 * host names.  So the guest is told of one shared interrupt per CPU in place
 * of the private one its VMM described (the "interrupts" of the tree's PMU
 * node are rewritten in boot.c; that form of the binding is as old as the
 * PMU's), and each vCPU is sent its own.
 *
 * How late that is.  By as much as the trip went on after the overflow.  That
 * does not matter to a counter that only counts: Linux starts those half their
 * range from overflowing.  A counter that is set up to overflow soon is one
 * somebody samples with, and while a guest has one, its trips are kept short:
 * a quarter of a millisecond to begin with, half as long whenever two trips in
 * a row end with an overflow, down to 50 microseconds, and longer again when
 * several pass without.  A sample is then taken up to that long after the
 * event that caused it, at the place the guest has got to by then.
 *
 * XHEE does not say when a guest has dealt with an interrupt, so what the
 * guest was told of is remembered until it is seen to have cleared the flag.
 * A guest that clears the flag and has the counter overflow again before the
 * trip is over leaves the flag as it found it, and would not be told.  Three
 * things are done about that.  The trips that follow an interrupt are kept
 * very short until the flag is seen down, so the two seldom fall into one.  A
 * counter that stands lower than it did at the last look has been set back by
 * the guest, which is what a guest does when it deals with an overflow: its
 * flag, if up, is a new one.  And a flag that is still up after a millisecond
 * in the guest is taken for a new overflow in any case.  (Measured before the
 * first two were there: a guest that sampled every 2,000,000 cycles got every
 * sample on a little core, 75 to 90 in a hundred on the fast ones, and no
 * guest got more than some 800 a second.)
 *
 * A guest's own handler stops the monitors while it runs (Linux does), so a
 * trip that ends inside it finds nothing set up to sample.  The short trips
 * are therefore kept up for some trips after the last time something was.
 *
 * What a guest gets is therefore the real thing, with these differences:
 *
 *   - Overflow interrupts are late, as said.
 *
 *   - A counter the guest lets count at EL1 also counts the few hundred
 *     instructions the host runs between loading the registers and XHEE
 *     entering the guest, and back.
 *
 *   - Guests that take their interrupts from ACPI tables get none from the
 *     PMU (a private interrupt is all those tables can name): counting works,
 *     sampling does not.
 *
 * And it has a price outside the guest.  The module tells an idle guest from a
 * waiting one, and learns of interrupts one vCPU sends another, from counters
 * of its own on the same hardware (idle.c).  Those stand still with the rest
 * while a guest has the monitors, so a VM that is given a PMU is watched
 * without them: it idles less quietly and its vCPUs wake each other more
 * slowly, as described there under "where the count is not to be had".
 *
 * The cores of one phone need not have the same monitors.  A guest reads the
 * number of counters where it happens to run and then uses them wherever it
 * runs, so the capability is only offered if every core guests may use has
 * the same number, of the same version.
 *
 * A guest that was given none
 * ---------------------------
 *
 * Not being told of a PMU keeps a guest from the monitors only if it goes by
 * what it is told.  XHEE hides nothing: the feature registers say PMUv3 and
 * the registers answer, so a guest that goes by those has the real monitors
 * of its core whether its VMM asked or not.  Windows is one.  Its kernel
 * starts the cycle counter while it boots (HalpCycleCounterInitialize) and
 * reads it as a time stamp from then on, in some 470 places; one of them is a
 * routine that draws random numbers from it and reads it again for as long as
 * what it read, mixed and multiplied, is zero.
 *
 * Left alone, such a guest shares the registers with Android, and they are
 * Android's to lose: its PMU driver resets them whenever a core comes back
 * from an idle state that powered it down, which a core gets to once a vCPU
 * thread sleeps on it for long enough (idle.c).  The cycle counter then
 * stands at zero and stays there.  Measured: a Windows guest of one vCPU went
 * to executing all of the time, in that routine, within two minutes of its
 * vCPU thread being allowed sleeps longer than idle_shallow_us, and what else
 * ran in it starved (the desktop went dark, and a process the system cannot
 * do without was given up on a few minutes later).  It did not with the core
 * held out of deep idle, and it came out of the routine at once when Android
 * was made to count cycles on that core.
 *
 * So a vCPU that was given no PMU is watched for its guest laying hands on
 * one.  The registers a guest cannot use the monitors without writing (the
 * control register, the two enable sets, user access, the cycle counter's
 * filter) are read on either side of every trip, with all the rest on the way
 * in; interrupts are off in between, so a difference is the guest's doing.
 * What happens then depends on what it has written.
 *
 * The cycle counter alone.  That is what the firmware of every guest that
 * boots through UEFI does on its first vCPU, long before any system runs, and
 * what Windows goes on with.  From that trip on the cycle counter, its
 * filter, its bits in the enable and overflow sets, user access and the bits
 * of the control register that say how it counts are the guest's during its
 * trips and Android's between them; the event counters stay Android's
 * throughout and run on, so the module still measures such a vCPU's trips by
 * them (idle.c).  This needs the bits of the control register that all
 * counters share (enable, long event counters, freeze on overflow, export) to
 * be the same for both, which they are for a guest that leaves the monitors
 * enabled while Android counts anything on that core.
 *
 * The event counters as well, or the shared bits set otherwise than Android
 * has them.  From then on that vCPU's monitors are exchanged around its trips
 * just as for a guest that was given them.  What the guest left in them is
 * what it starts from, less the event counters Android had running that it
 * left as they were; Android gets back what that trip found, counters
 * included, so its own counts lose one trip and nothing else.  A guest that
 * only resets the event counters (PMCR_EL0.P) has not laid hands on them:
 * Android's are put back where they stood and the trip is not measured.
 *
 * Either way such a guest is sent no interrupt for an overflow: it was told
 * of none to take one by, and its trips are not shortened for it either.
 *
 * The price: a vCPU that has all of the monitors is watched without them, as
 * said above.  One that has the cycle counter costs some forty register reads
 * and two dozen writes a trip, one that has written nothing some two dozen
 * reads; both are watched as before.
 */
#include <linux/bitfield.h>
#include <linux/cpumask.h>
#include <linux/moduleparam.h>
#include <linux/perf/arm_pmuv3.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/uaccess.h>
#include <asm/arm_pmuv3.h>
#include <asm/barrier.h>

#include "xk.h"

/*
 * A kernel before 6.12 has fewer of the register helpers.  What it lacks and
 * the hardware has is read here by the register's own name.  The instruction
 * counter of PMUv3.9 is another matter: such a kernel knows nothing of it and
 * has not seen to it that the register may be touched at all, so there it is
 * not looked for, a guest is not offered it, and it is never read or written.
 */
#ifndef ARMV8_PMU_PMCR_N
#define ARMV8_PMU_PMCR_N	(ARMV8_PMU_PMCR_N_MASK << ARMV8_PMU_PMCR_N_SHIFT)
#endif
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
#define XK_RETURN_READ_PMEVTYPERN(n)	return read_sysreg(pmevtyper##n##_el0)
static inline unsigned long xk_read_pmevtypern(int n)
{
	PMEVN_SWITCH(n, XK_RETURN_READ_PMEVTYPERN);
	return 0;
}
#define read_pmevtypern(n)	xk_read_pmevtypern(n)
#define read_pmccfiltr()	read_sysreg(pmccfiltr_el0)
#define pmuv3_has_icntr()	false
#define read_pmicntr()		0ULL
#define read_pmicfiltr()	0ULL
#define write_pmicntr(v)	((void)(v))
#define write_pmicfiltr(v)	((void)(v))
#endif

/* For a VMM that asks: DroidVM does not unless the VM's "PMU" switch is on. */
static bool xk_guest_pmu = true;
module_param_named(guest_pmu, xk_guest_pmu, bool, 0644);
MODULE_PARM_DESC(guest_pmu, "Give a guest the performance monitors when its VMM asks for them (default on; such a VM costs more when idle)");

/* For a guest that was not given any and writes them all the same. */
static bool xk_pmu_kept = true;
module_param_named(pmu_kept, xk_pmu_kept, bool, 0644);
MODULE_PARM_DESC(pmu_kept, "Keep the performance monitors for a guest that writes them without having been given a PMU, from the trip in which it first does (default on; off: such a guest shares them with Android, which resets them)");

#define XK_GPMU_SLICE_US	250	/* a trip of a guest that samples is no longer than this ... */
#define XK_GPMU_SLICE_MIN_US	50	/* ... and no shorter than this, however fast it samples */
#define XK_GPMU_STALE_US	1000	/* in the guest that long, flag still up: a new overflow */
#define XK_GPMU_TAKE_US		40	/* a trip in which the guest is to take the interrupt it was sent */
#define XK_GPMU_TAKE_TRIPS	3	/* that many of them at most for one interrupt */
#define XK_GPMU_LINGER		8	/* trips without anything to sample before trips are long again */
#define XK_GPMU_SOON		BIT_ULL(30)	/* events to go; fewer: the counter is there to overflow */

#define XK_PMCR_NOT_KEPT	(ARMV8_PMU_PMCR_P | ARMV8_PMU_PMCR_C)	/* these do, they are not state */

/* What the cores guests may use have in common; no counters: not offered. */
static unsigned int xk_gpmu_n;		/* event counters (PMCR_EL0.N) */
static unsigned int xk_gpmu_ver;
static bool xk_gpmu_icntr;		/* the instruction counter of PMUv3.9 */
static bool __maybe_unused xk_gpmu_uacr;	/* ... and its user access control register, where the kernel names it */
static u64 xk_gpmu_all;			/* every counter's bit in the set/clear registers */
static const char *xk_gpmu_why = "not looked at yet";

struct xk_gpmu_cpu {
	unsigned int ver, n;
	bool ok, icntr;
};

static void xk_gpmu_probe(void *arg)
{
	struct xk_gpmu_cpu *c = arg;

	c->ver = read_pmuver();
	c->ok = pmuv3_implemented(c->ver);
	if (!c->ok)
		return;
	c->n = FIELD_GET(ARMV8_PMU_PMCR_N, read_pmcr());
	c->icntr = pmuv3_has_icntr();
}

void xk_gpmu_init(void)
{
	struct xk_gpmu_cpu first = { 0 }, c;
	bool have = false;
	int cpu;

	for_each_cpu_and(cpu, &xk_guest_cpus, cpu_online_mask) {
		memset(&c, 0, sizeof(c));
		if (smp_call_function_single(cpu, xk_gpmu_probe, &c, 1) || !c.ok) {
			xk_gpmu_why = "a core guests may use has no PMUv3";
			return;
		}
		if (!have) {
			first = c;
			have = true;
		} else if (c.n != first.n || c.ver != first.ver || c.icntr != first.icntr) {
			xk_gpmu_why = "the cores guests may use do not have the same performance monitors";
			xk_info("guest PMU: cpu %d has %u counters of PMUv3 version %u, the first core looked at %u of version %u\n",
				cpu, c.n, c.ver, first.n, first.ver);
			return;
		}
	}
	if (!have || !first.n || first.n > XK_PMU_COUNTERS) {
		xk_gpmu_why = "no event counters";
		return;
	}
	xk_gpmu_ver = first.ver;
	xk_gpmu_icntr = first.icntr;
#ifdef SYS_PMUACR_EL1
	xk_gpmu_uacr = is_pmuv3p9(first.ver);
#endif
	xk_gpmu_all = GENMASK_ULL(first.n - 1, 0) | BIT_ULL(31) |
		      (first.icntr ? BIT_ULL(32) : 0);
	xk_gpmu_n = first.n;	/* last: this is what says "usable" */
	xk_gpmu_why = NULL;
}

bool xk_gpmu_available(void)
{
	return xk_gpmu_n && READ_ONCE(xk_guest_pmu);
}

/* ------------------------------------------------------------ registers */

/* Read the monitors out as they stand.  Interrupts off. */
static void xk_pmu_peek(struct xk_pmu_regs *r)
{
	unsigned int i;

	r->pmcr = read_pmcr();
	r->cnten = read_sysreg(pmcntenset_el0);
	r->inten = read_sysreg(pmintenset_el1);
	r->ovs = read_sysreg(pmovsset_el0);
	r->selr = read_sysreg(pmselr_el0);
	r->userenr = read_sysreg(pmuserenr_el0);
	r->ccfiltr = read_pmccfiltr();
	r->ccntr = read_pmccntr();
	if (xk_gpmu_icntr) {
		r->icfiltr = read_pmicfiltr();
		r->icntr = read_pmicntr();
	}
#ifdef SYS_PMUACR_EL1
	if (xk_gpmu_uacr)
		r->uacr = read_sysreg_s(SYS_PMUACR_EL1);
#endif
	for (i = 0; i < xk_gpmu_n; i++) {
		r->evtyper[i] = read_pmevtypern(i);
		r->evcntr[i] = read_pmevcntrn(i);
	}
}

/* Stop the monitors where they are and read them out.  Interrupts off. */
static void xk_pmu_take(struct xk_pmu_regs *r)
{
	const u64 pmcr = read_pmcr();

	write_pmcr(pmcr & ~(u64)(ARMV8_PMU_PMCR_E | XK_PMCR_NOT_KEPT));
	isb();
	xk_pmu_peek(r);
	r->pmcr = pmcr;
	write_pmcntenclr(xk_gpmu_all);
	write_pmintenclr(xk_gpmu_all);
	write_pmovsclr(xk_gpmu_all);
}

/*
 * Has any of the registers been written that a guest cannot use the monitors
 * without writing?  @was is how they stood; interrupts have been off since.
 */
static bool xk_pmu_touched(const struct xk_pmu_regs *was)
{
	return read_pmcr() != was->pmcr ||
	       read_sysreg(pmcntenset_el0) != was->cnten ||
	       read_sysreg(pmintenset_el1) != was->inten ||
	       read_sysreg(pmuserenr_el0) != was->userenr ||
	       read_pmccfiltr() != was->ccfiltr;
}

/* Put a set of registers in and let them count. */
static void xk_pmu_give(const struct xk_pmu_regs *r)
{
	unsigned int i;

	for (i = 0; i < xk_gpmu_n; i++) {
		write_pmevtypern(i, r->evtyper[i]);
		write_pmevcntrn(i, r->evcntr[i]);
	}
	write_pmccfiltr(r->ccfiltr);
	write_pmccntr(r->ccntr);
	if (xk_gpmu_icntr) {
		write_pmicfiltr(r->icfiltr);
		write_pmicntr(r->icntr);
	}
#ifdef SYS_PMUACR_EL1
	if (xk_gpmu_uacr)
		write_pmuacr(r->uacr);
#endif
	write_pmselr(r->selr);
	write_pmuserenr(r->userenr);
	write_sysreg(r->ovs & xk_gpmu_all, pmovsset_el0);
	write_pmintenset(r->inten & xk_gpmu_all);
	write_pmcntenset(r->cnten & xk_gpmu_all);
	write_pmcr(r->pmcr & ~(u64)XK_PMCR_NOT_KEPT);
	isb();
}

/*
 * Does the guest have a counter running that will overflow soon and wants an
 * interrupt when it does?  Event counters are 32 bits wide unless the guest
 * has asked for long ones, the cycle counter likewise.
 */
static bool xk_gpmu_sampling(const struct xk_pmu_regs *r)
{
	u64 live = r->cnten & r->inten & xk_gpmu_all;
	unsigned int i;

	if (!(r->pmcr & ARMV8_PMU_PMCR_E) || !live)
		return false;
	for (i = 0; i < xk_gpmu_n; i++) {
		u64 left = -r->evcntr[i];

		if (!(live & BIT_ULL(i)))
			continue;
		if (!(r->pmcr & ARMV8_PMU_PMCR_LP))
			left &= U32_MAX;
		if (left < XK_GPMU_SOON)
			return true;
	}
	if (live & BIT_ULL(31)) {
		u64 left = -r->ccntr;

		if (!(r->pmcr & ARMV8_PMU_PMCR_LC))
			left &= U32_MAX;
		if (left < XK_GPMU_SOON)
			return true;
	}
	return (live & BIT_ULL(32)) && -r->icntr < XK_GPMU_SOON;
}

/* Where the counter behind a bit of the set and clear registers stands, and where that is kept. */
static u64 xk_gpmu_value(const struct xk_pmu_regs *r, unsigned int bit)
{
	return bit == 31 ? r->ccntr : bit == 32 ? r->icntr : r->evcntr[bit];
}

static unsigned int xk_gpmu_slot(unsigned int bit)
{
	return bit == 31 ? XK_PMU_COUNTERS : bit == 32 ? XK_PMU_COUNTERS + 1 : bit;
}

/* Interrupts off and the private interrupts disabled: the last thing before the trip. */
void xk_gpmu_load(struct xk_vcpu *vcpu)
{
	struct xk_gpmu *p = vcpu->gpmu;

	xk_pmu_take(&p->host);
	xk_pmu_give(&p->guest);
	p->since = read_sysreg(cntvct_el0);
}

/* ... and the first thing after it, before those interrupts are enabled again. */
void xk_gpmu_save(struct xk_vcpu *vcpu)
{
	const u64 slice = xk_us_to_ticks(XK_GPMU_SLICE_US);
	struct xk_gpmu *p = vcpu->gpmu;
	struct xk_vm *vm = vcpu->vm;
	const bool brief = p->was_brief;
	u64 now, line, fresh, back = 0, bits;

	xk_pmu_take(&p->guest);
	xk_pmu_give(&p->host);
	now = read_sysreg(cntvct_el0);

	line = (p->guest.pmcr & ARMV8_PMU_PMCR_E) ? p->guest.ovs & p->guest.inten : 0;
	/* Told of, flag up, and the counter lower than it was: set back since, so a new one. */
	for (bits = line & p->told; bits; bits &= bits - 1) {
		const unsigned int bit = __ffs64(bits);
		const u64 v = xk_gpmu_value(&p->guest, bit);

		if (v < p->seen[xk_gpmu_slot(bit)])
			back |= BIT_ULL(bit);
		p->seen[xk_gpmu_slot(bit)] = v;
	}
	if (back)
		p->stat_back++;
	p->told &= line & ~back;	/* dealt with, or no longer wanted */
	p->ran = p->told ? p->ran + (now - p->since) : 0;
	fresh = line & ~p->told;
	if (!fresh && p->told && p->ran > xk_us_to_ticks(XK_GPMU_STALE_US)) {
		fresh = p->told;
		p->stat_again++;
	}

	/* How long the next trip may be (see the top). */
	if (xk_gpmu_sampling(&p->guest)) {
		p->unsampled = 0;
		if (!p->cap) {
			p->cap = slice;
		} else if (brief) {
			/* made short for another reason: says nothing about how fast it samples */
		} else if (fresh) {
			if (p->twice)
				p->cap = max(p->cap / 2, xk_us_to_ticks(XK_GPMU_SLICE_MIN_US));
			p->twice = true;
			p->quiet = 0;
		} else {
			p->twice = false;
			if (++p->quiet >= 4) {
				p->cap = min(2 * p->cap, slice);
				p->quiet = 0;
			}
		}
	} else if (!p->cap || (!p->told && !fresh && ++p->unsampled >= XK_GPMU_LINGER)) {
		p->cap = 0;
		p->quiet = 0;
		p->unsampled = 0;
		p->twice = false;
	}

	if (!fresh) {
		if (!p->told)
			p->brief = 0;
		else if (p->brief)
			p->brief--;
		p->was_brief = p->told && p->brief;
		return;
	}
	for (bits = fresh; bits; bits &= bits - 1)
		p->seen[xk_gpmu_slot(__ffs64(bits))] = xk_gpmu_value(&p->guest, __ffs64(bits));
	p->told |= fresh;
	p->ran = 0;
	p->brief = XK_GPMU_TAKE_TRIPS;
	p->was_brief = true;
	if (!READ_ONCE(vm->pmu_spi))
		return;			/* nothing to tell it by: the flag just stays up */
	spin_lock(&vm->irq_lock);
	if (!xk_sgic_hold(vm, XK_GPMU_GSI + vcpu->id))
		xk_hvc(XHEE_VCPU_INJECT_IRQ, vm->xhee_id, vcpu->id, XK_GPMU_GSI + vcpu->id, 0, NULL);
	spin_unlock(&vm->irq_lock);
	xk_vcpu_irq_queued(vcpu);
	p->stat_irqs++;
}

/*
 * Is the guest being sent interrupts for its monitors, or set up to be before
 * long?  Its core is then one on which XHEE's own interrupt happens (the guest
 * finishing with ours), and is not sent the tick (timer.c).
 */
bool xk_gpmu_busy(const struct xk_vcpu *vcpu)
{
	const struct xk_gpmu *p = vcpu->gpmu;

	return p && (p->cap || p->told || p->was_brief);
}

/* How long the next trip may last on the monitors' account, in ticks; 0: as long as it likes. */
u64 xk_gpmu_look(const struct xk_vcpu *vcpu)
{
	const struct xk_gpmu *p = vcpu->gpmu;

	if (!p)
		return 0;
	if (p->was_brief)
		return xk_us_to_ticks(XK_GPMU_TAKE_US);
	return p->cap;
}

/* ------------------------------------------- a guest that was given none */

/* Of PMCR_EL0: how the cycle counter counts.  Its user's. */
#define XK_PMCR_OWN	(ARMV8_PMU_PMCR_D | ARMV8_PMU_PMCR_DP | ARMV8_PMU_PMCR_LC)
/* ... and what every counter goes by (bit 9: freeze on overflow).  One value for both, or no sharing. */
#define XK_PMCR_BOTH	(ARMV8_PMU_PMCR_E | ARMV8_PMU_PMCR_X | ARMV8_PMU_PMCR_LP | BIT(9))

/* The counters that are not event counters: cycles, and instructions where there is one for them. */
static u64 xk_pmu_fixed(void)
{
	return xk_gpmu_all & (BIT_ULL(31) | BIT_ULL(32));
}

/* Stop the fixed counters and put one side's in: the registers the cycle counter's user has to itself. */
static void xk_pmu_give_fixed(const struct xk_pmu_regs *r, u64 pmcr)
{
	const u64 fixed = xk_pmu_fixed();

	write_pmcntenclr(fixed);
	write_pmintenclr(fixed);
	write_pmovsclr(fixed);
	write_pmccfiltr(r->ccfiltr);
	write_pmccntr(r->ccntr);
	if (xk_gpmu_icntr) {
		write_pmicfiltr(r->icfiltr);
		write_pmicntr(r->icntr);
	}
#ifdef SYS_PMUACR_EL1
	if (xk_gpmu_uacr)
		write_pmuacr(r->uacr);
#endif
	write_pmselr(r->selr);
	write_pmuserenr(r->userenr);
	write_pmcr(pmcr & ~(u64)XK_PMCR_NOT_KEPT);
	write_sysreg(r->ovs & fixed, pmovsset_el0);
	write_pmintenset(r->inten & fixed);
	write_pmcntenset(r->cnten & fixed);
	isb();
}

/*
 * Did the guest lay hands on the event counters, or on what all counters go
 * by?  @was is how the trip found the registers, @now how it left them.
 */
static bool xk_pmu_events_touched(const struct xk_pmu_regs *was, const struct xk_pmu_regs *now)
{
	const u64 ev = xk_gpmu_all & ~xk_pmu_fixed();
	unsigned int i;

	if (((now->cnten ^ was->cnten) | (now->inten ^ was->inten)) & ev)
		return true;
	if ((now->pmcr ^ was->pmcr) & XK_PMCR_BOTH)
		return true;
	for (i = 0; i < xk_gpmu_n; i++)
		if (now->evtyper[i] != was->evtyper[i])
			return true;
	return false;
}

/* Event counters Android had running that stand lower than they did, without having overflowed: set back. */
static u64 xk_pmu_events_reset(const struct xk_pmu_regs *was, const struct xk_pmu_regs *now)
{
	u64 back = 0;
	unsigned int i;

	for (i = 0; i < xk_gpmu_n; i++)
		if ((was->cnten & BIT_ULL(i)) && now->evcntr[i] < was->evcntr[i] &&
		    !(now->ovs & BIT_ULL(i)))
			back |= BIT_ULL(i);
	return back;
}

/*
 * The guest has all of the monitors from here on.  @t->guest holds them as it
 * left them; the event counters Android had running, and that it left as they
 * were, are not its own.
 */
static void xk_tpmu_all(struct xk_vcpu *vcpu)
{
	struct xk_tpmu *t = vcpu->tpmu;
	u64 theirs = 0;
	unsigned int i;

	for (i = 0; i < xk_gpmu_n; i++)
		if ((t->host.cnten & BIT_ULL(i)) && t->guest.evtyper[i] == t->host.evtyper[i])
			theirs |= BIT_ULL(i);
	t->guest.cnten &= ~theirs;
	t->guest.inten &= ~theirs;
	t->guest.ovs &= ~theirs;
	t->all = true;
	t->all_at = vcpu->stat_runs + 1;
}

/*
 * The last thing before a trip, where xk_gpmu_load() would be.  True if
 * Android's event counters run on through the trip, so that it can be
 * measured by them.
 */
bool xk_tpmu_load(struct xk_vcpu *vcpu)
{
	struct xk_tpmu *t = vcpu->tpmu;

	if (!t)
		return true;
	if (!t->taken) {
		t->armed = READ_ONCE(xk_pmu_kept);
		if (t->armed)
			xk_pmu_peek(&t->host);
		return true;
	}
	/* What all counters go by has to be one thing for both, or the guest has them all. */
	if (!t->all && ((t->guest.pmcr ^ read_pmcr()) & XK_PMCR_BOTH))
		xk_tpmu_all(vcpu);
	if (t->all) {
		xk_pmu_take(&t->host);
		xk_pmu_give(&t->guest);
		t->lent = false;
		t->stat_all++;
		return false;
	}
	xk_pmu_peek(&t->host);
	xk_pmu_give_fixed(&t->guest, (t->host.pmcr & ~(u64)XK_PMCR_OWN) | (t->guest.pmcr & XK_PMCR_OWN));
	t->lent = true;
	t->stat_lent++;
	return true;
}

/*
 * ... and the first thing after it.  True if what Android's event counters
 * show for this trip says nothing: the guest had its hands on them.
 */
bool xk_tpmu_save(struct xk_vcpu *vcpu)
{
	struct xk_tpmu *t = vcpu->tpmu;
	const u64 fixed = xk_pmu_fixed();
	u64 back;
	unsigned int i;

	if (!t)
		return false;
	if (t->taken && !t->lent) {
		xk_pmu_take(&t->guest);
		xk_pmu_give(&t->host);
		return false;	/* not measured by them in the first place */
	}
	if (!t->taken) {
		if (!t->armed || !xk_pmu_touched(&t->host))
			return false;
		/* What is in them now is what the guest starts from, ... */
		xk_pmu_take(&t->guest);
		if (xk_pmu_events_touched(&t->host, &t->guest)) {
			xk_tpmu_all(vcpu);
		} else {
			/* ... of the cycle counter; the event counters stay Android's ... */
			t->guest.cnten &= fixed;
			t->guest.inten &= fixed;
			t->guest.ovs &= fixed;
		}
		/* ... and Android has them back as the trip found them. */
		xk_pmu_give(&t->host);
		t->taken = true;
		t->taken_at = vcpu->stat_runs + 1;
		return true;
	}

	/* It had the cycle counter.  Has it left the rest alone? */
	xk_pmu_peek(&t->now);
	if (xk_pmu_events_touched(&t->host, &t->now)) {
		xk_pmu_take(&t->guest);
		xk_tpmu_all(vcpu);
		xk_pmu_give(&t->host);
		return true;
	}
	t->guest.ccfiltr = t->now.ccfiltr;
	t->guest.ccntr = t->now.ccntr;
	t->guest.icfiltr = t->now.icfiltr;
	t->guest.icntr = t->now.icntr;
	t->guest.uacr = t->now.uacr;
	t->guest.selr = t->now.selr;
	t->guest.userenr = t->now.userenr;
	t->guest.cnten = t->now.cnten & fixed;
	t->guest.inten = t->now.inten & fixed;
	t->guest.ovs = t->now.ovs & fixed;
	t->guest.pmcr = (t->now.pmcr & ~(u64)XK_PMCR_NOT_KEPT);
	xk_pmu_give_fixed(&t->host, t->host.pmcr);
	/* A guest that reset the event counters reset Android's: back where they stood. */
	back = xk_pmu_events_reset(&t->host, &t->now);
	for (i = 0; i < xk_gpmu_n; i++)
		if (back & BIT_ULL(i))
			write_pmevcntrn(i, t->host.evcntr[i]);
	if (back)
		t->stat_reset++;
	return back;
}

/* A vCPU is made.  Caller holds vm->lock. */
int xk_tpmu_vcpu_alloc(struct xk_vcpu *vcpu)
{
	/* Where the cores' monitors differ there is no one set of registers to keep. */
	if (!xk_gpmu_n)
		return 0;
	vcpu->tpmu = kzalloc(sizeof(*vcpu->tpmu), GFP_KERNEL_ACCOUNT);
	return vcpu->tpmu ? 0 : -ENOMEM;
}

/* KVM_ARM_VCPU_INIT: as after reset, nobody has touched anything.  Caller holds vcpu->mutex. */
void xk_tpmu_vcpu_reset(struct xk_vcpu *vcpu)
{
	if (vcpu->tpmu)
		memset(vcpu->tpmu, 0, sizeof(*vcpu->tpmu));
}

void xk_tpmu_vcpu_free(struct xk_vcpu *vcpu)
{
	kfree(vcpu->tpmu);
	vcpu->tpmu = NULL;
}

/* ------------------------------------------------------------- the VMM */

/* KVM_ARM_VCPU_INIT with the PMU feature.  Caller holds vcpu->mutex. */
int xk_gpmu_vcpu_init(struct xk_vcpu *vcpu)
{
	struct xk_gpmu *p = vcpu->gpmu;

	if (!xk_gpmu_available())
		return -EINVAL;
	if (!p) {
		p = kzalloc(sizeof(*p), GFP_KERNEL_ACCOUNT);
		if (!p)
			return -ENOMEM;
		vcpu->gpmu = p;
	} else {
		/* A vCPU that is initialized again starts with the monitors off, as after reset. */
		memset(&p->guest, 0, sizeof(p->guest));
		p->told = p->ran = p->cap = 0;
		p->quiet = p->unsampled = p->brief = 0;
		p->twice = p->was_brief = false;
	}
	WRITE_ONCE(vcpu->vm->pmu, true);
	return 0;
}

void xk_gpmu_vcpu_free(struct xk_vcpu *vcpu)
{
	kfree(vcpu->gpmu);
	vcpu->gpmu = NULL;
}

/* KVM_{HAS,SET,GET}_DEVICE_ATTR on a vCPU.  Caller holds vcpu->mutex. */
int xk_gpmu_attr(struct xk_vcpu *vcpu, unsigned int ioctl, const struct kvm_device_attr *attr)
{
	int __user *uirq = (int __user *)(unsigned long)attr->addr;
	struct xk_gpmu *p = vcpu->gpmu;
	int irq;

	if (!p || attr->group != KVM_ARM_VCPU_PMU_V3_CTRL)
		return -ENXIO;	/* nor stolen time, nor a choice of timer interrupts */

	switch (attr->attr) {
	case KVM_ARM_VCPU_PMU_V3_IRQ:
		if (ioctl == KVM_HAS_DEVICE_ATTR)
			return 0;
		if (ioctl == KVM_GET_DEVICE_ATTR) {
			if (!p->irq_set)
				return -ENXIO;
			return put_user(p->irq, uirq) ? -EFAULT : 0;
		}
		if (p->created || vcpu->vm->realized)
			return -EBUSY;
		if (get_user(irq, uirq))
			return -EFAULT;
		/* Kept and given back; the guest is told of a shared interrupt instead (see the top). */
		if (irq < 16 || irq >= 1020)
			return -EINVAL;
		p->irq = irq;
		p->irq_set = true;
		return 0;
	case KVM_ARM_VCPU_PMU_V3_INIT:
		if (ioctl == KVM_HAS_DEVICE_ATTR)
			return 0;
		if (ioctl != KVM_SET_DEVICE_ATTR)
			return -ENXIO;
		if (p->created)
			return -EBUSY;
		if (!p->irq_set)
			return -ENXIO;
		p->created = true;
		return 0;
	}
	return -ENXIO;	/* no event filter, no choice among PMUs or of how many counters */
}

/* ------------------------------------------------------------- /proc */

void xk_gpmu_show(struct seq_file *m)
{
	if (xk_gpmu_why)
		seq_printf(m, "guest PMU: not offered (%s)\n", xk_gpmu_why);
	else
		seq_printf(m, "guest PMU: %s, %u event counters%s, PMUv3 version %u\n",
			   READ_ONCE(xk_guest_pmu) ? "offered" : "switched off (guest_pmu=0)",
			   xk_gpmu_n, xk_gpmu_icntr ? " and the instruction counter" : "",
			   xk_gpmu_ver);
}

void xk_gpmu_show_vcpu(struct seq_file *m, const struct xk_vcpu *vcpu)
{
	const struct xk_gpmu *p = vcpu->gpmu;

	if (!p) {
		const struct xk_tpmu *t = vcpu->tpmu;

		if (!t || !READ_ONCE(t->taken))
			return;
		seq_printf(m, "    pmu: given none, wrote the real one's registers in trip %llu; ", t->taken_at);
		if (READ_ONCE(t->all))
			seq_printf(m, "all of them kept for it since trip %llu (%llu trips; before that the cycle counter, %llu trips)",
				   t->all_at, t->stat_all, t->stat_lent);
		else
			seq_printf(m, "its cycle counter kept for it since (%llu trips), the event counters left to Android", t->stat_lent);
		seq_printf(m, "; control %#llx, counting %#llx, cycles %llu", t->guest.pmcr, t->guest.cnten, t->guest.ccntr);
		if (t->stat_reset)
			seq_printf(m, "; it reset Android's event counters in %llu trips", t->stat_reset);
		seq_putc(m, '\n');
		return;
	}
	if (!p->created)
		seq_puts(m, "    pmu: not set up by the VMM\n");
	else if (!READ_ONCE(vcpu->vm->pmu_spi))
		seq_puts(m, "    pmu: counting only, there was no PMU node in the device tree to name an interrupt in\n");
	else
		seq_printf(m, "    pmu: interrupt %u (SPI %u), sent %llu times, %llu of them for a flag that stayed up, %llu for a counter set back%s%s\n",
			   32 + XK_GPMU_GSI + vcpu->id, XK_GPMU_GSI + vcpu->id,
			   p->stat_irqs, p->stat_again, p->stat_back,
			   p->cap ? "; the guest is sampling" : "",
			   p->told ? "; one is being dealt with" : "");
}

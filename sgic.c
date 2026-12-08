// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: the interrupt controller's registers, kept out here.
 *
 * XHEE's distributor and redistributors are a GICv3 as Linux uses one, and not
 * quite as the specification has it (docs/XHEE-VM-ABI.md).  Three of the
 * differences stop an operating system that goes by the specification, and
 * Windows is one:
 *
 *   - GICD_TYPER says there is a single security state and GICD_CTLR does
 *     not say DS, which goes with it.  Windows checks, and gives the
 *     controller up.
 *   - Every access has to be four or eight bytes wide.  Windows sets an
 *     interrupt's priority with one byte, and gets a data abort for it.
 *   - Priorities cannot be read back.
 *
 * All three are in EL2, where nothing from Android reaches.  What Android
 * does decide is where XHEE's controller is in the guest's address space
 * (boot.c: the two device registrations), and what the guest is told.  So
 * for a guest that needs it, XHEE's controller is put where the guest is told
 * of nothing, and the addresses the guest was told are left as ordinary
 * device pages: an access there comes out to the host like one to any device
 * of the VMM's, and is answered here.  The guest gets a distributor and a
 * redistributor that keep to the specification in the three points above,
 * take any access width, and read back what was written.
 *
 * Interrupts still reach the guest through XHEE and nothing else: the list
 * registers and the CPU interface are XHEE's and the hardware's, and XHEE
 * goes by its own tables for whether an interrupt is enabled, in which group
 * it is and at what priority it is presented.  Those tables only change when
 * the guest writes XHEE's registers, from inside, and this guest never will.
 * So the boot stub, which is the one piece of the module that runs inside
 * (stub.S), writes them once before the guest's first instruction: every
 * interrupt in Group 1, enabled, at one priority.  From then on:
 *
 *   - Enabled or not is decided here.  An interrupt the guest has not
 *     enabled, or raised while the distributor is off, is not handed to XHEE;
 *     it is remembered and handed over when the guest enables it.  The
 *     guest's timers are held back the same way (timer.c).
 *
 *   - Priority is the one thing that cannot follow the guest.  Every
 *     interrupt is presented at XK_SGIC_PRIO, whatever the guest writes
 *     (and reads back).  A guest that masks by priority, as Windows does
 *     for its interrupt levels (PMR = 0xF0 - 16 * IRQL, an interrupt at
 *     0xF0 - 16 * its level), sees every interrupt as one of the least
 *     urgent kind a device can have: it is taken whenever the guest is below
 *     the first device level and never while it is above.  So no interrupt
 *     arrives where the guest believes it masked, which is what must not
 *     happen; what is lost is one handler interrupting another.  Linux and
 *     firmware give all their interrupts one priority anyway.
 *
 *   - Groups: everything is Group 1.  A guest that puts an interrupt in
 *     Group 0 to have it as an FIQ does not get one.
 *
 * How much of the controller is answered here goes by the number of vCPUs.
 * The stub runs on the boot vCPU, a redistributor register of XHEE's acts on
 * the vCPU that writes it, and an interrupt that is enabled in XHEE's tables
 * and still in Group 0 stops the core in EL2 when it is delivered: a second
 * vCPU's own interrupts cannot be made safe from here, only by that vCPU
 * writing XHEE's redistributor itself.  So:
 *
 *   - One vCPU: the distributor and the redistributor, as described above.
 *     (And a guest's CPU_OFF takes the phone's core (boot.c), which an
 *     operating system that is told all of PSCI must not be given the chance
 *     of.)
 *
 *   - Several: the distributor only.  XHEE's redistributors are where the
 *     guest was told, and each vCPU sets its own interrupts up in them, as an
 *     operating system does; XHEE's distributor is out of sight, written by
 *     the stub, and the guest's is answered here.  The vCPUs' own interrupts
 *     (their timers, the interrupts they send each other) are then XHEE's
 *     business alone, and the shared ones are held back and handed on here.
 *
 * The second form is not for Windows, which cannot have a second processor on
 * XHEE for other reasons (docs/XHEE-VM-ABI.md).  It is for Linux.  The XHEE of
 * HyperOS 3 (the phones' 6.6 kernel) turns down every access to its
 * controller that names the zero register, and the guest takes a data abort;
 * the first thing Linux's driver does with a distributor is store the zero
 * register into GICD_CTLR, and it sets the sixty configuration registers the
 * same way.  HyperOS 4's XHEE takes those stores.  On a redistributor Linux
 * has no use for the zero register, which is as well: that frame cannot be
 * taken from a guest with several vCPUs.
 *
 * Which of the two XHEE is under the module is not asked for by name.  By
 * default (gic_shadow=-1) a guest gets what was there before 0.16 -- the
 * first form for one vCPU started through firmware, XHEE's own controller
 * for everything else -- unless this XHEE is one that turns the zero register
 * down (main.c: xk_xhee_refuses_zero()), where every guest gets the first or
 * the second form.  So on HyperOS 4 nothing is as it was not when it was
 * tested there.
 */
#include <linux/bitops.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>

#include "xk.h"

/* Which of the stub's steps are taken (stub.S): for finding out what XHEE makes of each. */
static unsigned int xk_gic_seed = 0x1f;
module_param_named(gic_seed, xk_gic_seed, uint, 0644);
MODULE_PARM_DESC(gic_seed, "What the boot stub sets up in XHEE's own interrupt controller for a guest whose registers are answered here, as bits: 1 the vCPU's own priorities, 2 the shared interrupts', 4 the vCPU's own enables, 8 the shared interrupts', 16 the distributor (default all; anything else is for testing)");

static int xk_gic_shadow = -1;
module_param_named(gic_shadow, xk_gic_shadow, int, 0644);
MODULE_PARM_DESC(gic_shadow, "Answer the interrupt controller's registers from here, to the specification: -1 as this XHEE needs (default: 1 where it turns the zero register down on its own controller, 3 where it takes it), 0 never (the guest has XHEE's own, as it is), 1 the distributor's for every guest and the redistributor's too for a guest with one vCPU, 2 the distributor's only, whatever the number of vCPUs, 3 both for a guest with one vCPU that is started through firmware, and nothing else (all there was before 0.16)");

/* The priority XHEE presents every interrupt at: the least urgent a device's can have. */
#define XK_SGIC_PRIO		0xc0U
#define XK_SGIC_IDS		1024
#define XK_SGIC_WORDS		(XK_SGIC_IDS / 32)
/* 992 lines, ten identifier bits, no LPIs, one security state: what XHEE's own says. */
#define XK_SGIC_TYPER		0x0048001eU
#define XK_SGIC_IIDR		0x0000043bU
#define XK_SGIC_CTLR_ARE	BIT(4)
#define XK_SGIC_CTLR_DS		BIT(6)
#define XK_SGIC_WAKER_ASLEEP	(BIT(1) | BIT(2))	/* ProcessorSleep, ChildrenAsleep */

struct xk_sgic {
	bool dist_only;			/* the redistributors are XHEE's own, where the guest was told */
	u64 gicd, gicr;			/* where the guest was told they are */
	u32 ctlr;			/* the distributor's two enable bits */
	u32 enabled[XK_SGIC_WORDS];	/* by interrupt id; word 0 is the vCPU's own */
	u32 pending[XK_SGIC_WORDS];	/* raised while it could not be handed on */
	u32 group[XK_SGIC_WORDS];
	u32 cfg[2 * XK_SGIC_WORDS];
	u8 prio[XK_SGIC_IDS];
	u64 router[XK_SGIC_IDS];
	u32 waker;
	u64 stat_reads, stat_writes, stat_narrow, stat_held, stat_handed;
};

/* The identification registers at the end of each frame: an Arm GICv3. */
static const u32 xk_sgic_id[12] = {
	0x44, 0, 0, 0,			/* PIDR4-7 */
	0x92, 0xb4, 0x3b, 0,		/* PIDR0-3: architecture revision 3 */
	0x0d, 0xf0, 0x05, 0xb1,		/* CIDR0-3 */
};

static bool xk_sgic_on(const struct xk_sgic *s, u32 intid)
{
	return (s->ctlr & 3) && (s->enabled[intid >> 5] & BIT(intid & 31));
}

/* Is the line of shared interrupt @intid up at this moment, as far as the VMM has said? */
static bool xk_sgic_level(const struct xk_vm *vm, u32 intid)
{
	return intid >= 32 && intid - 32 < XK_MAX_GSI && test_bit(intid - 32, vm->line_level);
}

/* Which vCPU a shared interrupt is handed to.  irq_lock held. */
static int xk_sgic_target(struct xk_vm *vm, u32 gsi)
{
	/* A vCPU's monitors interrupt that vCPU (pmu.c); the rest go where every shared interrupt goes (irq.c). */
	if (gsi >= XK_GPMU_GSI && gsi - XK_GPMU_GSI < vm->nr_vcpus && READ_ONCE(vm->pmu_spi))
		return gsi - XK_GPMU_GSI;
	return xk_irq_target(vm);
}

/*
 * Hand on what has become deliverable among the interrupts of @word in
 * @bits.  irq_lock held.  Returns the vCPUs that were handed something, a
 * bit each.
 */
static u32 xk_sgic_hand_on(struct xk_vm *vm, u32 word, u32 bits)
{
	struct xk_sgic *s = vm->sgic;
	u32 to = 0;

	if (!word || !(s->ctlr & 3))
		return 0;	/* the vCPU's own are not held here, see xk_sgic_ppi_off() */
	bits &= s->enabled[word];
	while (bits) {
		const u32 bit = __ffs(bits), intid = word * 32 + bit;
		int t;

		bits &= bits - 1;
		if (!(s->pending[word] & BIT(bit)) && !xk_sgic_level(vm, intid))
			continue;
		s->pending[word] &= ~BIT(bit);
		if (intid - 32 >= XK_MAX_GSI)
			continue;	/* nothing out here can have raised it */
		t = xk_sgic_target(vm, intid - 32);
		xk_hvc(XHEE_VCPU_INJECT_IRQ, vm->xhee_id, t, intid - 32, 0, NULL);
		s->stat_handed++;
		to |= BIT(t);
	}
	return to;
}

/* A register of the kind that has one bit an interrupt: which word of it @off is. */
static u32 xk_sgic_word(u32 off)
{
	return (off & 0x7c) >> 2;
}

/*
 * One register of either frame that holds per-interrupt state, 32 bits of it
 * at @off, for the block of interrupts that starts at word @base (0 in the
 * redistributor's second frame, where the registers are the vCPU's own; the
 * register's own word in the distributor, whose word 0 is not there).
 */
static u32 xk_sgic_state_read(const struct xk_sgic *s, u32 off, bool dist)
{
	const u32 w = xk_sgic_word(off);

	if (dist ? !w : w != 0)
		if (off < 0x400)
			return 0;
	switch (off) {
	case 0x0080 ... 0x00fc:
		return s->group[w];
	case 0x0100 ... 0x01fc:
		return s->enabled[w];
	case 0x0200 ... 0x02fc:
		return s->pending[w];
	case 0x0400 ... 0x07fc:
		if (dist ? off < 0x420 : off >= 0x420)
			return 0;
		return get_unaligned_le32(&s->prio[off - 0x400]);
	case 0x0c00 ... 0x0cfc: {
		const u32 c = (off - 0xc00) >> 2;

		if (dist ? c < 2 : c >= 2)
			return 0;
		return c ? s->cfg[c] : 0xaaaaaaaaU;	/* SGIs are edges */
	}
	}
	return 0;	/* active state is XHEE's and the hardware's; nothing is said of it */
}

/* ... and written, the bits of @mask.  Returns the vCPUs something was handed to XHEE for. */
static u32 xk_sgic_state_write(struct xk_vm *vm, u32 off, u32 val, u32 mask, bool dist)
{
	struct xk_sgic *s = vm->sgic;
	const u32 w = xk_sgic_word(off);
	unsigned int b;

	val &= mask;
	if (off < 0x400 && (dist ? !w : w != 0))
		return 0;
	switch (off) {
	case 0x0080 ... 0x00fc:
		s->group[w] = (s->group[w] & ~mask) | val;
		break;
	case 0x0100 ... 0x017c: {
		const u32 fresh = val & ~s->enabled[w];

		s->enabled[w] |= val;
		return xk_sgic_hand_on(vm, w, fresh);
	}
	case 0x0180 ... 0x01fc:
		/* Whether an SGI can be disabled is the implementation's to say: here it cannot,
		 * since XHEE delivers the ones a guest sends without asking anybody. */
		s->enabled[w] &= ~(w ? val : val & ~0xffffU);
		break;
	case 0x0200 ... 0x027c:
		s->pending[w] |= val;
		return xk_sgic_hand_on(vm, w, val);
	case 0x0280 ... 0x02fc:
		s->pending[w] &= ~val;
		break;
	case 0x0400 ... 0x07fc:
		if (dist ? off < 0x420 : off >= 0x420)
			break;
		for (b = 0; b < 4; b++)
			if (mask & (0xffU << (8 * b)))
				s->prio[off - 0x400 + b] = val >> (8 * b);
		break;
	case 0x0c00 ... 0x0cfc: {
		const u32 c = (off - 0xc00) >> 2;

		if (c && (dist ? c >= 2 : c < 2))
			s->cfg[c] = (s->cfg[c] & ~mask) | val;
		break;
	}
	}
	return 0;
}

static u32 xk_sgic_dist_read(const struct xk_sgic *s, u32 off)
{
	switch (off) {
	case 0x0000:
		return (s->ctlr & 3) | XK_SGIC_CTLR_ARE | XK_SGIC_CTLR_DS;
	case 0x0004:
		return XK_SGIC_TYPER;
	case 0x0008:
		return XK_SGIC_IIDR;
	case 0x0080 ... 0x07fc:
	case 0x0c00 ... 0x0cfc:
		return xk_sgic_state_read(s, off, true);
	case 0x6100 ... 0x7fdc: {
		const u64 r = s->router[(off - 0x6000) >> 3];

		return off & 4 ? upper_32_bits(r) : lower_32_bits(r);
	}
	case 0xffd0 ... 0xfffc:
		return xk_sgic_id[(off - 0xffd0) >> 2];
	}
	return 0;
}

static u32 xk_sgic_dist_write(struct xk_vm *vm, u32 off, u32 val, u32 mask)
{
	struct xk_sgic *s = vm->sgic;

	switch (off) {
	case 0x0000: {
		const u32 was = s->ctlr;
		u32 any = 0;
		u32 w;

		s->ctlr = ((s->ctlr & ~mask) | (val & mask)) & 3;
		if (!was && s->ctlr)
			for (w = 1; w < XK_SGIC_WORDS; w++)
				any |= xk_sgic_hand_on(vm, w, U32_MAX);
		return any;
	}
	case 0x0080 ... 0x07fc:
	case 0x0c00 ... 0x0cfc:
		return xk_sgic_state_write(vm, off, val, mask, true);
	case 0x6100 ... 0x7fdc: {
		u64 *r = &s->router[(off - 0x6000) >> 3];
		const u64 m = off & 4 ? (u64)mask << 32 : mask;
		const u64 v = off & 4 ? (u64)(val & mask) << 32 : val & mask;

		/* Kept and read back.  Where a shared interrupt goes is decided out here
		 * (irq.c), as it is for a guest that has XHEE's own distributor: XHEE
		 * sends an interrupt to the vCPU it is handed for and does not look. */
		*r = (*r & ~m) | v;
		break;
	}
	}
	return 0;
}

/* The redistributor: its own frame, then the one with the vCPU's SGIs and PPIs. */
static u32 xk_sgic_redist_read(const struct xk_sgic *s, u32 off)
{
	if (off >= SZ_64K)
		return xk_sgic_state_read(s, off - SZ_64K, false);
	switch (off) {
	case 0x0004:
		return XK_SGIC_IIDR;
	case 0x0008:
		return BIT(4);		/* GICR_TYPER: processor 0, and the last frame there is */
	case 0x0014:
		return s->waker;
	case 0xffd0 ... 0xfffc:
		return xk_sgic_id[(off - 0xffd0) >> 2];
	}
	return 0;			/* no LPIs: control and the table registers read as nothing */
}

static u32 xk_sgic_redist_write(struct xk_vm *vm, u32 off, u32 val, u32 mask)
{
	struct xk_sgic *s = vm->sgic;

	if (off >= SZ_64K)
		return xk_sgic_state_write(vm, off - SZ_64K, val, mask, false);
	if (off == 0x0014 && (mask & BIT(1)))
		s->waker = (val & BIT(1)) ? XK_SGIC_WAKER_ASLEEP : 0;
	return 0;
}

/*
 * The guest's access that XHEE has just passed out: is it to the interrupt
 * controller?  Then it is answered here, and the vCPU goes straight back in.
 */
bool xk_sgic_access(struct xk_vcpu *vcpu)
{
	struct xk_vm *vm = vcpu->vm;
	struct xk_sgic *s = vm->sgic;
	struct xhee_run *x = vcpu->xrun;
	const u64 addr = x->mmio.addr, data = x->mmio.data;
	const u32 len = x->mmio.len;
	const bool write = x->mmio.is_write;
	unsigned long flags;
	u32 off, done, part, handed = 0;
	u64 out = 0;
	bool dist;

	if (!s)
		return false;
	if (addr - s->gicd < XHEE_GICD_SIZE) {
		dist = true;
		off = addr - s->gicd;
	} else if (!s->dist_only && addr - s->gicr < XHEE_GICR_FRAME_SIZE) {
		dist = false;
		off = addr - s->gicr;
	} else {
		return false;
	}

	/* A register is 32 bits; an access is whatever the guest likes. */
	spin_lock_irqsave(&vm->irq_lock, flags);
	for (done = 0; done < len; done += part) {
		const u32 at = off + done, reg = at & ~3U, shift = (at & 3) * 8;
		u32 mask;

		part = min(len - done, 4 - (at & 3));
		mask = (part == 4 ? U32_MAX : BIT(8 * part) - 1) << shift;
		if (write) {
			const u32 v = (u32)(data >> (8 * done)) << shift;

			handed |= dist ? xk_sgic_dist_write(vm, reg, v, mask) :
					 xk_sgic_redist_write(vm, reg, v, mask);
		} else {
			const u32 v = dist ? xk_sgic_dist_read(s, reg) :
					     xk_sgic_redist_read(s, reg);

			out |= (u64)((v & mask) >> shift) << (8 * done);
		}
	}
	if (write)
		s->stat_writes++;
	else
		s->stat_reads++;
	if (len < 4)
		s->stat_narrow++;
	spin_unlock_irqrestore(&vm->irq_lock, flags);

	if (!write) {
		/* As xk_complete_mmio_read(): all eight bytes, and zero for the zero register. */
		x->mmio.data = x->mmio.reg >= 31 ? 0 : out;
		x->mmio.len = 8;
	}
	/* XHEE only moves it into a list register when the vCPU it is for next enters. */
	while (handed) {
		struct xk_vcpu *to = READ_ONCE(vm->vcpus[__ffs(handed)]);

		handed &= handed - 1;
		if (!to)
			continue;
		xk_vcpu_irq_queued(to);
		if (to != vcpu) {
			wake_up_interruptible(&to->wq);	/* it may be asleep (idle.c) */
			xk_vcpu_kick(to);
		}
	}
	return true;
}

/*
 * Shared interrupt @gsi is about to be handed to XHEE.  True if it is not to
 * be: the guest has it disabled, and it is kept until that changes.  Called
 * with irq_lock held.
 */
bool xk_sgic_hold(struct xk_vm *vm, u32 gsi)
{
	struct xk_sgic *s = vm->sgic;
	const u32 intid = gsi + 32;

	if (!s)
		return false;
	if (intid >= XK_SGIC_IDS)
		return true;
	if (xk_sgic_on(s, intid))
		return false;
	s->pending[intid >> 5] |= BIT(intid & 31);
	s->stat_held++;
	return true;
}

/* Its line went down again before the guest took it up.  irq_lock need not be held: one bit. */
void xk_sgic_lowered(struct xk_vm *vm, u32 gsi)
{
	struct xk_sgic *s = vm->sgic;
	const u32 intid = gsi + 32;
	unsigned long flags;

	if (!s || intid >= XK_SGIC_IDS)
		return;
	spin_lock_irqsave(&vm->irq_lock, flags);
	s->pending[intid >> 5] &= ~BIT(intid & 31);
	spin_unlock_irqrestore(&vm->irq_lock, flags);
}

/* Has the guest one of its vCPU's own interrupts (a timer's) disabled?  Then it is not sent. */
bool xk_sgic_ppi_off(const struct xk_vcpu *vcpu, u32 intid)
{
	const struct xk_sgic *s = vcpu->vm->sgic;

	return s && !s->dist_only && intid < 32 && !(READ_ONCE(s->enabled[0]) & BIT(intid));
}

/* Is it the distributor alone that is answered here, the redistributors being XHEE's? */
bool xk_sgic_dist_only(const struct xk_vm *vm)
{
	return vm->sgic && vm->sgic->dist_only;
}

/*
 * Is this guest's interrupt controller to be answered from here, and how much
 * of it?  Called while the VM is being built, before XHEE is told where its
 * own goes, with vm->lock held.  On success vm->xgicd_base and
 * vm->xgicr_base are where XHEE's goes instead: both clear of everything the
 * guest was told of, or, for a guest with several vCPUs, the distributor
 * alone, with the redistributors left where the guest expects them.
 * @firmware says the guest is not a Linux kernel entered directly, which
 * only the way things were before 0.16 goes by (gic_shadow=3).
 */
void xk_sgic_setup(struct xk_vm *vm, bool firmware)
{
	const int asked = READ_ONCE(xk_gic_shadow);
	const int mode = asked >= 0 ? asked : xk_xhee_refuses_zero() ? 1 : 3;
	const u64 span = XHEE_GICR_FRAME_SIZE + XHEE_GICD_SIZE;
	const bool dist_only = mode == 2 || (mode != 3 && vm->nr_vcpus != 1);
	struct xk_sgic *s;
	unsigned int try;
	u64 at;

	if (mode <= 0 || mode > 3 || !vm->stub || !xk_group1)
		return;
	if (mode == 3 && (!firmware || vm->nr_vcpus != 1))
		return;
	/* XHEE wants the redistributors below the distributor.  Just under the stub, or further down. */
	for (try = 0, at = vm->stub_ipa - SZ_256K; try < 16; try++, at -= SZ_256K) {
		if (at > vm->stub_ipa || !IS_ALIGNED(at, SZ_64K))
			break;
		if (xk_gpa_in_ram(vm, at, span))
			continue;
		if (at < vm->gicd_base + XHEE_GICD_SIZE && at + span > vm->gicr_base)
			continue;
		if (vm->power_ipa && at < vm->power_ipa + PAGE_SIZE && at + span > vm->power_ipa)
			continue;
		/* ... and when they stay where the guest has them, that settles how low it may go. */
		if (dist_only && vm->gicr_base + (u64)vm->nr_vcpus * XHEE_GICR_FRAME_SIZE >
				 at + XHEE_GICR_FRAME_SIZE)
			break;
		goto found;
	}
	xk_warn("vm %d: no room for XHEE's interrupt controller away from the guest's; the guest has XHEE's own, as it is\n",
		vm->xhee_id);
	return;
found:
	s = kvzalloc(sizeof(*s), GFP_KERNEL_ACCOUNT);
	if (!s)
		return;
	s->dist_only = dist_only;
	s->gicd = vm->gicd_base;
	s->gicr = vm->gicr_base;
	s->waker = XK_SGIC_WAKER_ASLEEP;
	s->enabled[0] = 0xffff;		/* SGIs: always */
	vm->xgicr_base = dist_only ? vm->gicr_base : at;
	vm->xgicd_base = at + XHEE_GICR_FRAME_SIZE;
	vm->sgic = s;
}

/* What the stub is to write into XHEE's own, for every interrupt: see the top. */
u64 xk_sgic_seed(const struct xk_vm *vm, u64 *own)
{
	u32 steps = READ_ONCE(xk_gic_seed) & 0x1f;

	if (!vm->sgic)
		return 0;
	if (vm->sgic->dist_only) {
		steps &= ~5U;	/* a vCPU's own interrupts are the guest's to set up, each vCPU its own */
		*own = 0;
	} else {
		*own = 0xffff | BIT(XK_VTIMER_INTID) | BIT(XK_PTIMER_INTID);
	}
	return steps | (XK_SGIC_PRIO << 8) | BIT(16);
}

void xk_sgic_free(struct xk_vm *vm)
{
	kvfree(vm->sgic);
	vm->sgic = NULL;
}

void xk_sgic_show(struct seq_file *m, const struct xk_vm *vm)
{
	const struct xk_sgic *s = vm->sgic;

	if (!s)
		return;
	if (s->dist_only)
		seq_printf(m, "  interrupt controller: the distributor's registers are answered here (XHEE's own is at %#llx, every shared interrupt at priority %#x; the redistributors are XHEE's, where the guest has them): %llu reads, %llu writes, %llu of them narrower than a word; %llu interrupts kept back for being disabled, %llu handed on when enabled; distributor %s\n",
			   vm->xgicd_base, XK_SGIC_PRIO, s->stat_reads, s->stat_writes,
			   s->stat_narrow, s->stat_held, s->stat_handed, (s->ctlr & 3) ? "on" : "off");
	else
		seq_printf(m, "  interrupt controller: its registers are answered here (XHEE's own is at %#llx and %#llx, every interrupt at priority %#x): %llu reads, %llu writes, %llu of them narrower than a word; %llu interrupts kept back for being disabled, %llu handed on when enabled; distributor %s\n",
			   vm->xgicd_base, vm->xgicr_base, XK_SGIC_PRIO, s->stat_reads, s->stat_writes,
			   s->stat_narrow, s->stat_held, s->stat_handed, (s->ctlr & 3) ? "on" : "off");
}

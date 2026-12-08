// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: virtual CPUs.
 *
 * A vCPU here is a file descriptor with KVM's vCPU ioctls on one side and one
 * XHEE call on the other: "run this vCPU until something happens".  XHEE owns
 * the guest's register state from the first run onwards and never hands it
 * back, so the register ioctls only matter before that.
 */
#include <linux/anon_inodes.h>
#include <linux/file.h>
#include <linux/mm.h>
#include <linux/nospec.h>
#include <linux/interrupt.h>
#include <linux/moduleparam.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <asm/cpufeature.h>
#include <asm/neon.h>
#include <asm/simd.h>

#include "xk.h"

#define XK_PSCI_VERSION		0x10001		/* what XHEE answers a guest: 1.1 */
#define XK_MPIDR(id)		(BIT_ULL(31) | (id))

#define XK_REG_CORE_OFF(id)	((u32)((id) & 0xffff))
#define XK_FP_FIRST		KVM_REG_ARM_CORE_REG(fp_regs.vregs[0])
#define XK_FP_FPSR		KVM_REG_ARM_CORE_REG(fp_regs.fpsr)
#define XK_FP_FPCR		KVM_REG_ARM_CORE_REG(fp_regs.fpcr)

#define XK_REG_MPIDR		ARM64_SYS_REG(3, 0, 0, 0, 5)

static const u64 xk_extra_regs[] = {
	XK_REG_MPIDR,
	KVM_REG_ARM_PSCI_VERSION,
};

/* ------------------------------------------------------------ registers */

static int xk_one_reg(struct xk_vcpu *vcpu, const struct kvm_one_reg *reg, bool set)
{
	void __user *uaddr = (void __user *)(unsigned long)reg->addr;
	u64 id = reg->id;
	u64 val = 0;
	u32 off;

	if ((id & KVM_REG_ARCH_MASK) != KVM_REG_ARM64)
		return -EINVAL;

	switch (id & KVM_REG_ARM_COPROC_MASK) {
	case KVM_REG_ARM_CORE:
		off = XK_REG_CORE_OFF(id);
		if (off >= XK_FP_FIRST) {
			/* FP/SIMD state starts out zero and cannot be loaded. */
			u8 zero[16] = { };
			u32 size = KVM_REG_SIZE(id);

			if (off > XK_FP_FPCR || size > sizeof(zero))
				return -ENOENT;
			if (set)
				return 0;
			return copy_to_user(uaddr, zero, size) ? -EFAULT : 0;
		}
		if ((id & KVM_REG_SIZE_MASK) != KVM_REG_SIZE_U64 || (off & 1) ||
		    off / 2 >= XK_NR_CORE_REGS)
			return -ENOENT;
		off = array_index_nospec(off / 2, XK_NR_CORE_REGS);
		if (!set)
			return put_user(vcpu->core[off], (u64 __user *)uaddr);
		if (vcpu->vm->realized)
			return -EBUSY;
		if (get_user(val, (u64 __user *)uaddr))
			return -EFAULT;
		vcpu->core[off] = val;
		return 0;

	case KVM_REG_ARM64_SYSREG:
		if (id != XK_REG_MPIDR)
			return -ENOENT;
		/*
		 * XHEE's GIC and PSCI emulation identify a vCPU by Aff0, so
		 * that is what the device tree must carry in "reg".
		 */
		if (set)
			return -EPERM;
		return put_user(XK_MPIDR(vcpu->id), (u64 __user *)uaddr);

	case KVM_REG_ARM_FW:
		if (id != KVM_REG_ARM_PSCI_VERSION)
			return -ENOENT;
		if (!set)
			return put_user((u64)XK_PSCI_VERSION, (u64 __user *)uaddr);
		if (get_user(val, (u64 __user *)uaddr))
			return -EFAULT;
		return val == XK_PSCI_VERSION ? 0 : -EINVAL;
	}
	return -ENOENT;
}

static int xk_get_reg_list(struct xk_vcpu *vcpu, struct kvm_reg_list __user *ulist)
{
	const u64 total = 34 + ARRAY_SIZE(xk_extra_regs);
	u64 __user *ureg = ulist->reg;
	unsigned int i;
	u64 n;

	if (get_user(n, &ulist->n))
		return -EFAULT;
	if (put_user(total, &ulist->n))
		return -EFAULT;
	if (n < total)
		return -E2BIG;

	for (i = 0; i < 34; i++)	/* x0-x30, sp, pc, pstate */
		if (put_user((u64)(KVM_REG_ARM64 | KVM_REG_SIZE_U64 |
				   KVM_REG_ARM_CORE | (i * 2)), ureg++))
			return -EFAULT;
	for (i = 0; i < ARRAY_SIZE(xk_extra_regs); i++)
		if (put_user(xk_extra_regs[i], ureg++))
			return -EFAULT;
	return 0;
}

static int xk_vcpu_init(struct xk_vcpu *vcpu, const struct kvm_vcpu_init *init)
{
	const u32 known = BIT(KVM_ARM_VCPU_POWER_OFF) | BIT(KVM_ARM_VCPU_PSCI_0_2) |
			  BIT(KVM_ARM_VCPU_PTRAUTH_ADDRESS) |
			  BIT(KVM_ARM_VCPU_PTRAUTH_GENERIC) |
			  (xk_gpmu_available() ? BIT(KVM_ARM_VCPU_PMU_V3) : 0);
	unsigned int i;
	int ret;

	if (init->target != KVM_ARM_TARGET_GENERIC_V8)
		return -EINVAL;
	/* No AArch32 EL1, no SVE negotiation, no nested EL2; the PMU only where pmu.c offers it. */
	if (init->features[0] & ~known)
		return -EINVAL;
	for (i = 1; i < ARRAY_SIZE(init->features); i++)
		if (init->features[i])
			return -EINVAL;
	if (vcpu->vm->realized)
		return -EBUSY;	/* XHEE cannot reset a vCPU that has run */

	if (init->features[0] & BIT(KVM_ARM_VCPU_PMU_V3)) {
		ret = xk_gpmu_vcpu_init(vcpu);
		if (ret)
			return ret;
	} else {
		xk_gpmu_vcpu_free(vcpu);
	}
	xk_tpmu_vcpu_reset(vcpu);

	memset(vcpu->core, 0, sizeof(vcpu->core));
	vcpu->pstate = PSR_MODE_EL1h | PSR_D_BIT | PSR_A_BIT | PSR_I_BIT | PSR_F_BIT;
	vcpu->power_off = init->features[0] & BIT(KVM_ARM_VCPU_POWER_OFF);
	/* XHEE only ever starts vCPU 0 by itself. */
	if (vcpu->id == 0 && vcpu->power_off)
		return -EINVAL;
	if (vcpu->id != 0 && !vcpu->power_off) {
		xk_warn("vCPU %d: only vCPU 0 can start powered on; treating as off\n",
			vcpu->id);
		vcpu->power_off = true;
	}
	vcpu->inited = true;
	return 0;
}

/* ------------------------------------------------------------------ run */

void xk_vcpu_kick(struct xk_vcpu *vcpu)
{
	struct task_struct *t;

	rcu_read_lock();
	t = rcu_dereference(vcpu->task);
	if (t)
		kick_process(t);
	rcu_read_unlock();
}

/* Something VM-wide changed: get every vCPU out of the guest or out of bed. */
void xk_vm_kick_all(struct xk_vm *vm)
{
	unsigned int i;

	for (i = 0; i < XK_MAX_VCPUS; i++) {
		struct xk_vcpu *v = READ_ONCE(vm->vcpus[i]);

		if (!v)
			continue;
		wake_up_interruptible(&v->wq);
		xk_vcpu_kick(v);
	}
}

/* Sleep until a signal arrives.  A stopped vCPU has nothing else to wait for. */
static int xk_vcpu_park(struct xk_vcpu *vcpu)
{
	set_current_state(TASK_INTERRUPTIBLE);
	if (!signal_pending(current) && !xk_immediate_exit(vcpu->run))
		schedule();
	__set_current_state(TASK_RUNNING);
	return -EINTR;
}

/* XHEE writes the value back into the guest register when the vCPU resumes. */
static void xk_complete_mmio_read(struct xk_vcpu *vcpu)
{
	struct xhee_run *x = vcpu->xrun;
	u64 val = 0;

	memcpy(&val, vcpu->run->mmio.data, min_t(u32, vcpu->mmio_len, 8));
	/*
	 * XHEE copies mmio.len bytes into the register and leaves the rest,
	 * where the architecture zero-extends.  Hand it all eight.  A load
	 * into the zero register must store zero: XHEE keeps a slot for
	 * "x31" that it also reads for stores from the zero register.
	 */
	if (x->mmio.reg >= 31)
		val = 0;
	x->mmio.data = val;
	x->mmio.len = 8;
	vcpu->mmio_read_pending = false;
}

static void xk_report_system_event(struct xk_vcpu *vcpu, u32 type)
{
	struct kvm_run *run = vcpu->run;

	run->exit_reason = KVM_EXIT_SYSTEM_EVENT;
	memset(&run->system_event, 0, sizeof(run->system_event));
	run->system_event.type = type;
	run->system_event.ndata = 1;
}

/* The guest has switched itself off or asked to be restarted. */
static void xk_guest_ended(struct xk_vcpu *vcpu, u32 type, const char *how)
{
	struct xk_vm *vm = vcpu->vm;

	xk_info("vm %d: guest asked for %s%s\n", vm->xhee_id,
		type == KVM_SYSTEM_EVENT_RESET ? "reset" : "power off", how);
	vm->dead_event = type;
	WRITE_ONCE(vm->dead, true);
	xk_vm_kick_all(vm);
	xk_report_system_event(vcpu, type);
}

/*
 * An access to the power register (fdt.h).  Returns the KVM system event it
 * asks for, or 0 once an access that asks for nothing has been dealt with.
 */
static u32 xk_power_access(struct xk_vcpu *vcpu)
{
	struct xhee_run *x = vcpu->xrun;
	u64 reg = x->mmio.addr - vcpu->vm->power_ipa;
	u8 val = x->mmio.data;

	if (!x->mmio.is_write) {
		x->mmio.data = 0;	/* nothing reads back; see xk_complete_mmio_read() */
		x->mmio.len = 8;
		return 0;
	}
	if (reg == XK_POWER_OFF_REG && (val & XK_POWER_OFF_VALUE))
		return KVM_SYSTEM_EVENT_SHUTDOWN;
	if (reg == XK_POWER_RESET_REG && val == XK_POWER_RESET_VALUE)
		return KVM_SYSTEM_EVENT_RESET;
	return 0;
}

static int xk_fail_entry(struct xk_vcpu *vcpu, u64 code, const char *what)
{
	struct xk_vm *vm = vcpu->vm;
	struct kvm_run *run = vcpu->run;

	xk_err("vm %d vcpu %d: %s (%#llx); the VM is lost\n", vm->xhee_id,
	       vcpu->id, what, code);
	xk_hyplog_tail("run failure");
	vm->failed = true;
	xk_vm_kick_all(vm);

	run->exit_reason = KVM_EXIT_FAIL_ENTRY;
	run->fail_entry.hardware_entry_failure_reason = code;
	run->fail_entry.cpu = raw_smp_processor_id();
	return 0;
}

/*
 * One trip into the guest.  Returns 0 with *reason set, -EAGAIN to simply try
 * again, or -EXDEV if the thread sits on a CPU guests may not use.
 */
/*
 * A trip on the CPU that kicks is ended by every tick, whichever core the tick
 * is for.  The interrupt has to be taken out here, but the trip need not be
 * over: if nothing has come for this vCPU and its own time has not, it goes
 * straight back in for the rest.  What the parts came to is added up, with
 * their number, so that the trip is judged as the one trip it was meant to be
 * (idle.c).  Without this a vCPU there had its
 * core 18 to 40 microseconds at a time, was never found idle, and was woken
 * late: a twentieth of what the same kind of core did next to it, on work that
 * sleeps and wakes.
 */
bool xk_carry = true;
module_param_named(carry, xk_carry, bool, 0644);
MODULE_PARM_DESC(carry, "On the CPU that kicks, go on with a trip that a tick meant for another core has cut short (default on)");

#define XK_CARRY_MIN_US		15	/* less of a trip than this is not gone back in for */
#define XK_CARRY_PARTS		16	/* nor is a trip made in more parts than this */

static bool xk_trip_goes_on(struct xk_vcpu *vcpu, u64 own_end, unsigned int parts)
{
	struct xk_vm *vm = vcpu->vm;

	if (!READ_ONCE(xk_carry) || parts >= XK_CARRY_PARTS ||
	    (raw_smp_processor_id() != xk_kick_cpu && !xk_tick_roams()) ||
	    vcpu->xrun->exit_reason != XHEE_EXIT_INTR)
		return false;
	/* Its own time has come, or as good as. */
	if ((s64)(own_end - read_sysreg(cntvct_el0)) < (s64)xk_us_to_ticks(XK_CARRY_MIN_US))
		return false;
	/* Android wants the core, or the VMM its thread. */
	if (need_resched() || signal_pending(current) ||
	    xk_immediate_exit(vcpu->run) || READ_ONCE(vm->dead) || READ_ONCE(vm->failed))
		return false;
	/* ... or has softirqs waiting that only the end of the trip lets run (compat.h). */
	if (xk_fp_holds_softirqs() && local_softirq_pending())
		return false;
	/* Something has come for it: an interrupt queued, or a sibling that may have sent one. */
	return atomic_read(&vcpu->irq_gen) == vcpu->irq_gen_seen &&
	       (u64)atomic64_read(&vm->event_seq) == vcpu->seen_event;
}

static void xk_slice_add(struct xk_slice *sum, const struct xk_slice *s, bool first)
{
	sum->ticks += s->ticks;
	sum->active += s->active;
	sum->insns += s->insns;
	sum->traps_ok = (first || sum->traps_ok) && s->traps_ok;
	sum->below_ok = (first || sum->below_ok) && s->below_ok;
	if (s->traps_ok)
		sum->traps = min_t(u64, (u64)sum->traps + s->traps, U32_MAX - 1);
	if (s->below_ok)
		sum->below += s->below;
}

static int xk_enter_guest(struct xk_vcpu *vcpu, u32 *reason, long *status)
{
	struct xk_vm *vm = vcpu->vm;
	struct xk_slice sum = { 0 };	/* what the parts of the trip have come to */
	struct xk_amu_sample before;
	struct xk_host_timer ht;
	unsigned int parts = 0;		/* times it has gone back in */
	u64 own_end = 0, own_leash = 0;
	bool own_timed = false, mended;
	unsigned long flags;
	int ret;

	xk_fp_begin(&vcpu->kfp);
	vcpu->log_mark = xk_hyplog_mark();
	vcpu->log_cpu = raw_smp_processor_id();
again:
	local_irq_save(flags);

	ret = xk_timer_enter(vcpu, &ht);
	if (ret) {
		local_irq_restore(flags);
		if (parts)
			goto made;	/* as far as it got, the trip has been made */
		xk_fp_end(&vcpu->kfp);
		return ret;
	}
	if (vcpu->sve_preds)
		xk_sve_load_preds(vcpu->sve_preds);

	vcpu->xrun->exit_reason = 0;
	if (xk_amu_ok) {
		/* A guest that has the performance monitors has ours too, for the trip. */
		before.pmu_ok = !vcpu->gpmu && xk_pmu_read(before.pmu);
		xk_amu_read(&before);
	}
	/* ... and so has one that was given none and uses them all (pmu.c). */
	if (vcpu->gpmu)
		xk_gpmu_load(vcpu);
	else if (!xk_tpmu_load(vcpu) && xk_amu_ok)
		before.pmu_ok = false;
	*status = xk_hvc(XHEE_VCPU_RUN, vm->xhee_id, vcpu->id, 0, 0, NULL);
	if (vcpu->gpmu)
		xk_gpmu_save(vcpu);
	else if (xk_tpmu_save(vcpu) && xk_amu_ok)
		before.pmu_ok = false;	/* it had its hands on ours during this one */
	if (xk_amu_ok)
		xk_amu_slice(vcpu, &before);

	if (vcpu->sve_preds)
		xk_sve_save_preds(vcpu->sve_preds);
	xk_timer_leave(vcpu, &ht);
	/* Did the core come back able to hear?  (gic.c) */
	mended = xk_gic_after_trip(vcpu->trip_left > vcpu->trip_end ?
			div64_u64(xk_ticks_to_ns(vcpu->trip_left - vcpu->trip_end), NSEC_PER_USEC) : 0);

	local_irq_restore(flags);	/* whatever ended it is taken here */

	vcpu->stat_runs++;
	if (xk_amu_ok)
		xk_slice_add(&sum, &vcpu->slice, !parts);
	if (!parts) {
		own_end = vcpu->trip_end;
		own_leash = vcpu->leash;
		own_timed = vcpu->trip_timed;
	}
	if (!mended && xk_trip_goes_on(vcpu, own_end, parts)) {
		parts++;
		/* The rest of it.  xk_trip_deadline() takes off what a kick takes, as it did the first time. */
		xk_tick_soon(vcpu, own_end - read_sysreg(cntvct_el0) + vcpu->kick_takes);
		goto again;
	}
made:
	if (parts) {
		vcpu->stat_carried += parts;
		if (xk_amu_ok) {
			/* One trip, made in this many entries: idle.c measures it by that. */
			sum.parts = parts + 1;
			vcpu->slice = sum;
		}
		vcpu->trip_end = own_end;
		vcpu->leash = own_leash;
		vcpu->trip_timed = own_timed;
	}
	xk_fp_end(&vcpu->kfp);

	*reason = vcpu->xrun->exit_reason;
	return 0;
}

static int xk_vcpu_run(struct xk_vcpu *vcpu)
{
	struct xk_vm *vm = vcpu->vm;
	struct kvm_run *run = vcpu->run;
	struct xhee_run *x = vcpu->xrun;
	unsigned int misplaced = 0;
	u64 waiting_since = 0;
	unsigned int again = 0;		/* trips in a row that Android's interrupts came before */
	bool ticking = false;
	int ret;

	if (!vcpu->inited)
		return -ENOEXEC;
	if (vcpu->gpmu && !vcpu->gpmu->created)
		return -EINVAL;		/* as KVM: asked for, never set up */
	if (xk_immediate_exit(run))
		goto interrupted;

	if (!READ_ONCE(vm->realized)) {
		ret = xk_vm_realize(vm);
		if (ret)
			return ret;
	}

	/* A secondary sleeps here until a sibling asks XHEE to turn it on. */
	if (vcpu->power_off && !READ_ONCE(vcpu->psci_on)) {
		ret = wait_event_interruptible(vcpu->wq,
				READ_ONCE(vcpu->psci_on) || READ_ONCE(vm->dead) ||
				READ_ONCE(vm->failed) ||
				xk_immediate_exit(run));
		if (ret || xk_immediate_exit(run))
			goto interrupted;
	}

	if (vcpu->mmio_read_pending)
		xk_complete_mmio_read(vcpu);

	ret = xk_vcpu_place(vcpu, false);
	if (ret)
		return ret;
	ret = xk_tick_get();
	if (ret)
		return ret;
	ticking = true;
	rcu_assign_pointer(vcpu->task, current);

	for (;;) {
		long status = 0;
		u32 reason = 0;
		bool sleepy;

		if (signal_pending(current) || xk_immediate_exit(run)) {
			run->exit_reason = KVM_EXIT_INTR;
			ret = -EINTR;
			break;
		}
		if (READ_ONCE(vm->failed)) {
			ret = -EIO;
			break;
		}
		if (READ_ONCE(vm->dead)) {
			/* Powered off or reset by another vCPU: nothing left to run. */
			RCU_INIT_POINTER(vcpu->task, NULL);
			xk_tick_put();
			ret = xk_vcpu_park(vcpu);
			run->exit_reason = KVM_EXIT_INTR;
			return ret;
		}
		cond_resched();

		{
			const u64 fired = vcpu->stat_vtimer + vcpu->stat_ptimer;

			xk_timer_check(vcpu);
			vcpu->trip_timer = vcpu->stat_vtimer + vcpu->stat_ptimer != fired;
		}

		/* What this trip starts from, for xk_idle_enter() to size it by
		 * and for xk_idle_account() to judge it by afterwards. */
		{
			u64 seq = atomic64_read(&vm->event_seq);

			vcpu->trip_news = seq != vcpu->seen_event;
			vcpu->seen_event = seq;
		}
		ret = atomic_read(&vcpu->irq_gen);
		vcpu->trip_queued = ret != vcpu->irq_gen_seen;
		vcpu->irq_gen_seen = ret;
		xk_idle_enter(vcpu);

		ret = xk_enter_guest(vcpu, &reason, &status);
		if (ret == -EAGAIN) {
			/*
			 * Android has an interrupt to take on this core first, and
			 * takes it the moment interrupts are on, which they are
			 * here.  Once or twice round, with other work or a sleep in
			 * between, is the ordinary case.  Thousands of times in a
			 * row with nothing taken is a core that has stopped hearing
			 * (gic.c), and going round here for ever would only keep it
			 * from everything else as well.
			 */
			const u64 now = read_sysreg(cntvct_el0);

			if (!again++) {
				waiting_since = now;
			} else if (again > 2000 && now - waiting_since > xk_us_to_ticks(5000)) {
				if (xk_gic_unstick()) {
					again = 0;
				} else if (again > 200000 && now - waiting_since > xk_us_to_ticks(200000)) {
					xk_err("cpu %d takes no interrupts and vCPU thread %d cannot go on there\n",
					       raw_smp_processor_id(), task_pid_nr(current));
					ret = -EIO;
					break;
				}
			}
			cpu_relax();
			continue;
		}
		again = 0;
		waiting_since = 0;
		if (ret == -EXDEV) {
			ret = xk_vcpu_place(vcpu, true);
			if (!ret && ++misplaced > 1000)
				ret = -EBUSY;
			if (ret) {
				xk_err("vCPU thread %d will not stay on a CPU its guest can run on\n",
				       task_pid_nr(current));
				break;
			}
			cond_resched();
			continue;
		}
		vcpu->started = true;
		sleepy = xk_idle_account(vcpu, reason);

		switch (reason) {
		case XHEE_EXIT_INTR:
			vcpu->stat_intr++;
			if (sleepy) {
				ret = xk_idle_sleep(vcpu, &ticking);
				if (ret)
					goto out;
			}
			continue;

		case XHEE_EXIT_MMIO: {
			u64 len = x->mmio.len;

			if (len != 1 && len != 2 && len != 4 && len != 8) {
				ret = xk_fail_entry(vcpu, len, "MMIO exit with a bad length");
				goto out;
			}
			atomic64_inc(&vm->activity);
			vcpu->stat_mmio++;
			if (xk_sgic_access(vcpu))
				continue;
			if (vm->power_ipa &&
			    x->mmio.addr - vm->power_ipa < XK_POWER_SIZE) {
				u32 type = xk_power_access(vcpu);

				if (!type)
					continue;
				xk_guest_ended(vcpu, type, " through the power register");
				ret = 0;
				goto out;
			}
			if (x->mmio.is_write &&
			    xk_ioeventfd_signal(vm, x->mmio.addr, len, x->mmio.data)) {
				vcpu->stat_ioevent++;
				continue;
			}
			run->exit_reason = KVM_EXIT_MMIO;
			run->mmio.phys_addr = x->mmio.addr;
			run->mmio.len = len;
			run->mmio.is_write = !!x->mmio.is_write;
			memset(run->mmio.data, 0, sizeof(run->mmio.data));
			if (x->mmio.is_write) {
				memcpy(run->mmio.data, &x->mmio.data, len);
			} else {
				vcpu->mmio_read_pending = true;
				vcpu->mmio_len = len;
			}
			ret = 0;
			goto out;
		}

		case XHEE_EXIT_CPU_ON: {
			u64 target = x->hcall.args[1];

			if (target < XK_MAX_VCPUS && vm->vcpus[target]) {
				struct xk_vcpu *t = vm->vcpus[target];

				xk_dbg(1, "vm %d: vCPU %d turns vCPU %llu on\n",
				       vm->xhee_id, vcpu->id, target);
				WRITE_ONCE(vm->ppi_unsettled_until, jiffies + 2 * HZ);
				WRITE_ONCE(t->psci_on, true);
				wake_up_interruptible(&t->wq);
			} else {
				xk_warn("vm %d: CPU_ON for vCPU %llu, which does not exist\n",
					vm->xhee_id, target);
			}
			continue;
		}

		case XHEE_EXIT_MEM_RELINQUISH:
			/* The guest gave a page back.  It stays pinned; nothing to do. */
			continue;

		case XHEE_EXIT_SYSTEM_EVENT: {
			u32 type = x->system.type == XHEE_SYSTEM_EVENT_RESET ?
				   KVM_SYSTEM_EVENT_RESET : KVM_SYSTEM_EVENT_SHUTDOWN;

			xk_guest_ended(vcpu, type, "");
			ret = 0;
			goto out;
		}

		case XHEE_EXIT_VM_STOPPED:
			WRITE_ONCE(vm->dead, true);
			continue;

		case 0:
			/* XHEE came back without running the vCPU and said why
			 * only in its own log. */
			ret = xk_fail_entry(vcpu, (u64)status,
					    vcpu->stat_runs > 1 ?
					    "XHEE returned without an exit reason" :
					    "XHEE refused to start the vCPU");
			goto out;

		default:
			ret = xk_fail_entry(vcpu, reason, "unknown exit reason");
			goto out;
		}
	}
out:
	RCU_INIT_POINTER(vcpu->task, NULL);
	if (ticking)
		xk_tick_put();
	return ret;

interrupted:
	run->exit_reason = KVM_EXIT_INTR;
	return -EINTR;
}

/* ------------------------------------------------------------- file ops */

static long xk_vcpu_ioctl(struct file *file, unsigned int ioctl, unsigned long arg)
{
	struct xk_vcpu *vcpu = file->private_data;
	void __user *argp = (void __user *)arg;
	long ret;

	if (vcpu->vm->mm != current->mm) {
		xk_dbg(2, "vcpu %d: ioctl %#x from a foreign address space\n",
		       vcpu->id, ioctl);
		return -EIO;
	}

	/* Everything on a vCPU is serialised, as in KVM. */
	if (mutex_lock_killable(&vcpu->mutex))
		return -EINTR;

	switch (ioctl) {
	case KVM_RUN:
		ret = arg ? -EINVAL : xk_vcpu_run(vcpu);
		break;

	case KVM_ARM_VCPU_INIT: {
		struct kvm_vcpu_init init;

		ret = -EFAULT;
		if (!copy_from_user(&init, argp, sizeof(init)))
			ret = xk_vcpu_init(vcpu, &init);
		break;
	}
	case KVM_GET_ONE_REG:
	case KVM_SET_ONE_REG: {
		struct kvm_one_reg reg;

		ret = -ENOEXEC;
		if (!vcpu->inited)
			break;
		ret = -EFAULT;
		if (!copy_from_user(&reg, argp, sizeof(reg)))
			ret = xk_one_reg(vcpu, &reg, ioctl == KVM_SET_ONE_REG);
		break;
	}
	case KVM_GET_REG_LIST:
		ret = vcpu->inited ? xk_get_reg_list(vcpu, argp) : -ENOEXEC;
		break;

	case KVM_GET_MP_STATE: {
		struct kvm_mp_state mp = {
			.mp_state = (vcpu->power_off && !vcpu->psci_on) ||
				    vcpu->vm->dead ?
				    KVM_MP_STATE_STOPPED : KVM_MP_STATE_RUNNABLE,
		};

		ret = copy_to_user(argp, &mp, sizeof(mp)) ? -EFAULT : 0;
		break;
	}
	case KVM_SET_MP_STATE: {
		struct kvm_mp_state mp;

		ret = -EFAULT;
		if (copy_from_user(&mp, argp, sizeof(mp)))
			break;
		ret = -EBUSY;
		if (vcpu->vm->realized)
			break;
		ret = 0;
		if (mp.mp_state == KVM_MP_STATE_STOPPED && vcpu->id != 0)
			vcpu->power_off = true;
		else if (mp.mp_state != KVM_MP_STATE_RUNNABLE || vcpu->id != 0)
			ret = -EINVAL;	/* only PSCI CPU_ON starts a secondary */
		break;
	}
	case KVM_HAS_DEVICE_ATTR:
	case KVM_SET_DEVICE_ATTR:
	case KVM_GET_DEVICE_ATTR: {
		struct kvm_device_attr attr;

		ret = -EFAULT;
		if (copy_from_user(&attr, argp, sizeof(attr)))
			break;
		ret = xk_gpmu_attr(vcpu, ioctl, &attr);
		break;
	}
	case KVM_ARM_VCPU_FINALIZE:
	case KVM_SET_GUEST_DEBUG:
		ret = -EINVAL;
		break;
	default:
		ret = -ENOTTY;
	}

	mutex_unlock(&vcpu->mutex);
	if (ret < 0 && ret != -EINTR)
		xk_dbg(2, "vcpu %d: ioctl %#x -> %ld\n", vcpu->id, ioctl, ret);
	return ret;
}

static int xk_vcpu_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct xk_vcpu *vcpu = file->private_data;

	if (vma->vm_pgoff || vma->vm_end - vma->vm_start != PAGE_SIZE)
		return -EINVAL;
	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
	return vm_insert_page(vma, vma->vm_start, vcpu->run_page);
}

static int xk_vcpu_release(struct inode *inode, struct file *file)
{
	struct xk_vcpu *vcpu = file->private_data;

	xk_vm_put(vcpu->vm);
	return 0;
}

static const struct file_operations xk_vcpu_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= xk_vcpu_ioctl,
	.compat_ioctl	= xk_vcpu_ioctl,
	.mmap		= xk_vcpu_mmap,
	.release	= xk_vcpu_release,
	.llseek		= noop_llseek,
};

void xk_vcpu_free(struct xk_vcpu *vcpu)
{
	if (!vcpu)
		return;
	xk_vcpu_unhome(vcpu);
	if (vcpu->run_page)
		__free_page(vcpu->run_page);
	if (vcpu->xrun_page)
		__free_page(vcpu->xrun_page);
	kfree(vcpu->sve_preds);
	xk_gpmu_vcpu_free(vcpu);
	xk_tpmu_vcpu_free(vcpu);
	kfree(vcpu);
}

/* Caller holds vm->lock. */
int xk_create_vcpu(struct xk_vm *vm, unsigned long id)
{
	struct xk_vcpu *vcpu;
	int fd;

	if (id >= XK_MAX_VCPUS) {
		pr_info_ratelimited(XK_TAG "vCPU %lu was asked for: XHEE has room for %d in a VM\n",
				    id, XK_MAX_VCPUS);
		return -EINVAL;
	}
	if (vm->realized)
		return -EBUSY;
	if (vm->vcpus[id])
		return -EEXIST;

	vcpu = kzalloc(sizeof(*vcpu), GFP_KERNEL_ACCOUNT);
	if (!vcpu)
		return -ENOMEM;
	vcpu->vm = vm;
	vcpu->id = id;
	vcpu->home_cpu = -1;
	mutex_init(&vcpu->mutex);
	init_waitqueue_head(&vcpu->wq);

	vcpu->run_page = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);
	vcpu->xrun_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (system_supports_sve())
		vcpu->sve_preds = kzalloc(XK_SVE_PREDS_BYTES, GFP_KERNEL_ACCOUNT);
	if (!vcpu->run_page || !vcpu->xrun_page ||
	    (system_supports_sve() && !vcpu->sve_preds) || xk_tpmu_vcpu_alloc(vcpu)) {
		xk_vcpu_free(vcpu);
		return -ENOMEM;
	}
	vcpu->run = page_address(vcpu->run_page);
	vcpu->xrun = page_address(vcpu->xrun_page);

	xk_vm_get(vm);
	fd = anon_inode_getfd("xhee-kvm-vcpu", &xk_vcpu_fops, vcpu, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		xk_vm_put(vm);
		xk_vcpu_free(vcpu);
		return fd;
	}
	/* The fd is live from here on; the vCPU itself is freed with the VM. */
	vm->vcpus[id] = vcpu;
	if (id + 1 > vm->nr_vcpus)
		vm->nr_vcpus = id + 1;
	return fd;
}

// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: which core a vCPU runs on.
 *
 * Three facts decide it.
 *
 * A core that runs a guest has lent its timer to the guest (timer.c), so one
 * CPU kicks the others out of their guests in time.  Where it has to keep its
 * own timer for that, that CPU never runs a guest; where a spare timer of the
 * SoC's does the timekeeping (hwtick.c), it runs guests like the rest.
 *
 * XHEE shows a guest the core as it is: the identification registers read as
 * the hardware's.  A phone has several kinds of core, and a guest learns what
 * each of its CPUs is once, when it brings that CPU up.  So a vCPU stays on
 * the kind of core it started on.
 *
 * A trip into the guest cannot be preempted: interrupts are off from the way
 * in to the way out.  Two vCPU threads on one core therefore take turns a
 * whole slice at a time, and the one with work to do waits for the one that is
 * only sitting in its guest's WFI.  The scheduler cannot know that, and it
 * packs these threads together exactly when it hurts, because a thread that
 * sleeps through its guest's idle time (idle.c) looks like a light one.  So
 * every vCPU thread is given one core, and vCPUs share a core only when there
 * are more of them than cores to choose from.
 *
 * Who chooses.  A VMM that has confined a vCPU thread to some CPUs has made a
 * placement of its own -- crosvm's --cpu-affinity, which is what DroidVM's CPU
 * pinning becomes -- and it may have told the guest: the capacity and the
 * frequencies of that CPU in the guest's device tree are those of the cores it
 * named.  Such a thread gets a core out of its own set.  A thread that is free
 * to run anywhere gets one from the pool: the most numerous kind of core, so
 * that a guest nobody described its CPUs to sees CPUs that are alike.  Only
 * when every core of the pool has a vCPU does one go to a core of another
 * kind, and then only to a kind whose feature registers read exactly as the
 * pool's do: a guest that was told nothing must not find one of its CPUs
 * lacking what the others have.  After that, vCPUs double up on the pool,
 * slowest core first, which is where the first vCPUs of a guest are not.
 *
 * A placement the VMM made and could not carry out.  Android keeps the threads
 * of the app in front off the two small cores of this phone: its "top-app"
 * cpuset is CPUs 2-9, and crosvm is started from in there.  The kernel then
 * refuses to confine a thread to CPU 0 or 1, crosvm says so in its log and
 * goes on, and the vCPU's thread is left with all eight other cores -- it
 * looks free, and would be given a core of the pool, on top of the vCPU that
 * was really meant to have it.  But the VMM had already told the guest what
 * it meant: a tree that describes the CPUs after the host's gives each the
 * capacity of the core it is to run on.  So a vCPU whose thread may use no
 * core of the capacity its guest was told of, while guests can use cores that
 * have it, is put on one of those, as if the VMM had named them.  That is
 * outside the thread's cpuset, which is a rule about which threads of Android
 * get the fast cores and nothing a vCPU of ten should be bound by; the
 * parameter beyond_cpuset=0 keeps to it all the same.
 */
#include <linux/arch_topology.h>
#include <linux/cpu.h>
#include <linux/cpumask.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/smp.h>
#include <asm/cputype.h>
#include <asm/sysreg.h>

#include "xk.h"

int xk_kick_cpu;
module_param_named(kick_cpu, xk_kick_cpu, int, 0444);
MODULE_PARM_DESC(kick_cpu, "CPU that carries the guest tick and runs no guest");

static bool xk_kick_cpu_guests = true;
module_param_named(kick_cpu_guests, xk_kick_cpu_guests, bool, 0444);
MODULE_PARM_DESC(kick_cpu_guests, "Let kick_cpu run guests too (default; it does so only with the SoC's spare timers behind it, and is the last core a vCPU is given)");

static char *xk_guest_cpus_str;
module_param_named(guest_cpus, xk_guest_cpus_str, charp, 0444);
MODULE_PARM_DESC(guest_cpus, "CPUs a guest may run on (default: all but kick_cpu)");

static char *xk_pool_cpus_str;
module_param_named(pool_cpus, xk_pool_cpus_str, charp, 0444);
MODULE_PARM_DESC(pool_cpus, "CPUs for vCPUs their VMM has not placed (default: the most numerous kind of core)");

static bool xk_spread = true;
module_param_named(spread, xk_spread, bool, 0644);
MODULE_PARM_DESC(spread, "Give every vCPU thread one core of its own while there are enough");

static bool xk_beyond_cpuset = true;
module_param_named(beyond_cpuset, xk_beyond_cpuset, bool, 0644);
MODULE_PARM_DESC(beyond_cpuset, "Put a vCPU its VMM could not pin on a core of the capacity its guest was told of, even one outside the thread's cpuset (default on)");

struct cpumask xk_guest_cpus;
struct cpumask xk_pool_cpus;
DEFINE_PER_CPU(u32, xk_cpu_kind);	/* MIDR_EL1 */
static DEFINE_PER_CPU(bool, xk_cpu_alike);	/* same features as the pool's cores */

static DEFINE_MUTEX(xk_home_lock);
static DEFINE_PER_CPU(unsigned int, xk_home_users);

struct xk_cpu_id {
	u64 midr;
	u64 ctr;
	u64 pfr0, pfr1, isar0, isar1, isar2, mmfr0, mmfr1, mmfr2, zfr0, dfr0;
};

static void xk_read_cpu_id(void *arg)
{
	struct xk_cpu_id *id = arg;

	id->midr = read_cpuid_id();
	id->ctr = read_sysreg(ctr_el0);
	id->pfr0 = read_sysreg(id_aa64pfr0_el1);
	id->pfr1 = read_sysreg(id_aa64pfr1_el1);
	id->isar0 = read_sysreg(id_aa64isar0_el1);
	id->isar1 = read_sysreg(id_aa64isar1_el1);
	id->isar2 = read_sysreg_s(SYS_ID_AA64ISAR2_EL1);
	id->mmfr0 = read_sysreg(id_aa64mmfr0_el1);
	id->mmfr1 = read_sysreg(id_aa64mmfr1_el1);
	id->mmfr2 = read_sysreg(id_aa64mmfr2_el1);
	id->zfr0 = read_sysreg_s(SYS_ID_AA64ZFR0_EL1);
	id->dfr0 = read_sysreg(id_aa64dfr0_el1);
}

/* What a guest can find out about a core, MIDR aside. */
static bool xk_same_features(const struct xk_cpu_id *a, const struct xk_cpu_id *b)
{
	return a->pfr0 == b->pfr0 && a->pfr1 == b->pfr1 && a->isar0 == b->isar0 &&
	       a->isar1 == b->isar1 && a->isar2 == b->isar2 && a->mmfr0 == b->mmfr0 &&
	       a->mmfr1 == b->mmfr1 && a->mmfr2 == b->mmfr2 && a->zfr0 == b->zfr0 &&
	       a->dfr0 == b->dfr0 && a->ctr == b->ctr;
}

/* Cores of @set that are of @kind and online.  @out may be @set itself. */
static void xk_kind_mask(struct cpumask *out, const struct cpumask *set, u32 kind)
{
	int cpu;

	cpumask_and(out, set, cpu_online_mask);
	for_each_cpu(cpu, out)
		if (per_cpu(xk_cpu_kind, cpu) != kind)
			cpumask_clear_cpu(cpu, out);
}

/*
 * Of the kinds of core in @set, the one there are most of; of two as numerous,
 * the slower, which is what a VMM that named both has to assume it will get.
 */
static u32 xk_pick_kind(const struct cpumask *set)
{
	unsigned long best_cap = 0;
	unsigned int best_n = 0;
	u32 best = 0;
	int cpu, other;

	for_each_cpu(cpu, set) {
		u32 kind = per_cpu(xk_cpu_kind, cpu);
		unsigned long cap = ULONG_MAX;
		unsigned int n = 0;

		for_each_cpu(other, set) {
			if (per_cpu(xk_cpu_kind, other) != kind)
				continue;
			n++;
			cap = min(cap, topology_get_cpu_scale(other));
		}
		if (n > best_n || (n == best_n && cap < best_cap)) {
			best = kind;
			best_n = n;
			best_cap = cap;
		}
	}
	return best;
}

/*
 * The core of @set with the fewest vCPUs on it; on a tie the faster one, or
 * with @slow the slower.  -1 when @set has no core that is online.  Caller
 * holds xk_home_lock.
 *
 * @kick says what the CPU that kicks is to this vCPU when it is as free as
 * another: -1 the last choice, 1 the first, 0 nothing.  A guest's devices all
 * interrupt its first vCPU, and each of those interrupts has XHEE handle one
 * of its own afterwards; the CPU that kicks is taken out of its guest more
 * often than any other.  The two together are what leaves an interrupt taken
 * and unfinished most often (gic.c), so the first vCPU is kept off that CPU,
 * and where the cores to choose from are alike another vCPU takes it instead.
 */
static int xk_least_used(const struct cpumask *set, unsigned int *users_out, bool slow, int kick)
{
	unsigned long best_cap = 0;
	unsigned int best_users = UINT_MAX;
	int cpu, best = -1, best_pref = 0;

	for_each_cpu_and(cpu, set, cpu_online_mask) {
		unsigned int users = per_cpu(xk_home_users, cpu);
		unsigned long cap = topology_get_cpu_scale(cpu);
		int pref = cpu == xk_kick_cpu ? kick : 0;

		if (users < best_users ||
		    (users == best_users && (pref > best_pref ||
		     (pref == best_pref && (slow ? cap < best_cap : cap > best_cap))))) {
			best = cpu;
			best_users = users;
			best_cap = cap;
			best_pref = pref;
		}
	}
	if (users_out)
		*users_out = best_users;
	return best;
}

/*
 * A core outside the pool for a vCPU the pool has no free core for: one that
 * no vCPU is on, that the thread may use, and that a guest cannot tell from
 * the pool's by its features.  The fastest such core, or -1.  Caller holds
 * xk_home_lock.
 */
static int xk_spill_core(const struct cpumask *allowed)
{
	unsigned long best_cap = 0;
	int cpu, best = -1;

	for_each_cpu_and(cpu, allowed, cpu_online_mask) {
		unsigned long cap = topology_get_cpu_scale(cpu);

		if (cpumask_test_cpu(cpu, &xk_pool_cpus) || per_cpu(xk_home_users, cpu) ||
		    !per_cpu(xk_cpu_alike, cpu))
			continue;
		if (best < 0 || cap > best_cap) {
			best = cpu;
			best_cap = cap;
		}
	}
	return best;
}

/*
 * What the guest's device tree says of its CPUs, from boot.c.  Kept only if it
 * tells them apart: a tree that gives every CPU the same capacity says nothing
 * about where each of them belongs.
 */
void xk_cpus_told(struct xk_vm *vm, const u32 *capacity, unsigned int n)
{
	unsigned int i, nr = min3(vm->nr_vcpus, n, (unsigned int)XK_MAX_VCPUS);
	bool apart = false;
	u32 first = 0;

	for (i = 0; i < nr; i++) {
		if (!capacity[i])
			continue;
		if (!first)
			first = capacity[i];
		else if (capacity[i] != first)
			apart = true;
	}
	for (i = 0; i < XK_MAX_VCPUS; i++)
		WRITE_ONCE(vm->cpu_told[i], apart && i < nr ? capacity[i] : 0);
}

/*
 * The cores this vCPU's guest was told of, where its thread cannot have one
 * (see the top).  @set is the guest CPUs the thread may use; if none of them
 * has the capacity the tree gives this CPU and other guest CPUs have, @set
 * becomes those and the answer is true.
 */
static bool xk_told_cores(const struct xk_vcpu *vcpu, struct cpumask *set)
{
	u32 told = vcpu->id < XK_MAX_VCPUS ? READ_ONCE(vcpu->vm->cpu_told[vcpu->id]) : 0;
	bool any = false;
	int cpu;

	if (!told || !READ_ONCE(xk_beyond_cpuset))
		return false;
	for_each_cpu_and(cpu, set, cpu_online_mask)
		if (topology_get_cpu_scale(cpu) == told)
			return false;	/* it can have what was promised where it is */
	for_each_cpu_and(cpu, &xk_guest_cpus, cpu_online_mask)
		if (topology_get_cpu_scale(cpu) == told)
			any = true;
	if (!any)
		return false;
	cpumask_clear(set);
	for_each_cpu_and(cpu, &xk_guest_cpus, cpu_online_mask)
		if (topology_get_cpu_scale(cpu) == told)
			cpumask_set_cpu(cpu, set);
	return true;
}

/*
 * Another vCPU thread has been given the same core.  Read without the lock by
 * a thread deciding whether to keep its idle guest on the core (idle.c): a
 * stale answer costs one trip.
 */
bool xk_vcpu_shares_core(const struct xk_vcpu *vcpu)
{
	int cpu = READ_ONCE(vcpu->home_cpu);

	return cpu >= 0 && READ_ONCE(per_cpu(xk_home_users, cpu)) > 1;
}

static void xk_unhome_locked(struct xk_vcpu *vcpu)
{
	if (vcpu->home_cpu >= 0)
		per_cpu(xk_home_users, vcpu->home_cpu)--;
	vcpu->home_cpu = -1;
	vcpu->home_task = NULL;
}

void xk_vcpu_unhome(struct xk_vcpu *vcpu)
{
	mutex_lock(&xk_home_lock);
	xk_unhome_locked(vcpu);
	mutex_unlock(&xk_home_lock);
}

/*
 * Put the calling vCPU thread where its guest may run.  Called on the way into
 * KVM_RUN, where it costs one mask comparison for as long as nobody has moved
 * the thread, and again with @force when the thread turned out to be on a core
 * it must not use.
 */
int xk_vcpu_place(struct xk_vcpu *vcpu, bool force)
{
	cpumask_var_t set;
	unsigned int users = 0;
	bool ours, free, told, lost_kind = false, nowhere = false;
	int cpu = -1, ret = 0;

	ours = vcpu->home_task == current &&
	       cpumask_equal(current->cpus_ptr, &vcpu->placed);
	if (ours && !force)
		return 0;
	if (!alloc_cpumask_var(&set, GFP_KERNEL))
		return -ENOMEM;

again:
	told = false;
	mutex_lock(&xk_home_lock);
	xk_unhome_locked(vcpu);
	vcpu->home_task = current;

	/*
	 * What there is to choose from.  A mask that is this module's own doing
	 * says nothing new about what the VMM wants: what was decided the last
	 * time still holds.  Any other mask is somebody's wish: a thread that
	 * may use the whole pool has been left free, one that may not has been
	 * placed.
	 */
	if (ours) {
		free = vcpu->placed_free;
		cpumask_copy(set, free ? &xk_guest_cpus : &vcpu->placed);
	} else {
		free = cpumask_subset(&xk_pool_cpus, current->cpus_ptr);
		cpumask_and(set, current->cpus_ptr, &xk_guest_cpus);
		/* Before the guest has seen a core of any kind: the kind it was told of. */
		if (!vcpu->kind && !vcpu->told_refused && xk_told_cores(vcpu, set)) {
			told = true;
			free = false;
		}
	}
	cpumask_and(set, set, cpu_online_mask);

	if (vcpu->kind) {
		/* The kind comes first: the guest has seen it. */
		xk_kind_mask(set, set, vcpu->kind);
		if (cpumask_empty(set))
			xk_kind_mask(set, &xk_guest_cpus, vcpu->kind);
		if (cpumask_empty(set)) {
			lost_kind = true;
			vcpu->kind = 0;
			free = true;
			cpumask_and(set, &xk_guest_cpus, cpu_online_mask);
		}
	} else if (!free && cpumask_empty(set)) {
		/* Confined to CPUs no guest can run on. */
		nowhere = true;
		free = true;
		cpumask_and(set, &xk_guest_cpus, cpu_online_mask);
	}

	/* Where the cores are of one kind, the CPU that kicks goes to a vCPU other than the first (xk_least_used()). */
	if (vcpu->kind) {
		cpu = xk_least_used(set, NULL, false, vcpu->id ? 1 : -1);
	} else if (free) {
		cpu = xk_least_used(&xk_pool_cpus, &users, false, vcpu->id ? 0 : -1);
		if (cpu < 0 || users) {
			int spill = xk_spill_core(set);

			if (spill >= 0)
				cpu = spill;
			else if (cpu >= 0)
				cpu = xk_least_used(&xk_pool_cpus, NULL, true, vcpu->id ? 0 : -1);
		}
		if (cpu < 0)
			cpu = xk_least_used(set, NULL, false, vcpu->id ? 0 : -1);
	} else {
		xk_kind_mask(set, set, xk_pick_kind(set));
		cpu = xk_least_used(set, NULL, false, vcpu->id ? 1 : -1);
	}

	if (cpu < 0) {
		ret = -ENODEV;
	} else {
		vcpu->kind = per_cpu(xk_cpu_kind, cpu);
		if (READ_ONCE(xk_spread)) {
			per_cpu(xk_home_users, cpu)++;
			vcpu->home_cpu = cpu;
			cpumask_copy(set, cpumask_of(cpu));
		} else if (!free) {
			xk_kind_mask(set, set, vcpu->kind);
		} else if (cpumask_test_cpu(cpu, &xk_pool_cpus)) {
			xk_kind_mask(set, &xk_pool_cpus, vcpu->kind);
		} else {
			xk_kind_mask(set, &xk_guest_cpus, vcpu->kind);
		}
		cpumask_copy(&vcpu->placed, set);
		vcpu->placed_free = free;
		if (!ours)
			vcpu->placed_told = told;
	}
	mutex_unlock(&xk_home_lock);

	if (lost_kind)
		xk_warn("vm %d: no core of the kind vCPU %d started on is left online; "
			"it continues on cpu %d, which its guest was not told of\n",
			vcpu->vm->xhee_id, vcpu->id, cpu);
	if (nowhere)
		pr_warn_once(XK_TAG "a vCPU thread was confined to CPUs no guest can run on "
			     "(%*pbl; cpu %d carries the guest tick): it is given another core\n",
			     cpumask_pr_args(current->cpus_ptr), xk_kick_cpu);

	if (!ret) {
		ret = set_cpus_allowed_ptr(current, set);
		if (ret)
			xk_vcpu_unhome(vcpu);
		if (ret && told) {
			/* Not to be had after all: as before, among the thread's own CPUs. */
			pr_warn_once(XK_TAG "a vCPU thread cannot be put on cpu %d, the kind of core its guest was told of (%d): it stays among its own CPUs %*pbl\n",
				     cpu, ret, cpumask_pr_args(current->cpus_ptr));
			vcpu->kind = 0;
			vcpu->placed_told = false;
			vcpu->told_refused = true;
			ret = 0;
			goto again;
		}
	}
	if (ret)
		xk_err("vCPU thread %d cannot be put on a guest CPU (%d)\n",
		       task_pid_nr(current), ret);
	else
		xk_dbg(1, "vm %d: vCPU %d on cpu%s %*pbl (%s)\n", vcpu->vm->xhee_id, vcpu->id,
		       cpumask_weight(set) > 1 ? "s" : "", cpumask_pr_args(set),
		       told ? "the kind of core its guest was told of, which its thread was not confined to" :
		       free ? "chosen here" : "out of the set its VMM gave it");
	free_cpumask_var(set);
	return ret;
}

/* How many vCPUs can have a core each without the VMM placing them. */
int xk_cpu_recommended(void)
{
	int cpu, n = 0;

	for_each_cpu_and(cpu, &xk_guest_cpus, cpu_online_mask)
		if (cpumask_test_cpu(cpu, &xk_pool_cpus) || per_cpu(xk_cpu_alike, cpu))
			n++;
	return max(n, 1);
}

void xk_cpu_show(struct seq_file *m)
{
	seq_printf(m, "guest cpus %*pbl", cpumask_pr_args(&xk_guest_cpus));
	if (!cpumask_equal(&xk_pool_cpus, &xk_guest_cpus))
		seq_printf(m, " (%*pbl first)", cpumask_pr_args(&xk_pool_cpus));
}

/*
 * Look at every core once: what kind it is, and the smallest data cache line
 * (CTR_EL0.DminLine, log2 of the words in it), which the flushes go by.
 */
int xk_cpu_init(void)
{
	static struct xk_cpu_id id[NR_CPUS];
	unsigned long line = ~0UL;
	int cpu, other, best = -1, best_n = 0;
	bool kick_asked = true;		/* unless guest_cpus leaves it out */

	if (xk_kick_cpu < 0 || xk_kick_cpu >= nr_cpu_ids || !cpu_online(xk_kick_cpu)) {
		xk_err("kick_cpu=%d is not an online CPU\n", xk_kick_cpu);
		return -EINVAL;
	}
	xk_kick_hw_init();

	cpumask_clear(&xk_guest_cpus);
	for_each_online_cpu(cpu) {
		if (smp_call_function_single(cpu, xk_read_cpu_id, &id[cpu], 1))
			continue;
		line = min(line, 4UL << ((id[cpu].ctr >> 16) & 0xf));
		per_cpu(xk_cpu_kind, cpu) = (u32)id[cpu].midr;
		cpumask_set_cpu(cpu, &xk_guest_cpus);
		xk_dbg(1, "cpu %d: midr %#llx pfr0 %#llx pfr1 %#llx isar0 %#llx isar1 %#llx isar2 %#llx\n",
		       cpu, id[cpu].midr, id[cpu].pfr0, id[cpu].pfr1,
		       id[cpu].isar0, id[cpu].isar1, id[cpu].isar2);
		xk_dbg(1, "cpu %d: mmfr0 %#llx mmfr1 %#llx mmfr2 %#llx zfr0 %#llx dfr0 %#llx\n",
		       cpu, id[cpu].mmfr0, id[cpu].mmfr1, id[cpu].mmfr2,
		       id[cpu].zfr0, id[cpu].dfr0);
	}
	if (line != ~0UL)
		xk_dcache_line = line;

	if (xk_guest_cpus_str && *xk_guest_cpus_str) {
		struct cpumask asked;

		if (cpulist_parse(xk_guest_cpus_str, &asked)) {
			xk_err("guest_cpus=%s is not a CPU list\n", xk_guest_cpus_str);
			return -EINVAL;
		}
		cpumask_and(&xk_guest_cpus, &xk_guest_cpus, &asked);
		kick_asked = cpumask_test_cpu(xk_kick_cpu, &asked);
	}
	/*
	 * The CPU that kicks runs guests too, but only if a core on which
	 * XHEE has left an interrupt unfinished can be fetched out of its
	 * guest whatever that interrupt was (hwtick.c): its own trip that
	 * nothing ends would end everybody's, and on the XRING O1 the phone's
	 * watchdog lives there.  The interrupt left unfinished was XHEE's own
	 * there, twice within a minute of a guest using all its processors,
	 * when the guard was less urgent than that and did not get through.
	 * It is also the last core a vCPU is given, and never a guest's
	 * first vCPU while another core will do (xk_least_used()).
	 * kick_cpu_guests=0 keeps it out of it altogether.
	 */
	if (!kick_asked || !xk_kick_cpu_guests || !xk_kick_hw || !xk_hwtick_guarded() ||
	    !xk_hwtick_above()) {
		if (kick_asked)
			xk_info("cpu %d keeps the tick and runs no guest: %s\n",
				xk_kick_cpu,
				!xk_kick_hw ? "it keeps the tick with its own timer" :
				!xk_hwtick_guarded() ? "there is no guard for it" :
				!xk_hwtick_above() ? "its guard is not more urgent than XHEE's own interrupt" :
				"kick_cpu_guests=0");
		cpumask_clear_cpu(xk_kick_cpu, &xk_guest_cpus);
	}
	if (cpumask_empty(&xk_guest_cpus)) {
		xk_err("no CPU left to run guests on\n");
		return -EINVAL;
	}

	if (xk_pool_cpus_str && *xk_pool_cpus_str) {
		if (cpulist_parse(xk_pool_cpus_str, &xk_pool_cpus)) {
			xk_err("pool_cpus=%s is not a CPU list\n", xk_pool_cpus_str);
			return -EINVAL;
		}
		cpumask_and(&xk_pool_cpus, &xk_pool_cpus, &xk_guest_cpus);
		/* One kind only: that is what the pool is for. */
		xk_kind_mask(&xk_pool_cpus, &xk_pool_cpus, xk_pick_kind(&xk_pool_cpus));
	} else {
		for_each_cpu(cpu, &xk_guest_cpus) {
			int n = 0;

			for_each_cpu(other, &xk_guest_cpus)
				if (per_cpu(xk_cpu_kind, other) == per_cpu(xk_cpu_kind, cpu))
					n++;
			if (n > best_n) {
				best_n = n;
				best = cpu;
			}
		}
		xk_kind_mask(&xk_pool_cpus, &xk_guest_cpus, per_cpu(xk_cpu_kind, best));
	}
	if (cpumask_empty(&xk_pool_cpus)) {
		xk_err("no CPU left for vCPUs their VMM has not placed\n");
		return -EINVAL;
	}
	best = cpumask_first(&xk_pool_cpus);
	for_each_cpu(cpu, &xk_guest_cpus)
		per_cpu(xk_cpu_alike, cpu) = xk_same_features(&id[cpu], &id[best]);
	return 0;
}

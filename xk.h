/* SPDX-License-Identifier: GPL-2.0 */
/*
 * xhee-kvm: a KVM-ABI front end for the XRING XHEE hypervisor.
 *
 * Internal definitions shared by the module's translation units.
 */
#ifndef _XK_H
#define _XK_H

#include <linux/atomic.h>
#include <linux/eventfd.h>
#include <linux/kref.h>
#include <linux/kvm.h>		/* the KVM user ABI; nothing from kvm_host.h */
#include <linux/list.h>
#include <linux/math64.h>
#include <linux/mm_types.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <clocksource/arm_arch_timer.h>
#include <asm/ptrace.h>
#include <asm/sysreg.h>

#include "compat.h"
#include "xhee_abi.h"
#include "fdt.h"

#define XK_TAG			"[Ennea-xkvm] "
#define xk_info(fmt, ...)	pr_info(XK_TAG fmt, ##__VA_ARGS__)
#define xk_warn(fmt, ...)	pr_warn(XK_TAG fmt, ##__VA_ARGS__)
#define xk_err(fmt, ...)	pr_err(XK_TAG fmt, ##__VA_ARGS__)
#define xk_dbg(lvl, fmt, ...)						\
	do {								\
		if (xk_debug >= (lvl))					\
			pr_info(XK_TAG fmt, ##__VA_ARGS__);		\
	} while (0)

#define XK_MAX_VCPUS		XHEE_MAX_VCPUS
#define XK_MAX_SLOTS		32
#define XK_MAX_GSI		224	/* gsi n is SPI n, i.e. INTID 32 + n */
/* The last of them are the vCPUs' performance-monitor interrupts, when a guest has those (pmu.c). */
#define XK_GPMU_GSI		(XK_MAX_GSI - XK_MAX_VCPUS)
#define XK_MAX_RANGES		256	/* half for what a device tree names, half for cutting them up */
#define XK_NR_CORE_REGS		41	/* x0-x30 sp pc pstate sp_el1 elr_el1 spsr[5] */

/*
 * The boot stub region: a few pages this module owns inside the guest's
 * physical address space.  Page 0 holds the stub code and the register block,
 * page 1 the device tree XHEE inspects, the rest the MMIO guard table.
 */
#define XK_STUB_ORDER		2
#define XK_STUB_PAGES		(1UL << XK_STUB_ORDER)
#define XK_STUB_SIZE		(XK_STUB_PAGES << PAGE_SHIFT)
#define XK_STUB_REGS_OFF	0x800
#define XK_STUB_FDT_OFF		0x1000
#define XK_STUB_TABLE_OFF	0x2000
#define XK_STUB_TABLE_MAX	((XK_STUB_SIZE - XK_STUB_TABLE_OFF) / 16 - 1)

/* Architected timer interrupts, and the timer control bits. */
#define XK_VTIMER_INTID		27
#define XK_PTIMER_INTID		30
#define XK_TIMER_CTL_ENABLE	BIT(0)
#define XK_TIMER_CTL_IMASK	BIT(1)
#define XK_TIMER_CTL_ISTATUS	BIT(2)

struct xk_vm;

/*
 * One of a guest's two generic timers while the vCPU is out of the guest, and
 * what has been done about its interrupt.
 */
struct xk_gtimer {
	u64 ctl;		/* ENABLE and IMASK as the guest left them */
	u64 cval;
	bool injected;		/* an interrupt was queued for this cval ... */
	u64 injected_cval;
	u64 queued_at;		/* ... at this count ... */
	u64 retry_at;		/* ... and is queued again at this one */
	u64 backoff;		/* counter ticks */
	unsigned int retries;	/* ... which has happened this often */
	u64 held;		/* expiries that were kept back for the one before them (timer.c) */
};

/* One trip into the guest, as the activity monitors saw it (idle.c). */
/*
 * What the performance monitors count for a trip, at EL0 and EL1 only: the
 * exceptions that go from the guest to XHEE, by kind, and the instructions the
 * guest itself retires.
 */
enum {
	XK_TRAP_OTHER,		/* a trapped instruction: a system register write, an SMC */
	XK_TRAP_ABORT,		/* a data abort: an access to memory that is not there */
	XK_TRAP_KINDS,
	XK_PMU_BELOW = XK_TRAP_KINDS,	/* instructions retired below XHEE */
	XK_PMU_KINDS
};

struct xk_amu_sample {
	u64 ticks;		/* system counter */
	u64 cycles;		/* constant-frequency cycles; stops in WFI and WFE */
	u64 insns;		/* instructions retired */
	u64 pmu[XK_PMU_KINDS];	/* each of the above so far, if pmu_ok */
	bool pmu_ok;
};

struct xk_slice {
	u64 ticks;		/* how long the trip lasted, in counter ticks */
	u64 active;		/* of those, the ones the core spent executing */
	u64 insns;		/* instructions retired, XHEE's own included */
	u32 traps;		/* times the guest had XHEE do something for it; only if traps_ok */
	bool traps_ok;
	u64 below;		/* instructions retired below XHEE, the host's few included; only if below_ok */
	bool below_ok;
	u32 parts;		/* entries the trip was made in (vcpu.c) */
};

#define XK_HIST_INSNS	32
#define XK_LAST_SLICES	40

struct xk_slice_log {
	u64 ticks, active, insns;
	u32 traps;		/* U32_MAX: not known */
	u32 below;		/* instructions below XHEE; U32_MAX: not known */
	u64 at;			/* counter value when the trip ended */
	u64 slept;		/* ticks asleep just before it */
	u32 reason;
	bool queued;
	bool idle;
};

struct xk_idle_stats {
	u64 ticks, active, total_insns;
	/* [0] trips that ended for a reason of the guest's, [1] by the tick */
	u64 insns[2][XK_HIST_INSNS];
	u64 busy[2][11];
	struct xk_slice_log last[XK_LAST_SLICES];
	unsigned int last_at;
	u64 sleeps, slept, polls, events;
	u64 sends;		/* trips after which the siblings were told to look */
	u64 put_off;		/* ... and trips after which that was put off (idle.c) */
	u64 looks, looks_idle;	/* trips made for what a sibling did, and those that found nothing */
	u64 kicked, kick_late;	/* trips a kick ended, and by how many ticks past their time in all */
	u64 host_ticks;		/* ticks between trips that were not spent asleep */
	u64 refused;		/* trips spent asking firmware for an idle state it turned down */
};

/*
 * What an idle trip of this vCPU looks like, learned from the trips
 * themselves (idle.c).
 */
struct xk_idle_state {
	u64 floor;		/* fewest instructions a quiet trip of this vCPU retires */
	u64 least_below;	/* fewest instructions any trip has retired below XHEE: the host's own few */
	unsigned int quiet;	/* quiet trips seen, up to the number the floor needs */
	u64 cost;		/* counter ticks an idle trip spends executing */
	unsigned int idle;	/* consecutive idle trips */
	unsigned int linger;	/* idle trips to make before sleeping */
	unsigned int unpaid;	/* times in a row that staying was ended by nothing but the guest's own timer */
	unsigned int polls;	/* times in a row the thread came back with nothing due and found nothing */
	bool under;		/* when last seen waiting, the guest had not gone round an idle loop */
	bool woke;		/* the trip being made is the first after a sleep ... */
	u64 slept;		/* ... which lasted this many ticks ... */
	bool cut;		/* ... and was ended before its time, by something that happened */
	bool looked;		/* ... which was a sibling doing something */
	bool fresh;		/* no trip has been made since the sleep */
	bool resting;		/* the guest was waiting when it last came out */
	bool unsure;		/* ... or so it is assumed: the last trip was too short to tell */
	u64 leash;		/* ticks the next trip of a guest at work is to last; 0: to the grid */
	u64 burst;		/* ticks the guest has been executing since it was last seen waiting */
	u64 burst_usual;	/* what that comes to before it waits again, lately */
	u64 gap;		/* ticks to stay away from what siblings do, once looking found nothing */
	u64 late[2];		/* ticks the thread comes back late from a sleep that ran its course:
				 * [0] a long one, [1] one its core was kept awake for */
	bool away;		/* asleep, and not to be woken for a sibling's sake */
	bool owed;		/* the siblings have yet to be told of what an earlier trip may have sent ... */
	u64 owed_by;		/* ... and are to be by this count */
};

struct xk_memslot {
	bool used;
	u32 id;
	u32 flags;
	u64 gpa;
	u64 size;
	u64 hva;
	struct page **pages;	/* pinned at realize time */
	unsigned long npages;
};

struct xk_irqfd {
	struct list_head node;
	struct xk_vm *vm;
	u32 gsi;
	struct eventfd_ctx *trigger;
	struct eventfd_ctx *resample;
	wait_queue_entry_t wait;
	poll_table pt;
	struct work_struct shutdown;
	struct delayed_work resample_work;
	unsigned int backoff_ms;
	u64 seen_activity;
	bool dying;
};

struct xk_ioeventfd {
	struct list_head node;
	u64 addr;
	u32 len;		/* 0 matches any length */
	bool datamatch;
	u64 data;
	struct eventfd_ctx *evt;
};

/* The performance monitors' registers, as one set (pmu.c). */
#define XK_PMU_COUNTERS		31
struct xk_pmu_regs {
	u64 pmcr, cnten, inten, ovs, selr, userenr, uacr;
	u64 ccfiltr, ccntr, icfiltr, icntr;
	u64 evtyper[XK_PMU_COUNTERS];
	u64 evcntr[XK_PMU_COUNTERS];
};

/* A vCPU whose VMM asked for a PMU. */
struct xk_gpmu {
	struct xk_pmu_regs guest;	/* the guest's, whenever it is not in a trip */
	struct xk_pmu_regs host;	/* Android's, while it is */
	u64 told;			/* overflows the guest has been sent an interrupt for */
	u64 since;			/* system counter when the trip began */
	u64 ran;			/* ticks in the guest since it was last told */
	u64 cap;			/* ticks a trip may last while the guest samples; 0: it does not */
	u64 seen[XK_PMU_COUNTERS + 2];	/* where a counter it was told of stood when last looked at */
	unsigned int quiet;		/* trips in a row that ended without an overflow */
	unsigned int unsampled;		/* trips in a row that found nothing set up to sample */
	unsigned int brief;		/* trips still to be kept short for the guest to take what it was sent */
	bool was_brief;			/* the trip that is ending was one of those */
	bool twice;			/* the last trip ended with one */
	int irq;			/* the interrupt its VMM named: kept, not used */
	bool irq_set;
	bool created;			/* KVM_ARM_VCPU_PMU_V3_INIT done */
	u64 stat_irqs, stat_again, stat_back;
};

/*
 * A vCPU whose VMM asked for none.  XHEE lets its guest at the real one all
 * the same, so the vCPU is watched for that.  Once its guest has written the
 * monitors, the cycle counter is kept for it; and all of them, like those of
 * a guest that was given them, once it has laid hands on the event counters.
 */
struct xk_tpmu {
	struct xk_pmu_regs guest;	/* the guest's, whenever it is not in a trip; once taken */
	struct xk_pmu_regs host;	/* Android's: as the trip found them */
	struct xk_pmu_regs now;		/* as the trip left them, while that is being looked at */
	bool taken;			/* the guest has written one of them */
	bool all;			/* ... and it has all of them for its trips, not the cycle counter alone */
	bool armed;			/* this trip is one that is watched for it */
	bool lent;			/* this trip has the cycle counter only */
	u64 taken_at, all_at;		/* which of the vCPU's trips each was seen in */
	u64 stat_lent, stat_all, stat_reset;
};

struct xk_vcpu {
	struct xk_vm *vm;
	int id;
	struct mutex mutex;

	struct kvm_run *run;		/* mmap()ed by the VMM */
	struct page *run_page;
	struct xhee_run *xrun;		/* shared with XHEE */
	struct page *xrun_page;

	/*
	 * What the VMM set before the first run, laid out like the start of
	 * struct kvm_regs.  XHEE keeps the live state and does not give it back.
	 */
	union {
		u64 core[XK_NR_CORE_REGS];
		struct {
			u64 gpr[31];
			u64 sp;
			u64 pc;
			u64 pstate;
			u64 sp_el1;
			u64 elr_el1;
			u64 spsr[5];
		};
	};

	bool inited;			/* KVM_ARM_VCPU_INIT done */
	bool power_off;			/* created with KVM_ARM_VCPU_POWER_OFF */
	bool psci_on;			/* a sibling called PSCI CPU_ON for us */
	bool started;			/* has been inside the guest */
	bool mmio_read_pending;
	u32 mmio_len;
	wait_queue_head_t wq;

	/*
	 * Guest state XHEE does not switch, held here whenever the vCPU is not
	 * in the guest: both generic timers, the debug control register, user
	 * access to the activity monitors, the SVE predicate registers and the
	 * performance monitors.
	 */
	struct xk_gtimer vtimer;
	struct xk_gtimer ptimer;
	u64 mdscr;
	u64 amuserenr;
	u8 *sve_preds;			/* P0-P15 and FFR, or NULL without SVE */
	struct xk_gpmu *gpmu;		/* the performance monitors, or NULL if it was given none */
	struct xk_tpmu *tpmu;		/* ... and what it does with them then; NULL where they cannot be kept */

	struct task_struct __rcu *task;	/* thread inside KVM_RUN, for kicks */
	int home_cpu;			/* the core this vCPU's thread was given, or -1 */
	struct task_struct *home_task;	/* the thread that decision was made for (never dereferenced) */
	u32 kind;			/* MIDR of the cores this vCPU keeps to; 0 before it has run */
	struct cpumask placed;		/* the CPUs that thread was confined to here */
	bool placed_free;		/* ... by this module's choice, not out of a set the VMM gave */
	bool placed_told;		/* ... on a core its thread's own CPUs do not include (cpu.c) */
	bool told_refused;		/* that was tried and the scheduler would not have it */

	struct xk_slice slice;		/* the last trip into the guest */
	atomic_t irq_gen;		/* counts interrupts queued for this vCPU */
	int irq_gen_seen;		/* its value when the last trip began */
	bool trip_queued;		/* the last trip began with a newly queued interrupt */
	u64 log_mark;			/* where XHEE's log stood when the trip began, and on which CPU that was */
	int log_cpu;
	bool trip_news;			/* ... or after a sibling had done something */
	bool trip_timer;		/* ... and with its own timer's interrupt just queued */
	u64 soon;			/* ticks the next trip was asked to last; 0: not asked */
	u64 leash;			/* ticks the last trip was given; 0: it ran to the grid */
	u64 trip_end, trip_left;	/* when the last trip was to end, and when it was over */
	u64 trip_slept;			/* ticks asleep since then */
	bool trip_kicked;		/* ... because the kick for that time had been sent */
	u64 kick_takes;			/* the least a kick has taken to get this vCPU out, in ticks */
	bool kick_known;
	bool trip_timed;		/* ... or rather to when the guest's own timer came due */
	u64 seen_event;			/* vm->event_seq when the last trip began */
	struct xk_idle_state idle_state;
	struct xk_idle_stats idle;

	struct user_fpsimd_state kfp;

	u64 stat_runs;
	u64 stat_carried;		/* entries that went on with a trip which a tick for another core had cut */
	u64 stat_mmio;
	u64 stat_ioevent;
	u64 stat_intr;
	u64 stat_vtimer;
	u64 stat_ptimer;
	u64 stat_timer_retry;
};

struct xk_vm {
	struct kref kref;
	struct list_head node;		/* xk_vm_list */
	struct mutex lock;		/* configuration, realize */
	struct mm_struct *mm;
	pid_t owner;

	int xhee_id;			/* -1 until realized */
	bool realized;
	bool watching;			/* holds the performance counters (xk_watch_get()) */
	bool failed;			/* realize failed; the VM is unusable */
	bool dead;			/* guest powered off or reset */
	u32 dead_event;			/* KVM_SYSTEM_EVENT_* reported for it */

	struct xk_memslot slots[XK_MAX_SLOTS];
	struct xk_vcpu *vcpus[XK_MAX_VCPUS];
	unsigned int nr_vcpus;

	/*
	 * Counts trips, of any vCPU, in which the guest did something.  A vCPU
	 * thread may only sleep if none ended since its own last trip began,
	 * and is woken when one does (idle.c).
	 */
	unsigned long ppi_unsettled_until;	/* jiffies; see xk_gtimer_due() */
	atomic64_t event_seq;
	atomic_t sleepers;

	/*
	 * What the guest's device tree says each of its CPUs can do
	 * ("capacity-dmips-mhz"), by vCPU; 0 where it says nothing, and all 0
	 * unless it tells the CPUs apart (cpu.c: a vCPU its VMM could not pin).
	 */
	u32 cpu_told[XK_MAX_VCPUS];

	bool pmu;			/* a vCPU of it was given performance monitors */
	bool pmu_spi;			/* ... and the guest was told of their interrupts as SPIs */

	bool vgic_created;
	bool vgic_ready;
	u64 gicd_base;
	u64 gicr_base;
	u32 nr_irqs;

	spinlock_t irq_lock;		/* irqfds, ioeventfds, pending_gsi */
	struct list_head irqfds;
	struct list_head ioeventfds;
	DECLARE_BITMAP(pending_gsi, XK_MAX_GSI);
	DECLARE_BITMAP(line_level, XK_MAX_GSI);
	int irq_target;			/* the vCPU its devices' interrupts are handed to (irq.c) */
	u64 stat_irq_moved;		/* how often that changed */
	atomic64_t activity;		/* bumped on every MMIO exit */

	struct page *stub;		/* XK_STUB_PAGES pages, or NULL */
	u64 stub_ipa;
	unsigned int guard_pages;	/* MMIO pages the stub enrols */
	u64 power_ipa;			/* the power register (fdt.h), or 0 */
	/* Where XHEE's interrupt controller is: where the guest was told (gicd_base, gicr_base),
	 * or out of its sight when its registers are answered here (sgic.c). */
	u64 xgicd_base, xgicr_base;
	struct xk_sgic *sgic;
	u64 log_mark;			/* where XHEE's log stood when the VM was made (main.c) */
	bool payload_scanned, payload_linux, payload_power;	/* what it starts (boot.c) */
	/* Guest memory as XHEE was given it. */
	u64 mem_pages;
	u64 mem_extents;
	u64 mem_block_pages;		/* of mem_pages, those XHEE can map with 2 MiB blocks */
	bool psci01;			/* the guest was told of PSCI CPU_ON only */
};

/* main.c */
extern int xk_debug;
extern unsigned int xk_tick_us;
extern int xk_kick_cpu;			/* cpu.c */
extern struct cpumask xk_guest_cpus;	/* cpu.c */
extern struct cpumask xk_pool_cpus;	/* cpu.c */
extern bool xk_guard;
extern bool xk_group1;
extern unsigned long long xk_stub_ipa;
extern unsigned int xk_guard_max_pages;
extern unsigned int xk_max_extents;
extern bool xk_thp;
extern bool xk_mlock;
extern bool xk_psci_smc;
extern bool xk_dma_pool;
extern bool xk_pci_carve;
extern bool xk_wdt_off;
extern int xk_irq_vcpu;
extern int xk_psci01;
extern unsigned long long xk_power_ipa;
extern bool xk_poisoned;

long xk_hvc(unsigned long fid, unsigned long a1, unsigned long a2,
	    unsigned long a3, unsigned long a4, unsigned long *ret1);
void xk_poison(const char *why);
void xk_hyplog_tail(const char *why);
u64 xk_hyplog_mark(void);
u64 xk_hyplog_where(void);
bool xk_xhee_refuses_zero(void);
bool xk_hyplog_refusals(u64 mark, int cpu);
unsigned int xk_hyplog_count(u64 mark, const char *what);
void xk_vm_get(struct xk_vm *vm);
void xk_vm_put(struct xk_vm *vm);

/* mem.c */
extern unsigned long xk_dcache_line;
int xk_set_memory_region(struct xk_vm *vm,
			 const struct kvm_userspace_memory_region *mr);
int xk_mem_pin_all(struct xk_vm *vm);
void xk_mem_unpin_all(struct xk_vm *vm);
int xk_mem_program(struct xk_vm *vm);
void xk_mem_flush_all(struct xk_vm *vm);
void xk_flush_dcache(void *va, size_t len);
bool xk_gpa_in_ram(struct xk_vm *vm, u64 gpa, u64 len);
int xk_guest_read(struct xk_vm *vm, u64 gpa, void *buf, size_t len);
int xk_guest_write(struct xk_vm *vm, u64 gpa, const void *buf, size_t len);

/* boot.c */
int xk_vm_realize(struct xk_vm *vm);
void xk_vm_unrealize(struct xk_vm *vm);

/* vcpu.c */
int xk_create_vcpu(struct xk_vm *vm, unsigned long id);
void xk_vcpu_free(struct xk_vcpu *vcpu);
void xk_vcpu_kick(struct xk_vcpu *vcpu);
void xk_vm_kick_all(struct xk_vm *vm);

/* irq.c */
int xk_create_device(struct xk_vm *vm, struct kvm_create_device *cd);
int xk_irq_line(struct xk_vm *vm, const struct kvm_irq_level *lvl);
int xk_irqfd(struct xk_vm *vm, const struct kvm_irqfd *args);
int xk_ioeventfd(struct xk_vm *vm, const struct kvm_ioeventfd *args);
bool xk_ioeventfd_signal(struct xk_vm *vm, u64 addr, u32 len, u64 data);
void xk_inject_gsi(struct xk_vm *vm, u32 gsi);
int xk_irq_target(struct xk_vm *vm);

/* sgic.c */
struct seq_file;
void xk_sgic_setup(struct xk_vm *vm, bool firmware);
bool xk_sgic_dist_only(const struct xk_vm *vm);
void xk_sgic_free(struct xk_vm *vm);
u64 xk_sgic_seed(const struct xk_vm *vm, u64 *own);
bool xk_sgic_access(struct xk_vcpu *vcpu);
bool xk_sgic_hold(struct xk_vm *vm, u32 gsi);
void xk_sgic_lowered(struct xk_vm *vm, u32 gsi);
bool xk_sgic_ppi_off(const struct xk_vcpu *vcpu, u32 intid);
void xk_sgic_show(struct seq_file *m, const struct xk_vm *vm);
void xk_irq_flush_pending(struct xk_vm *vm);
void xk_irq_release(struct xk_vm *vm);

/* timer.c */
struct xk_host_timer {
	u64 cntv_ctl;
	u64 cntv_cval;
	u64 cntp_ctl;
	u64 cntp_cval;
	u64 mdscr;
	u64 amuserenr;
	u32 ppi;		/* PPI enables to put back */
	u32 ctlr;		/* the redistributor's control register, as found */
	bool aside;		/* ... which was changed for the trip */
};

/* Between microseconds or nanoseconds and ticks of the system counter. */
static inline u64 xk_us_to_ticks(u64 us)
{
	return mul_u64_u64_div_u64(us, arch_timer_get_cntfrq(), USEC_PER_SEC);
}

static inline u64 xk_ticks_to_ns(u64 ticks)
{
	return mul_u64_u64_div_u64(ticks, NSEC_PER_SEC, arch_timer_get_cntfrq());
}

void __iomem *xk_gicr_sgi_this(void);
void __iomem *xk_gicr_sgi_of(int cpu);

/* gic.c */
int xk_gic_init(void);
void xk_gic_exit(void);
bool xk_gic_after_trip(u64 late_us);
extern bool xk_carry;		/* vcpu.c: a trip goes on across a tick that was for another core */
bool xk_gic_unstick(void);
void xk_gic_note_all(void);
int xk_gic_spi_priority_get(unsigned int irq, u8 *prio);
int xk_gic_spi_priority_set(unsigned int irq, u8 prio);
void xk_gic_show(struct seq_file *m);

extern bool xk_kick_hw;			/* the tick is kept by a timer of the SoC's (hwtick.c) */
void xk_kick_hw_init(void);
void xk_kick_again(void);
bool xk_tick_roams(void);
int xk_timer_init(void);
void xk_timer_exit(void);
int xk_tick_get(void);
void xk_tick_soon(struct xk_vcpu *vcpu, u64 ticks);
u64 xk_timer_idle_ticks(const struct xk_vcpu *vcpu, u64 now);
void xk_tick_put(void);
int xk_timer_enter(struct xk_vcpu *vcpu, struct xk_host_timer *ht);
void xk_timer_leave(struct xk_vcpu *vcpu, struct xk_host_timer *ht);
void xk_timer_check(struct xk_vcpu *vcpu);
void xk_timer_show(struct seq_file *m);

/* hwtick.c */
struct seq_file;
bool xk_hwtick_init(int cpu, void (*fn)(void));
void xk_hwtick_exit(void);
void xk_hwtick_set(u64 ns);
void xk_hwtick_set_on(int cpu, u64 ns);
int xk_hwtick_route(void);
void xk_hwtick_unroute(void);
void xk_hwtick_roam(bool on);
void xk_hwtick_stop(void);
bool xk_hwtick_guarded(void);
void xk_hwtick_guard(u64 ns);
bool xk_hwtick_call(int cpu, bool again);
bool xk_hwtick_above(void);
void xk_hwtick_show(struct seq_file *m);

/* pmu.c */
void xk_gpmu_init(void);
bool xk_gpmu_available(void);
int xk_gpmu_vcpu_init(struct xk_vcpu *vcpu);
void xk_gpmu_vcpu_free(struct xk_vcpu *vcpu);
int xk_gpmu_attr(struct xk_vcpu *vcpu, unsigned int ioctl, const struct kvm_device_attr *attr);
void xk_gpmu_load(struct xk_vcpu *vcpu);
void xk_gpmu_save(struct xk_vcpu *vcpu);
u64 xk_gpmu_look(const struct xk_vcpu *vcpu);
bool xk_gpmu_busy(const struct xk_vcpu *vcpu);
void xk_gpmu_show(struct seq_file *m);
void xk_gpmu_show_vcpu(struct seq_file *m, const struct xk_vcpu *vcpu);
int xk_tpmu_vcpu_alloc(struct xk_vcpu *vcpu);
void xk_tpmu_vcpu_reset(struct xk_vcpu *vcpu);
void xk_tpmu_vcpu_free(struct xk_vcpu *vcpu);
bool xk_tpmu_load(struct xk_vcpu *vcpu);
bool xk_tpmu_save(struct xk_vcpu *vcpu);

/* cpu.c */
struct seq_file;
DECLARE_PER_CPU(u32, xk_cpu_kind);
int xk_cpu_init(void);
int xk_cpu_recommended(void);
void xk_cpu_show(struct seq_file *m);
int xk_vcpu_place(struct xk_vcpu *vcpu, bool force);
void xk_cpus_told(struct xk_vm *vm, const u32 *capacity, unsigned int n);
void xk_vcpu_unhome(struct xk_vcpu *vcpu);
bool xk_vcpu_shares_core(const struct xk_vcpu *vcpu);

/* idle.c */
extern bool xk_amu_ok;
void xk_idle_init(void);
void xk_idle_exit(void);
void xk_watch_get(void);
void xk_watch_put(void);
bool xk_pmu_read(u64 *pmu);
void xk_idle_show_cpus(struct seq_file *m);
bool xk_idle_cpu_watched(int cpu);
void xk_amu_slice(struct xk_vcpu *vcpu, const struct xk_amu_sample *from);
bool xk_idle_account(struct xk_vcpu *vcpu, u32 reason);
int xk_idle_sleep(struct xk_vcpu *vcpu, bool *ticking);
void xk_idle_enter(struct xk_vcpu *vcpu);
void xk_idle_show(struct seq_file *m, const struct xk_vcpu *vcpu);

/* An interrupt has been queued for this vCPU: its next trip is not an idle one. */
static inline void xk_vcpu_irq_queued(struct xk_vcpu *vcpu)
{
	atomic_inc(&vcpu->irq_gen);
}

static inline void xk_amu_read(struct xk_amu_sample *s)
{
	s->ticks = read_sysreg(cntvct_el0);
	s->cycles = read_sysreg_s(SYS_AMEVCNTR0_CONST_EL0);
	s->insns = read_sysreg_s(SYS_AMEVCNTR0_INST_RET_EL0);
}

/* stub.S */
extern const char xk_stub_begin[];
extern const char xk_stub_end[];

/* sve.S: P0-P15 and FFR to and from a buffer of XK_SVE_PREDS_BYTES */
#define XK_SVE_PREDS_BYTES	(17 * 32)	/* enough for 2048-bit vectors */
void xk_sve_save_preds(void *buf);
void xk_sve_load_preds(const void *buf);

#endif /* _XK_H */

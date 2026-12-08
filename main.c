// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: run KVM's user ABI on top of the XRING XHEE hypervisor.
 *
 * On XRING O1 the vendor hypervisor XHEE owns EL2 and Android's kernel is
 * started at EL1, so KVM never initialises and there is no /dev/kvm.  XHEE can
 * nevertheless create and run virtual machines for the host: it has a complete
 * dynamic-VM implementation with an in-EL2 GICv3, PSCI and a pKVM-compatible
 * guest ABI, reached through a handful of hypercalls that no shipped driver
 * uses.
 *
 * This module registers the device node a VMM expects and translates.  A VMM
 * that speaks KVM (crosvm, as DroidVM ships it) runs unmodified:
 *
 *   KVM_CREATE_VM / VCPU, memory slots, vGIC device   recorded
 *   first KVM_RUN                                     the VM is built in XHEE
 *   KVM_RUN                                           XHEE "run vCPU" call
 *   MMIO exits, irqfd, ioeventfd, PSCI events         translated both ways
 *
 * What XHEE cannot do is listed in docs/PLAN.md; the short version
 * is that guest memory is fixed and pinned once the VM starts, XHEE never tells
 * the host that a guest is idle, and a VM cannot be reset in place.
 */
#include <linux/anon_inodes.h>
#include <linux/arm-smccc.h>
#include <linux/cpumask.h>
#include <linux/file.h>
#include <linux/io.h>
#include <linux/kernfs.h>
#include <linux/kobject.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/proc_fs.h>
#include <linux/sched/mm.h>
#include <linux/seq_file.h>
#include <linux/ctype.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/uaccess.h>
#include <asm/cputype.h>
#include <asm/sysreg.h>

#include "xk.h"

int xk_debug;
module_param_named(debug, xk_debug, int, 0644);
MODULE_PARM_DESC(debug, "Log verbosity (0-2)");

unsigned int xk_tick_us = 500;
module_param_named(tick_us, xk_tick_us, uint, 0444);
MODULE_PARM_DESC(tick_us, "Longest uninterrupted guest run, in microseconds");

bool xk_guard = true;
module_param_named(guard, xk_guard, bool, 0644);
MODULE_PARM_DESC(guard, "Register the guest's device MMIO from a boot stub, for guests without pKVM guest support");

bool xk_group1 = true;
module_param_named(group1, xk_group1, bool, 0644);
MODULE_PARM_DESC(group1, "Have the boot stub put the guest's interrupts into Group 1, for firmware that leaves interrupt groups alone");

unsigned long long xk_stub_ipa = 0x7fff0000ULL;
module_param_named(stub_ipa, xk_stub_ipa, ullong, 0644);
MODULE_PARM_DESC(stub_ipa, "Guest physical address of the boot stub (four free pages)");

unsigned int xk_guard_max_pages = 16384;
module_param_named(guard_max_pages, xk_guard_max_pages, uint, 0644);
MODULE_PARM_DESC(guard_max_pages, "Most MMIO pages the boot stub registers");

unsigned int xk_max_extents = 65536;
module_param_named(max_extents, xk_max_extents, uint, 0644);
MODULE_PARM_DESC(max_extents, "Most physical extents of guest memory handed to XHEE");

bool xk_thp = true;
module_param_named(thp, xk_thp, bool, 0644);
MODULE_PARM_DESC(thp, "Ask for huge pages behind guest memory even where the VMM has not");

bool xk_mlock = true;
module_param_named(mlock, xk_mlock, bool, 0644);
MODULE_PARM_DESC(mlock, "Mark guest memory mappings locked, as the pages are: the kernel then refuses to punch holes in them");

bool xk_psci_smc = true;
module_param_named(psci_smc, xk_psci_smc, bool, 0644);
MODULE_PARM_DESC(psci_smc, "Point the guest's device tree at SMC for PSCI, hiding XHEE's pKVM guest services");

bool xk_dma_pool;
module_param_named(dma_pool, xk_dma_pool, bool, 0644);

/*
 * Keep the PCI bridge's memory window, as a guest started by firmware is told
 * of it, clear of the VMM's other devices (fdt.h).  0: tell it as the VMM did.
 */
bool xk_pci_carve = true;
module_param_named(pci_carve, xk_pci_carve, bool, 0644);

/*
 * Switch off a watchdog node of the VMM's whose per-CPU interrupt number is
 * not one of the sixteen, before a guest takes it for a device's interrupt
 * (fdt.h).  0: leave the node as the VMM wrote it.
 */
bool xk_wdt_off = true;
module_param_named(wdt_off, xk_wdt_off, bool, 0644);

/*
 * The vCPU a guest's device interrupts are handed to (irq.c).  -1: the first
 * one found fit for it, on a core where that is cheap; the first vCPU until
 * then.  0: the first vCPU, always.  n: vCPU n, once it is fit.
 */
int xk_irq_vcpu = -1;
module_param_named(irq_vcpu, xk_irq_vcpu, int, 0644);
MODULE_PARM_DESC(dma_pool, "leave a restricted DMA pool the VMM describes in the guest's device tree (default: switch it off)");

static unsigned int xk_udmabuf_list = 262144;
module_param_named(udmabuf_list, xk_udmabuf_list, uint, 0444);
MODULE_PARM_DESC(udmabuf_list, "Raise udmabuf's list_limit to at least this many pieces per buffer when the module loads (0: leave it alone)");

int xk_psci01 = 1;
module_param_named(psci01, xk_psci01, int, 0644);
MODULE_PARM_DESC(psci01, "Describe PSCI to a guest by the 0.1 binding, with no call that switches a CPU off: 0 never, 1 when the guest can still switch itself off, 2 always");

unsigned long long xk_power_ipa = 0x5000;
module_param_named(power_ipa, xk_power_ipa, ullong, 0644);
MODULE_PARM_DESC(power_ipa, "Guest physical address of the power register (one free page); 0 for none");

static char *xk_devname = "kvm";
module_param_named(devname, xk_devname, charp, 0444);
MODULE_PARM_DESC(devname, "Name of the device node under /dev");

static bool xk_force;
module_param_named(force, xk_force, bool, 0444);
MODULE_PARM_DESC(force, "Skip the check that this is an XRING device");

static unsigned long long xk_hyplog_pa;
module_param_named(hyplog_pa, xk_hyplog_pa, ullong, 0444);
MODULE_PARM_DESC(hyplog_pa, "Physical address of XHEE's log slot (control page, then text); default: found through the device tree");

bool xk_poisoned;

static DEFINE_MUTEX(xk_vm_list_lock);
static LIST_HEAD(xk_vm_list);
static void *xk_hyplog;
static struct proc_dir_entry *xk_proc, *xk_proc_hyplog;

/* ------------------------------------------------------------- XHEE call */

long xk_hvc(unsigned long fid, unsigned long a1, unsigned long a2,
	    unsigned long a3, unsigned long a4, unsigned long *ret1)
{
	struct arm_smccc_res res;

	arm_smccc_hvc(fid, a1, a2, a3, a4, 0, 0, 0, &res);
	if (ret1)
		*ret1 = res.a1;
	return (long)(s32)res.a0;	/* XHEE returns 32-bit status codes */
}

/*
 * Some of XHEE's calls do not clean up after themselves when they fail, and
 * the next call of the same kind then takes the machine down.  Once one of
 * those has failed no further VM is built until the phone has been restarted.
 */
void xk_poison(const char *why)
{
	if (!xk_poisoned)
		xk_err("%s: no further VMs until the device is restarted\n", why);
	xk_poisoned = true;
}

/*
 * XHEE's log.  XHEE writes it into the firmware log area that the device tree
 * reserves ("rsv_mem_log"; DFX_RESERVED_MEM in the vendor kernel's
 * platform/O1/dfx_memory_layout.h), in the 128 KiB slot that header lists as
 * DFX_MEM_RSV4: a control page holding the write position, then a ring of
 * text.  It is the only place XHEE says why it refused something, so its
 * newest lines are copied into the kernel log whenever a call fails.
 */
#define XK_HYPLOG_NODE		"rsv_mem_log"
#define XK_HYPLOG_AREA		0x82000		/* DFX_MEM_RSV4 within that node */
#define XK_HYPLOG_LEN		0x20000
#define XK_HYPLOG_CURSOR	0x8		/* u64: where in the ring the next byte goes */
#define XK_HYPLOG_RING		0x1000
#define XK_HYPLOG_RING_LEN	(XK_HYPLOG_LEN - XK_HYPLOG_RING)

/*
 * Where the newest text ends.  HyperOS 4's XHEE says: it keeps the word at
 * XK_HYPLOG_CURSOR up to date, and a message that does not fit before the end
 * of the ring is cut in two.  HyperOS 3's keeps its position to itself (the
 * word stays zero) and puts such a message at the start of the ring whole.
 * There the end is read from the text: every message begins
 * "[XHEE][cpuN][seconds.microseconds]", and XHEE is behind the one with the
 * latest time.
 */
#define XK_HYPLOG_SAME_US	500	/* two cores' messages may be this far out of order */

/* The position XHEE publishes; 0 when this build does not, U64_MAX without a log. */
static u64 xk_hyplog_published(void)
{
	u64 cur;

	if (!xk_hyplog)
		return U64_MAX;
	cur = READ_ONCE(*(const u64 *)(xk_hyplog + XK_HYPLOG_CURSOR));
	return cur > XK_HYPLOG_RING_LEN ? 0 : cur;
}

/* The time a message was written at, if @p is the start of one. */
static bool xk_hyplog_stamp(const char *p, const char *end, u64 *us)
{
	static const char head[] = "[XHEE][cpu";
	u64 sec = 0, frac = 0;

	if (end - p < (long)sizeof(head) + 6 || memcmp(p, head, sizeof(head) - 1))
		return false;
	for (p += sizeof(head) - 1; p < end && isdigit(*p); p++)
		;
	if (end - p < 3 || p[0] != ']' || p[1] != '[' || !isdigit(p[2]))
		return false;
	for (p += 2; p < end && isdigit(*p); p++)
		sec = sec * 10 + (*p - '0');
	if (p >= end || *p != '.')
		return false;
	for (p++; p < end && isdigit(*p); p++)
		frac = frac * 10 + (*p - '0');
	if (p >= end || *p != ']')
		return false;
	*us = sec * USEC_PER_SEC + frac;	/* the fraction is microseconds, not padded */
	return true;
}

/*
 * ... read from the text: the end of the message with the latest time.  All of
 * the ring is gone through, in place: a tenth of a millisecond.  U64_MAX:
 * there is no message in it.
 */
static u64 xk_hyplog_find(u64 *when)
{
	const char *ring = xk_hyplog + XK_HYPLOG_RING, *end = ring + XK_HYPLOG_RING_LEN;
	const char *p, *nl, *at = NULL;
	u64 latest = 0, us;

	for (p = ring; p < end; p = nl + 1) {
		if (xk_hyplog_stamp(p, end, &us) && (!at || us > latest)) {
			latest = us;
			at = p;
		}
		nl = memchr(p, '\n', end - p);
		if (!nl)
			break;
	}
	if (!at)
		return U64_MAX;
	nl = memchr(at, '\n', end - at);
	*when = latest;
	return nl ? (u64)(nl + 1 - ring) % XK_HYPLOG_RING_LEN : (u64)(at - ring);
}

/*
 * The same, kept up from one call to the next, which a vCPU's trip can afford:
 * XHEE only ever adds behind the place it was last seen at, or starts over at
 * the beginning of the ring with a message that would not fit, so there is
 * that place to look at and the beginning, and nothing to do when neither has
 * anything newer.  What stands at the place and is no message's start is the
 * rest of something -- of a message of several lines, or of an old one that
 * has been written over up to here -- and is stepped over only to a message
 * that is not older than the newest seen.  The bytes in front of the place
 * are remembered, a whole message of them with its time: if they are no
 * longer there XHEE has been all the way round since, and the end is looked
 * for afresh.
 */
#define XK_HYPLOG_SIG	64
#define XK_HYPLOG_STEP	256	/* messages followed in one call before looking afresh is cheaper */

static DEFINE_RAW_SPINLOCK(xk_hyplog_lock);
static u64 xk_hyplog_at = U64_MAX;	/* where XHEE's next message goes; U64_MAX: not known */
static u64 xk_hyplog_us;		/* the time of the newest message seen */
static u64 xk_hyplog_lap_us;		/* ... and of the one at the ring's start when it was last begun from */
static char xk_hyplog_sig[XK_HYPLOG_SIG];
static unsigned int xk_hyplog_siglen;
static unsigned int xk_hyplog_resyncs;
module_param_named(hyplog_resyncs, xk_hyplog_resyncs, uint, 0444);
MODULE_PARM_DESC(hyplog_resyncs, "How often the end of XHEE's log had to be looked for in all of it (an XHEE that does not publish it)");

static u64 xk_hyplog_follow(void)
{
	const char *ring = xk_hyplog + XK_HYPLOG_RING, *end = ring + XK_HYPLOG_RING_LEN;
	unsigned int lines = 0;
	unsigned long flags;
	bool fresh = false;
	u64 at, us;

	raw_spin_lock_irqsave(&xk_hyplog_lock, flags);
	at = xk_hyplog_at;
	if (at != U64_MAX && xk_hyplog_siglen &&
	    memcmp(ring + at - xk_hyplog_siglen, xk_hyplog_sig, xk_hyplog_siglen))
		at = U64_MAX;		/* overtaken */
again:
	if (at == U64_MAX && !fresh) {
		at = xk_hyplog_find(&xk_hyplog_us);
		xk_hyplog_resyncs++;
		fresh = true;
		if (at != U64_MAX && !xk_hyplog_stamp(ring, end, &xk_hyplog_lap_us))
			xk_hyplog_lap_us = 0;
	}
	while (at != U64_MAX) {
		const char *p = ring + at, *q = p, *nl;

		if (p < end && *p && !xk_hyplog_stamp(p, end, &us)) {
			nl = memchr(p, '\n', min_t(size_t, end - p, 512));
			q = nl ? nl + 1 : end;
		}
		if (q < end && xk_hyplog_stamp(q, end, &us) && us + XK_HYPLOG_SAME_US >= xk_hyplog_us) {
			nl = memchr(q, '\n', min_t(size_t, end - q, 512));
			if (!nl)
				break;		/* still being written */
			if (us > xk_hyplog_us)
				xk_hyplog_us = us;
			at = nl + 1 - ring;
			if (at >= XK_HYPLOG_RING_LEN)
				at = 0;
		} else if (at && xk_hyplog_stamp(ring, end, &us) && us > xk_hyplog_lap_us &&
			   us + XK_HYPLOG_SAME_US >= xk_hyplog_us) {
			xk_hyplog_lap_us = us;	/* XHEE has started over at the beginning */
			at = 0;
			continue;
		} else {
			break;			/* nothing newer */
		}
		if (++lines > XK_HYPLOG_STEP && !fresh) {
			at = U64_MAX;	/* far behind: look afresh, once */
			goto again;
		}
	}
	xk_hyplog_at = at;
	xk_hyplog_siglen = at == U64_MAX ? 0 : min_t(u64, at, XK_HYPLOG_SIG);
	if (xk_hyplog_siglen)
		memcpy(xk_hyplog_sig, ring + at - xk_hyplog_siglen, xk_hyplog_siglen);
	raw_spin_unlock_irqrestore(&xk_hyplog_lock, flags);
	return at;
}

/* Where XHEE's log ends, however that has to be found out.  U64_MAX: nowhere. */
static u64 xk_hyplog_end(void)
{
	const u64 cur = xk_hyplog_published();

	if (cur == U64_MAX)
		return U64_MAX;
	return cur ? cur % XK_HYPLOG_RING_LEN : xk_hyplog_follow();
}

/* The newest @want bytes of the ring, oldest first, without the unused part. */
static unsigned int xk_hyplog_copy(char *buf, unsigned int want)
{
	const char *ring = xk_hyplog + XK_HYPLOG_RING;
	const u64 end = xk_hyplog_end(), cur = end == U64_MAX ? 0 : end;
	unsigned int i, n = 0;

	want = min_t(unsigned int, want, XK_HYPLOG_RING_LEN);
	for (i = 0; i < want; i++) {
		char c = ring[(cur + XK_HYPLOG_RING_LEN - want + i) % XK_HYPLOG_RING_LEN];

		if (c)
			buf[n++] = c;
	}
	return n;
}

/*
 * Where XHEE's log stands, to ask later what has been written since.  One read
 * where XHEE publishes it; a look at one place in the log, and now and then at
 * all of it, where it does not.  U64_MAX: there is no log to read.
 */
u64 xk_hyplog_mark(void)
{
	return xk_hyplog_end();
}

/* The same under the name the slower callers know it by (xk_hyplog_count()). */
u64 xk_hyplog_where(void)
{
	return xk_hyplog_end();
}

/*
 * Has XHEE, since @mark, been writing one thing only, and that from CPU @cpu:
 * that a guest's call for an idle state was turned down by firmware?  A guest
 * whose firmware tables name a state this phone does not have makes that call
 * for as long as it has nothing to do, some 180,000 times a second, and XHEE
 * writes a line each time (idle.c).  The newest half kilobyte is looked at,
 * which is the last 45 microseconds of such a guest.
 */
bool xk_hyplog_refusals(u64 mark, int cpu)
{
	static const char what[] = "[psci]: vCPU suspend standby failed";
	const char *ring;
	char text[512], tag[16];
	unsigned int n, i, start, lines = 0, own = 0;
	u64 cur, grown;

	if (!xk_hyplog || mark >= XK_HYPLOG_RING_LEN)
		return false;
	cur = xk_hyplog_end();
	if (cur >= XK_HYPLOG_RING_LEN)
		return false;
	grown = (cur + XK_HYPLOG_RING_LEN - mark) % XK_HYPLOG_RING_LEN;
	if (grown < 3 * sizeof(what))
		return false;		/* a handful of lines at least, all of them from this trip */
	n = min_t(u64, grown, sizeof(text) - 1);
	ring = xk_hyplog + XK_HYPLOG_RING;
	for (i = 0; i < n; i++)
		text[i] = ring[(cur + XK_HYPLOG_RING_LEN - n + i) % XK_HYPLOG_RING_LEN];
	text[n] = 0;
	snprintf(tag, sizeof(tag), "[cpu%d]", cpu);

	/* Whole lines only: from after the first line end, unless the piece starts a line. */
	start = 0;
	if (n < grown || text[0] != '[') {
		const char *nl = memchr(text, '\n', n);

		if (!nl)
			return false;
		start = nl - text + 1;
	}
	for (i = start; i < n; ) {
		const char *nl = memchr(text + i, '\n', n - i);
		unsigned int len;

		if (!nl)
			break;		/* the line being written */
		len = nl - (text + i);
		if (len < sizeof(what) - 1 ||
		    memcmp(nl - (sizeof(what) - 1), what, sizeof(what) - 1))
			return false;	/* XHEE had something else to say: not a guest that only waits */
		text[i + len] = 0;
		if (strstr(text + i, tag))
			own++;
		lines++;
		i += len + 1;
	}
	return lines >= 3 && own >= 3;
}

/*
 * Does this XHEE answer an access to its interrupt controller that names the
 * zero register with a data abort in the guest?  HyperOS 3's does and HyperOS
 * 4's takes it (docs/XHEE-VM-ABI.md, "Two builds"), and nothing can be asked
 * of either that would say so.  What is gone by: the same two builds differ
 * in how they keep their log, the one that refuses being the one that does
 * not publish where its log ends; and, whatever build it is, XHEE writes a
 * line each time it refuses, which is seen when a VM closes (xk_vm_release())
 * and remembered.  Without a log to read the answer is yes: a guest whose
 * distributor is answered out here runs on both.
 */
static bool xk_zero_refused;

bool xk_xhee_refuses_zero(void)
{
	return READ_ONCE(xk_zero_refused) || !xk_hyplog || !xk_hyplog_published();
}

/*
 * How often XHEE has written @what since @mark (xk_hyplog_where()), as far as
 * its log still has it: the ring is 124 KiB, and a count that went round it
 * comes out short.  May sleep.
 */
unsigned int xk_hyplog_count(u64 mark, const char *what)
{
	const size_t len = strlen(what);
	unsigned int n = 0;
	const char *ring, *at;
	u64 cur, grown, i;
	char *text;

	if (!xk_hyplog || mark >= XK_HYPLOG_RING_LEN)
		return 0;
	cur = xk_hyplog_end();
	if (cur >= XK_HYPLOG_RING_LEN)
		return 0;
	grown = (cur + XK_HYPLOG_RING_LEN - mark) % XK_HYPLOG_RING_LEN;
	if (grown < len)
		return 0;
	text = kvmalloc(grown + 1, GFP_KERNEL);
	if (!text)
		return 0;
	ring = xk_hyplog + XK_HYPLOG_RING;
	for (i = 0; i < grown; i++) {
		const char c = ring[(mark + i) % XK_HYPLOG_RING_LEN];

		text[i] = c ? c : ' ';
	}
	text[grown] = 0;
	for (at = text; (at = strstr(at, what)); at += len)
		n++;
	kvfree(text);
	return n;
}

static bool xk_hyplog_looks_right(const char *area)
{
	static const char sig[] = "[XHEE]";
	const char *ring = area + XK_HYPLOG_RING;
	unsigned int i;

	if (*(const u64 *)(area + XK_HYPLOG_CURSOR) >= XK_HYPLOG_RING_LEN)
		return false;
	for (i = 0; i + sizeof(sig) - 1 <= XK_HYPLOG_RING_LEN; i++)
		if (ring[i] == sig[0] && !memcmp(ring + i, sig, sizeof(sig) - 1))
			return true;
	return false;
}

static void xk_hyplog_init(void)
{
	struct device_node *np;
	struct resource res;
	void *area;

	if (!xk_hyplog_pa) {
		np = of_find_node_by_name(NULL, XK_HYPLOG_NODE);
		if (!np)
			return;
		if (!of_address_to_resource(np, 0, &res) &&
		    resource_size(&res) >= XK_HYPLOG_AREA + XK_HYPLOG_LEN)
			xk_hyplog_pa = res.start + XK_HYPLOG_AREA;
		of_node_put(np);
		if (!xk_hyplog_pa)
			return;
	}
	area = memremap(xk_hyplog_pa, XK_HYPLOG_LEN, MEMREMAP_WB);
	if (!area) {
		xk_warn("cannot map the XHEE log at %#llx\n", xk_hyplog_pa);
		return;
	}
	if (!xk_hyplog_looks_right(area)) {
		xk_dbg(1, "no XHEE log at %#llx\n", xk_hyplog_pa);
		memunmap(area);
		return;
	}
	xk_hyplog = area;
}

/* Put the end of XHEE's own log into the kernel log, if we know where it is. */
void xk_hyplog_tail(const char *why)
{
	const unsigned int want = 1536;
	unsigned int i, len, n = 0;
	char line[200];
	char *text;

	if (!xk_hyplog)
		return;
	text = kmalloc(want, GFP_KERNEL);
	if (!text)
		return;
	len = xk_hyplog_copy(text, want);

	xk_info("XHEE log tail (%s):\n", why);
	/* Start at a line boundary unless that would leave nothing. */
	for (i = 0; i < len && text[i] != '\n'; i++)
		;
	if (i >= len)
		i = 0;
	for (; i < len; i++) {
		char c = text[i];

		if (c == '\n' || n == sizeof(line) - 1) {
			line[n] = 0;
			if (n)
				xk_info("  | %s\n", line);
			n = 0;
			if (c == '\n')
				continue;
		}
		line[n++] = (c >= 32 && c < 127) ? c : '.';
	}
	line[n] = 0;
	if (n)
		xk_info("  | %s\n", line);
	kfree(text);
}

/* --------------------------------------------------------------- VM life */

void xk_vm_get(struct xk_vm *vm)
{
	kref_get(&vm->kref);
}

static void xk_vm_destroy(struct kref *kref)
{
	struct xk_vm *vm = container_of(kref, struct xk_vm, kref);
	unsigned int i;

	mutex_lock(&xk_vm_list_lock);
	list_del(&vm->node);
	mutex_unlock(&xk_vm_list_lock);

	/* No eventfd may fire into the VM, then XHEE lets go of the memory. */
	xk_irq_release(vm);
	mutex_lock(&vm->lock);
	if (vm->xhee_id > 0) {
		/* XHEE answers what it will not emulate with a data abort in the guest and a
		 * line in its log, and nothing out here is told.  Its log is the machine's,
		 * not this guest's: what is counted is what was written while the guest was. */
		const unsigned int refused = xk_hyplog_count(vm->log_mark, "abort emulation failed");
		const unsigned int zero = xk_hyplog_count(vm->log_mark, "reg_val >= NUM_GP_REGS");

		xk_dbg(1, "vm %d: XHEE's log went from %#llx to %#llx while the guest was there\n",
		       vm->xhee_id, vm->log_mark, xk_hyplog_where());
		if (zero && !xk_xhee_refuses_zero()) {
			WRITE_ONCE(xk_zero_refused, true);
			xk_warn("this XHEE turns the zero register down on its interrupt controller after all: from the next VM on a guest's distributor is answered here (gic_shadow)\n");
		}
		if (refused)
			xk_warn("vm %d: XHEE turned down %u access(es) to its interrupt controller while this guest ran and gave the guest an abort for each%s\n",
				vm->xhee_id, refused,
				zero ? "; some named the zero register, which this build of XHEE does not take there" : "");
		xk_info("vm %d: closing\n", vm->xhee_id);
		for (i = 0; i < XK_MAX_VCPUS && xk_debug; i++) {
			const struct xk_vcpu *c = vm->vcpus[i];

			if (c)
				xk_info("vm %d vcpu %d: runs %llu intr %llu mmio %llu ioeventfd %llu vtimer %llu ptimer %llu timer-retry %llu\n",
					vm->xhee_id, c->id, c->stat_runs, c->stat_intr,
					c->stat_mmio, c->stat_ioevent,
					c->stat_vtimer, c->stat_ptimer, c->stat_timer_retry);
		}
	}
	xk_vm_unrealize(vm);
	mutex_unlock(&vm->lock);

	for (i = 0; i < XK_MAX_VCPUS; i++)
		xk_vcpu_free(vm->vcpus[i]);
	mmdrop(vm->mm);
	kfree(vm);
}

void xk_vm_put(struct xk_vm *vm)
{
	kref_put(&vm->kref, xk_vm_destroy);
}

static int xk_check_extension(unsigned long ext)
{
	switch (ext) {
	case KVM_CAP_USER_MEMORY:
	case KVM_CAP_DESTROY_MEMORY_REGION_WORKS:
	case KVM_CAP_JOIN_MEMORY_REGIONS_WORKS:
	case KVM_CAP_SYNC_MMU:
	case KVM_CAP_ONE_REG:
	case KVM_CAP_IRQFD:
	case KVM_CAP_IRQFD_RESAMPLE:
	case KVM_CAP_IOEVENTFD:
	case KVM_CAP_IOEVENTFD_NO_LENGTH:
	case KVM_CAP_IMMEDIATE_EXIT:
	case KVM_CAP_DEVICE_CTRL:
	case KVM_CAP_ENABLE_CAP_VM:
	case KVM_CAP_CHECK_EXTENSION_VM:
	case KVM_CAP_MP_STATE:
	case KVM_CAP_ARM_PSCI:
	case KVM_CAP_ARM_PSCI_0_2:
	case KVM_CAP_ARM_USER_IRQ:
		return 1;
	case KVM_CAP_ARM_PMU_V3:
		return xk_gpmu_available();	/* the real one, for the asking (pmu.c) */
	case KVM_CAP_ARM_PROTECTED_VM:
		/*
		 * Not protected VMs: guest memory stays visible to Android.
		 * But XHEE shares pKVM's restrictions on memory slots, and a
		 * VMM that sees this capability plans around them.
		 */
		return 1;
	case KVM_CAP_ARM_VM_IPA_SIZE:
		return XHEE_IPA_BITS;
	case KVM_CAP_NR_VCPUS:
		return min_t(int, XK_MAX_VCPUS, xk_cpu_recommended());
	case KVM_CAP_MAX_VCPUS:
	case KVM_CAP_MAX_VCPU_ID:
		return XK_MAX_VCPUS;
	case KVM_CAP_NR_MEMSLOTS:
		return XK_MAX_SLOTS;
	}
	/* Notably absent: read-only slots, dirty logging, SVE negotiation,
	 * MTE, stolen time, guest debug, counter offsets. */
	return 0;
}

static long xk_vm_enable_cap(struct xk_vm *vm, const struct kvm_enable_cap *cap)
{
	if (cap->cap != KVM_CAP_ARM_PROTECTED_VM)
		return -EINVAL;

	switch (cap->flags) {
	case KVM_CAP_ARM_PROTECTED_VM_FLAGS_INFO: {
		struct kvm_protected_vm_info info = { };	/* no firmware */

		if (copy_to_user((void __user *)(unsigned long)cap->args[0],
				 &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}
	}
	/*
	 * XHEE has a pvmfw of its own but refuses to run a VM that was given
	 * it, and without it a guest's memory stays readable by Android.  A VM
	 * that was to be protected is better not started than started as if
	 * it were.
	 */
	pr_info_ratelimited(XK_TAG "a protected VM was asked for (flags %#x): XHEE keeps guest memory "
			    "visible to Android, so there is none to be had here\n", cap->flags);
	return -EINVAL;
}

static long xk_vm_ioctl(struct file *file, unsigned int ioctl, unsigned long arg)
{
	struct xk_vm *vm = file->private_data;
	void __user *argp = (void __user *)arg;
	long ret;

	if (vm->mm != current->mm)
		return -EIO;

	switch (ioctl) {
	case KVM_CHECK_EXTENSION:
		return xk_check_extension(arg);

	case KVM_CREATE_VCPU:
		mutex_lock(&vm->lock);
		ret = xk_create_vcpu(vm, arg);
		mutex_unlock(&vm->lock);
		return ret;

	case KVM_SET_USER_MEMORY_REGION: {
		struct kvm_userspace_memory_region mr;

		if (copy_from_user(&mr, argp, sizeof(mr)))
			return -EFAULT;
		mutex_lock(&vm->lock);
		ret = xk_set_memory_region(vm, &mr);
		mutex_unlock(&vm->lock);
		if (ret == -EBUSY)
			xk_dbg(1, "vm %d: memory slot %u at %#llx refused: the VM has started\n",
			       vm->xhee_id, mr.slot, (u64)mr.guest_phys_addr);
		return ret;
	}
	case KVM_CREATE_DEVICE: {
		struct kvm_create_device cd;

		if (copy_from_user(&cd, argp, sizeof(cd)))
			return -EFAULT;
		ret = xk_create_device(vm, &cd);
		if (!ret && copy_to_user(argp, &cd, sizeof(cd)))
			ret = -EFAULT;
		return ret;
	}
	case KVM_IRQ_LINE: {
		struct kvm_irq_level lvl;

		if (copy_from_user(&lvl, argp, sizeof(lvl)))
			return -EFAULT;
		return xk_irq_line(vm, &lvl);
	}
	case KVM_IRQFD: {
		struct kvm_irqfd data;

		if (copy_from_user(&data, argp, sizeof(data)))
			return -EFAULT;
		return xk_irqfd(vm, &data);
	}
	case KVM_IOEVENTFD: {
		struct kvm_ioeventfd data;

		if (copy_from_user(&data, argp, sizeof(data)))
			return -EFAULT;
		return xk_ioeventfd(vm, &data);
	}
	case KVM_SET_GSI_ROUTING:
		return 0;	/* GSI n is always SPI n */

	case KVM_ARM_PREFERRED_TARGET: {
		struct kvm_vcpu_init init = { .target = KVM_ARM_TARGET_GENERIC_V8 };

		return copy_to_user(argp, &init, sizeof(init)) ? -EFAULT : 0;
	}
	case KVM_ENABLE_CAP: {
		struct kvm_enable_cap cap;

		if (copy_from_user(&cap, argp, sizeof(cap)))
			return -EFAULT;
		return xk_vm_enable_cap(vm, &cap);
	}
	case KVM_GET_DIRTY_LOG:
		return -ENOENT;
	case KVM_HAS_DEVICE_ATTR:
	case KVM_SET_DEVICE_ATTR:
	case KVM_GET_DEVICE_ATTR:
		return -ENXIO;
	}
	return -ENOTTY;
}

static int xk_vm_release(struct inode *inode, struct file *file)
{
	xk_vm_put(file->private_data);
	return 0;
}

static const struct file_operations xk_vm_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= xk_vm_ioctl,
	.compat_ioctl	= xk_vm_ioctl,
	.release	= xk_vm_release,
	.llseek		= noop_llseek,
};

static long xk_create_vm(unsigned long type)
{
	struct xk_vm *vm;
	int fd;

	/* Bits 0-7 ask for an IPA width; everything else, protected VMs
	 * included, is something XHEE cannot provide. */
	if (type & ~0xffUL)
		return -EINVAL;
	if ((type & 0xff) > XHEE_IPA_BITS)
		return -EINVAL;
	if (xk_poisoned)
		return -ENODEV;

	vm = kzalloc(sizeof(*vm), GFP_KERNEL_ACCOUNT);
	if (!vm)
		return -ENOMEM;
	kref_init(&vm->kref);
	mutex_init(&vm->lock);
	spin_lock_init(&vm->irq_lock);
	INIT_LIST_HEAD(&vm->irqfds);
	INIT_LIST_HEAD(&vm->ioeventfds);
	vm->xhee_id = -1;
	vm->ppi_unsettled_until = jiffies;
	vm->owner = task_tgid_nr(current);
	vm->mm = current->mm;
	mmgrab(vm->mm);

	mutex_lock(&xk_vm_list_lock);
	list_add_tail(&vm->node, &xk_vm_list);
	mutex_unlock(&xk_vm_list_lock);

	fd = anon_inode_getfd("xhee-kvm-vm", &xk_vm_fops, vm, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		xk_vm_put(vm);
	return fd;
}

/* ------------------------------------------------------------ /dev node */

static long xk_dev_ioctl(struct file *file, unsigned int ioctl, unsigned long arg)
{
	switch (ioctl) {
	case KVM_GET_API_VERSION:
		return arg ? -EINVAL : KVM_API_VERSION;
	case KVM_CREATE_VM:
		return xk_create_vm(arg);
	case KVM_CHECK_EXTENSION:
		return xk_check_extension(arg);
	case KVM_GET_VCPU_MMAP_SIZE:
		return arg ? -EINVAL : PAGE_SIZE;
	}
	return -ENOTTY;
}

static const struct file_operations xk_dev_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= xk_dev_ioctl,
	.compat_ioctl	= xk_dev_ioctl,
	.llseek		= noop_llseek,
};

static struct miscdevice xk_miscdev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.fops	= &xk_dev_fops,
	.mode	= 0660,
};

/* ----------------------------------------------------------------- /proc */

static int xk_proc_show(struct seq_file *m, void *v)
{
	struct xk_vm *vm;
	unsigned int i;

	seq_printf(m, "xhee-kvm: device /dev/%s, ", xk_devname);
	xk_cpu_show(m);
	seq_printf(m, ", tick %u us on cpu %d%s\n", xk_tick_us, xk_kick_cpu,
		   xk_poisoned ? ", POISONED (restart the device)" : "");
	xk_timer_show(m);
	xk_hwtick_show(m);
	xk_gic_show(m);
	xk_gpmu_show(m);
	xk_idle_show_cpus(m);

	mutex_lock(&xk_vm_list_lock);
	list_for_each_entry(vm, &xk_vm_list, node) {
		seq_printf(m, "vm pid %d xhee_id %d%s%s%s vcpus %u stub %#llx guard_pages %u power %#llx psci %s\n",
			   vm->owner, vm->xhee_id,
			   vm->realized ? " running" : " configuring",
			   vm->dead ? " stopped" : "", vm->failed ? " FAILED" : "",
			   vm->nr_vcpus, vm->stub ? vm->stub_ipa : 0ULL, vm->guard_pages,
			   vm->power_ipa, vm->psci01 ? "0.1" : "as the VMM said");
		seq_printf(m, "  its devices' interrupts are handed to vcpu %d (changed %llu times)\n",
			   READ_ONCE(vm->irq_target), READ_ONCE(vm->stat_irq_moved));
		xk_sgic_show(m, vm);
		if (vm->mem_pages)
			seq_printf(m, "  memory %llu MiB in %llu extents, %llu MiB of it in 2 MiB blocks\n",
				   vm->mem_pages >> (20 - PAGE_SHIFT), vm->mem_extents,
				   vm->mem_block_pages >> (20 - PAGE_SHIFT));
		for (i = 0; i < XK_MAX_VCPUS; i++) {
			const struct xk_vcpu *c = vm->vcpus[i];

			if (!c)
				continue;
			seq_printf(m, "  vcpu %d%s", c->id,
				   c->power_off && !c->psci_on ? " off" : "");
			if (c->home_cpu >= 0)
				seq_printf(m, " on cpu %d", c->home_cpu);
			if (c->kind)
				seq_printf(m, " (core part %#x%s)", (c->kind >> 4) & 0xfff,
					   c->placed_told ? ", as its guest was told: its VMM could not pin it there" : "");
			seq_printf(m, " runs %llu intr %llu mmio %llu ioeventfd %llu vtimer %llu ptimer %llu timer-retry %llu timer-held %llu carried %llu\n",
				   c->stat_runs, c->stat_intr, c->stat_mmio,
				   c->stat_ioevent, c->stat_vtimer, c->stat_ptimer,
				   c->stat_timer_retry,
				   c->vtimer.held + c->ptimer.held, c->stat_carried);
			xk_idle_show(m, c);
			xk_gpmu_show_vcpu(m, c);
			if (c->amuserenr)
				seq_printf(m, "    activity monitors: its guest lets user space read them (AMUSERENR_EL0 %#llx); kept apart from Android's setting\n",
					   c->amuserenr);
		}
	}
	mutex_unlock(&xk_vm_list_lock);
	return 0;
}

/* /proc/xhee_kvm_hyplog: XHEE's log, oldest line first. */
static int xk_hyplog_show(struct seq_file *m, void *unused)
{
	char *text = kvmalloc(XK_HYPLOG_RING_LEN, GFP_KERNEL);

	if (!text)
		return -ENOMEM;
	seq_write(m, text, xk_hyplog_copy(text, XK_HYPLOG_RING_LEN));
	kvfree(text);
	return 0;
}

/* --------------------------------------------------------------- udmabuf */

/*
 * A guest buffer the host hands to the GPU is put together by udmabuf from the
 * pieces of guest memory it lies in, and the kernel takes 1024 pieces for one
 * buffer unless it is told otherwise. Nothing can be mapped into a running
 * guest here, so every buffer a guest shares with the GPU is one the guest
 * allocated itself, page by page, out of its ordinary memory: a few megabytes
 * of that are already more pieces than the kernel takes, and the buffer is
 * refused with EINVAL. DroidVM raises udmabuf's size limit whenever it starts a
 * guest with a GPU; the limit on pieces is raised here.
 */
static unsigned int xk_udmabuf_was;	/* the limit before this module raised it */

/*
 * /sys/module/udmabuf/parameters/list_limit, read or written the way sysfs
 * itself does it: through the attribute behind the file. A GKI kernel does not
 * let a module like this one open a file and write to it (kernel_write is not
 * on the list of symbols open to it); the objects of sysfs it does.
 */
static ssize_t xk_udmabuf_attr(char *text, size_t len, bool write)
{
	/* Not const here: show and store take it const from 6.14 only, and either takes this. */
	struct module_attribute *mattr;
	struct kernfs_node *dir, *kn;
	struct module_kobject *mk;
	struct kobject *kobj;
	ssize_t n = -ENOENT;

	/* Every module's directory is in the set this module's own one is in. */
	kobj = kset_find_obj(THIS_MODULE->mkobj.kobj.kset, "udmabuf");
	if (!kobj)
		return -ENOENT;
	mk = container_of(kobj, struct module_kobject, kobj);
	dir = kobj->sd ? kernfs_find_and_get(kobj->sd, "parameters") : NULL;
	kn = dir ? kernfs_find_and_get(dir, "list_limit") : NULL;
	if (kn && kernfs_type(kn) == KERNFS_FILE && kn->priv) {
		/* The private pointer of a sysfs file is its attribute. */
		mattr = container_of((struct attribute *)kn->priv,
				     struct module_attribute, attr);
		if (write)
			n = mattr->store ? mattr->store(mattr, mk, text, len) : -EPERM;
		else
			n = mattr->show ? mattr->show(mattr, mk, text) : -EPERM;
	}
	if (kn)
		kernfs_put(kn);
	if (dir)
		kernfs_put(dir);
	kobject_put(kobj);
	return n;
}

static int xk_udmabuf_get(unsigned int *limit)
{
	/* An attribute is shown into a page. */
	char *page = (char *)get_zeroed_page(GFP_KERNEL);
	ssize_t n;
	int ret;

	if (!page)
		return -ENOMEM;
	n = xk_udmabuf_attr(page, 0, false);
	if (n <= 0 || n >= PAGE_SIZE) {
		ret = n < 0 ? n : -ENODATA;
	} else {
		page[n] = 0;
		ret = kstrtouint(strim(page), 10, limit);
	}
	free_page((unsigned long)page);
	return ret;
}

static int xk_udmabuf_set(unsigned int limit)
{
	char text[24];
	ssize_t n = scnprintf(text, sizeof(text), "%u", limit);

	n = xk_udmabuf_attr(text, n, true);
	return n < 0 ? n : 0;
}

static void xk_udmabuf_raise(void)
{
	unsigned int now;
	int ret;

	if (!xk_udmabuf_list)
		return;
	ret = xk_udmabuf_get(&now);
	if (ret) {
		xk_dbg(1, "udmabuf: no list limit to read (%d)\n", ret);
		return;
	}
	if (now >= xk_udmabuf_list)
		return;
	ret = xk_udmabuf_set(xk_udmabuf_list);
	if (ret) {
		xk_warn("udmabuf: the list limit stays at %u (%d); a guest buffer of more "
			"pieces than that will not reach the GPU\n", now, ret);
		return;
	}
	xk_udmabuf_was = now;
	xk_info("udmabuf: list limit %u -> %u (guest buffers come in page-sized pieces here)\n",
		now, xk_udmabuf_list);
}

static void xk_udmabuf_restore(void)
{
	unsigned int now;

	/* A value somebody else has written since stays. */
	if (!xk_udmabuf_was || xk_udmabuf_get(&now) || now != xk_udmabuf_list)
		return;
	xk_udmabuf_set(xk_udmabuf_was);
}

/* ------------------------------------------------------------------ init */

static bool xk_is_xring(void)
{
	const char *model = NULL;

	if (!of_root || of_property_read_string(of_root, "model", &model) || !model)
		return false;
	return strnstr(model, "Xring", 256) || strnstr(model, "XRING", 256) ||
	       strnstr(model, "Franklin", 256);
}

static int __init xk_init(void)
{
	unsigned long bits = 0;
	long st;
	int ret;

	if (!xk_force && !xk_is_xring()) {
		xk_err("not an XRING device (model check); refusing to issue XHEE calls. "
		       "Override with force=1\n");
		return -ENODEV;
	}
	if (read_sysreg(CurrentEL) != CurrentEL_EL1) {
		xk_err("the kernel is not running at EL1, so there is no XHEE above it\n");
		return -ENODEV;
	}

	/* A read-only query that XHEE answers with the guest IPA width. */
	st = xk_hvc(XHEE_GET_IPA_BITS, 0, 0, 0, 0, &bits);
	if (st || bits != XHEE_IPA_BITS) {
		xk_err("XHEE did not answer as expected (status %ld, ipa bits %lu); "
		       "this build of XHEE is not supported\n", st, bits);
		return -ENODEV;
	}

	xk_gic_init();		/* before the timer of the SoC's is looked for: its interrupt's priority is set through it */
	ret = xk_cpu_init();
	if (ret) {
		xk_hwtick_exit();	/* it is looked for in there */
		xk_gic_exit();
		return ret;
	}
	ret = xk_timer_init();
	if (ret) {
		xk_hwtick_exit();
		xk_gic_exit();
		return ret;
	}
	xk_idle_init();
	xk_gpmu_init();

	xk_hyplog_init();

	xk_miscdev.name = xk_devname;
	ret = misc_register(&xk_miscdev);
	if (ret) {
		xk_err("cannot register /dev/%s (%d)\n", xk_devname, ret);
		goto err_timer;
	}
	xk_proc = proc_create_single("xhee_kvm", 0444, NULL, xk_proc_show);
	if (xk_hyplog)
		xk_proc_hyplog = proc_create_single("xhee_kvm_hyplog", 0400, NULL,
						    xk_hyplog_show);
	xk_udmabuf_raise();

	xk_info("ready: /dev/%s, %d-bit guest addresses, guests on cpus %*pbl (%*pbl first), "
		"tick %u us from cpu %d, dcache line %lu, activity monitors %s, XHEE log %s\n",
		xk_devname, XHEE_IPA_BITS, cpumask_pr_args(&xk_guest_cpus),
		cpumask_pr_args(&xk_pool_cpus),
		xk_tick_us, xk_kick_cpu, xk_dcache_line, xk_amu_ok ? "in use" : "not usable",
		!xk_hyplog ? "not found" :
		xk_hyplog_published() ? "found" : "found (it does not say where it ends: that is followed in its text)");
	xk_info("this XHEE %s the zero register on its interrupt controller: %s\n",
		xk_xhee_refuses_zero() ? "is taken to turn down" : "takes",
		xk_xhee_refuses_zero() ?
		"every guest has its distributor answered here, a guest of one vCPU its redistributor too" :
		"a guest of one vCPU started through firmware has its interrupt controller answered here, any other has XHEE's own");
	return 0;

err_timer:
	if (xk_hyplog)
		memunmap(xk_hyplog);
	xk_idle_exit();
	xk_timer_exit();
	xk_gic_exit();
	return ret;
}

static void __exit xk_exit(void)
{
	xk_udmabuf_restore();
	if (xk_proc_hyplog)
		proc_remove(xk_proc_hyplog);
	if (xk_proc)
		proc_remove(xk_proc);
	misc_deregister(&xk_miscdev);
	xk_idle_exit();
	xk_timer_exit();
	xk_gic_exit();
	if (xk_hyplog)
		memunmap(xk_hyplog);
	xk_info("unloaded\n");
}

module_init(xk_init);
module_exit(xk_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("ennea");
MODULE_DESCRIPTION("KVM user ABI on the XRING XHEE hypervisor");
/* With a version, modpost adds a srcversion; DroidVM compares the loaded one
 * with the file it ships and swaps a build that an update has left behind. */
MODULE_VERSION("0.16");

// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: turning a configured KVM-style VM into an XHEE VM.
 *
 * A VMM configures a KVM VM piecemeal and in no fixed order.  XHEE wants its
 * calls in one order, all before the first vCPU runs, and offers no way to
 * change anything afterwards.  So nothing reaches XHEE until the first
 * KVM_RUN; this file then issues the whole sequence:
 *
 *   create VM -> vGIC distributor -> vGIC redistributors -> vCPUs in index
 *   order -> memory -> device tree -> boot registers
 *
 * The redistributor address has to be known before a vCPU is created, and the
 * distributor has to be registered (above every redistributor frame) before
 * that, or vCPU creation fails.
 */
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <asm/ptrace.h>

#include "xk.h"

/* crosvm's AArch64 device layout, used when the VMM's device tree is unreadable. */
static const struct xk_range xk_default_mmio[] = {
	{ 0x00000000, 0x00010000 },	/* serial, RTC and other platform devices */
	{ 0x00010000, 0x00110000 },	/* PCI configuration space, bus 0 */
	{ 0x02000000, 0x04000000 },	/* 32-bit PCI memory window */
};

static unsigned int xk_range_sub(struct xk_range *r, unsigned int n,
				 unsigned int max, u64 s, u64 e)
{
	unsigned int i = 0;

	while (i < n) {
		if (e <= r[i].start || s >= r[i].end) {
			i++;
		} else if (s <= r[i].start && e >= r[i].end) {
			r[i] = r[--n];
		} else if (s > r[i].start && e < r[i].end) {
			if (n < max) {
				r[n].start = e;
				r[n].end = r[i].end;
				n++;
			}
			r[i].end = s;
			i++;
		} else {
			if (s <= r[i].start)
				r[i].start = e;
			else
				r[i].end = s;
			i++;
		}
	}
	return n;
}

static int xk_range_cmp_size(const void *a, const void *b)
{
	const struct xk_range *x = a, *y = b;
	u64 sx = x->end - x->start, sy = y->end - y->start;

	return sx < sy ? -1 : sx > sy;
}

/* The arm64 Linux boot image header, as far as it matters here. */
#define XK_IMAGE_SIZE_OFF	16		/* u64, little endian */
#define XK_IMAGE_MAGIC_OFF	56
#define XK_IMAGE_MAGIC		0x644d5241U	/* "ARM\x64" */
#define XK_SCAN_MAX		(256ULL << 20)
#define XK_SCAN_CHUNK		(64U << 10)
#define XK_SCAN_OVERLAP		32U

/*
 * What is the guest about to start: a Linux kernel, entered directly?  And if
 * so, does it have the two drivers that work the power register?  A driver
 * that is built in leaves its match string in the image.
 *
 * DroidVM's firmware wears the header of a Linux image too, so that anything
 * able to start a kernel can start it; what tells the two apart is the banner
 * every kernel carries.
 */
static void xk_payload_scan(struct xk_vm *vm, bool *linux_kernel, bool *power_drivers)
{
	static const char banner[] = "Linux version ";
	static const char off[] = "syscon-poweroff", reboot[] = "syscon-reboot";
	const size_t longest = sizeof(off);
	bool has_banner = false, has_off = false, has_reboot = false;
	u64 gpa = vm->vcpus[0]->pc, size;
	size_t have = 0;
	u8 hdr[64], *buf;

	*linux_kernel = false;
	*power_drivers = false;
	if (xk_guest_read(vm, gpa, hdr, sizeof(hdr)) ||
	    get_unaligned_le32(hdr + XK_IMAGE_MAGIC_OFF) != XK_IMAGE_MAGIC)
		return;
	size = get_unaligned_le64(hdr + XK_IMAGE_SIZE_OFF);
	if (!size || size > XK_SCAN_MAX)
		size = XK_SCAN_MAX;
	buf = kvmalloc(XK_SCAN_CHUNK + XK_SCAN_OVERLAP, GFP_KERNEL);
	if (!buf)
		return;

	while (size && !(has_banner && has_off && has_reboot)) {
		size_t chunk = min_t(u64, size, XK_SCAN_CHUNK), n, i;

		if (xk_guest_read(vm, gpa, buf + have, chunk))
			break;		/* the end of guest memory */
		n = have + chunk;
		for (i = 0; i + longest <= n; i++) {
			const u8 *p = buf + i;

			/* The match strings with their terminators, the banner
			 * without. */
			if (*p == 'L')
				has_banner |= !memcmp(p, banner, sizeof(banner) - 1);
			else if (*p != 's')
				continue;
			else if (!memcmp(p, off, sizeof(off)))
				has_off = true;
			else if (!memcmp(p, reboot, sizeof(reboot)))
				has_reboot = true;
		}
		have = min_t(size_t, n, XK_SCAN_OVERLAP);
		memmove(buf, buf + n - have, have);
		gpa += chunk;
		size -= chunk;
		cond_resched();
	}
	kvfree(buf);
	*linux_kernel = has_banner;
	*power_drivers = has_off && has_reboot;
}

/* ... looked at once for a VM: the image does not change before it runs. */
static void xk_payload(struct xk_vm *vm, bool *linux_kernel, bool *power_drivers)
{
	if (!vm->payload_scanned) {
		xk_payload_scan(vm, &vm->payload_linux, &vm->payload_power);
		vm->payload_scanned = true;
	}
	*linux_kernel = vm->payload_linux;
	*power_drivers = vm->payload_power;
}

/*
 * What a guest is told about PSCI.
 *
 * The conduit.  XHEE answers a guest's hypercalls with pKVM's guest services,
 * memory sharing included, and a kernel built with pKVM guest support uses
 * them when it finds them.  They are made for a host that has handed its
 * guests' memory over; here Android keeps all of it and the VMM works on it,
 * so a guest must not use them.  Those
 * services are only looked for when the device tree says firmware is reached
 * by HVC.  XHEE serves PSCI to a guest by SMC just as well, and refuses the
 * hypervisor service range on that path, so the tree is changed to say "smc"
 * and the guest never learns the services exist.
 *
 * The calls.  XHEE gives a guest's CPU_OFF, and its CPU_SUSPEND and
 * SYSTEM_SUSPEND, to the code that serves Android: the *physical* core is
 * powered down under the kernel that is running on it, and the phone restarts.
 * A Linux guest makes that call whenever it takes a CPU offline, which is what
 * suspend to RAM, hibernation and kexec begin with, and nothing on the host
 * can step in: the call goes from the guest to XHEE to firmware.  What can be
 * done is not to tell the guest of the call.  The device-tree binding for PSCI
 * 0.1 names each function the firmware has, one property each; a tree that
 * names CPU_ON and nothing else leaves Linux able to start its processors and
 * unable to stop one, so it refuses to take a CPU offline and offers no
 * suspend but suspend-to-idle.  The node keeps "arm,psci-0.2" as its second
 * compatible string: Linux goes by the first, firmware and other systems,
 * which look for the second, see what they saw before.
 *
 * That binding has no call to switch the machine off or restart it either.
 * Firmware does not need one from the tree (it uses the standard calls, and an
 * operating system it starts reaches them through the UEFI runtime).  A Linux
 * kernel started directly does, so the tree also gets the power register,
 * described the way Linux's syscon-poweroff and syscon-reboot drivers want it,
 * and such a kernel is only given the 0.1 view if it has those drivers.
 *
 * The pool.  A VMM that is told to (crosvm's --swiotlb, which DroidVM passes
 * by default) describes a "restricted-dma-pool": memory set aside that every
 * buffer a guest hands a device is first copied into, for hypervisors whose
 * host cannot read a guest's own memory.  Here it can read all of it, so the
 * copy buys nothing, costs every disk, network and display transfer one
 * memcpy, and breaks whatever relies on the device seeing the guest's very
 * pages (graphics memory the guest allocates and the GPU renders into).  The
 * node is marked disabled: Linux then reserves nothing and maps for devices
 * directly.  Parameter dma_pool=1 leaves it as the VMM wrote it.
 *
 * Returns true if the tree was changed in a way that moves things in it.
 */
static bool xk_fdt_adapt(struct xk_vm *vm, u64 fdt_gpa, const u8 *blob, u32 total,
			 const struct xk_fdt_info *info)
{
	struct xk_fdt_edit e = {
		.psci_smc = xk_psci_smc,
		.phandle = info->max_phandle + 1,
		.addr_cells = info->addr_cells,
		.size_cells = info->size_cells,
	};
	bool describable = vm->power_ipa && !info->power_nodes &&
			   info->max_phandle < 0xfffffffeU &&
			   (info->addr_cells == 2 ||
			    (info->addr_cells == 1 && !upper_32_bits(vm->power_ipa))) &&
			   (info->size_cells == 1 || info->size_cells == 2);
	bool linux_kernel = false, power_drivers = false, moved = false;
	bool scanned = false;
	u8 *out = NULL, *tail = NULL;
	size_t n;

	if (xk_psci01 && vm->stub && info->psci && info->psci_std && !info->psci_ids) {
		xk_payload(vm, &linux_kernel, &power_drivers);
		scanned = true;
		e.psci01 = xk_psci01 > 1 || !linux_kernel ||
			   (power_drivers && (describable || info->power_nodes));
		if (!e.psci01)
			xk_warn("vm %d: this guest kernel could not switch itself off without PSCI (%s), so PSCI stays as the VMM described it: do not take a CPU offline, suspend to RAM or hibernate in this guest\n",
				vm->xhee_id, power_drivers ? "no room for the power register" :
				"no syscon-poweroff and syscon-reboot drivers in it");
	}
	if (e.psci01 && describable)
		e.power_ipa = vm->power_ipa;
	e.no_dma_pool = info->dma_pool && !xk_dma_pool;
	e.no_wdt = info->wdt_intid && xk_wdt_off;
	/*
	 * Devices of the VMM's inside the PCI bridge's memory window (fdt.h).
	 * A Linux kernel started directly leaves the PCI devices where the
	 * VMM put them, clear of the others, and is to see the window as it
	 * is; anything else is firmware, which hands the window out again.
	 */
	if (xk_pci_carve && info->pci_ranges_len && vm->stub) {
		if (!scanned)
			xk_payload(vm, &linux_kernel, &power_drivers);
		if (!linux_kernel) {
			e.pci_ranges = info->pci_ranges;
			e.pci_ranges_len = info->pci_ranges_len;
		}
	}
	/* The performance monitors' interrupts, for a guest that has them (pmu.c). */
	if (vm->pmu && info->pmu && vm->nr_vcpus <= XK_FDT_CPUS) {
		e.pmu_nr = vm->nr_vcpus;
		e.pmu_gsi = XK_GPMU_GSI;
		e.cpu_phandle = info->cpu_phandle;
	}

	if (e.psci01 || e.no_dma_pool || e.no_wdt || e.pmu_nr || e.pci_ranges) {
		out = kvmalloc(total + XK_FDT_EDIT_ROOM, GFP_KERNEL);
		tail = kvmalloc(XK_FDT_EDIT_ROOM, GFP_KERNEL);
		n = out && tail ? xk_fdt_edit(blob, total, out, total + XK_FDT_EDIT_ROOM, &e) : 0;
		/*
		 * The tree grows by a few dozen bytes.  A VMM leaves room
		 * after it (crosvm two megabytes); make sure of it all the
		 * same: what the tree grows into must be memory nobody has
		 * written to.
		 */
		if (n > total && (xk_guest_read(vm, fdt_gpa + total, tail, n - total) ||
				  memchr_inv(tail, 0, n - total)))
			n = 0;
		if (n && !xk_guest_write(vm, fdt_gpa, out, n)) {
			moved = true;
			vm->psci01 = e.psci01;
			if (e.psci01)
				xk_info("vm %d: the guest is told of PSCI CPU_ON only (no call that powers a core down)%s\n",
					vm->xhee_id, e.power_ipa ?
					"; power off and restart also through the power register" : "");
			if (e.no_dma_pool)
				xk_info("vm %d: the pool for copying device I/O through is switched off in the device tree (this host reads all of a guest's memory)\n",
					vm->xhee_id);
			if (e.no_wdt)
				xk_info("vm %d: the VMM's watchdog node asks for per-CPU interrupt %u of 16, which a guest takes for shared interrupt %u, some device's: the node is switched off (no guest's driver takes it as it is)\n",
					vm->xhee_id, info->wdt_intid - 16, info->wdt_intid);
			if (e.pci_ranges)
				xk_info("vm %d: %u device register block(s) of the VMM's lie inside the PCI bridge's memory window %#llx-%#llx, which firmware hands out afresh: the guest is told the window is %#llx-%#llx\n",
					vm->xhee_id, info->pci_inside,
					info->pci_was.start, info->pci_was.end - 1,
					info->pci_now.start, info->pci_now.end - 1);
			if (e.pmu_nr) {
				WRITE_ONCE(vm->pmu_spi, true);
				xk_info("vm %d: the guest has the performance monitors; their interrupts are described as shared ones, %u to %u, one per CPU\n",
					vm->xhee_id, 32 + XK_GPMU_GSI, 32 + XK_GPMU_GSI + e.pmu_nr - 1);
			}
		} else {
			xk_warn("vm %d: the device tree could not be rewritten; it stays as the VMM described it\n",
				vm->xhee_id);
		}
		kvfree(tail);
		kvfree(out);
	}
	if (!moved && info->psci_method && xk_psci_smc &&
	    !memcmp(blob + info->psci_method, "hvc", 4)) {
		xk_guest_write(vm, fdt_gpa + info->psci_method, "smc", 4);
		xk_dbg(1, "vm %d: PSCI conduit in the device tree changed to SMC\n",
		       vm->xhee_id);
	}
	return moved;
}

/*
 * Read the device tree the VMM left at @fdt_gpa: collect the MMIO ranges of
 * the guest's devices into @r (when @r is not NULL) and see to what it says
 * about PSCI.  Returns the number of ranges.
 */
static unsigned int xk_scan_guest_fdt(struct xk_vm *vm, u64 fdt_gpa,
				      struct xk_range *r, unsigned int max)
{
	u64 cap = (u64)xk_guard_max_pages << PAGE_SHIFT;
	struct xk_fdt_info info;
	struct xk_range none;
	u8 hdr[8];
	void *blob;
	u32 total;
	int n = -ENOENT, i;

	if (!xk_guest_read(vm, fdt_gpa, hdr, sizeof(hdr)) &&
	    get_unaligned_be32(hdr) == 0xd00dfeedU) {
		total = get_unaligned_be32(hdr + 4);
		if (total >= 40 && total <= XHEE_DTB_MAX_SIZE) {
			blob = kvmalloc(total, GFP_KERNEL);
			if (blob) {
				if (!xk_guest_read(vm, fdt_gpa, blob, total))
					n = xk_fdt_collect_mmio(blob, total,
							r ? r : &none, r ? max : 0,
							cap, &info);
				/* A device of the VMM's where the power register
				 * would go: the VMM's it is. */
				for (i = 0; r && i < n; i++)
					if (vm->power_ipa < r[i].end &&
					    vm->power_ipa + XK_POWER_SIZE > r[i].start)
						vm->power_ipa = 0;
				if (n >= 0 && r && info.ranges_lost)
					xk_warn("vm %d: the device tree names more device registers than the %u ranges kept; a device beyond them will not answer the guest\n",
						vm->xhee_id, max);
				if (n >= 0) {
					xk_cpus_told(vm, info.cpu_capacity, XK_FDT_CPUS);
					xk_fdt_adapt(vm, fdt_gpa, blob, total, &info);
				}
				kvfree(blob);
			}
		}
	}
	if (n < 0)
		xk_warn("vm %d: no usable device tree at guest %#llx\n",
			vm->xhee_id, fdt_gpa);
	if (!r)
		return 0;
	if (n > 0)
		return n;

	xk_warn("vm %d: guarding crosvm's default MMIO layout\n", vm->xhee_id);
	n = min_t(unsigned int, max, ARRAY_SIZE(xk_default_mmio));
	memcpy(r, xk_default_mmio, n * sizeof(*r));
	return n;
}

/* Fill the stub region: code, register block, device tree for XHEE, guard table. */
static int xk_stub_build(struct xk_vm *vm)
{
	const struct xk_vcpu *v0 = vm->vcpus[0];
	const size_t code = xk_stub_end - xk_stub_begin;
	void *base = page_address(vm->stub);
	struct xk_range *r;
	unsigned int n, i, total = 0;
	u64 budget = xk_guard_max_pages;
	u64 *tbl, *regs;

	if (code > XK_STUB_REGS_OFF)
		return -ENOSPC;
	memset(base, 0, XK_STUB_SIZE);
	memcpy(base, xk_stub_begin, code);

	regs = base + XK_STUB_REGS_OFF;
	regs[0] = v0->gpr[0];
	regs[1] = v0->gpr[1];
	regs[2] = v0->gpr[2];
	regs[3] = v0->gpr[3];
	regs[4] = v0->pc;
	if (xk_group1) {
		regs[5] = vm->xgicd_base;
		regs[6] = vm->xgicr_base;	/* vCPU 0 has the first frame */
		regs[7] = xk_sgic_seed(vm, &regs[8]);
	}

	/* XHEE maps and cache-flushes "the kernel": make that the whole stub. */
	if (!xk_build_cfg_fdt(base + XK_STUB_FDT_OFF, PAGE_SIZE,
			      lower_32_bits(vm->stub_ipa), XK_STUB_SIZE))
		return -ENOSPC;

	r = kcalloc(XK_MAX_RANGES, sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	n = xk_scan_guest_fdt(vm, v0->gpr[0], r, XK_MAX_RANGES / 2);

	for (i = 0; i < n; i++) {
		r[i].start = round_down(r[i].start, PAGE_SIZE);
		r[i].end = min_t(u64, round_up(r[i].end, PAGE_SIZE),
				 BIT_ULL(XHEE_IPA_BITS));
		if (r[i].end < r[i].start)
			r[i].end = r[i].start;
	}
	/* The power register is answered here, whoever else describes the page. */
	if (vm->power_ipa) {
		n = xk_range_sub(r, n, XK_MAX_RANGES, vm->power_ipa,
				 vm->power_ipa + XK_POWER_SIZE);
		if (n < XK_MAX_RANGES) {
			r[n].start = vm->power_ipa;
			r[n].end = vm->power_ipa + XK_POWER_SIZE;
			n++;
		} else {
			vm->power_ipa = 0;
		}
	}
	/* Registering a page unmaps it from the guest: never RAM, never the stub.
	 * The vGIC is emulated inside XHEE and needs no registration. */
	for (i = 0; i < XK_MAX_SLOTS; i++)
		if (vm->slots[i].used)
			n = xk_range_sub(r, n, XK_MAX_RANGES, vm->slots[i].gpa,
					 vm->slots[i].gpa + vm->slots[i].size);
	if (xk_sgic_dist_only(vm)) {
		/* Its redistributors where the guest has them, a frame a vCPU, and
		 * its distributor somewhere else altogether. */
		n = xk_range_sub(r, n, XK_MAX_RANGES, vm->xgicr_base,
				 vm->xgicr_base + (u64)vm->nr_vcpus * XHEE_GICR_FRAME_SIZE);
		n = xk_range_sub(r, n, XK_MAX_RANGES, vm->xgicd_base,
				 vm->xgicd_base + XHEE_GICD_SIZE);
	} else {
		n = xk_range_sub(r, n, XK_MAX_RANGES, vm->xgicr_base,
				 vm->xgicd_base + XHEE_GICD_SIZE);
	}
	if (vm->sgic) {
		/* ... which this guest is not shown, all of it or the distributor.
		 * What it is shown instead is answered out here (sgic.c), so those
		 * pages are registered like a device's. */
		const bool both = !xk_sgic_dist_only(vm);

		n = xk_range_sub(r, n, XK_MAX_RANGES, vm->gicd_base,
				 vm->gicd_base + XHEE_GICD_SIZE);
		if (both)
			n = xk_range_sub(r, n, XK_MAX_RANGES, vm->gicr_base,
					 vm->gicr_base + XHEE_GICR_FRAME_SIZE);
		if (n + 2 <= XK_MAX_RANGES) {
			r[n].start = vm->gicd_base;
			r[n].end = vm->gicd_base + XHEE_GICD_SIZE;
			n++;
			if (both) {
				r[n].start = vm->gicr_base;
				r[n].end = vm->gicr_base + XHEE_GICR_FRAME_SIZE;
				n++;
			}
		}
	}
	n = xk_range_sub(r, n, XK_MAX_RANGES, vm->stub_ipa,
			 vm->stub_ipa + XK_STUB_SIZE);

	/* Small ranges get their pages first; whatever is left goes to the big
	 * windows.  The table is then written largest first, so the small, busy
	 * device pages are registered last and found first. */
	sort(r, n, sizeof(*r), xk_range_cmp_size, NULL);
	for (i = 0; i < n; i++) {
		u64 pages = (r[i].end - r[i].start) >> PAGE_SHIFT;

		if (pages > budget) {
			/* The usual case is a 64-bit PCI window, which holds
			 * memory-backed BARs and nothing that needs trapping. */
			xk_dbg(1, "vm %d: MMIO %#llx-%#llx: only the first %llu of %llu pages can be trapped\n",
			       vm->xhee_id, r[i].start, r[i].end, budget, pages);
			pages = budget;
		}
		r[i].end = r[i].start + (pages << PAGE_SHIFT);
		budget -= pages;
	}

	tbl = base + XK_STUB_TABLE_OFF;
	for (i = n; i-- > 0; ) {
		u64 pages = (r[i].end - r[i].start) >> PAGE_SHIFT;

		if (!pages)
			continue;
		if ((void *)(tbl + 4) > base + XK_STUB_SIZE)
			break;
		*tbl++ = r[i].start;
		*tbl++ = pages;
		total += pages;
		xk_dbg(1, "vm %d: guard %#llx + %llu pages\n", vm->xhee_id,
		       r[i].start, pages);
	}
	*tbl++ = 0;
	*tbl = 0;
	vm->guard_pages = total;
	kfree(r);
	return 0;
}

static long xk_create_vgic(struct xk_vm *vm)
{
	struct xhee_dev_desc *d = (void *)get_zeroed_page(GFP_KERNEL);
	long st;

	if (!d)
		return -ENOMEM;

	d->type = XHEE_DEV_VGICD;
	d->base = vm->xgicd_base;
	d->size = XHEE_GICD_SIZE;
	st = xk_hvc(XHEE_VM_CREATE_DEVICE, vm->xhee_id, virt_to_phys(d), 0, 0, NULL);
	if (st) {
		xk_err("vm %d: vGIC distributor at %#llx refused (%ld)\n",
		       vm->xhee_id, vm->xgicd_base, st);
		xk_poison("XHEE device registration failed");
		goto out;
	}

	memset(d, 0, sizeof(*d));
	d->type = XHEE_DEV_VGICR;
	d->base = vm->xgicr_base;
	d->size = XHEE_GICR_FRAME_SIZE;
	st = xk_hvc(XHEE_VM_CREATE_DEVICE, vm->xhee_id, virt_to_phys(d), 0, 0, NULL);
	if (st) {
		xk_err("vm %d: vGIC redistributors at %#llx refused (%ld)\n",
		       vm->xhee_id, vm->xgicr_base, st);
		xk_poison("XHEE device registration failed");
	}
out:
	free_page((unsigned long)d);
	return st;
}

static long xk_set_reg(struct xk_vm *vm, int vcpu, u64 reg, u64 val)
{
	long st = xk_hvc(XHEE_VCPU_SET_REG, vm->xhee_id, vcpu, reg, val, NULL);

	if (st)
		xk_err("vm %d vcpu %d: set register %#llx refused (%ld)\n",
		       vm->xhee_id, vcpu, reg, st);
	return st;
}

/* Only EL1h with the caller's interrupt masks: XHEE loads this value into
 * SPSR_EL2 for its exception return without looking at it. */
static u64 xk_sanitise_pstate(u64 pstate)
{
	return (pstate & (PSR_D_BIT | PSR_A_BIT | PSR_I_BIT | PSR_F_BIT)) |
	       PSR_MODE_EL1h;
}

static int xk_check_config(struct xk_vm *vm)
{
	unsigned int i;

	if (!vm->nr_vcpus || !vm->vcpus[0]) {
		xk_err("no vCPU 0\n");
		return -EINVAL;
	}
	for (i = 0; i < vm->nr_vcpus; i++) {
		if (!vm->vcpus[i]) {
			xk_err("vCPU ids must be 0..n-1 with no holes (vCPU %u missing)\n", i);
			return -EINVAL;
		}
		if (!vm->vcpus[i]->inited)
			return -ENOEXEC;
	}
	if (!vm->vgic_created || !vm->gicd_base || !vm->gicr_base) {
		xk_err("a GICv3 with distributor and redistributor addresses is required\n");
		return -ENODEV;
	}
	if (vm->gicr_base + (u64)vm->nr_vcpus * XHEE_GICR_FRAME_SIZE > vm->gicd_base) {
		xk_err("XHEE needs every redistributor frame below the distributor "
		       "(GICD %#llx, GICR %#llx x %u)\n",
		       vm->gicd_base, vm->gicr_base, vm->nr_vcpus);
		return -EINVAL;
	}
	for (i = 0; i < XK_MAX_SLOTS; i++)
		if (vm->slots[i].used)
			return 0;
	xk_err("no guest memory\n");
	return -EINVAL;
}

void xk_vm_unrealize(struct xk_vm *vm)
{
	if (vm->xhee_id > 0) {
		long st = xk_hvc(XHEE_VM_DESTROY, vm->xhee_id, 0, 0, 0, NULL);

		if (st)
			xk_err("vm %d: destroy returned %ld\n", vm->xhee_id, st);
		else
			xk_dbg(1, "vm %d: destroyed\n", vm->xhee_id);
		vm->xhee_id = -1;
	}
	xk_mem_unpin_all(vm);
	if (vm->stub) {
		__free_pages(vm->stub, XK_STUB_ORDER);
		vm->stub = NULL;
	}
	vm->power_ipa = 0;
	xk_sgic_free(vm);
	vm->payload_scanned = false;
	vm->realized = false;
	if (vm->watching) {
		vm->watching = false;
		xk_watch_put();
	}
}

/*
 * Create the XHEE VM for @vm.  Called from KVM_RUN, so in the VMM's context.
 * Returns 0 once the VM can be run; any failure is permanent for this VM.
 */
int xk_vm_realize(struct xk_vm *vm)
{
	struct xk_vcpu *v0;
	unsigned long id = 0;
	u64 dtb_ipa, dtb_size, x0, pc;
	unsigned int i;
	long st;
	int ret;

	mutex_lock(&vm->lock);
	if (vm->realized) {
		ret = 0;
		goto unlock;
	}
	if (vm->failed || xk_poisoned) {
		xk_dbg(1, "not building a VM: %s\n", vm->failed ?
		       "this one already failed" : "XHEE is in an unknown state");
		ret = -EIO;
		goto unlock;
	}
	ret = xk_check_config(vm);
	if (ret)
		goto unlock;	/* not fatal: the VMM may still fix it */
	v0 = vm->vcpus[0];

	xk_dbg(2, "building a VM for pid %d: %u vCPU(s), GICD %#llx GICR %#llx\n",
	       vm->owner, vm->nr_vcpus, vm->gicd_base, vm->gicr_base);
	ret = xk_mem_pin_all(vm);
	if (ret) {
		xk_err("cannot pin guest memory (%d)\n", ret);
		goto fail;
	}

	if (xk_guard) {
		vm->stub_ipa = xk_stub_ipa;
		if (!PAGE_ALIGNED(vm->stub_ipa) ||
		    vm->stub_ipa + XK_STUB_SIZE > BIT_ULL(XHEE_IPA_BITS) ||
		    xk_gpa_in_ram(vm, vm->stub_ipa, XK_STUB_SIZE) ||
		    (vm->stub_ipa < vm->gicd_base + XHEE_GICD_SIZE &&
		     vm->stub_ipa + XK_STUB_SIZE > vm->gicr_base)) {
			xk_err("stub_ipa %#llx collides with the guest's memory map; "
			       "pick another with the stub_ipa= parameter\n",
			       vm->stub_ipa);
			ret = -EINVAL;
			goto fail;
		}
		vm->stub = alloc_pages(GFP_KERNEL | __GFP_ZERO, XK_STUB_ORDER);
		if (!vm->stub) {
			ret = -ENOMEM;
			goto fail;
		}
		/* The power register needs a page nothing else is in; without
		 * one there is none, and the guest keeps PSCI's own calls. */
		vm->power_ipa = xk_power_ipa;
		if (!PAGE_ALIGNED(vm->power_ipa) ||
		    vm->power_ipa + XK_POWER_SIZE > BIT_ULL(XHEE_IPA_BITS) ||
		    xk_gpa_in_ram(vm, vm->power_ipa, XK_POWER_SIZE) ||
		    (vm->power_ipa < vm->gicd_base + XHEE_GICD_SIZE &&
		     vm->power_ipa + XK_POWER_SIZE > vm->gicr_base) ||
		    (vm->power_ipa < vm->stub_ipa + XK_STUB_SIZE &&
		     vm->power_ipa + XK_POWER_SIZE > vm->stub_ipa))
			vm->power_ipa = 0;
	}

	st = xk_hvc(XHEE_VM_CREATE, 0, 0, 0, 0, &id);
	if (st || id < 1 || id > XHEE_MAX_VMS) {
		xk_err("XHEE would not create a VM (%ld, id %lu); at most %d may exist\n",
		       st, id, XHEE_MAX_VMS);
		ret = -ENOSPC;
		goto fail;
	}
	vm->xhee_id = id;
	vm->log_mark = xk_hyplog_where();
	xk_info("vm %d: created for pid %d, %u vCPU(s)\n", vm->xhee_id,
		vm->owner, vm->nr_vcpus);

	/* Where XHEE's interrupt controller goes: where the guest was told, unless
	 * this guest's registers are to be answered out here (sgic.c). */
	vm->xgicd_base = vm->gicd_base;
	vm->xgicr_base = vm->gicr_base;
	if (vm->stub) {
		bool linux_kernel, power_drivers;

		xk_payload(vm, &linux_kernel, &power_drivers);
		xk_sgic_setup(vm, !linux_kernel);
	}

	ret = -EIO;
	if (xk_create_vgic(vm))
		goto fail;

	for (i = 0; i < vm->nr_vcpus; i++) {
		st = xk_hvc(XHEE_VCPU_CREATE, vm->xhee_id, i,
			    page_to_phys(vm->vcpus[i]->xrun_page), 0, NULL);
		if (st) {
			xk_err("vm %d: vCPU %u refused (%ld)\n", vm->xhee_id, i, st);
			xk_poison("XHEE vCPU creation failed");
			goto fail;
		}
	}

	if (vm->stub) {
		ret = xk_stub_build(vm);
		if (ret)
			goto fail;
		ret = -EIO;
		dtb_ipa = vm->stub_ipa + XK_STUB_FDT_OFF;
		dtb_size = PAGE_SIZE;
		x0 = dtb_ipa;
		pc = vm->stub_ipa;
	} else {
		u8 hdr[8];

		/* Without the stub XHEE reads /config/kernel-size straight out of
		 * the VMM's device tree, which crosvm always provides. */
		dtb_ipa = v0->gpr[0];
		dtb_size = XHEE_DTB_MAX_SIZE;
		xk_scan_guest_fdt(vm, dtb_ipa, NULL, 0);
		if (!xk_guest_read(vm, dtb_ipa, hdr, sizeof(hdr)) &&
		    get_unaligned_be32(hdr) == 0xd00dfeedU)
			dtb_size = clamp_t(u64, get_unaligned_be32(hdr + 4),
					   PAGE_SIZE, XHEE_DTB_MAX_SIZE);
		x0 = v0->gpr[0];
		pc = v0->pc;
	}

	if (xk_mem_program(vm))
		goto fail;

	st = xk_hvc(XHEE_VM_SET_DTB, vm->xhee_id, dtb_ipa, dtb_size, 0, NULL);
	if (st) {
		xk_err("vm %d: device tree at %#llx refused (%ld)\n",
		       vm->xhee_id, dtb_ipa, st);
		goto fail;
	}

	/* Exactly these three on the boot vCPU, exactly PSTATE on the others:
	 * XHEE compares the set of configured registers for equality. */
	if (xk_set_reg(vm, 0, XHEE_REG_X0, x0) ||
	    xk_set_reg(vm, 0, XHEE_REG_PC, pc) ||
	    xk_set_reg(vm, 0, XHEE_REG_PSTATE, xk_sanitise_pstate(v0->pstate)))
		goto fail;
	for (i = 1; i < vm->nr_vcpus; i++)
		if (xk_set_reg(vm, i, XHEE_REG_PSTATE,
			       xk_sanitise_pstate(vm->vcpus[i]->pstate)))
			goto fail;

	xk_mem_flush_all(vm);

	xk_watch_get();
	vm->watching = true;
	vm->realized = true;
	xk_info("vm %d: ready, entry %#llx, x0 %#llx, %s\n", vm->xhee_id,
		v0->pc, v0->gpr[0],
		!vm->stub ? "no boot stub" :
		xk_sgic_dist_only(vm) ? "boot stub registers MMIO, sets interrupt groups and sets every shared interrupt up in XHEE; the distributor's registers are answered here, the redistributors are XHEE's" :
		vm->sgic ? "boot stub registers MMIO and sets every interrupt up in XHEE; the interrupt controller's registers are answered here" :
		xk_group1 ? "boot stub registers MMIO and sets interrupt groups" :
			    "boot stub registers MMIO");
	if (vm->stub)
		xk_dbg(1, "vm %d: stub at %#llx registers %u MMIO pages\n",
		       vm->xhee_id, vm->stub_ipa, vm->guard_pages);
	mutex_unlock(&vm->lock);

	xk_irq_flush_pending(vm);
	return 0;

fail:
	vm->failed = true;
	xk_hyplog_tail("VM setup failure");
	xk_vm_unrealize(vm);
unlock:
	mutex_unlock(&vm->lock);
	return ret;
}

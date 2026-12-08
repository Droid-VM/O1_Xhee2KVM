/* SPDX-License-Identifier: GPL-2.0 */
/*
 * xhee-kvm: what the module does with flattened device trees (fdt.c).
 *
 * Nothing in here needs the kernel, so that fdt.c can also be built into the
 * test in selftest/fdt-test.c and run on the machine it was written on.
 */
#ifndef _XK_FDT_H
#define _XK_FDT_H

struct xk_range {
	u64 start;
	u64 end;		/* exclusive */
};

/*
 * The power register: one page of guest-physical address space the module
 * answers for itself.  A write to it switches the VM off or restarts it, for
 * guests that are not shown the PSCI calls for that (see boot.c).  The layout
 * is that of ACPI's sleep-control and reset registers, and the default address
 * the one DroidVM's firmware names in its ACPI tables, so a guest that goes by
 * those finds the same thing.
 */
#define XK_POWER_SIZE		0x1000
#define XK_POWER_OFF_REG	0x0	/* a write with bit 5 (SLP_EN) set: off */
#define XK_POWER_OFF_VALUE	0x20
#define XK_POWER_RESET_REG	0x8	/* a write of 0x42: restart */
#define XK_POWER_RESET_VALUE	0x42

#define XK_PSCI_CPU_ON		0xc4000003U	/* SMC64 CPU_ON */

/* How many CPU nodes xk_fdt_collect_mmio() keeps the phandles of. */
#define XK_FDT_CPUS		16

/*
 * The PCI host bridge's windows.  A VMM hands out guest-physical addresses for
 * its devices from one pool, PCI or not, and then describes the whole pool as
 * the bridge's memory window: crosvm's battery sits in the middle of it.  That
 * is sound as long as the addresses the VMM gave the PCI devices stand, which
 * is what it tells Linux to assume ("linux,pci-probe-only").  Firmware does
 * not read that: it hands the window out afresh, lowest address first, and
 * the first device to be given the battery's page loses its registers to it
 * (the keyboard of a guest started by DroidVM's firmware, which then reads no
 * feature bits and is refused by its driver).  So xk_fdt_collect_mmio() also
 * works out what the windows are without the devices inside them: of what a
 * window has below the lowest and above the highest of them, the larger piece.
 */
/*
 * crosvm describes a watchdog that a guest keeps alive from every CPU
 * ("vmwdt", for Linux's vcpu_stall_detector) with a per-CPU interrupt, and
 * gives the interrupt's number where the binding wants its index among the
 * sixteen per-CPU ones: 31 for interrupt 31.  Linux adds sixteen and has
 * interrupt 47, a shared one, set up edge-triggered; the driver then refuses
 * the device (it wants a per-CPU interrupt), but the setting stays.  The
 * device that really has interrupt 47 is refused it when its driver comes
 * later than that ("type mismatch"): a virtio-mmio device whose driver is a
 * module, for one.  Since the watchdog works for no guest as it is described,
 * the node is switched off for a guest that would be told so.
 */
#define XK_FDT_PPIS		16
#define XK_FDT_INTIDS		1020

#define XK_FDT_DEVS		128	/* register blocks of root devices looked at */
#define XK_FDT_PCI_RANGES	224	/* bytes of a "ranges" property worked on */
#define XK_FDT_PCI_ALIGN	0x10000ULL	/* a window begins and ends on this */
#define XK_FDT_PCI_LEAST	0x100000ULL	/* and is not cut to less than this */

/* What xk_fdt_collect_mmio() learnt about a tree besides its MMIO ranges. */
struct xk_fdt_info {
	u32 psci_method;	/* offset in the blob of /psci's "method" value, or 0 */
	bool psci;		/* there is a /psci node ... */
	bool psci_std;		/* ... for PSCI 0.2 or later, standard function ids ... */
	bool psci_ids;		/* ... or one that lists function ids (the 0.1 binding) */
	bool power_nodes;	/* power-off or restart through a register is described */
	bool dma_pool;		/* a pool that device I/O is to be bounced through */
	bool pmu;		/* there is a /pmu node for Arm's performance monitors */
	u32 cpu_phandle[XK_FDT_CPUS];	/* of the CPU node whose "reg" is the index; 0: none */
	u32 cpu_capacity[XK_FDT_CPUS];	/* that node's "capacity-dmips-mhz"; 0: not said */
	u32 max_phandle;
	bool ranges_lost;	/* devices had more MMIO ranges than the caller made room for */
	u32 wdt_intid;		/* /vmwdt names a per-CPU interrupt there is none of: the shared one it is taken for; 0: no */
	u32 addr_cells;		/* of the root node */
	u32 size_cells;
	u32 pci_inside;		/* register blocks found inside the PCI bridge's memory windows */
	u32 pci_ranges_len;	/* its "ranges" with those cut clear; 0: nothing to cut, or no way to */
	u8 pci_ranges[XK_FDT_PCI_RANGES];
	struct xk_range pci_was, pci_now;	/* the first window cut, before and after */
};

/* What xk_fdt_edit() is to change. */
struct xk_fdt_edit {
	bool psci01;		/* describe PSCI by the 0.1 binding, CPU_ON only */
	bool psci_smc;		/* say that PSCI is reached by SMC */
	bool no_dma_pool;	/* switch a "restricted-dma-pool" off */
	bool no_wdt;		/* switch /vmwdt off */
	u64 power_ipa;		/* describe the power register at this address; 0: none */
	u32 pmu_nr;		/* give /pmu one shared interrupt per CPU, for this many; 0: leave it */
	u32 pmu_gsi;		/* ... the SPIs from this number on, in CPU order */
	const u32 *cpu_phandle;	/* ... each tied to the CPU node of this phandle, or NULL */
	const u8 *pci_ranges;	/* the PCI bridge's "ranges" becomes this; NULL: leave it */
	u32 pci_ranges_len;	/* ... which is as long as the one it has */
	u32 phandle;		/* a phandle nothing in the tree uses */
	u32 addr_cells;		/* of the root node */
	u32 size_cells;
};

/* Most that xk_fdt_edit() adds to a tree, in bytes. */
#define XK_FDT_EDIT_ROOM	1024

size_t xk_build_cfg_fdt(void *buf, size_t space, u32 kernel_addr, u32 kernel_size);
int xk_fdt_collect_mmio(const void *fdt, size_t len, struct xk_range *out,
			unsigned int max, u64 cap, struct xk_fdt_info *info);
size_t xk_fdt_edit(const void *fdt, size_t len, void *out, size_t space,
		   const struct xk_fdt_edit *e);

#endif /* _XK_FDT_H */

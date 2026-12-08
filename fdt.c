// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: the three things this module needs from a flattened device tree.
 *
 * Writing: XHEE refuses to start a VM until it has read a "kernel-size" out of
 * the /config node of a device tree in guest memory (the pvmfw convention that
 * crosvm follows).  When the boot stub is in use that tree is ours.
 *
 * Reading: to know which pages the stub must register, walk the device tree
 * the VMM built and collect the "reg" of every device and the windows of every
 * PCI host bridge.
 *
 * Editing: the VMM describes PSCI as the hypervisor it thinks it is talking to
 * would serve it.  XHEE serves it differently, so the description is changed
 * before the guest reads it (boot.c says what to and why).
 *
 * libfdt is in the kernel but not exported to modules, and none of the three
 * needs more than a token walk.
 */
#ifdef __KERNEL__
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#else
#include <asm/unaligned.h>		/* where it was before 6.12 */
#endif
#else
#include "fdt-host.h"		/* the host-side test supplies it */
#endif

#include "fdt.h"

#define FDT_MAGIC		0xd00dfeedU
#define FDT_BEGIN_NODE		1
#define FDT_END_NODE		2
#define FDT_PROP		3
#define FDT_NOP			4
#define FDT_END			9
#define FDT_HEADER_SIZE		40

struct xk_fdt_w {
	u8 *p;
	u8 *end;
	bool overflow;
};

static void w32(struct xk_fdt_w *w, u32 v)
{
	if (w->p + 4 > w->end) {
		w->overflow = true;
		return;
	}
	put_unaligned_be32(v, w->p);
	w->p += 4;
}

static void wstr(struct xk_fdt_w *w, const char *s)
{
	size_t n = ALIGN(strlen(s) + 1, 4);

	if (w->p + n > w->end) {
		w->overflow = true;
		return;
	}
	memset(w->p, 0, n);
	memcpy(w->p, s, strlen(s));
	w->p += n;
}

/* @n bytes and the padding that brings the stream back to a word boundary. */
static void wbytes(struct xk_fdt_w *w, const void *p, size_t n)
{
	size_t padded = ALIGN(n, 4);

	if (padded < n || (size_t)(w->end - w->p) < padded) {
		w->overflow = true;
		return;
	}
	memcpy(w->p, p, n);
	memset(w->p + n, 0, padded - n);
	w->p += padded;
}

static void wprop(struct xk_fdt_w *w, u32 nameoff, const void *val, u32 len)
{
	w32(w, FDT_PROP);
	w32(w, len);
	w32(w, nameoff);
	wbytes(w, val, len);
}

static void wprop32(struct xk_fdt_w *w, u32 nameoff, u32 v)
{
	w32(w, FDT_PROP);
	w32(w, 4);
	w32(w, nameoff);
	w32(w, v);
}

static void wcells(struct xk_fdt_w *w, u64 v, u32 cells)
{
	if (cells == 2)
		w32(w, upper_32_bits(v));
	w32(w, lower_32_bits(v));
}

/*
 * Build "/config { kernel-address = <...>; kernel-size = <...>; };".
 * Returns the size of the blob, or 0 if it does not fit.
 */
size_t xk_build_cfg_fdt(void *buf, size_t space, u32 kernel_addr, u32 kernel_size)
{
	static const char strings[] = "kernel-address\0kernel-size";
	const u32 off_rsv = FDT_HEADER_SIZE;
	const u32 off_struct = off_rsv + 16;
	struct xk_fdt_w w = { .p = buf, .end = buf + space };
	u32 size_struct, off_strings, total;
	u8 *hdr = buf;

	if (space < FDT_HEADER_SIZE + 16)
		return 0;
	memset(buf, 0, FDT_HEADER_SIZE + 16);	/* header, empty reserve map */
	w.p = buf + off_struct;

	w32(&w, FDT_BEGIN_NODE);
	wstr(&w, "");
	w32(&w, FDT_BEGIN_NODE);
	wstr(&w, "config");
	w32(&w, FDT_PROP);
	w32(&w, 4);
	w32(&w, 0);			/* "kernel-address" */
	w32(&w, kernel_addr);
	w32(&w, FDT_PROP);
	w32(&w, 4);
	w32(&w, 15);			/* "kernel-size" */
	w32(&w, kernel_size);
	w32(&w, FDT_END_NODE);
	w32(&w, FDT_END_NODE);
	w32(&w, FDT_END);
	if (w.overflow)
		return 0;

	size_struct = w.p - ((u8 *)buf + off_struct);
	off_strings = off_struct + size_struct;
	if (w.p + sizeof(strings) > w.end)
		return 0;
	memcpy(w.p, strings, sizeof(strings));
	total = ALIGN(off_strings + sizeof(strings), 4);
	if (total > space)
		return 0;
	memset(w.p + sizeof(strings), 0, total - off_strings - sizeof(strings));

	put_unaligned_be32(FDT_MAGIC, hdr + 0);
	put_unaligned_be32(total, hdr + 4);
	put_unaligned_be32(off_struct, hdr + 8);
	put_unaligned_be32(off_strings, hdr + 12);
	put_unaligned_be32(off_rsv, hdr + 16);
	put_unaligned_be32(17, hdr + 20);		/* version */
	put_unaligned_be32(16, hdr + 24);		/* last compatible version */
	put_unaligned_be32(0, hdr + 28);		/* boot cpu */
	put_unaligned_be32(sizeof(strings), hdr + 32);
	put_unaligned_be32(size_struct, hdr + 36);
	return total;
}

struct xk_fdt_node {
	char name[32];
	u32 addr_cells;		/* this node's own #address-cells */
	u32 size_cells;
	const u8 *reg;
	u32 reg_len;
	const u8 *ranges;
	u32 ranges_len;
	bool is_pci;
	bool is_memory;
	bool named_pci;		/* by its name, which is all xk_fdt_edit() goes by */
};

struct xk_fdt_out {
	struct xk_range *r;
	unsigned int n;
	unsigned int max;
	bool lost;		/* a range that found no room in @r */
	u64 cap;
	/* For the PCI windows: where the root's devices are, uncapped ... */
	struct xk_range *dev;
	unsigned int ndev, maxdev;
	bool dev_lost;		/* ... unless there were more than fit */
	/* ... and the first bridge's windows. */
	const u8 *pci_ranges;
	u32 pci_ranges_len;
	u32 pci_size_cells;
};

static u64 rd_cells(const u8 *p, u32 cells)
{
	u64 v = 0;

	while (cells--) {
		v = (v << 32) | get_unaligned_be32(p);
		p += 4;
	}
	return v;
}

static void xk_fdt_add(struct xk_fdt_out *o, u64 base, u64 size)
{
	if (!size || base + size < base)
		return;
	if (o->n >= o->max) {
		o->lost = true;
		return;
	}
	if (size > o->cap)
		size = o->cap;
	o->r[o->n].start = base;
	o->r[o->n].end = base + size;
	o->n++;
}

static bool name_is(const char *name, const char *prefix)
{
	size_t n = strlen(prefix);

	return !strncmp(name, prefix, n) && (name[n] == '\0' || name[n] == '@');
}

/* Is @s one of the strings of the string-list property @val? */
static bool strlist_has(const u8 *val, u32 len, const char *s)
{
	size_t n = strlen(s) + 1;

	while (len >= n) {
		size_t l = strnlen((const char *)val, len);

		if (l == len)
			break;		/* not terminated */
		if (l + 1 == n && !memcmp(val, s, n))
			return true;
		val += l + 1;
		len -= l + 1;
	}
	return false;
}

/* A child of the root has just ended: take its MMIO, if it is a device. */
static void xk_fdt_take(struct xk_fdt_out *o, const struct xk_fdt_node *root,
			const struct xk_fdt_node *n)
{
	static const char * const not_devices[] = {
		"memory", "reserved-memory", "cpus", "chosen", "aliases", "psci",
		"timer", "config", "pmu", "intc", "interrupt-controller",
		"firmware", "__symbols__", "__overlay__",
	};
	u32 pac = root->addr_cells, psc = root->size_cells;
	u32 step, i;

	if (n->is_memory || pac == 0 || pac > 2 || psc == 0 || psc > 2)
		return;
	/*
	 * Where everything with registers is, the interrupt controller
	 * included, for the PCI windows to be kept clear of; a bridge's own
	 * registers are its configuration space, never part of a window.
	 */
	step = (pac + psc) * 4;
	if (!n->is_pci && !name_is(n->name, "memory") &&
	    !name_is(n->name, "reserved-memory") && !name_is(n->name, "cpus")) {
		for (i = 0; n->reg && i + step <= n->reg_len; i += step) {
			u64 base = rd_cells(n->reg + i, pac);
			u64 size = rd_cells(n->reg + i + pac * 4, psc);

			if (!size || base + size < base)
				continue;
			if (o->ndev >= o->maxdev) {
				o->dev_lost = true;
				break;
			}
			o->dev[o->ndev].start = base;
			o->dev[o->ndev].end = base + size;
			o->ndev++;
		}
	}
	if (n->named_pci && !o->pci_ranges && n->ranges && n->addr_cells == 3 &&
	    n->size_cells >= 1 && n->size_cells <= 2) {
		o->pci_ranges = n->ranges;
		o->pci_ranges_len = n->ranges_len;
		o->pci_size_cells = n->size_cells;
	}
	for (i = 0; i < ARRAY_SIZE(not_devices); i++)
		if (name_is(n->name, not_devices[i]))
			return;

	for (i = 0; n->reg && i + step <= n->reg_len; i += step) {
		xk_fdt_add(o, rd_cells(n->reg + i, pac),
			   rd_cells(n->reg + i + pac * 4, psc));
		if (n->is_pci)
			break;		/* only the first entry is the ECAM */
	}

	if (n->is_pci && n->ranges && n->addr_cells == 3 &&
	    n->size_cells >= 1 && n->size_cells <= 2) {
		step = (3 + pac + n->size_cells) * 4;
		for (i = 0; i + step <= n->ranges_len; i += step) {
			u32 space = (get_unaligned_be32(n->ranges + i) >> 24) & 3;

			if (space != 2 && space != 3)
				continue;	/* not a memory window */
			xk_fdt_add(o, rd_cells(n->ranges + i + 12, pac),
				   rd_cells(n->ranges + i + 12 + pac * 4,
					    n->size_cells));
		}
	}
}

/*
 * The first PCI bridge's "ranges" with the devices of the root taken out of
 * its memory windows (fdt.h has the why): into @i, if there is anything to
 * take out and a way to.  @pac is the root's #address-cells.
 */
static void xk_fdt_carve(const struct xk_fdt_out *o, u32 pac, struct xk_fdt_info *i)
{
	const u32 step = (3 + pac + o->pci_size_cells) * 4;
	u32 at;

	if (!o->pci_ranges || o->dev_lost || !o->pci_ranges_len ||
	    o->pci_ranges_len > XK_FDT_PCI_RANGES || o->pci_ranges_len % step)
		return;
	memcpy(i->pci_ranges, o->pci_ranges, o->pci_ranges_len);

	for (at = 0; at < o->pci_ranges_len; at += step) {
		u8 *e = i->pci_ranges + at;
		u32 space = (get_unaligned_be32(e) >> 24) & 3;
		u64 bus = rd_cells(e + 4, 2);
		u64 base = rd_cells(e + 12, pac);
		u64 size = rd_cells(e + 12 + pac * 4, o->pci_size_cells);
		u64 end = base + size, lo = end, hi = base, nb, ne;
		unsigned int d, inside = 0;

		if ((space != 2 && space != 3) || !size || end < base)
			continue;	/* not a memory window */
		for (d = 0; d < o->ndev; d++) {
			if (o->dev[d].start >= end || o->dev[d].end <= base)
				continue;
			inside++;
			lo = min(lo, max(o->dev[d].start, base));
			hi = max(hi, min(o->dev[d].end, end));
		}
		if (!inside)
			continue;
		i->pci_inside += inside;
		lo = round_down(lo, XK_FDT_PCI_ALIGN);
		hi = round_up(hi, XK_FDT_PCI_ALIGN);
		if (lo < base)
			lo = base;
		if (hi > end || hi < base)
			hi = end;
		if (lo - base >= end - hi) {
			nb = base;
			ne = lo;
		} else {
			nb = hi;
			ne = end;
		}
		if (ne - nb < XK_FDT_PCI_LEAST) {
			/* Nothing worth calling a window is left: leave all as it is. */
			i->pci_ranges_len = 0;
			return;
		}
		/* The address on the bus moves with the one the CPU sees. */
		put_unaligned_be32(upper_32_bits(bus + (nb - base)), e + 4);
		put_unaligned_be32(lower_32_bits(bus + (nb - base)), e + 8);
		if (pac == 2)
			put_unaligned_be32(upper_32_bits(nb), e + 12);
		put_unaligned_be32(lower_32_bits(nb), e + 12 + (pac - 1) * 4);
		if (o->pci_size_cells == 2)
			put_unaligned_be32(upper_32_bits(ne - nb), e + 12 + pac * 4);
		put_unaligned_be32(lower_32_bits(ne - nb),
				   e + 12 + pac * 4 + (o->pci_size_cells - 1) * 4);
		if (!i->pci_ranges_len) {
			i->pci_was.start = base;
			i->pci_was.end = end;
			i->pci_now.start = nb;
			i->pci_now.end = ne;
		}
		i->pci_ranges_len = o->pci_ranges_len;
	}
}

/*
 * Collect the MMIO ranges of the devices directly under the root of @fdt.
 * Every range is clipped to @cap bytes.  Returns how many were found, or a
 * negative error if the blob is not a usable device tree.  *@info, if given,
 * is filled with what else the walk came across.
 */
/*
 * What a VMM calls the pool that all of a guest's device I/O is to be copied
 * through, for a guest whose own memory its devices cannot reach.
 */
static const char xk_dma_pool_compatible[] = "restricted-dma-pool";

static int xk_fdt_walk(const void *fdt, size_t len, struct xk_fdt_out *o,
		       struct xk_fdt_info *info)
{
	struct xk_fdt_node root, child;
	struct xk_fdt_info i = { 0 };
	const u8 *b = fdt, *s, *se, *str;
	u32 total, off_struct, size_struct, off_strings, size_strings;
	struct {
		bool on;	/* inside a /cpus/cpu@... node */
		bool has_reg;
		u32 reg, phandle, capacity;
	} cpu = { 0 };
	int depth = 0;

	if (len < FDT_HEADER_SIZE || get_unaligned_be32(b) != FDT_MAGIC)
		return -EINVAL;
	total = get_unaligned_be32(b + 4);
	off_struct = get_unaligned_be32(b + 8);
	off_strings = get_unaligned_be32(b + 12);
	size_strings = get_unaligned_be32(b + 32);
	size_struct = get_unaligned_be32(b + 36);
	if (total > len || get_unaligned_be32(b + 20) < 16 ||
	    off_struct > total || size_struct > total - off_struct ||
	    off_strings > total || size_strings > total - off_strings)
		return -EINVAL;

	s = b + off_struct;
	se = s + size_struct;
	str = b + off_strings;
	memset(&root, 0, sizeof(root));
	memset(&child, 0, sizeof(child));

	while (s + 4 <= se) {
		u32 tok = get_unaligned_be32(s);

		s += 4;
		switch (tok) {
		case FDT_BEGIN_NODE: {
			size_t nlen = strnlen((const char *)s, se - s);
			struct xk_fdt_node *n = NULL;

			if (nlen == (size_t)(se - s))
				return -EINVAL;
			depth++;
			if (depth == 1)
				n = &root;
			else if (depth == 2)
				n = &child;
			if (n) {
				memset(n, 0, sizeof(*n));
				strscpy(n->name, (const char *)s, sizeof(n->name));
				n->addr_cells = 2;	/* devicetree defaults */
				n->size_cells = 1;
				if (name_is(n->name, "pci") || name_is(n->name, "pcie"))
					n->is_pci = n->named_pci = true;
			}
			if (depth == 2) {
				if (name_is(child.name, "psci"))
					i.psci = true;
				else if (name_is(child.name, "syscon-poweroff") ||
					 name_is(child.name, "syscon-reboot"))
					i.power_nodes = true;
			}
			if (depth == 3) {
				cpu.on = name_is(child.name, "cpus") &&
					 !strncmp((const char *)s, "cpu@", 4);
				cpu.has_reg = false;
				cpu.phandle = 0;
				cpu.capacity = 0;
			}
			s += ALIGN(nlen + 1, 4);
			break;
		}
		case FDT_END_NODE:
			if (depth <= 0)
				return -EINVAL;
			if (depth == 2)
				xk_fdt_take(o, &root, &child);
			if (depth == 3 && cpu.on) {
				if (cpu.has_reg && cpu.reg < XK_FDT_CPUS) {
					i.cpu_phandle[cpu.reg] = cpu.phandle;
					i.cpu_capacity[cpu.reg] = cpu.capacity;
				}
				cpu.on = false;
			}
			depth--;
			break;
		case FDT_PROP: {
			u32 plen, nameoff;
			const char *pname;
			const u8 *val;
			struct xk_fdt_node *n;

			if (s + 8 > se)
				return -EINVAL;
			plen = get_unaligned_be32(s);
			nameoff = get_unaligned_be32(s + 4);
			s += 8;
			if (plen > (u32)(se - s) || nameoff >= size_strings)
				return -EINVAL;
			val = s;
			s += ALIGN(plen, 4);
			if (depth < 1)
				return -EINVAL;
			pname = (const char *)str + nameoff;
			if (strnlen(pname, size_strings - nameoff) ==
			    size_strings - nameoff)
				return -EINVAL;
			if (plen == 4 && (!strcmp(pname, "phandle") ||
					  !strcmp(pname, "linux,phandle")))
				i.max_phandle = max(i.max_phandle,
						    get_unaligned_be32(val));
			if (!strcmp(pname, "compatible") &&
			    strlist_has(val, plen, xk_dma_pool_compatible))
				i.dma_pool = true;
			if (depth == 3 && cpu.on) {
				/* The last cell: the others are zero for any CPU a VMM describes. */
				if (!strcmp(pname, "reg") && plen >= 4 && !(plen & 3)) {
					cpu.reg = get_unaligned_be32(val + plen - 4);
					cpu.has_reg = true;
				} else if (plen == 4 && (!strcmp(pname, "phandle") ||
							 !strcmp(pname, "linux,phandle"))) {
					cpu.phandle = get_unaligned_be32(val);
				} else if (plen == 4 && !strcmp(pname, "capacity-dmips-mhz")) {
					cpu.capacity = get_unaligned_be32(val);
				}
			}
			if (depth > 2)
				break;
			n = depth == 1 ? &root : &child;
			if (depth == 2 && name_is(n->name, "psci")) {
				if (plen == 4 && !strcmp(pname, "method"))
					i.psci_method = val - b;
				else if (!strcmp(pname, "compatible"))
					i.psci_std = strlist_has(val, plen, "arm,psci-0.2") ||
						     strlist_has(val, plen, "arm,psci-1.0");
				else if (!strcmp(pname, "cpu_on") ||
					 !strcmp(pname, "cpu_off") ||
					 !strcmp(pname, "cpu_suspend") ||
					 !strcmp(pname, "migrate"))
					i.psci_ids = true;
				break;
			}
			if (depth == 2 && !strcmp(pname, "compatible") &&
			    (strlist_has(val, plen, "syscon-poweroff") ||
			     strlist_has(val, plen, "syscon-reboot")))
				i.power_nodes = true;
			if (depth == 2 && !strcmp(pname, "compatible") &&
			    name_is(n->name, "pmu") &&
			    strlist_has(val, plen, "arm,armv8-pmuv3"))
				i.pmu = true;
			/* <1 n flags>: per-CPU interrupt n of sixteen (fdt.h). */
			if (depth == 2 && name_is(n->name, "vmwdt") &&
			    !strcmp(pname, "interrupts") && plen >= 12 &&
			    get_unaligned_be32(val) == 1) {
				u32 ppi = get_unaligned_be32(val + 4);

				if (ppi >= XK_FDT_PPIS && ppi < XK_FDT_INTIDS - 16)
					i.wdt_intid = 16 + ppi;
			}
			if (!strcmp(pname, "reg")) {
				n->reg = val;
				n->reg_len = plen;
			} else if (!strcmp(pname, "ranges")) {
				n->ranges = val;
				n->ranges_len = plen;
			} else if (!strcmp(pname, "#address-cells") && plen == 4) {
				n->addr_cells = get_unaligned_be32(val);
			} else if (!strcmp(pname, "#size-cells") && plen == 4) {
				n->size_cells = get_unaligned_be32(val);
			} else if (!strcmp(pname, "device_type") && plen) {
				if (!strncmp((const char *)val, "pci", plen))
					n->is_pci = true;
				else if (!strncmp((const char *)val, "memory", plen))
					n->is_memory = true;
			}
			break;
		}
		case FDT_NOP:
			break;
		case FDT_END:
			goto done;
		default:
			return -EINVAL;
		}
	}
done:
	i.addr_cells = root.addr_cells;
	i.size_cells = root.size_cells;
	if (root.addr_cells >= 1 && root.addr_cells <= 2)
		xk_fdt_carve(o, root.addr_cells, &i);
	i.ranges_lost = o->lost && o->max;
	if (info)
		*info = i;
	return o->n;
}

int xk_fdt_collect_mmio(const void *fdt, size_t len, struct xk_range *out,
			unsigned int max, u64 cap, struct xk_fdt_info *info)
{
	struct xk_fdt_out o = { .r = out, .max = max, .cap = cap };
	int ret;

	/* Without this table the PCI windows are left as the VMM has them. */
	o.dev = kmalloc_array(XK_FDT_DEVS, sizeof(*o.dev), GFP_KERNEL);
	o.maxdev = o.dev ? XK_FDT_DEVS : 0;
	ret = xk_fdt_walk(fdt, len, &o, info);
	kfree(o.dev);
	return ret;
}

/*
 * The names of the properties xk_fdt_edit() adds.  They go to the end of the
 * strings block; a name that is in the block already is simply there twice,
 * which nothing minds, since property names are compared as strings.
 */
static const char xk_fdt_names[] =
	"cpu_on\0compatible\0reg\0phandle\0regmap\0offset\0value\0status\0"
	"interrupts\0interrupt-affinity";
enum {
	XK_NAME_CPU_ON		= 0,
	XK_NAME_COMPATIBLE	= 7,
	XK_NAME_REG		= 18,
	XK_NAME_PHANDLE		= 22,
	XK_NAME_REGMAP		= 30,
	XK_NAME_OFFSET		= 37,
	XK_NAME_VALUE		= 44,
	XK_NAME_STATUS		= 50,
	XK_NAME_INTERRUPTS	= 57,
	XK_NAME_AFFINITY	= 68,
};

/* What Linux reads as "PSCI by the 0.1 binding" and firmware as "PSCI". */
static const char xk_psci01_compatible[] = "arm,psci\0arm,psci-0.2";

/*
 * The power register as three nodes: the register block, and the two things a
 * write to it does, in the form Linux's syscon-poweroff and syscon-reboot
 * drivers take.  @names is where xk_fdt_names starts in the strings block.
 */
static void xk_fdt_power_nodes(struct xk_fdt_w *w, const struct xk_fdt_edit *e,
			       u32 names)
{
	char name[32];

	snprintf(name, sizeof(name), "syscon@%llx", (unsigned long long)e->power_ipa);
	w32(w, FDT_BEGIN_NODE);
	wstr(w, name);
	wprop(w, names + XK_NAME_COMPATIBLE, "syscon", sizeof("syscon"));
	w32(w, FDT_PROP);
	w32(w, (e->addr_cells + e->size_cells) * 4);
	w32(w, names + XK_NAME_REG);
	wcells(w, e->power_ipa, e->addr_cells);
	wcells(w, XK_POWER_SIZE, e->size_cells);
	wprop32(w, names + XK_NAME_PHANDLE, e->phandle);
	w32(w, FDT_END_NODE);

	w32(w, FDT_BEGIN_NODE);
	wstr(w, "syscon-poweroff");
	wprop(w, names + XK_NAME_COMPATIBLE, "syscon-poweroff", sizeof("syscon-poweroff"));
	wprop32(w, names + XK_NAME_REGMAP, e->phandle);
	wprop32(w, names + XK_NAME_OFFSET, XK_POWER_OFF_REG);
	wprop32(w, names + XK_NAME_VALUE, XK_POWER_OFF_VALUE);
	w32(w, FDT_END_NODE);

	w32(w, FDT_BEGIN_NODE);
	wstr(w, "syscon-reboot");
	wprop(w, names + XK_NAME_COMPATIBLE, "syscon-reboot", sizeof("syscon-reboot"));
	wprop32(w, names + XK_NAME_REGMAP, e->phandle);
	wprop32(w, names + XK_NAME_OFFSET, XK_POWER_RESET_REG);
	wprop32(w, names + XK_NAME_VALUE, XK_POWER_RESET_VALUE);
	w32(w, FDT_END_NODE);
}

/*
 * The interrupts of the performance monitors as one shared interrupt per CPU,
 * which is the form the binding had before there were private ones, and the
 * only form this host can deliver (pmu.c).  "interrupt-affinity" says which is
 * whose; without it Linux takes the n-th for its n-th CPU, and says so.
 */
static void xk_fdt_pmu_props(struct xk_fdt_w *w, const struct xk_fdt_edit *e, u32 names)
{
	bool bound = e->cpu_phandle != NULL;
	u32 i;

	w32(w, FDT_PROP);
	w32(w, 12 * e->pmu_nr);
	w32(w, names + XK_NAME_INTERRUPTS);
	for (i = 0; i < e->pmu_nr; i++) {
		w32(w, 0);			/* a shared interrupt */
		w32(w, e->pmu_gsi + i);
		w32(w, 4);			/* level, active high */
	}
	for (i = 0; bound && i < e->pmu_nr; i++)
		bound = e->cpu_phandle[i] != 0;
	if (!bound)
		return;
	w32(w, FDT_PROP);
	w32(w, 4 * e->pmu_nr);
	w32(w, names + XK_NAME_AFFINITY);
	for (i = 0; i < e->pmu_nr; i++)
		w32(w, e->cpu_phandle[i]);
}

/*
 * Copy the tree @fdt to @out with the changes @e asks for:
 *
 *   psci01     /psci gets the compatible list "arm,psci", "arm,psci-0.2" and
 *              a cpu_on property, and nothing else that names a function
 *   psci_smc   its method becomes "smc" if it was "hvc"
 *   power_ipa  three nodes describing the power register are added to the root
 *   pmu_nr     /pmu gets "interrupts" for that many shared interrupts, and
 *              "interrupt-affinity" if every CPU's phandle is known
 *   pci_ranges the first PCI bridge's "ranges" is replaced, if it is of that
 *              length
 *
 * Everything else is carried over as it is.  Returns the size of the new tree,
 * which is at most XK_FDT_EDIT_ROOM more than the old one, or 0 if @fdt is not
 * a tree this can be done to or @space is too little; @out is then garbage.
 */
size_t xk_fdt_edit(const void *fdt, size_t len, void *out, size_t space,
		   const struct xk_fdt_edit *e)
{
	const u8 *b = fdt, *s, *se, *str, *rsv, *rsv_end;
	u32 total, off_struct, size_struct, off_strings, size_strings, off_rsv;
	u32 new_struct, new_strings, new_total;
	struct xk_fdt_w w = { .p = out, .end = (u8 *)out + space };
	u8 *hdr = out, *struct_at;
	bool in_psci = false, in_pmu = false, in_pci = false, pci_done = false;
	bool in_wdt = false;
	bool ended = false;
	int depth = 0, pool_depth = 0;

	BUILD_BUG_ON(sizeof(xk_fdt_names) != XK_NAME_AFFINITY + sizeof("interrupt-affinity"));

	if (len < FDT_HEADER_SIZE || get_unaligned_be32(b) != FDT_MAGIC)
		return 0;
	total = get_unaligned_be32(b + 4);
	off_struct = get_unaligned_be32(b + 8);
	off_strings = get_unaligned_be32(b + 12);
	off_rsv = get_unaligned_be32(b + 16);
	size_strings = get_unaligned_be32(b + 32);
	size_struct = get_unaligned_be32(b + 36);
	if (total > len || get_unaligned_be32(b + 20) < 16 ||
	    off_struct > total || size_struct > total - off_struct ||
	    off_strings > total || size_strings > total - off_strings ||
	    off_rsv < FDT_HEADER_SIZE || off_rsv > total)
		return 0;
	if (e->power_ipa &&
	    (e->addr_cells < 1 || e->addr_cells > 2 ||
	     e->size_cells < 1 || e->size_cells > 2 || !e->phandle ||
	     e->phandle == 0xffffffffU ||
	     (e->addr_cells == 1 && upper_32_bits(e->power_ipa))))
		return 0;
	if (e->pmu_nr > XK_FDT_CPUS)
		return 0;

	/* The memory reservation map ends with an entry of two zero words. */
	rsv = b + off_rsv;
	for (rsv_end = rsv; ; rsv_end += 16) {
		if ((size_t)(b + total - rsv_end) < 16)
			return 0;
		if (!get_unaligned_be64(rsv_end) && !get_unaligned_be64(rsv_end + 8))
			break;
	}
	rsv_end += 16;

	if (space < FDT_HEADER_SIZE)
		return 0;
	memset(out, 0, FDT_HEADER_SIZE);
	w.p += FDT_HEADER_SIZE;
	wbytes(&w, rsv, rsv_end - rsv);
	struct_at = w.p;

	s = b + off_struct;
	se = s + size_struct;
	str = b + off_strings;
	while (!ended && s + 4 <= se) {
		u32 tok = get_unaligned_be32(s);

		s += 4;
		switch (tok) {
		case FDT_BEGIN_NODE: {
			size_t nlen = strnlen((const char *)s, se - s);

			if (nlen == (size_t)(se - s))
				return 0;
			depth++;
			w32(&w, FDT_BEGIN_NODE);
			wbytes(&w, s, nlen + 1);
			if (depth == 2 && name_is((const char *)s, "psci")) {
				in_psci = true;
				/* Properties come before subnodes: put ours first. */
				if (e->psci01)
					wprop32(&w, size_strings + XK_NAME_CPU_ON,
						XK_PSCI_CPU_ON);
			}
			if (depth == 2 && e->pmu_nr && name_is((const char *)s, "pmu")) {
				in_pmu = true;
				xk_fdt_pmu_props(&w, e, size_strings);
			}
			if (depth == 2 && e->pci_ranges && !pci_done &&
			    (name_is((const char *)s, "pci") ||
			     name_is((const char *)s, "pcie")))
				in_pci = true;
			if (depth == 2 && e->no_wdt && name_is((const char *)s, "vmwdt")) {
				in_wdt = true;
				wprop(&w, size_strings + XK_NAME_STATUS, "disabled", 9);
			}
			s += ALIGN(nlen + 1, 4);
			break;
		}
		case FDT_END_NODE:
			if (depth <= 0)
				return 0;
			if (depth == 1 && e->power_ipa)
				xk_fdt_power_nodes(&w, e, size_strings);
			if (depth == 2) {
				in_psci = in_pmu = in_wdt = false;
				if (in_pci)
					pci_done = true;	/* the first bridge only */
				in_pci = false;
			}
			if (depth == pool_depth)
				pool_depth = 0;
			depth--;
			w32(&w, FDT_END_NODE);
			break;
		case FDT_PROP: {
			u32 plen, nameoff;
			const char *pname;
			const u8 *val;

			if (s + 8 > se || depth < 1)
				return 0;
			plen = get_unaligned_be32(s);
			nameoff = get_unaligned_be32(s + 4);
			s += 8;
			if (plen > (u32)(se - s) || nameoff >= size_strings)
				return 0;
			val = s;
			s += ALIGN(plen, 4);
			pname = (const char *)str + nameoff;
			if (strnlen(pname, size_strings - nameoff) ==
			    size_strings - nameoff)
				return 0;
			if (in_psci && depth == 2) {
				if (e->psci01 && !strcmp(pname, "compatible")) {
					wprop(&w, nameoff, xk_psci01_compatible,
					      sizeof(xk_psci01_compatible));
					break;
				}
				if (e->psci_smc && plen == 4 &&
				    !strcmp(pname, "method") && !memcmp(val, "hvc", 4)) {
					wprop(&w, nameoff, "smc", 4);
					break;
				}
			}
			if (in_pci && depth == 2 && plen == e->pci_ranges_len &&
			    !strcmp(pname, "ranges")) {
				wprop(&w, nameoff, e->pci_ranges, plen);
				break;
			}
			/* The VMM's word on the monitors' interrupts is replaced. */
			if (in_pmu && depth == 2 && (!strcmp(pname, "interrupts") ||
						     !strcmp(pname, "interrupt-affinity")))
				break;
			/*
			 * A node that is "disabled" is one Linux neither sets
			 * memory aside for nor ties any device to; the VMM's
			 * own word on the matter, if it had one, goes.
			 */
			if (pool_depth == depth && !strcmp(pname, "status"))
				break;
			if (in_wdt && depth == 2 && !strcmp(pname, "status"))
				break;
			wprop(&w, nameoff, val, plen);
			if (e->no_dma_pool && !pool_depth && !strcmp(pname, "compatible") &&
			    strlist_has(val, plen, xk_dma_pool_compatible)) {
				pool_depth = depth;
				wprop(&w, size_strings + XK_NAME_STATUS, "disabled", 9);
			}
			break;
		}
		case FDT_NOP:
			break;
		case FDT_END:
			if (depth)
				return 0;
			w32(&w, FDT_END);
			ended = true;
			break;
		default:
			return 0;
		}
	}
	if (!ended || w.overflow)
		return 0;

	new_struct = w.p - struct_at;
	new_strings = size_strings + sizeof(xk_fdt_names);
	if ((size_t)(w.end - w.p) < new_strings)
		return 0;
	memcpy(w.p, str, size_strings);
	memcpy(w.p + size_strings, xk_fdt_names, sizeof(xk_fdt_names));
	new_total = ALIGN((u32)(w.p - hdr) + new_strings, 8);
	if (new_total > space || new_total > total + XK_FDT_EDIT_ROOM)
		return 0;
	memset(w.p + new_strings, 0, new_total - (w.p - hdr) - new_strings);

	put_unaligned_be32(FDT_MAGIC, hdr + 0);
	put_unaligned_be32(new_total, hdr + 4);
	put_unaligned_be32(struct_at - hdr, hdr + 8);
	put_unaligned_be32(w.p - hdr, hdr + 12);
	put_unaligned_be32(FDT_HEADER_SIZE, hdr + 16);
	put_unaligned_be32(17, hdr + 20);		/* version */
	put_unaligned_be32(16, hdr + 24);		/* last compatible version */
	put_unaligned_be32(get_unaligned_be32(b + 28), hdr + 28);	/* boot cpu */
	put_unaligned_be32(new_strings, hdr + 32);
	put_unaligned_be32(new_struct, hdr + 36);
	return new_total;
}

// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: guest memory.
 *
 * KVM faults guest pages in on demand and can change memory slots at any time.
 * XHEE can do neither: it takes a list of host physical extents once, before
 * the first vCPU runs, and maps the lot.  So the slots are only recorded here
 * until the VM is realized; then every page is pinned, handed to XHEE as
 * extents, and flushed out of the data cache.
 */
#include <linux/kasan.h>
#include <linux/mm.h>
#include <linux/mmap_lock.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <asm/sysreg.h>

#include "xk.h"

/* Smallest data cache line of any CPU, set once at module init. */
unsigned long xk_dcache_line = 64;

#define XK_CFG_ORDER		4	/* one 64 KiB descriptor buffer */
#define XK_CFG_BYTES		(PAGE_SIZE << XK_CFG_ORDER)
#define XK_CFG_MAX_EXTENTS	\
	((XK_CFG_BYTES - sizeof(struct xhee_mem_cfg)) / sizeof(struct xhee_mem_extent))

static bool xk_ranges_overlap(u64 a, u64 alen, u64 b, u64 blen)
{
	return a < b + blen && b < a + alen;
}

/*
 * Two things the kernel has to know about a mapping that is guest memory,
 * said the way the VMM itself would have said them: with madvise() and
 * mlock().  Only mappings that lie wholly inside the slot are touched.
 *
 * Huge pages.  Under KVM they are a matter of speed and the VMM's to ask for.
 * Here they are closer to a matter of working at all: XHEE takes guest memory
 * as a list of physical extents, keeps the list in a heap of 32 MiB, and maps
 * each extent with the largest block that fits.  Measured on a 2 GiB guest:
 * 517 extents and 2 MiB blocks with huge pages; 28100 extents of small pages
 * without, and a guest in which a read that misses the TLB takes 25 ns instead
 * of 14.  And small pages save nothing here: every page of the guest is
 * allocated and pinned before the guest first runs, whatever size it is.  A
 * mapping the VMM has spoken for either way is left as it is, and whether
 * huge pages are then used is still up to the system
 * (transparent_hugepage/shmem_enabled for a memfd, .../enabled for anonymous
 * memory) and to there being any free.
 *
 * Locked.  XHEE maps guest memory once and for good, so every page stays
 * pinned until the VM is gone, and the page a guest address leads to must not
 * change.  A VMM that believes it is on KVM does not know that: asked to
 * inflate a balloon, crosvm punches the pages out of its memfd
 * (MADV_REMOVE), and from then on it and the guest see different memory at
 * the same address.  The kernel refuses that, and MADV_DONTNEED, on a locked
 * mapping, so the balloon gets an error and nothing changes; and it stops
 * looking for memory to reclaim among pages it could never take.
 *
 * Runs in the VMM's context when it registers the slot, which is before it
 * has put anything into the memory: pages already there stay as they are.
 */
static void xk_mem_claim(unsigned long start, unsigned long len)
{
	const unsigned long end = start + len;
	const bool huge = IS_ENABLED(CONFIG_TRANSPARENT_HUGEPAGE) && READ_ONCE(xk_thp);
	const bool lock = READ_ONCE(xk_mlock);
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned long huge_pages = 0, locked_pages = 0;

	if (!mm || (!huge && !lock))
		return;
	if (mmap_write_lock_killable(mm))
		return;
	{
		VMA_ITERATOR(vmi, mm, start);

		for_each_vma_range(vmi, vma, end) {
			if (vma->vm_start < start || vma->vm_end > end)
				continue;
			if (vma->vm_flags & (VM_HUGETLB | VM_SPECIAL))
				continue;
			if (huge && !(vma->vm_flags & (VM_HUGEPAGE | VM_NOHUGEPAGE))) {
				vm_flags_set(vma, VM_HUGEPAGE);
				huge_pages += vma_pages(vma);
			}
			if (lock && !(vma->vm_flags & VM_LOCKED)) {
				/* As mlock() accounts it, so that munmap() balances. */
				mm->locked_vm += vma_pages(vma);
				vm_flags_set(vma, VM_LOCKED);
				locked_pages += vma_pages(vma);
			}
		}
	}
	mmap_write_unlock(mm);
	if (huge_pages || locked_pages)
		xk_dbg(1, "guest memory at %#lx: asked for huge pages behind %lu MiB, marked %lu MiB locked\n",
		       start, huge_pages >> (20 - PAGE_SHIFT),
		       locked_pages >> (20 - PAGE_SHIFT));
}

/* Caller holds vm->lock. */
int xk_set_memory_region(struct xk_vm *vm,
			 const struct kvm_userspace_memory_region *mr)
{
	struct xk_memslot *slot;
	unsigned int i;

	if (mr->slot >= XK_MAX_SLOTS)
		return -EINVAL;
	if (mr->flags & ~KVM_MEM_LOG_DIRTY_PAGES) {
		/* XHEE maps everything read-write: a read-only slot cannot be expressed. */
		pr_info_ratelimited(XK_TAG "pid %d: memory slot %u at %#llx was asked for with flags %#x; "
				    "XHEE knows read-write memory only\n",
				    vm->owner, mr->slot, mr->guest_phys_addr, mr->flags);
		return -EINVAL;
	}
	if (vm->realized) {
		/*
		 * XHEE maps guest memory once, when the first vCPU first runs.
		 * What asks for more later is a device that wants to show the
		 * guest memory of the host's: a GPU blob, a DAX window.
		 */
		if (mr->memory_size)
			pr_info_ratelimited(XK_TAG "vm %d: %llu MiB of memory at %#llx was asked for after "
					    "the guest had started; XHEE takes none then\n",
					    vm->xhee_id, mr->memory_size >> 20, mr->guest_phys_addr);
		return -EBUSY;
	}

	slot = &vm->slots[mr->slot];
	if (mr->memory_size == 0) {
		slot->used = false;
		return 0;
	}

	if (!PAGE_ALIGNED(mr->guest_phys_addr) || !PAGE_ALIGNED(mr->memory_size) ||
	    !PAGE_ALIGNED(mr->userspace_addr))
		return -EINVAL;
	if (mr->guest_phys_addr + mr->memory_size < mr->guest_phys_addr ||
	    mr->guest_phys_addr + mr->memory_size > BIT_ULL(XHEE_IPA_BITS))
		return -EINVAL;
	if (!access_ok((void __user *)(unsigned long)mr->userspace_addr,
		       mr->memory_size))
		return -EINVAL;

	for (i = 0; i < XK_MAX_SLOTS; i++) {
		const struct xk_memslot *o = &vm->slots[i];

		if (i == mr->slot || !o->used)
			continue;
		if (xk_ranges_overlap(mr->guest_phys_addr, mr->memory_size,
				      o->gpa, o->size))
			return -EEXIST;
	}

	slot->used = true;
	slot->id = mr->slot;
	slot->flags = mr->flags;
	slot->gpa = mr->guest_phys_addr;
	slot->size = mr->memory_size;
	slot->hva = mr->userspace_addr;
	xk_mem_claim(slot->hva, slot->size);
	return 0;
}

bool xk_gpa_in_ram(struct xk_vm *vm, u64 gpa, u64 len)
{
	unsigned int i;

	for (i = 0; i < XK_MAX_SLOTS; i++) {
		const struct xk_memslot *s = &vm->slots[i];

		if (s->used && xk_ranges_overlap(gpa, len, s->gpa, s->size))
			return true;
	}
	return false;
}

static void xk_slot_unpin(struct xk_memslot *slot)
{
	if (!slot->pages)
		return;
	if (slot->npages)
		unpin_user_pages(slot->pages, slot->npages);
	kvfree(slot->pages);
	slot->pages = NULL;
	slot->npages = 0;
}

void xk_mem_unpin_all(struct xk_vm *vm)
{
	unsigned int i;

	for (i = 0; i < XK_MAX_SLOTS; i++)
		xk_slot_unpin(&vm->slots[i]);
}

/*
 * Say what could not be pinned.  The usual reason is a mapping of an ordinary
 * file, a disk image given to the guest as persistent memory: its pages belong
 * to a filesystem, which has to be able to write them back and take them away,
 * and the kernel does not let anybody hold them for good.
 */
static void xk_pin_failed(const struct xk_memslot *slot, unsigned long done,
			  unsigned long want, int err)
{
	const unsigned long addr = slot->hva + (done << PAGE_SHIFT);
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;

	mmap_read_lock(mm);
	vma = find_vma(mm, addr);
	if (vma && vma->vm_start <= addr && vma->vm_file)
		xk_err("guest memory at %#llx is a mapping of %pD, of which page %lu of %lu could "
		       "not be pinned (%d): memory that XHEE maps has to stay where it is, which "
		       "only anonymous and memfd memory can promise\n",
		       slot->gpa, vma->vm_file, done, want, err);
	else
		xk_err("guest memory at %#llx: pinning stopped at page %lu of %lu (%d)\n",
		       slot->gpa, done, want, err);
	mmap_read_unlock(mm);
}

/*
 * Pin every page of every slot for the life of the VM.  Runs in the VMM's
 * context, so the fast GUP path applies.
 */
int xk_mem_pin_all(struct xk_vm *vm)
{
	unsigned int i;
	int ret;

	for (i = 0; i < XK_MAX_SLOTS; i++) {
		struct xk_memslot *slot = &vm->slots[i];
		unsigned long want, done = 0;

		if (!slot->used)
			continue;
		want = slot->size >> PAGE_SHIFT;
		slot->pages = kvmalloc_array(want, sizeof(*slot->pages),
					     GFP_KERNEL_ACCOUNT);
		if (!slot->pages) {
			ret = -ENOMEM;
			goto fail;
		}
		while (done < want) {
			int n = pin_user_pages_fast(slot->hva + (done << PAGE_SHIFT),
						    min(want - done, 512UL),
						    FOLL_WRITE | FOLL_LONGTERM,
						    slot->pages + done);
			if (n <= 0) {
				slot->npages = done;
				ret = n ? n : -EFAULT;
				xk_pin_failed(slot, done, want, ret);
				goto fail;
			}
			done += n;
			cond_resched();
		}
		slot->npages = done;
	}
	return 0;
fail:
	xk_mem_unpin_all(vm);
	return ret;
}

/*
 * Fill one descriptor with as much of the slot as fits, starting at page *pos.
 * @max_run caps the length of an extent; @align, when set, also stops an
 * extent at every physical boundary of that many pages.
 */
static unsigned int xk_fill_cfg(struct xhee_mem_cfg *cfg, const struct xk_memslot *slot,
				unsigned long *pos, unsigned long max_run,
				unsigned long align)
{
	unsigned long i = *pos;
	unsigned int n = 0;

	cfg->ipa_base = slot->gpa + (i << PAGE_SHIFT);
	cfg->pad0 = 0;
	while (i < slot->npages && n < XK_CFG_MAX_EXTENTS) {
		unsigned long pfn = page_to_pfn(slot->pages[i]);
		unsigned long run = 1;

		while (i + run < slot->npages && run < max_run &&
		       page_to_pfn(slot->pages[i + run]) == pfn + run &&
		       !(align && ((pfn + run) & (align - 1)) == 0))
			run++;
		cfg->extent[n].pa = PFN_PHYS(pfn);
		cfg->extent[n].nr_pages = run;
		n++;
		i += run;
	}
	cfg->nr_extents = n;
	*pos = i;
	return n;
}

static unsigned long xk_count_extents(const struct xk_memslot *slot)
{
	unsigned long i = 0, n = 0;

	while (i < slot->npages) {
		unsigned long pfn = page_to_pfn(slot->pages[i]);
		unsigned long run = 1;

		while (i + run < slot->npages &&
		       page_to_pfn(slot->pages[i + run]) == pfn + run)
			run++;
		i += run;
		n++;
	}
	return n;
}

/*
 * What XHEE makes of a descriptor it has accepted.  It maps each extent by
 * itself, with a 2 MiB block wherever the guest address and the physical one
 * are both on a 2 MiB boundary and that much of the extent is left.
 */
static void xk_mem_account(struct xk_vm *vm, const struct xhee_mem_cfg *cfg)
{
	u64 ipa = cfg->ipa_base;
	unsigned int i;

	for (i = 0; i < cfg->nr_extents; i++) {
		const u64 bytes = (u64)cfg->extent[i].nr_pages << PAGE_SHIFT;

		vm->mem_extents++;
		vm->mem_pages += cfg->extent[i].nr_pages;
		if (!((ipa ^ cfg->extent[i].pa) & (PMD_SIZE - 1))) {
			u64 first = ALIGN(ipa, PMD_SIZE);
			u64 last = ALIGN_DOWN(ipa + bytes, PMD_SIZE);

			if (last > first)
				vm->mem_block_pages += (last - first) >> PAGE_SHIFT;
		}
		ipa += bytes;
	}
}

static long xk_send_cfg(struct xk_vm *vm, struct xhee_mem_cfg *cfg)
{
	size_t bytes = sizeof(*cfg) + cfg->nr_extents * sizeof(cfg->extent[0]);

	/* XHEE maps the descriptor read-only at EL2 and copies it out. */
	xk_flush_dcache(cfg, bytes);
	return xk_hvc(XHEE_VM_SET_MEMORY, vm->xhee_id, bytes, virt_to_phys(cfg),
		      0, NULL);
}

/*
 * Describe all pinned memory to XHEE.  XHEE rejects a whole descriptor if any
 * extent is not contained in a single region of Android's own memory map, which
 * a physically contiguous run can straddle, so a rejected descriptor is retried
 * with extents cut at 2 MiB boundaries and then page by page.  A rejected
 * descriptor leaves nothing behind in XHEE.
 */
int xk_mem_program(struct xk_vm *vm)
{
	static const struct {
		unsigned long max_run;
		unsigned long align;
	} tries[] = {
		{ ULONG_MAX, 0 },
		{ 512, 512 },
		{ 1, 0 },
	};
	struct xhee_mem_cfg *cfg;
	struct page *cfg_page;
	unsigned long total = 0;
	unsigned int i;
	int ret = 0;

	for (i = 0; i < XK_MAX_SLOTS; i++)
		if (vm->slots[i].used)
			total += xk_count_extents(&vm->slots[i]);
	if (total > xk_max_extents) {
		xk_err("vm %d: guest memory is in %lu physical extents and XHEE is given at most %u "
		       "(max_extents): it needs huge pages behind it, which the system is not "
		       "handing out (transparent_hugepage/shmem_enabled, or memory too fragmented)\n",
		       vm->xhee_id, total, xk_max_extents);
		return -E2BIG;
	}
	vm->mem_pages = vm->mem_extents = vm->mem_block_pages = 0;

	cfg_page = alloc_pages(GFP_KERNEL | __GFP_ZERO, XK_CFG_ORDER);
	if (!cfg_page)
		return -ENOMEM;
	cfg = page_address(cfg_page);

	for (i = 0; i < XK_MAX_SLOTS && !ret; i++) {
		const struct xk_memslot *slot = &vm->slots[i];
		unsigned long pos = 0;

		if (!slot->used)
			continue;
		while (pos < slot->npages) {
			unsigned long start = pos;
			unsigned int t;
			long st = -EINVAL;

			for (t = 0; t < ARRAY_SIZE(tries); t++) {
				pos = start;
				xk_fill_cfg(cfg, slot, &pos, tries[t].max_run,
					    tries[t].align);
				st = xk_send_cfg(vm, cfg);
				/* Only a rejected extent (-EINVAL) is cleaned up
				 * after inside XHEE and worth another shape. */
				if (st != -EINVAL)
					break;
			}
			if (st && st != -EINVAL)
				xk_poison("XHEE ran out of memory describing guest RAM");
			if (st) {
				xk_err("vm %d: XHEE refused memory at ipa %#llx (%ld)\n",
				       vm->xhee_id, cfg->ipa_base, st);
				ret = -EIO;
				break;
			}
			xk_mem_account(vm, cfg);
			xk_dbg(2, "vm %d: ipa %#llx, %u extents, %lu pages\n",
			       vm->xhee_id, cfg->ipa_base, cfg->nr_extents, pos - start);
			cond_resched();
		}
	}

	if (!ret && vm->stub) {
		cfg->ipa_base = vm->stub_ipa;
		cfg->nr_extents = 1;
		cfg->pad0 = 0;
		cfg->extent[0].pa = page_to_phys(vm->stub);
		cfg->extent[0].nr_pages = XK_STUB_PAGES;
		if (xk_send_cfg(vm, cfg)) {
			xk_err("vm %d: XHEE refused the boot stub region\n",
			       vm->xhee_id);
			ret = -EIO;
		}
	}

	__free_pages(cfg_page, XK_CFG_ORDER);
	if (!ret)
		xk_info("vm %d: guest memory %llu MiB in %llu extents, %llu MiB of it in 2 MiB blocks\n",
			vm->xhee_id, vm->mem_pages >> (20 - PAGE_SHIFT), vm->mem_extents,
			vm->mem_block_pages >> (20 - PAGE_SHIFT));
	return ret;
}

/* Clean and invalidate [va, va + len) to the point of coherency. */
void xk_flush_dcache(void *va, size_t len)
{
	unsigned long line = xk_dcache_line;
	unsigned long p = (unsigned long)kasan_reset_tag(va);
	unsigned long end = p + len;

	for (p &= ~(line - 1); p < end; p += line)
		asm volatile("dc civac, %0" : : "r" (p) : "memory");
	asm volatile("dsb ish" : : : "memory");
}

/*
 * A guest starts with its MMU and caches off, so it reads RAM directly and
 * would miss anything the VMM wrote that is still sitting in the data cache;
 * worse, a stale line could later hide what the guest itself wrote.  XHEE only
 * flushes the kernel image and the device tree it is told about.
 */
void xk_mem_flush_all(struct xk_vm *vm)
{
	unsigned int i;

	for (i = 0; i < XK_MAX_SLOTS; i++) {
		const struct xk_memslot *slot = &vm->slots[i];
		unsigned long n;

		if (!slot->used)
			continue;
		for (n = 0; n < slot->npages; n++) {
			xk_flush_dcache(page_address(slot->pages[n]), PAGE_SIZE);
			if ((n & 0xff) == 0xff)
				cond_resched();
		}
	}
	if (vm->stub)
		xk_flush_dcache(page_address(vm->stub), XK_STUB_SIZE);
}

/* Copy out of or into pinned guest memory.  Only valid once the slots are pinned. */
static int xk_guest_rw(struct xk_vm *vm, u64 gpa, void *buf, size_t len, bool write)
{
	while (len) {
		const struct xk_memslot *slot = NULL;
		unsigned long idx, off, chunk;
		unsigned int i;
		void *p;

		for (i = 0; i < XK_MAX_SLOTS; i++) {
			const struct xk_memslot *s = &vm->slots[i];

			if (s->used && s->pages && gpa >= s->gpa &&
			    gpa < s->gpa + s->size) {
				slot = s;
				break;
			}
		}
		if (!slot)
			return -EFAULT;
		idx = (gpa - slot->gpa) >> PAGE_SHIFT;
		off = offset_in_page(gpa);
		chunk = min_t(size_t, len, PAGE_SIZE - off);
		if (idx >= slot->npages)
			return -EFAULT;
		p = page_address(slot->pages[idx]) + off;
		if (write)
			memcpy(p, buf, chunk);
		else
			memcpy(buf, p, chunk);
		buf += chunk;
		gpa += chunk;
		len -= chunk;
	}
	return 0;
}

int xk_guest_read(struct xk_vm *vm, u64 gpa, void *buf, size_t len)
{
	return xk_guest_rw(vm, gpa, buf, len, false);
}

int xk_guest_write(struct xk_vm *vm, u64 gpa, const void *buf, size_t len)
{
	return xk_guest_rw(vm, gpa, (void *)buf, len, true);
}

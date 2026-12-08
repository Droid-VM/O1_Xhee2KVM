// SPDX-License-Identifier: GPL-2.0
/*
 * xhee-kvm: the interrupt controller as the VMM sees it.
 *
 * XHEE emulates a GICv3 for its guests entirely at EL2: distributor and
 * redistributor accesses never leave it.  The host's part is small.  It tells
 * XHEE where the two register frames are, and it can make an interrupt pending
 * on a vCPU.  It cannot read or write the emulated GIC's state, and it is not
 * told when the guest signals end-of-interrupt.
 *
 * A GSI here is an SPI index, as in KVM's default arm64 routing: GSI n is
 * INTID 32 + n.  XHEE's injection call takes the same number.
 */
#include <linux/anon_inodes.h>
#include <linux/eventfd.h>
#include <linux/file.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "xk.h"

/* KVM_VGIC_V3_ADDR_TYPE_REDIST_REGION packs count, base, flags and index. */
#define XK_RDIST_REGION_INDEX	GENMASK_ULL(11, 0)
#define XK_RDIST_REGION_BASE	GENMASK_ULL(51, 16)

/* ------------------------------------------------------------------ vGIC */

static int xk_vgic_set_attr(struct xk_vm *vm, const struct kvm_device_attr *attr)
{
	int ret = 0;

	mutex_lock(&vm->lock);
	switch (attr->group) {
	case KVM_DEV_ARM_VGIC_GRP_ADDR: {
		u64 addr;

		if (vm->realized) {
			ret = -EBUSY;
			break;
		}
		if (get_user(addr, (u64 __user *)(unsigned long)attr->addr)) {
			ret = -EFAULT;
			break;
		}
		switch (attr->attr) {
		case KVM_VGIC_V3_ADDR_TYPE_DIST:
			if (!IS_ALIGNED(addr, SZ_64K))
				ret = -EINVAL;
			else
				vm->gicd_base = addr;
			break;
		case KVM_VGIC_V3_ADDR_TYPE_REDIST:
			if (!IS_ALIGNED(addr, SZ_64K))
				ret = -EINVAL;
			else
				vm->gicr_base = addr;
			break;
		case KVM_VGIC_V3_ADDR_TYPE_REDIST_REGION:
			/* One contiguous region is all XHEE has. */
			if (addr & XK_RDIST_REGION_INDEX)
				ret = -EINVAL;
			else
				vm->gicr_base = addr & XK_RDIST_REGION_BASE;
			break;
		default:
			ret = -ENXIO;
		}
		break;
	}
	case KVM_DEV_ARM_VGIC_GRP_NR_IRQS: {
		u32 nr;

		if (get_user(nr, (u32 __user *)(unsigned long)attr->addr))
			ret = -EFAULT;
		else if (nr < 64 || nr > 1024 || (nr & 31))
			ret = -EINVAL;
		else
			vm->nr_irqs = nr;
		break;
	}
	case KVM_DEV_ARM_VGIC_GRP_CTRL:
		switch (attr->attr) {
		case KVM_DEV_ARM_VGIC_CTRL_INIT:
			vm->vgic_ready = true;
			break;
		case KVM_DEV_ARM_VGIC_SAVE_PENDING_TABLES:
			break;		/* no LPIs, nothing to save */
		default:
			ret = -ENXIO;
		}
		break;
	default:
		ret = -ENXIO;
	}
	mutex_unlock(&vm->lock);
	return ret;
}

static int xk_vgic_has_attr(const struct kvm_device_attr *attr)
{
	switch (attr->group) {
	case KVM_DEV_ARM_VGIC_GRP_ADDR:
		switch (attr->attr) {
		case KVM_VGIC_V3_ADDR_TYPE_DIST:
		case KVM_VGIC_V3_ADDR_TYPE_REDIST:
		case KVM_VGIC_V3_ADDR_TYPE_REDIST_REGION:
			return 0;
		}
		return -ENXIO;
	case KVM_DEV_ARM_VGIC_GRP_NR_IRQS:
		return 0;
	case KVM_DEV_ARM_VGIC_GRP_CTRL:
		switch (attr->attr) {
		case KVM_DEV_ARM_VGIC_CTRL_INIT:
		case KVM_DEV_ARM_VGIC_SAVE_PENDING_TABLES:
			return 0;
		}
		return -ENXIO;
	}
	/* Register groups: the emulated GIC's state lives in XHEE, out of reach. */
	return -ENXIO;
}

static long xk_vgic_ioctl(struct file *file, unsigned int ioctl, unsigned long arg)
{
	struct xk_vm *vm = file->private_data;
	struct kvm_device_attr attr;

	switch (ioctl) {
	case KVM_SET_DEVICE_ATTR:
	case KVM_HAS_DEVICE_ATTR:
		if (copy_from_user(&attr, (void __user *)arg, sizeof(attr)))
			return -EFAULT;
		return ioctl == KVM_SET_DEVICE_ATTR ? xk_vgic_set_attr(vm, &attr) :
						      xk_vgic_has_attr(&attr);
	case KVM_GET_DEVICE_ATTR:
		return -ENXIO;
	}
	return -ENOTTY;
}

static int xk_vgic_release(struct inode *inode, struct file *file)
{
	xk_vm_put(file->private_data);
	return 0;
}

static const struct file_operations xk_vgic_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= xk_vgic_ioctl,
	.compat_ioctl	= xk_vgic_ioctl,
	.release	= xk_vgic_release,
	.llseek		= noop_llseek,
};

int xk_create_device(struct xk_vm *vm, struct kvm_create_device *cd)
{
	int fd;

	/* XHEE has no GICv2; the VMM falls back from v3 only if v3 fails. */
	if (cd->type != KVM_DEV_TYPE_ARM_VGIC_V3)
		return -ENODEV;
	if (cd->flags & KVM_CREATE_DEVICE_TEST)
		return 0;

	mutex_lock(&vm->lock);
	if (vm->vgic_created) {
		mutex_unlock(&vm->lock);
		return -EEXIST;
	}
	vm->vgic_created = true;
	mutex_unlock(&vm->lock);

	xk_vm_get(vm);
	fd = anon_inode_getfd("xhee-kvm-vgic", &xk_vgic_fops, vm, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		xk_vm_put(vm);
		mutex_lock(&vm->lock);
		vm->vgic_created = false;
		mutex_unlock(&vm->lock);
		return fd;
	}
	cd->fd = fd;
	return 0;
}

/* ------------------------------------------------------------- injection */

/*
 * Which vCPU takes a device's interrupt.
 *
 * XHEE hands an interrupt to the vCPU named in the call, whatever the guest
 * wrote into its interrupt controller, and does not say what that was; so the
 * choice is made here, and a guest's own choice (irqbalance, smp_affinity) is
 * without effect either way.  Linux takes an interrupt on whichever CPU it
 * arrives.
 *
 * The first vCPU is the one that is always there: firmware runs on it alone,
 * and so does a kernel until it has started the others.  It is also the worst
 * one to disturb.  DroidVM puts it on the phone's first core, a little one, on
 * which a trip cannot be told from one that sent its siblings something
 * (idle.c): every interrupt it takes has all the others woken to look.  A
 * vCPU on a core where that can be told costs one trip of its own instead.
 *
 * So once another vCPU is seen to be a running processor of an operating
 * system - it has been inside the guest and has taken its own timer's
 * interrupt XK_IRQ_FIT_TIMERS times, which a processor parked by firmware
 * never does - the devices' interrupts go to it, and stay there.  Parameter
 * irq_vcpu: 0 never moves them, -1 takes the first vCPU that is fit and sits
 * on such a core, n takes vCPU n once it is fit.
 */
#define XK_IRQ_FIT_TIMERS	256

static bool xk_irq_fit(const struct xk_vcpu *v)
{
	return v && READ_ONCE(v->started) && READ_ONCE(v->stat_vtimer) >= XK_IRQ_FIT_TIMERS;
}

/* Called with vm->irq_lock held. */
int xk_irq_target(struct xk_vm *vm)
{
	int want = READ_ONCE(xk_irq_vcpu), t = vm->irq_target, i;

	if (want == 0 || (want > 0 && want == t))
		goto out;
	if (want > 0) {
		if (want < vm->nr_vcpus && xk_irq_fit(vm->vcpus[want]))
			t = want;
		goto out;
	}
	if (t > 0)
		return t;		/* chosen once: it stays */
	for (i = 1; i < vm->nr_vcpus; i++) {
		const struct xk_vcpu *v = vm->vcpus[i];

		if (xk_irq_fit(v) && xk_idle_cpu_watched(READ_ONCE(v->home_cpu))) {
			t = i;
			break;
		}
	}
out:
	if (want == 0)
		t = 0;
	if (t != vm->irq_target) {
		vm->irq_target = t;
		vm->stat_irq_moved++;
	}
	return t;
}

/* Callable from any context, including a wait queue callback with IRQs off. */
void xk_inject_gsi(struct xk_vm *vm, u32 gsi)
{
	struct xk_vcpu *to = NULL;
	unsigned long flags;

	if (gsi >= XK_MAX_GSI)
		return;

	spin_lock_irqsave(&vm->irq_lock, flags);
	if (vm->realized && vm->xhee_id > 0) {
		/* A guest whose controller is answered here may have it disabled (sgic.c). */
		if (!xk_sgic_hold(vm, gsi)) {
			int t = xk_irq_target(vm);

			xk_hvc(XHEE_VCPU_INJECT_IRQ, vm->xhee_id, t, gsi, 0, NULL);
			to = vm->vcpus[t];
		}
	} else {
		__set_bit(gsi, vm->pending_gsi);
	}
	spin_unlock_irqrestore(&vm->irq_lock, flags);

	/* XHEE only moves it into a list register when the vCPU next enters. */
	if (to) {
		xk_vcpu_irq_queued(to);
		wake_up_interruptible(&to->wq);	/* it may be asleep (idle.c) */
		xk_vcpu_kick(to);
	}
}

/* Deliver what arrived before the XHEE VM existed. */
void xk_irq_flush_pending(struct xk_vm *vm)
{
	unsigned long flags;
	unsigned int gsi;

	spin_lock_irqsave(&vm->irq_lock, flags);
	for_each_set_bit(gsi, vm->pending_gsi, XK_MAX_GSI) {
		__clear_bit(gsi, vm->pending_gsi);
		if (vm->realized && vm->xhee_id > 0 && !xk_sgic_hold(vm, gsi))
			xk_hvc(XHEE_VCPU_INJECT_IRQ, vm->xhee_id, 0, gsi, 0, NULL);
	}
	spin_unlock_irqrestore(&vm->irq_lock, flags);
}

int xk_irq_line(struct xk_vm *vm, const struct kvm_irq_level *lvl)
{
	u32 type = (lvl->irq >> KVM_ARM_IRQ_TYPE_SHIFT) & KVM_ARM_IRQ_TYPE_MASK;
	u32 num = lvl->irq & KVM_ARM_IRQ_NUM_MASK;
	u32 gsi;

	switch (type) {
	case KVM_ARM_IRQ_TYPE_SPI:
		if (num < 32)
			return -EINVAL;
		gsi = num - 32;
		break;
	case 0:
		gsi = num;	/* a bare GSI, which is what crosvm passes */
		break;
	default:
		return -EINVAL;	/* per-CPU interrupts cannot be driven from here */
	}
	if (gsi >= XK_MAX_GSI)
		return -EINVAL;

	/* XHEE can only make an interrupt pending, so a level is its rising edge. */
	if (lvl->level) {
		if (!test_and_set_bit(gsi, vm->line_level))
			xk_inject_gsi(vm, gsi);
	} else {
		clear_bit(gsi, vm->line_level);
		xk_sgic_lowered(vm, gsi);
	}
	return 0;
}

/* ----------------------------------------------------------------- irqfd */

/*
 * A resampling irqfd is a level-triggered line: KVM signals the resample
 * eventfd when the guest ends the interrupt, and the device raises the line
 * again if it is still asserted.  There is no end-of-interrupt notification
 * here, so the device is asked again a little later instead, backing off while
 * the guest shows no sign of life so that a hung guest cannot be buried under
 * queued interrupts.
 */
#define XK_RESAMPLE_MIN_MS	8
#define XK_RESAMPLE_MAX_MS	512

static void xk_irqfd_resample(struct work_struct *work)
{
	struct xk_irqfd *ifd = container_of(to_delayed_work(work), struct xk_irqfd,
					    resample_work);
	u64 act = atomic64_read(&ifd->vm->activity);

	if (act != ifd->seen_activity) {
		ifd->seen_activity = act;
		ifd->backoff_ms = XK_RESAMPLE_MIN_MS;
	} else if (ifd->backoff_ms < XK_RESAMPLE_MAX_MS) {
		ifd->backoff_ms *= 2;
	}
	xk_eventfd_signal(ifd->resample);
}

static void xk_irqfd_free(struct xk_irqfd *ifd)
{
	u64 cnt;

	eventfd_ctx_remove_wait_queue(ifd->trigger, &ifd->wait, &cnt);
	if (ifd->resample) {
		cancel_delayed_work_sync(&ifd->resample_work);
		eventfd_ctx_put(ifd->resample);
	}
	eventfd_ctx_put(ifd->trigger);
	kfree(ifd);
}

/* The trigger eventfd was closed while still registered. */
static void xk_irqfd_shutdown(struct work_struct *work)
{
	struct xk_irqfd *ifd = container_of(work, struct xk_irqfd, shutdown);
	struct xk_vm *vm = ifd->vm;
	unsigned long flags;
	bool mine;

	spin_lock_irqsave(&vm->irq_lock, flags);
	mine = !list_empty(&ifd->node);
	if (mine)
		list_del_init(&ifd->node);
	spin_unlock_irqrestore(&vm->irq_lock, flags);
	if (mine)
		xk_irqfd_free(ifd);
}

static int xk_irqfd_wakeup(wait_queue_entry_t *wait, unsigned int mode, int sync,
			   void *key)
{
	struct xk_irqfd *ifd = container_of(wait, struct xk_irqfd, wait);
	__poll_t flags = key_to_poll(key);

	if (flags & EPOLLIN) {
		u64 cnt;

		eventfd_ctx_do_read(ifd->trigger, &cnt);
		xk_inject_gsi(ifd->vm, ifd->gsi);
		if (ifd->resample)
			mod_delayed_work(system_wq, &ifd->resample_work,
					 msecs_to_jiffies(ifd->backoff_ms));
	}
	if (flags & EPOLLHUP)
		queue_work(system_wq, &ifd->shutdown);
	return 0;
}

static void xk_irqfd_queue_proc(struct file *file, wait_queue_head_t *wqh,
				poll_table *pt)
{
	struct xk_irqfd *ifd = container_of(pt, struct xk_irqfd, pt);

	add_wait_queue_priority(wqh, &ifd->wait);
}

static int xk_irqfd_assign(struct xk_vm *vm, const struct kvm_irqfd *args)
{
	struct xk_irqfd *ifd, *o;
	unsigned long flags;
	__poll_t events;
	int ret;

	if (args->gsi >= XK_MAX_GSI)
		return -EINVAL;

	ifd = kzalloc(sizeof(*ifd), GFP_KERNEL_ACCOUNT);
	if (!ifd)
		return -ENOMEM;
	ifd->vm = vm;
	ifd->gsi = args->gsi;
	ifd->backoff_ms = XK_RESAMPLE_MIN_MS;
	INIT_LIST_HEAD(&ifd->node);
	INIT_WORK(&ifd->shutdown, xk_irqfd_shutdown);
	INIT_DELAYED_WORK(&ifd->resample_work, xk_irqfd_resample);

	CLASS(fd, f)(args->fd);
	if (fd_empty(f)) {
		ret = -EBADF;
		goto free;
	}
	ifd->trigger = eventfd_ctx_fileget(fd_file(f));
	if (IS_ERR(ifd->trigger)) {
		ret = PTR_ERR(ifd->trigger);
		goto free;
	}
	if (args->flags & KVM_IRQFD_FLAG_RESAMPLE) {
		ifd->resample = eventfd_ctx_fdget(args->resamplefd);
		if (IS_ERR(ifd->resample)) {
			ret = PTR_ERR(ifd->resample);
			goto put_trigger;
		}
	}

	spin_lock_irqsave(&vm->irq_lock, flags);
	list_for_each_entry(o, &vm->irqfds, node) {
		if (o->trigger == ifd->trigger) {
			spin_unlock_irqrestore(&vm->irq_lock, flags);
			ret = -EBUSY;
			goto put_resample;
		}
	}
	list_add_tail(&ifd->node, &vm->irqfds);
	spin_unlock_irqrestore(&vm->irq_lock, flags);

	init_waitqueue_func_entry(&ifd->wait, xk_irqfd_wakeup);
	init_poll_funcptr(&ifd->pt, xk_irqfd_queue_proc);
	events = vfs_poll(fd_file(f), &ifd->pt);
	if (events & EPOLLIN)
		xk_inject_gsi(vm, ifd->gsi);
	return 0;

put_resample:
	if (ifd->resample)
		eventfd_ctx_put(ifd->resample);
put_trigger:
	eventfd_ctx_put(ifd->trigger);
free:
	kfree(ifd);
	return ret;
}

static int xk_irqfd_deassign(struct xk_vm *vm, const struct kvm_irqfd *args)
{
	struct eventfd_ctx *trigger = eventfd_ctx_fdget(args->fd);
	struct xk_irqfd *ifd, *found = NULL;
	unsigned long flags;

	if (IS_ERR(trigger))
		return PTR_ERR(trigger);

	spin_lock_irqsave(&vm->irq_lock, flags);
	list_for_each_entry(ifd, &vm->irqfds, node) {
		if (ifd->trigger == trigger && ifd->gsi == args->gsi) {
			list_del_init(&ifd->node);
			found = ifd;
			break;
		}
	}
	spin_unlock_irqrestore(&vm->irq_lock, flags);
	eventfd_ctx_put(trigger);

	if (!found)
		return -ENOENT;
	cancel_work_sync(&found->shutdown);
	xk_irqfd_free(found);
	return 0;
}

int xk_irqfd(struct xk_vm *vm, const struct kvm_irqfd *args)
{
	if (args->flags & ~(KVM_IRQFD_FLAG_DEASSIGN | KVM_IRQFD_FLAG_RESAMPLE))
		return -EINVAL;
	if (args->flags & KVM_IRQFD_FLAG_DEASSIGN)
		return xk_irqfd_deassign(vm, args);
	return xk_irqfd_assign(vm, args);
}

/* ------------------------------------------------------------- ioeventfd */

int xk_ioeventfd(struct xk_vm *vm, const struct kvm_ioeventfd *args)
{
	const u32 known = KVM_IOEVENTFD_FLAG_DATAMATCH | KVM_IOEVENTFD_FLAG_DEASSIGN;
	bool datamatch = args->flags & KVM_IOEVENTFD_FLAG_DATAMATCH;
	struct xk_ioeventfd *e, *found = NULL;
	struct eventfd_ctx *evt;
	unsigned long flags;

	if (args->flags & ~known)
		return -EINVAL;		/* no port I/O, no virtio-ccw */
	if (args->len != 0 && args->len != 1 && args->len != 2 &&
	    args->len != 4 && args->len != 8)
		return -EINVAL;
	if (datamatch && !args->len)
		return -EINVAL;

	evt = eventfd_ctx_fdget(args->fd);
	if (IS_ERR(evt))
		return PTR_ERR(evt);

	if (args->flags & KVM_IOEVENTFD_FLAG_DEASSIGN) {
		spin_lock_irqsave(&vm->irq_lock, flags);
		list_for_each_entry(e, &vm->ioeventfds, node) {
			if (e->evt == evt && e->addr == args->addr &&
			    e->len == args->len && e->datamatch == datamatch &&
			    (!datamatch || e->data == args->datamatch)) {
				list_del(&e->node);
				found = e;
				break;
			}
		}
		spin_unlock_irqrestore(&vm->irq_lock, flags);
		eventfd_ctx_put(evt);
		if (!found)
			return -ENOENT;
		eventfd_ctx_put(found->evt);
		kfree(found);
		return 0;
	}

	e = kzalloc(sizeof(*e), GFP_KERNEL_ACCOUNT);
	if (!e) {
		eventfd_ctx_put(evt);
		return -ENOMEM;
	}
	e->addr = args->addr;
	e->len = args->len;
	e->datamatch = datamatch;
	e->data = args->datamatch;
	e->evt = evt;

	spin_lock_irqsave(&vm->irq_lock, flags);
	list_add_tail(&e->node, &vm->ioeventfds);
	spin_unlock_irqrestore(&vm->irq_lock, flags);
	return 0;
}

/* A guest write of @len bytes of @data to @addr: true if an eventfd took it. */
bool xk_ioeventfd_signal(struct xk_vm *vm, u64 addr, u32 len, u64 data)
{
	struct xk_ioeventfd *e;
	unsigned long flags;
	bool hit = false;

	if (len < 8)
		data &= BIT_ULL(len * 8) - 1;

	spin_lock_irqsave(&vm->irq_lock, flags);
	list_for_each_entry(e, &vm->ioeventfds, node) {
		if (e->addr != addr || (e->len && e->len != len))
			continue;
		if (e->datamatch && e->data != data)
			continue;
		xk_eventfd_signal(e->evt);
		hit = true;
	}
	spin_unlock_irqrestore(&vm->irq_lock, flags);
	return hit;
}

/* The last reference to the VM is gone: nothing may fire into it any more. */
void xk_irq_release(struct xk_vm *vm)
{
	struct xk_ioeventfd *e, *en;
	struct xk_irqfd *ifd;
	unsigned long flags;

	for (;;) {
		spin_lock_irqsave(&vm->irq_lock, flags);
		ifd = list_first_entry_or_null(&vm->irqfds, struct xk_irqfd, node);
		if (ifd)
			list_del_init(&ifd->node);
		spin_unlock_irqrestore(&vm->irq_lock, flags);
		if (!ifd)
			break;
		cancel_work_sync(&ifd->shutdown);
		xk_irqfd_free(ifd);
	}

	list_for_each_entry_safe(e, en, &vm->ioeventfds, node) {
		list_del(&e->node);
		eventfd_ctx_put(e->evt);
		kfree(e);
	}
}

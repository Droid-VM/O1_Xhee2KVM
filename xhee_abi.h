/* SPDX-License-Identifier: GPL-2.0 */
/*
 * XRING XHEE (NS-EL2) dynamic-VM hypercall ABI, host side.
 *
 * XHEE is the vendor hypervisor that owns EL2 on XRING O1 ("Franklin").  Android
 * runs as its primary VM (vm_id 0) and can create up to eight more VMs through
 * the "vm_hvc" service: HVC64, owner 6 (vendor specific hypervisor), function
 * numbers 0x14..0x22.  Nothing in the kernel tree documents these calls (the
 * vendor's hvc_id.h sets owner 6 aside and defines nothing in it); every
 * constant and layout below was recovered from the OS4.0.5 production image
 * (XHEE build 29f6610, 2026-11-12).  The build of XHEE that has symbols is an
 * older one without these calls: it names the objects underneath them
 * (xhee_vcpu, vm_os_config, the vCPU states) and nothing that is in this file.
 * See docs/XHEE-VM-ABI.md.
 *
 * Calling convention: x0 = function id, x1.. = arguments.  On return x0 is 0 or
 * a negative errno-style value (sign extended from 32 bits) and x1 carries the
 * result, if any.  An unknown function id returns x0 = -1 and logs a line; it
 * does not reset the machine.
 */
#ifndef _XHEE_ABI_H
#define _XHEE_ABI_H

#include <linux/types.h>

#define XHEE_VM_FID(n)		(0xC6000000UL | (n))

/* x1 = vm type (0 or 1; no behavioural difference observed)  ->  x1 = vm_id */
#define XHEE_VM_CREATE		XHEE_VM_FID(0x14)
/* x1 = vm_id */
#define XHEE_VM_DESTROY		XHEE_VM_FID(0x15)
/* x1 = vm_id, x2 = vcpu_id (must be the next unused index), x3 = PA of run page */
#define XHEE_VCPU_CREATE	XHEE_VM_FID(0x16)
/* x1 = vm_id, x2 = vcpu_id.  Spins at EL2 until the vCPU is out of the guest. */
#define XHEE_VCPU_REMOVE	XHEE_VM_FID(0x17)
/* x1 = vm_id, x2 = byte size of the descriptor, x3 = PA of struct xhee_mem_cfg */
#define XHEE_VM_SET_MEMORY	XHEE_VM_FID(0x18)
/* x1 = vm_id, x2 = vcpu_id.  Returns when the guest exits; x1 = exit reason. */
#define XHEE_VCPU_RUN		XHEE_VM_FID(0x19)
/* x1 = vm_id, x2 = vcpu_id, x3 = KVM ONE_REG id  ->  x1 = value */
#define XHEE_VCPU_GET_REG	XHEE_VM_FID(0x1a)
/* x1 = vm_id, x2 = vcpu_id, x3 = KVM ONE_REG id, x4 = value */
#define XHEE_VCPU_SET_REG	XHEE_VM_FID(0x1b)
/* x1 = vm_id, x2 = PA of one page holding struct xhee_dev_desc */
#define XHEE_VM_CREATE_DEVICE	XHEE_VM_FID(0x1d)
/* x1 = vm_id, x2 = guest IPA of a flattened device tree, x3 = its size (<= 2 MiB) */
#define XHEE_VM_SET_DTB		XHEE_VM_FID(0x1e)
/* x1 = vm_id, x2 = guest IPA (page aligned) to copy the built-in pvmfw to */
#define XHEE_VM_SET_PVMFW	XHEE_VM_FID(0x1f)
/* ->  x1 = pvmfw size (0x100000) */
#define XHEE_GET_PVMFW_SIZE	XHEE_VM_FID(0x20)
/* ->  x1 = guest IPA width in bits (39) */
#define XHEE_GET_IPA_BITS	XHEE_VM_FID(0x21)
/* x1 = vm_id, x2 = vcpu_id, x3 = interrupt number minus 32 (32 bit, wraps) */
#define XHEE_VCPU_INJECT_IRQ	XHEE_VM_FID(0x22)

/*
 * Guest-side calls XHEE answers for the VMs it runs.  They are the AOSP pKVM
 * guest ABI, number for number, and XHEE reports the KVM vendor UID, so a guest
 * built with pKVM guest support treats XHEE as pKVM.
 */
#define XHEE_GUEST_MMIO_GUARD_MAP	XHEE_VM_FID(0x07)

/*
 * The only registers XHEE accepts before a vCPU has run, in KVM's ONE_REG
 * encoding (KVM_REG_ARM64 | KVM_REG_SIZE_U64 | KVM_REG_ARM_CORE | index).
 * Each one sets a bit in a per-vCPU "configured" mask that XHEE compares for
 * equality on the first run: the boot vCPU must have exactly X0, PC and PSTATE,
 * a secondary exactly PSTATE (its entry point comes from PSCI CPU_ON).
 */
#define XHEE_REG_X0		0x6030000000100000ULL
#define XHEE_REG_X2		0x6030000000100004ULL	/* must NOT be set */
#define XHEE_REG_PC		0x6030000000100040ULL
#define XHEE_REG_PSTATE		0x6030000000100042ULL

/* Hard limits compiled into XHEE. */
#define XHEE_MAX_VMS		8	/* vm_id 1..8; 0 is Android itself */
#define XHEE_MAX_VCPUS		10
#define XHEE_IPA_BITS		39
#define XHEE_DTB_MAX_SIZE	0x200000UL

/* The vGIC only accepts these sizes, and every redistributor frame must lie
 * below the distributor.  This is crosvm's AArch64 layout. */
#define XHEE_GICD_SIZE		0x10000UL
#define XHEE_GICR_FRAME_SIZE	0x20000UL	/* per vCPU */

/* Exit reasons: written to xhee_run.exit_reason and returned in x1. */
#define XHEE_EXIT_MMIO		0x92920001U
#define XHEE_EXIT_MEM_RELINQUISH 0x92920002U
#define XHEE_EXIT_INTR		0x92920003U	/* a host interrupt is pending */
#define XHEE_EXIT_SYSTEM_EVENT	0x92920008U
#define XHEE_EXIT_VM_STOPPED	0x92920009U
#define XHEE_EXIT_CPU_ON	0x9292000BU

#define XHEE_SYSTEM_EVENT_SHUTDOWN	1
#define XHEE_SYSTEM_EVENT_RESET		2

/*
 * Per-vCPU page shared with XHEE.  XHEE zeroes the first 264 bytes on every
 * exit and then fills in the fields for that exit.
 *
 * After an MMIO *read* the host stores the value in mmio.data and runs the vCPU
 * again; XHEE then copies mmio.len bytes into guest register mmio.reg.  It
 * re-reads reg, len and is_write from this page at that point and does not
 * range-check them, so they must be left exactly as XHEE wrote them.
 */
struct xhee_run {
	__u32 exit_reason;
	__u32 pad0;
	union {
		struct {
			__u64 addr;		/* faulting guest IPA */
			__u64 data;
			__u64 len;		/* 1, 2, 4 or 8 */
			__u32 reg;		/* guest GPR index */
			__u8  is_write;
		} mmio;
		struct {
			__u32 type;		/* XHEE_SYSTEM_EVENT_* */
		} system;
		struct {
			__u64 nr;		/* SMCCC function id */
			__u64 args[2];
		} hcall;
		__u8 raw[256];
	};
};

/* XHEE_VM_SET_MEMORY: one run of guest physical memory starting at ipa_base,
 * backed by a list of host physical extents laid end to end. */
struct xhee_mem_extent {
	__u64 pa;		/* page aligned, inside Android's own RAM */
	__u64 nr_pages;
};

struct xhee_mem_cfg {
	__u64 ipa_base;
	__u32 nr_extents;
	__u32 pad0;
	struct xhee_mem_extent extent[];
};

/* XHEE_VM_CREATE_DEVICE */
#define XHEE_DEV_VGICD		0
#define XHEE_DEV_VGICR		1

struct xhee_dev_desc {
	__u32 type;
	__u32 pad0;
	__u64 pad1;
	__u64 base;
	__u64 size;
};

#endif /* _XHEE_ABI_H */

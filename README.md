# xhee2kvm

`/dev/kvm` for Xiaomi's XRING O1 (dijun, violin, jinghu), so that DroidVM's
unmodified crosvm runs virtual machines on it.

![How xhee2kvm works](xhee2kvm.svg)

On the O1 the vendor hypervisor XHEE owns EL2 and Android's kernel starts at
EL1, so KVM never initialises and there is no `/dev/kvm`. XHEE can still create
and run VMs for Android: it has a VM implementation of its own, with stage-2
translation, a GICv3 and PSCI at EL2, reached through a handful of hypercalls
(`HVC 0xC6000014`–`0xC6000022`, see `xhee_abi.h`).

This module registers `/dev/kvm` and answers KVM's ioctls with those calls. A
VMM sets a KVM VM up piece by piece and in any order; XHEE wants its calls once,
in one order, before the first vCPU runs. So the module records the VM's
configuration and builds the XHEE VM at the first `KVM_RUN`. From then on
`KVM_RUN` is one call to XHEE, "run this vCPU until something happens", and what
happened becomes a KVM exit (an MMIO access for one of crosvm's devices, a PSCI
system event) or, if it was only an interrupt for Android or the tick, the next
call.

| File | |
|---|---|
| `main.c` | `/dev/kvm`, the VM and its ioctls |
| `vcpu.c` | vCPUs: `KVM_RUN` and its exits |
| `boot.c` | the XHEE VM, built at the first `KVM_RUN` |
| `mem.c` | memory slots: pinned and handed to XHEE as extents |
| `irq.c`, `sgic.c` | interrupts made pending through XHEE; the distributor registers kept here for a guest that follows the specification |
| `timer.c`, `hwtick.c`, `gic.c` | what ends a trip into the guest; a spare SoC timer to do it; a core that hears no interrupts after a trip |
| `cpu.c` | which core a vCPU runs on |
| `idle.c` | telling an idle guest from a busy one (XHEE does not trap WFI) |
| `pmu.c` | the guest's performance counters |
| `fdt.c`, `stub.S` | the device tree, and a boot stub for guests without pKVM guest support |
| `sve.S` | the SVE predicate registers across an exit |
| `compat.h` | the differences between the two kernels |
| `xhee_abi.h` | XHEE's VM calls |
| `abi-check.c` | optional: a build-time check of structure layouts against a header made from the target kernel's BTF (`XK_ABI`) |

## Kernels

| DroidVM directory | System | Kernel |
|---|---|---|
| `android15-6.6` | HyperOS 3 | 6.6.118-android15-8 |
| `android17-6.18` | HyperOS 4 | 6.18.21-android17-5 |

## Building

```sh
./build.sh                  # both, in the DDK docker images -> dist/<kmi>/xhee2kvm.ko
./build.sh android17-6.18   # one of them
KDIR=<kernel source> KOUT=<prepared output tree> CLANG_BIN=<clang bin> ./build.sh android15-6.6
```

The phone's kernel takes a module by the versions of the symbols it imports, so
the kernel it is built against has to be of the phone's KMI generation
(android17-6.18 on HyperOS 4.0.5: generation 5).

## Using

DroidVM lists it as "Xhee2KVM" on an O1 and loads it from its kernel-module
page. By hand, as root: `insmod xhee2kvm.ko`; `/dev/kvm` appears, and
`/proc/xhee_kvm` says what the module found.

GPL-2.0

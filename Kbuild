# SPDX-License-Identifier: GPL-2.0
#
# xhee2kvm: KVM's user ABI on top of the XRING XHEE hypervisor.
#
# The object's name is the module's: "xhee2kvm" to the kernel, xhee2kvm.ko on
# disk, and the name DroidVM lists and loads it by (it takes a module's name
# from its file's, and looks for that name in /proc/modules).

obj-m := xhee2kvm.o

xhee2kvm-y := main.o boot.o mem.o fdt.o vcpu.o cpu.o irq.o sgic.o timer.o hwtick.o gic.o idle.o pmu.o stub.o sve.o

# No directory of the machine it was built on in the module: the file names a
# warning carries are kept relative to this directory and to the kernel's source.
ccflags-y += -fmacro-prefix-map=$(src)/= -fmacro-prefix-map=$(srctree)/=

# Optional: compile-time proof that the tree lays kernel structures out the way
# the target kernel does.  XK_ABI names a header of static assertions generated
# from that kernel's own type information (/sys/kernel/btf/vmlinux); see
# abi-check.c.  Without it the check is left out.
ifneq ($(XK_ABI),)
xhee2kvm-y += abi-check.o
CFLAGS_abi-check.o += -DXK_ABI_HEADER='"$(XK_ABI)"'
endif

# Libs/arch.mk -- target architecture of the XenevaOS user space, the
# libraries and the driver DLLs.
#
# Included by every user space/driver Makefile, before its own variables:
#
#   make llvm                 AArch64 (default; aliases aarch64, arm64)
#   make ARCH=x86_64 llvm     x86_64  (aliases x64, amd64)
#
# What a Makefile uses from here:
#   XE_LLVM_TARGET   clang/lld target triple (-target ...)
#   XE_ARCH_DEFINES  ARCH_ARM64 or ARCH_X64 (+ x86_64 code generation flags)
#   XE_LIBDIR        where the static libraries of this architecture live,
#                    relative to the library directory: "" for AArch64 (the
#                    historical place, scripts keep working), "x86_64/"
#   XE_OBJSUFFIX     object directory suffix, so both builds can coexist
#   XE_BINDIR        where the programs (.exe) and driver/library DLLs of
#                    this architecture are linked, relative to the Makefile:
#                    "" for AArch64 (unchanged), "x86_64/" (created here)
#   XE_KERNEL_LIB    the kernel import library drivers link against
#   XE_ARM_ONLY      $(call XE_ARM_ONLY,objs): objs on AArch64, nothing on
#                    x86_64 -- for AArch64 only objects a Makefile lists by
#                    name (crt0 stubs: XEClib provides them on x86_64)
#
# AArch64 assembly in a program directory (the crt0 _aumain stubs, the
# _fastcpy helpers) has no x86_64 counterpart file: on x86_64 the S_SRCS
# and S_OBJS lists of the including Makefile are emptied and the x86_64
# XEClib provides the same symbols (Libs/XEClib/xe_x86_64_rt.S).

ARCH ?= arm64
ifneq ($(filter $(ARCH),arm64 aarch64 AA64 aa64),)
    override ARCH := arm64
else ifneq ($(filter $(ARCH),x86_64 x64 X64 amd64),)
    override ARCH := x86_64
else
    $(error ARCH must be arm64 (aarch64) or x86_64 (x64), got "$(ARCH)")
endif

ifeq ($(ARCH),x86_64)
    XE_LLVM_TARGET  = -target x86_64-unknown-windows
    # no stack probes: the user runtime's __chkstk is a stub, stacks are
    # mapped up front (as on AArch64)
    XE_ARCH_DEFINES = -DARCH_X64 -mno-stack-arg-probe
    XE_LIBDIR       = x86_64/
    XE_OBJSUFFIX    = -x86_64
    XE_BINDIR       = x86_64/
    $(shell mkdir -p x86_64)
    XE_KERNEL_LIB_NAME = KernelX64.lib
    ifndef XE_ARCH_KEEP_ASM
        override S_SRCS :=
        override S_OBJS :=
    endif
else
    XE_LLVM_TARGET  = -target aarch64-unknown-windows
    XE_ARCH_DEFINES = -DARCH_ARM64
    XE_LIBDIR       =
    XE_OBJSUFFIX    =
    XE_BINDIR       =
    XE_KERNEL_LIB_NAME = KernelAA64.lib
endif

XE_ARM_ONLY = $(if $(filter x86_64,$(ARCH)),,$(1))

# XenevaOS KernelAA64 Makefile
#
# One kernel source tree for two architectures. ARCH selects the target:
#
#   make llvm                 AArch64 (default; aliases: aarch64, arm64)
#   make ARCH=x86_64 llvm     x86_64  (aliases: x64, amd64); LLVM only
#
# Architecture specific code lives in Hal/AA64 style files (Hal/aa64*,
# Hal/gic.c, Board/, ...) for AArch64 and in Hal/x86_64/ for x86_64; the
# lists below keep each architecture's files out of the other build. Both
# builds produce a PE32+ image the EFI loader starts as \EFI\XENEVA\xnkrnl.exe.
ARCH ?= arm64
ifneq ($(filter $(ARCH),arm64 aarch64 AA64 aa64),)
    override ARCH := arm64
else ifneq ($(filter $(ARCH),x86_64 x64 X64 amd64),)
    override ARCH := x86_64
else
    $(error ARCH must be arm64 (aarch64) or x86_64 (x64), got "$(ARCH)")
endif

ifeq ($(ARCH),x86_64)
    # build outputs never overlap the AArch64 ones, so both can sit side by side
    KERNEL_NAME = KernelX64
    OBJDIR = obj-x86_64
    # there is no PE producing gcc flow for x86_64, the kernel is clang + lld only
    override TOOLCHAIN := llvm
else
    KERNEL_NAME = KernelAA64
    OBJDIR = obj
endif

TARGET = $(KERNEL_NAME).elf

# MSYS2 shells (MINGW64/CLANG64/UCRT64/MSYS/...) set $MSYSTEM. There's no
# aarch64-linux-gnu-gcc cross toolchain packaged for MSYS2, so default to
# llvm there; everywhere else (Linux) keeps defaulting to gcc.
ifdef MSYSTEM
    TOOLCHAIN ?= llvm
endif
TOOLCHAIN ?= gcc

BLEED ?= 0
GPUSRV ?= 0
ifeq ($(GPUSRV),1)
    GPUSRV_FLAGS = -D__XENEVA_GPUSRV__
endif
DRV_SELFTEST ?= 0
ifeq ($(DRV_SELFTEST),1)
    DRV_SELFTEST_FLAGS = -D__XENEVA_DRV_SELFTEST__
endif
ifeq ($(BLEED),1)
    BLEED_FLAGS = -D__XENEVA_BLEED__
endif

SOAK ?= 0
ifeq ($(SOAK),1)
    SOAK_FLAGS = -D__XENEVA_SOAK__
endif

# SMPSOAK=1: CPU heavy user mode threads on every core (Hal/smp_soak.c)
SMPSOAK ?= 0
ifeq ($(SMPSOAK),1)
    SMPSOAK_FLAGS = -D__XENEVA_SMP_SOAK__
endif
# SMPSOAK=2: the same plus core reservation (isolated cores, latency probes)
ifeq ($(SMPSOAK),2)
    SMPSOAK_FLAGS = -D__XENEVA_SMP_SOAK__ -D__XENEVA_SMP_SOAK_ISO__
endif

# Stage 1 always allocates owner accounting; Stages 2-3 (redzones,
# poisoning, caller tracking, leak dump, frame-table owner scan) compile
# in only with DEBUG_ALLOC=1. Threaded through from
# Scripts/Linux/build_and_run_qemu.sh --debug-alloc.
DEBUG_ALLOC ?= 0
ifeq ($(DEBUG_ALLOC),1)
    DEBUG_ALLOC_FLAGS = -D__XENEVA_DEBUG_ALLOC__
endif

# --bypass-virtgpu, kernel half: the image-side half
# (Scripts/Linux/build_and_run_qemu.sh) drops the internal virtgpu.dll so
# nothing claims 1AF4:1050; this define arms the DCL scan that creates the
# virtio device (DCL/modload_test.c), which is what lets the vendored DRM
# virtio-gpu driver probe. Off by default: with the internal driver in the
# image the same scan would take the device out from under it.
BYPASS_VIRTGPU ?= 0
ifeq ($(BYPASS_VIRTGPU),1)
    BYPASS_VIRTGPU_FLAGS = -D__XENEVA_BYPASS_VIRTGPU__
endif

# --bypass-virtio-input, kernel half: leaves 1AF4:1052 to the vendored Linux
# input core + virtio_input driver instead of the native virtiokbd/tablet
# pair.  The native board scan and /dev/inputsrv are compiled out under this
# define; the DCL bus scan and timer-driven queue poll are compiled in.
BYPASS_VIRTIO_INPUT ?= 0
ifeq ($(BYPASS_VIRTIO_INPUT),1)
    BYPASS_VIRTIO_INPUT_FLAGS = -D__XENEVA_BYPASS_VIRTIO_INPUT__
endif

# Kernel profile: WEIGHT_CACHE_MB=0 (default) is the general purpose kernel.
# WEIGHT_CACHE_MB=N > 0 builds the LLM kernel: __XENEVA_LLM__ is defined and
# N MiB of physical memory are reserved at boot for the bounded weight cache
# (Mm/weight_cache.c). WEIGHT_CACHE_FRAME_KB is the chunk/frame size (power of
# two, >= 4). WEIGHT_CACHE_TRACE=1 logs every miss and eviction. Threaded
# through from Scripts/Linux/build_and_run_qemu.sh --weight-cache-mb=N.
WEIGHT_CACHE_MB ?= 0
WEIGHT_CACHE_FRAME_KB ?= 256
WEIGHT_CACHE_TRACE ?= 0
ifneq ($(shell printf '%s' '$(WEIGHT_CACHE_MB)' | grep -Ex '0|[1-9][0-9]*'),$(WEIGHT_CACHE_MB))
    $(error WEIGHT_CACHE_MB must be a non-negative integer in MiB without leading zeros, got "$(WEIGHT_CACHE_MB)")
endif
ifneq ($(WEIGHT_CACHE_MB),0)
    WEIGHT_CACHE_FLAGS = -D__XENEVA_LLM__ -D__XENEVA_WEIGHT_CACHE_MB__=$(WEIGHT_CACHE_MB) \
                         -D__XENEVA_WEIGHT_CACHE_FRAME_KB__=$(WEIGHT_CACHE_FRAME_KB)
    ifeq ($(WEIGHT_CACHE_TRACE),1)
        WEIGHT_CACHE_FLAGS += -D__XENEVA_WCACHE_TRACE__
    endif
endif

# Triggered when you run "make llvm"
.PHONY: all clean llvm
llvm:
	@$(MAKE) TOOLCHAIN=llvm all

# Target Board selection (Default: qemu_virt on AArch64, pc on x86_64)
ifeq ($(ARCH),x86_64)
BOARD ?= pc
else
BOARD ?= qemu_virt
endif
# RPI3_WIFI=1 (build_rpi3.sh): the Pi 3's EMMC controller drives the
# on-board WLAN and the SD card moves to SDHOST (Board/Rpi3bp/rpi3sdhci.c)
RPI3_WIFI ?= 0
ifeq ($(RPI3_WIFI), 1)
    RPI3_WIFI_FLAGS = -D__XENEVA_RPI3_WIFI__
endif
ifeq ($(ARCH),x86_64)
    # PC compatible machine: firmware tables come from ACPI, not a DTB
    ifneq ($(BOARD), pc)
        $(error BOARD=$(BOARD) is an AArch64 board; ARCH=x86_64 builds BOARD=pc)
    endif
    BOARD_FLAG = -D__TARGET_BOARD_PC__
else ifeq ($(BOARD), rpi3)
    BOARD_FLAG = -D__TARGET_BOARD_RPI3__
else ifeq ($(BOARD), rpi5)
    BOARD_FLAG = -D__TARGET_BUILD_RPI5__
else ifeq ($(BOARD), imx8mp)
    # Toradex Verdin iMX8M Plus (on Dahlia or any Verdin carrier). Own object
    # tree and output name: a later QEMU "make" must never find these objects
    # or a KernelAA64.elf that is newer than its own obj/ (it would not relink)
    BOARD_FLAG = -D__TARGET_BOARD_IMX8MP_VERDIN_DAHLIA__
    KERNEL_NAME = KernelAA64_imx8mp
    OBJDIR = obj-imx8mp
    # IMX8MP_NO_HDMI_POWER=1: skip the HDMIMIX power/clock bring-up at boot
    # (Board/imx8mp/imx8mp_board.c), to tell a display problem from a boot one
    ifeq ($(IMX8MP_NO_HDMI_POWER),1)
        BOARD_FLAG += -D__IMX8MP_NO_HDMI_POWER__
    endif
else
    BOARD_FLAG = -D__TARGET_BOARD_QEMU_VIRT__
endif

INCLUDES = -I../BaseHdr -I../Acpica/include -I../Acpica -I.

ifeq ($(ARCH),x86_64)
    ARCH_FLAG   = -DARCH_X64
    EXPORTS_DEF = exports_x86_64.def
    LLVM_TARGET = -target x86_64-unknown-windows
    # no red zone: interrupts run on the interrupted kernel stack. No stack
    # probes: there is no __chkstk, kernel stacks are mapped up front.
    # SSE stays on, the exception entry saves the interrupted FPU state
    # (fxsave) before any C runs, the same contract as the AArch64 NEON frame.
    ARCH_CFLAGS = -mno-red-zone -mno-stack-arg-probe -fno-pic
else
    ARCH_FLAG   = -DARCH_ARM64
    EXPORTS_DEF = exports.def
    LLVM_TARGET = -target aarch64-unknown-windows
    ARCH_CFLAGS =
endif

ifeq ($(TOOLCHAIN), llvm)
    # llvm configuration
    CC      = clang
    LD      = ld.lld
    OBJCOPY = llvm-objcopy

    # __KERNEL__: mainline's build always has it, and the headers gate on it
    # -- compiler_types.h:85 opens on the attribute battery (__noreturn,
    # __counted_by, __always_inline proper) that ports of kthread.h,
    # dma-fence-array.h and the drm set assume, and uapi/linux/stddef.h:5
    # pulls compiler_types in first so its fallbacks never shadow them.
    CFLAGS  = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
              -O2 -g -gdwarf-4 $(LLVM_TARGET) -fno-builtin $(ARCH_CFLAGS) \
              $(ARCH_FLAG) -D__KERNEL__ $(BOARD_FLAG) $(RPI3_WIFI_FLAGS) -D__STDC_LIMIT_MACROS $(BLEED_FLAGS) $(GPUSRV_FLAGS) $(DRV_SELFTEST_FLAGS) $(SOAK_FLAGS) $(SMPSOAK_FLAGS) $(DEBUG_ALLOC_FLAGS) $(WEIGHT_CACHE_FLAGS) $(BYPASS_VIRTGPU_FLAGS) -D__XENEVA_BYPASS_VIRTIO_INPUT__ \
              -Wno-error=incompatible-pointer-types -Wno-error=int-conversion \
              -Wno-implicit-function-declaration -Wno-error=conflicting-types $(INCLUDES)

    LDFLAGS = $(LLVM_TARGET) -fuse-ld=lld -nostdlib \
              -Wl,-entry:_AuMain \
            -Wl,-base:0xFFFFC00000000000 \
            -Wl,-subsystem:native \
            -Wl,-def:$(EXPORTS_DEF) \
            -Wl,-map:$(KERNEL_NAME).map

    ifeq ($(shell command -v $(CC) 2>/dev/null),)
        $(error $(CC) not found on PATH. On MSYS2: pacman -S mingw-w64-clang-x86_64-toolchain (or the clangarm64/ucrt64 package matching your shell), then reopen the shell)
    endif
    ifeq ($(shell command -v ld.lld 2>/dev/null),)
        $(error ld.lld not found on PATH. It ships with the clang toolchain package above)
    endif

else
    # original gcc configuration
    ifdef MSYSTEM
        $(error TOOLCHAIN=gcc needs aarch64-linux-gnu-gcc, which MSYS2 doesn't package. Run "make llvm" instead (MSYS2 already defaults to it))
    endif

    CROSS_COMPILE ?= aarch64-linux-gnu-
    CC      = $(CROSS_COMPILE)gcc
    LD      = $(CROSS_COMPILE)ld
    OBJCOPY = $(CROSS_COMPILE)objcopy

    CFLAGS  = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
              -O2 \
              -DARCH_ARM64 -D__KERNEL__ $(BOARD_FLAG) $(RPI3_WIFI_FLAGS) -D__STDC_LIMIT_MACROS $(BLEED_FLAGS) $(GPUSRV_FLAGS) $(DRV_SELFTEST_FLAGS) $(SOAK_FLAGS) $(SMPSOAK_FLAGS) $(DEBUG_ALLOC_FLAGS) $(WEIGHT_CACHE_FLAGS) $(BYPASS_VIRTGPU_FLAGS) $(BYPASS_VIRTIO_INPUT_FLAGS) \
              $(INCLUDES)
endif


C_SRCS_ALL = $(shell find . -path './obj*' -prune -o -name '*.c' -print)
# Exclude dead allocator code (replaced by TLSF)
C_SRCS_COMMON = $(filter-out ./Mm/dlmalloc.c ./Mm/liballoc.c, $(filter-out ./Board/Rpi3bp/vc4dsi.c, $(C_SRCS_ALL)))

# AArch64 only sources: the boards, the GIC, the exception vectors, the
# PL011/SDHCI/PL031 drivers, the device tree, the TTBR0/TTBR1 page tables and
# the AArch64 Linux syscall ABI. Hal/x86_64/ holds the x86_64 counterparts,
# Mm/x86_64/ the x86_64 page tables and TLB shootdown.
ARM64_ONLY_C = ./Board/% ./Hal/aa64% ./Hal/gic.c ./Hal/vector.c ./Hal/serial.c \
               ./Hal/smp_soak.c ./Hal/linux_abi.c ./Hal/linux_mm.c ./Hal/linux_signal.c ./Hal/linux_proc.c ./Hal/linux_procfs.c ./Hal/linux_shm.c ./Hal/linux_props.c ./Ipc/binder.c ./Hal/basicacpi.c ./dtb.c ./Drivers/uart.c ./Drivers/sdio.c \
               ./Drivers/sdhci.c ./Drivers/rtcmmio.c ./Mm/vmmngr.c \
               ./Hal/AA64/%
X86_64_ONLY_C = ./Hal/x86_64/% ./Mm/x86_64/%

ifeq ($(ARCH),x86_64)
C_SRCS = $(filter-out $(ARM64_ONLY_C), $(C_SRCS_COMMON))
# x86_64 assembly is preprocessed (.S): it shares constants with the C headers
S_SRCS =
SX_SRCS = $(shell find ./Hal/x86_64 -name '*.S')
else
C_SRCS = $(filter-out $(X86_64_ONLY_C), $(C_SRCS_COMMON))
S_SRCS = $(filter-out ./Hal/x86_64/%, $(shell find . -path './obj*' -prune -o -name '*.s' -print))
SX_SRCS =
endif

# DCL (Driver Compatibility Layer) sources live outside KernelAA64, in ../DCL.
# Their objects are rewritten into $(OBJDIR)/DCL/ so nothing escapes obj/.
DCL_C_SRCS := $(patsubst ../DCL/%,%,$(shell find ../DCL -name '*.c' 2>/dev/null))
# DCL assembly is per architecture: *.s is AArch64, *_x86_64.S is x86_64
ifeq ($(ARCH),x86_64)
DCL_S_SRCS := $(patsubst ../DCL/%,%,$(shell find ../DCL -name '*_x86_64.S' 2>/dev/null))
else
DCL_S_SRCS := $(patsubst ../DCL/%,%,$(shell find ../DCL -name '*.s' 2>/dev/null))
endif

# Vendored mainline sources live in ../Vendored: byte-identical copies of
# upstream *.c compiled straight into the image. Same treatment as ../DCL, in
# a separate tree, for two reasons that only show up once a few drivers are
# in here:
#
#   1. ../DCL is enumerated by the test gate ("DCL sources = N"), so moving a
#      driver into it changes an assertion meant to track DCL itself.
#   2. the Makefile enumerates ../DCL with $(shell find ...), so a file
#      dropped in there while a build holds Build/.build.lock would be
#      compiled mid-run. A separate tree keeps that hazard scoped to DCL.
#
# A .c here is expected to be unmodified from upstream: porting fixes go in
# BaseHdr/ or in a ../DCL shim, never in the vendored file. DCL/tty_buffer.c
# is held to the same rule (md5-identical to v7.2) for the same reason.
VENDORED_C_SRCS := $(patsubst ../Vendored/%,%,$(shell find ../Vendored -name '*.c' 2>/dev/null))
VENDORED_S_SRCS := $(patsubst ../Vendored/%,%,$(shell find ../Vendored -name '*.s' 2>/dev/null))

C_OBJS = $(patsubst %.c,$(OBJDIR)/%.o,$(C_SRCS))
S_OBJS = $(patsubst %.s,$(OBJDIR)/%.o,$(S_SRCS)) $(patsubst %.S,$(OBJDIR)/%.o,$(SX_SRCS))
DCL_C_OBJS = $(patsubst %.c,$(OBJDIR)/DCL/%.o,$(DCL_C_SRCS))
DCL_S_OBJS = $(patsubst %.s,$(OBJDIR)/DCL/%.o,$(filter %.s,$(DCL_S_SRCS))) $(patsubst %.S,$(OBJDIR)/DCL/%.o,$(filter %.S,$(DCL_S_SRCS)))
VENDORED_C_OBJS = $(patsubst %.c,$(OBJDIR)/Vendored/%.o,$(VENDORED_C_SRCS))
VENDORED_S_OBJS = $(patsubst %.s,$(OBJDIR)/Vendored/%.o,$(VENDORED_S_SRCS))

OBJS = $(C_OBJS) $(S_OBJS) $(DCL_C_OBJS) $(DCL_S_OBJS) $(VENDORED_C_OBJS) $(VENDORED_S_OBJS)

# Unikernel profile: STATIC_COMPONENTS=1 (llvm only) links the QEMU virtio
# drivers into the kernel image instead of shipping them as PE .dll files. Each
# driver is compiled with its exported entry points renamed so they can coexist
# (AuDriverMain -> AuDriverMain_<name>); KernelAA64/staticcomp.c holds the table
# the driver manager consults before it goes looking for a file.
STATIC_COMPONENTS ?= 0
STATIC_DRIVERS = virtnet virtgpu virtsnd virtblk
SRC_virtnet = ../Drivers/Net/virtionet/virtionet.cpp
SRC_virtgpu = ../Drivers/GPU/virtiogpu/virtgpu.cpp ../Drivers/GPU/virtiogpu/virtscreen.cpp ../Drivers/GPU/virtiogpu/cmd2d.cpp
SRC_virtsnd = ../Drivers/Sound/virtiosnd/main.cpp
SRC_virtblk = ../Drivers/virtioblk/virtioblk.cpp
ifeq ($(STATIC_COMPONENTS)-$(TOOLCHAIN),1-llvm)
    CFLAGS += -D__XENEVA_STATIC_COMPONENTS__
    STATIC_CXXFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin -fno-exceptions -fno-rtti -nostdinc \
                      $(ARCH_FLAG) $(ARCH_CFLAGS) $(BOARD_FLAG) -D__XENEVA_STATIC_COMPONENTS__ $(LLVM_TARGET) -I../BaseHdr
    STATIC_OBJS = $(foreach d,$(STATIC_DRIVERS),$(foreach s,$(SRC_$(d)),$(OBJDIR)/static/$(d)/$(notdir $(basename $(s))).o))
    OBJS += $(STATIC_OBJS)
define STATIC_OBJ_RULE
$(OBJDIR)/static/$(1)/$(notdir $(basename $(2))).o: $(2)
	@mkdir -p $$(dir $$@)
	clang++ $(STATIC_CXXFLAGS) -DAuDriverMain=AuDriverMain_$(1) -DAuDriverUnload=AuDriverUnload_$(1) -DAuDriverFlags=AuDriverFlags_$(1) -c $$< -o $$@
endef
$(foreach d,$(STATIC_DRIVERS),$(foreach s,$(SRC_$(d)),$(eval $(call STATIC_OBJ_RULE,$(d),$(s)))))
endif


all: $(TARGET)

ifeq ($(TOOLCHAIN), llvm)

$(TARGET): $(OBJS)
	@echo "Linking native PE32+ Kernel using LLVM..."
	$(CC) $(LDFLAGS) $(OBJS) -o $(KERNEL_NAME).exe
	@touch $(TARGET)
else

$(TARGET): $(OBJS)
	@echo "Linking KernelAA64 using GCC..."
	$(LD) -nostdlib -T linker.ld $(OBJS) -o $@
	@echo "Converting ELF to PE32+..."
	$(OBJCOPY) -O pei-aarch64-little $@ KernelAA64.exe
endif

# Compile C source files
$(OBJDIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Compile DCL (Driver Compatibility Layer) sources from ../DCL
$(OBJDIR)/DCL/%.o: ../DCL/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Assemble ASM source files
$(OBJDIR)/%.o: %.s
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Assemble preprocessed (x86_64) ASM source files
$(OBJDIR)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -D__ASSEMBLY__ -c $< -o $@

# Assemble DCL ASM source files from ../DCL
$(OBJDIR)/DCL/%.o: ../DCL/%.s
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/DCL/%.o: ../DCL/%.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -D__ASSEMBLY__ -c $< -o $@

# Compile vendored mainline sources from ../Vendored (same flags as everything
# else -- they see BaseHdr/linux via $(INCLUDES), which is the whole point:
# the headers become the contract the driver is compiled against).
#
# KBUILD_MODNAME mirrors what kbuild passes a module: the driver's own basename,
# used for .driver.name. $(basename $(notdir $<)) -- "virtio-rng" from
# ../Vendored/drivers/char/hw_random/virtio-rng.c. The nested quoting is the
# point: the shell has to deliver -DKBUILD_MODNAME="virtio-rng" as one argv
# entry so clang sees a string literal, not an identifier.
$(OBJDIR)/Vendored/%.o: ../Vendored/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -DKBUILD_MODNAME='"$(basename $(notdir $<))"' -c $< -o $@

# Assemble vendored ASM source files from ../Vendored
$(OBJDIR)/Vendored/%.o: ../Vendored/%.s
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET) $(KERNEL_NAME).exe

# LittleBoot -- flat AArch64 loader for Raspberry Pi 3B/3B+ and Pi 5
#
# Produces kernel8.img, the raw binary the Pi firmware loads at 0x80000
# when config.txt has arm_64bit=1 (the Pi 5 config.txt also sets
# kernel_address=0x80000). LittleBoot then reads EFI/XENEVA/xnkrnl.exe out
# of the FAT32 initramfs and jumps to KernelAA64.
#
#   make            build with $(TOOLCHAIN) (default: llvm) for $(BOARD)
#   make llvm       build with clang + ld.lld + llvm-objcopy
#   make gcc        build with aarch64-linux-gnu-{gcc,ld,objcopy}
#   make BOARD=rpi5 Raspberry Pi 5 build (__TARGET_BUILD_RPI5__)
#   make clean
#
# Override CROSS_COMPILE for a different GNU prefix (e.g. aarch64-none-elf-).

TOOLCHAIN ?= llvm

# Target board: rpi3 (default, Raspberry Pi 3B/3B+) or rpi5
BOARD ?= rpi3
ifeq ($(BOARD),rpi5)
    # BCM2712: Cortex-A76, loaded right above TF-A's 512 KiB at 0x0,
    # SoC addresses shared with the kernel through BaseHdr/Board/Rpi5
    BOARD_FLAGS  = -D__TARGET_BUILD_RPI5__ -I../BaseHdr
    LB_CPU       = cortex-a76
    LB_LOAD_ADDR = 0x80000
else ifeq ($(BOARD),rpi3)
    BOARD_FLAGS  =
    LB_CPU       = cortex-a53
    LB_LOAD_ADDR = 0x80000
else
    $(error BOARD must be rpi3 or rpi5, got "$(BOARD)")
endif

# FB_SIZE=WxH (rpi5): ask the firmware for a framebuffer of this size
# instead of the size of the HDMI mode; the display pipeline scales it to
# the mode. For panels whose EDID asks for more than they show (Waveshare
# HDMI LCDs come up at 1920x1080). Run "make clean" when changing it.
ifneq ($(FB_SIZE),)
    BOARD_FLAGS += -DLB_FB_FORCE_WIDTH=$(word 1,$(subst x, ,$(FB_SIZE))) \
                   -DLB_FB_FORCE_HEIGHT=$(word 2,$(subst x, ,$(FB_SIZE)))
endif

# DESKTOP_SIZE=WxH (rpi5): desktop size handed to the kernel as the boot
# info desktop override. The framebuffer stays at the HDMI mode and the
# kernel stretches the desktop over it (Pi 5 firmware does not scale).
# Run "make clean" when changing it.
ifneq ($(DESKTOP_SIZE),)
    BOARD_FLAGS += -DLB_DESKTOP_WIDTH=$(word 1,$(subst x, ,$(DESKTOP_SIZE))) \
                   -DLB_DESKTOP_HEIGHT=$(word 2,$(subst x, ,$(DESKTOP_SIZE)))
endif

TARGET_ELF = littleboot.elf
TARGET_IMG = kernel8.img
TARGET_MAP = littleboot.map
LDSCRIPT   = linker.ld

C_SRCS   = littleboot.c ctype.c dtb.c physm.c ramdisk.c string.c uart.c vector.c vmmngr.c
ASM_SRCS = start.s vector.s

# one object directory per board: switching BOARD never mixes objects
OBJDIR = obj/$(BOARD)
# Assembly objects get a .s.o suffix: vector.s and vector.c would both map
# to obj/vector.o otherwise. start.s.o goes first so _start lands at
# LB_LOAD_ADDR (linker.ld also pins .text.boot).
ASM_OBJS = $(patsubst %.s,$(OBJDIR)/%.s.o,$(ASM_SRCS))
C_OBJS   = $(patsubst %.c,$(OBJDIR)/%.o,$(C_SRCS))
OBJS     = $(ASM_OBJS) $(C_OBJS)

# Freestanding, no FP/SIMD (CPACR_EL1.FPEN is not set before the kernel
# runs) and strict alignment (LittleBoot runs with the MMU off at first, so
# all memory is Device-nGnRnE and unaligned accesses fault).
COMMON_FLAGS = -ffreestanding -fno-builtin -nostdlib -fno-stack-protector \
               -fno-pic -fno-pie -mgeneral-regs-only -mstrict-align \
               -fno-omit-frame-pointer -O2 -g -I. $(BOARD_FLAGS)

# The sources are older-style C (implicit decls, pointer/int mixing in a
# few spots); keep those as warnings rather than hard errors.
WARN_FLAGS = -Wall -Wno-unused-variable -Wno-unused-but-set-variable \
             -Wno-pointer-sign -Wno-incompatible-pointer-types \
             -Wno-int-conversion -Wno-implicit-function-declaration \
             -Wno-builtin-declaration-mismatch -Wno-incompatible-library-redeclaration

# make POISON=1: fill free RAM with junk before the kernel runs (testing
# only, catches code that relies on QEMU's zeroed memory)
ifeq ($(POISON),1)
    COMMON_FLAGS += -DLB_POISON_RAM
endif

.PHONY: all clean llvm gcc FORCE

all: $(TARGET_IMG)

llvm:
	@$(MAKE) TOOLCHAIN=llvm BOARD=$(BOARD) all

gcc:
	@$(MAKE) TOOLCHAIN=gcc BOARD=$(BOARD) all

ifeq ($(TOOLCHAIN),llvm)
    CC      = clang
    LD      = ld.lld
    OBJCOPY = llvm-objcopy
    CFLAGS  = --target=aarch64-none-elf -mcpu=$(LB_CPU) $(COMMON_FLAGS) $(WARN_FLAGS) \
              -Wno-unknown-warning-option
    ASFLAGS = --target=aarch64-none-elf -mcpu=$(LB_CPU)

    ifeq ($(shell command -v $(CC) 2>/dev/null),)
        $(error $(CC) not found on PATH)
    endif
    ifeq ($(shell command -v $(LD) 2>/dev/null),)
        $(error $(LD) not found on PATH. It ships with the clang/lld package)
    endif
else
    CROSS_COMPILE ?= aarch64-linux-gnu-
    CC      = $(CROSS_COMPILE)gcc
    LD      = $(CROSS_COMPILE)ld
    OBJCOPY = $(CROSS_COMPILE)objcopy
    CFLAGS  = -mcpu=$(LB_CPU) $(COMMON_FLAGS) $(WARN_FLAGS) -fno-asynchronous-unwind-tables
    ASFLAGS = -mcpu=$(LB_CPU)
endif

LDFLAGS = -nostdlib -static -T $(LDSCRIPT) -Map=$(TARGET_MAP) --no-dynamic-linker \
          --defsym=LB_LOAD_ADDR=$(LB_LOAD_ADDR)

$(TARGET_IMG): $(TARGET_ELF)
	$(OBJCOPY) -O binary $< $@
	@echo "[LittleBoot] $@ ready for $(BOARD) ($$(stat -c %s $@) bytes)"

# kernel8.img in the tree belongs to whichever board was built last:
# obj/.board holds that board's name and is rewritten only when BOARD
# changes, which relinks the image
BOARD_STAMP = obj/.board

$(BOARD_STAMP): FORCE
	@mkdir -p obj
	@echo "$(BOARD)" | cmp -s - $@ || echo "$(BOARD)" > $@

$(TARGET_ELF): $(OBJS) $(LDSCRIPT) $(BOARD_STAMP)
	$(LD) $(LDFLAGS) $(OBJS) -o $@

$(OBJDIR)/%.o: %.c | $(OBJDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/%.s.o: %.s | $(OBJDIR)
	$(CC) $(ASFLAGS) -c $< -o $@

$(OBJDIR):
	@mkdir -p $@

# headers are few and shared by nearly everything
$(OBJS): $(wildcard *.h) $(wildcard ../BaseHdr/Board/Rpi5/*.h) Makefile

# every board's objects: obj/ holds one directory per board
clean:
	rm -rf obj $(TARGET_ELF) $(TARGET_IMG) $(TARGET_MAP)

# handctl -- hand gestures drive the pointer (camera -> hand landmarks ->
# /dev/inputsrv). Netra (../../Libs/Netra) is built in; the MJPEG decoder
# comes from libChitralekha.
#
#   make llvm              build handctl.exe
#   make CPU=cortex-a76    tune for the Raspberry Pi 5

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TOOLCHAIN ?= llvm
CPU ?= cortex-a76
ifneq ($(CPU),)
CPU_FLAGS = $(call XE_ARM_ONLY,-mcpu=$(CPU))
endif

TARGET = $(XE_BINDIR)handctl.exe
INCLUDES = -I../../Libs/XEClib/includes -I../../BaseHdr -I../../Libs/Chitralekha -I../../Libs/Netra
OBJDIR = obj$(XE_OBJSUFFIX)
C_SRCS = main.c handtrack.c handgesture.c
C_OBJS = $(patsubst %.c,$(OBJDIR)/%.o,$(C_SRCS)) $(OBJDIR)/netra.o
S_OBJS = $(OBJDIR)/crt0_arm64.o
OBJS = $(C_OBJS) $(S_OBJS)

CC  = clang
LD  = clang++
LLVM_TARGET = $(XE_LLVM_TARGET)
CFLAGS = -Wall -Wextra -std=gnu11 -ffreestanding -fno-stack-protector -fno-stack-check \
         -fno-strict-aliasing -fno-math-errno -O3 $(LLVM_TARGET) \
         $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS \
         $(CPU_FLAGS) $(INCLUDES)
LDFLAGS = $(LLVM_TARGET) -fuse-ld=lld -nostdlib -Wl,-entry:_aumain -Wl,-base:0x600000000 -Wl,-subsystem:native

HEADERS = handtrack.h handgesture.h ../../Libs/Netra/netra.h Makefile

.PHONY: all clean llvm
llvm all: $(TARGET)

$(TARGET): $(OBJS)
	$(LD) $(LDFLAGS) $(OBJS) ../../Libs/Chitralekha/$(XE_LIBDIR)libChitralekha.a ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a -o $@

$(OBJDIR)/%.o: %.c $(HEADERS)
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/netra.o: ../../Libs/Netra/netra.c $(HEADERS)
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/crt0_arm64.o: ../../Process/Init/crt0arm64.s
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS) -Wno-unused-command-line-argument -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET)

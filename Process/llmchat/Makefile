# llmchat.exe -- terminal chat over GGUF models, weights from the kernel's
# LLM weight store (/dev/wstoreN). LLVM only, statically linked with
# Process/Init/crt0arm64.s and XEClib like the other command line apps.
# Host build for testing: make -f Makefile.host

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TOOLCHAIN ?= llvm
# hand-written NEON quant kernels (quant.c); NEON=0 builds the plain C loops
NEON ?= 1
ifeq ($(NEON),1)
NEON_FLAGS = -DQ_NEON_KERNELS
endif
# CPU=cortex-a76 (Raspberry Pi 5): tune for that core; its ARMv8.2 dot
# product (SDOT) replaces the int16 widening in the int8 kernels. The
# default build runs on any ARMv8.0 core (Pi 3, QEMU)
CPU ?=
ifneq ($(CPU),)
CPU_FLAGS = -mcpu=$(CPU)
endif
TARGET = $(XE_BINDIR)llmchat.exe
INCLUDES = -I../../Libs/XEClib/includes -I../../BaseHdr -I../../Ports/mbedtls/port
OBJDIR = obj$(XE_OBJSUFFIX)
C_SRCS = main.c gguf.c tok.c model.c quant.c sample.c xmath.c serve.c stage.c web.c plat_xeneva.c
C_OBJS = $(patsubst %.c,$(OBJDIR)/%.o,$(C_SRCS))
S_OBJS = $(OBJDIR)/crt0_arm64.o
OBJS = $(C_OBJS) $(S_OBJS)

CC  = clang
LD  = clang++
LLVM_TARGET = $(XE_LLVM_TARGET)
CFLAGS = -Wall -Wextra -std=gnu11 -ffreestanding -fno-stack-protector -fno-stack-check \
         -fno-strict-aliasing -fno-math-errno -O2 $(LLVM_TARGET) \
         $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS \
         $(NEON_FLAGS) $(CPU_FLAGS) $(INCLUDES)
LDFLAGS = $(LLVM_TARGET) -fuse-ld=lld -nostdlib -Wl,-entry:_aumain -Wl,-base:0x600000000 -Wl,-subsystem:native

.PHONY: all clean llvm
llvm all: $(TARGET)

# HTTPS for web lookups (web.c): the same client and libraries as curl.exe
NETLIBS = ../../Ports/mbedtls/$(XE_LIBDIR)libmbedtls.a ../../Ports/zlib/$(XE_LIBDIR)libz.a ../../Ports/brotli/$(XE_LIBDIR)libbrotlidec.a

$(TARGET): $(OBJS)
	$(LD) $(LDFLAGS) $(OBJS) $(NETLIBS) ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a -o $@

$(OBJDIR)/%.o: %.c llm.h stage.h Makefile
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/crt0_arm64.o: ../../Process/Init/crt0arm64.s
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS) -Wno-unused-command-line-argument -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET)

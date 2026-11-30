# LLVM mbrtest.exe + mbrrecv.exe (Maibra headless test, Docs/Development/Maibra.md)

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TOOLCHAIN ?= gcc
TARGETS = $(XE_BINDIR)mbrtest.exe $(XE_BINDIR)mbrrecv.exe
INCLUDES = -I../../Libs/XEClib/includes -I../../Libs/XEClib/includes/c++ -I../../BaseHdr -I../../Libs/Maibra
OBJDIR = obj$(XE_OBJSUFFIX)
LIBS = ../../Libs/Maibra/$(XE_LIBDIR)libMaibra.a ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a

ifeq ($(TOOLCHAIN), llvm)
    CXX = clang++
    CC  = clang
    LD  = clang++
    LLVM_TARGET = $(XE_LLVM_TARGET)
    CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 -fno-exceptions -fno-rtti $(LLVM_TARGET) \
               $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS \
               -Wno-error=incompatible-pointer-types -Wno-error=int-conversion \
               -Wno-implicit-function-declaration -Wno-c++11-narrowing \
               $(INCLUDES)
    LDFLAGS = $(LLVM_TARGET) -fuse-ld=lld -nostdlib -Wl,-entry:_aumain -Wl,-base:0x600000000 -Wl,-subsystem:native
endif

.PHONY: all clean llvm
llvm:
	@$(MAKE) TOOLCHAIN=llvm all

all: $(TARGETS)

$(XE_BINDIR)mbrtest.exe: $(OBJDIR)/main.o $(call XE_ARM_ONLY,$(OBJDIR)/crt0_arm64.o)
	$(LD) $(LDFLAGS) $^ $(LIBS) -o $@

$(XE_BINDIR)mbrrecv.exe: $(OBJDIR)/recv.o $(call XE_ARM_ONLY,$(OBJDIR)/crt0_arm64.o)
	$(LD) $(LDFLAGS) $^ $(LIBS) -o $@

$(OBJDIR)/main.o: main.cpp
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/recv.o: main.cpp
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) -DMBR_RECEIVER_ONLY -c $< -o $@

$(OBJDIR)/crt0_arm64.o: ../../Process/Init/crt0arm64.s
	@mkdir -p $(OBJDIR)
	$(CC) $(CXXFLAGS) -Wno-unused-command-line-argument -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(TARGETS)

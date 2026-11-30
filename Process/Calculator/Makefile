# XenevaOS Calculator Makefile (GCC / LLVM Build)

# Default toolchain is GCC
# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TOOLCHAIN ?= gcc

TARGET = calc.elf
CROSS_COMPILE ?= aarch64-linux-gnu-

INCLUDES = -I../../Libs/XEClib/includes -I../../Libs/XEClib/includes/c++ -I../../BaseHdr -I../../Libs/Chitralekha -I../../Ports/freetype2/include

CPP_SRCS = main.cpp actions.cpp
S_SRCS = crt_arm64.s

OBJDIR = obj$(XE_OBJSUFFIX)
CPP_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(CPP_SRCS))
S_OBJS = $(patsubst %.s,$(OBJDIR)/%.o,$(S_SRCS))
OBJS = $(CPP_OBJS) $(S_OBJS)

ifeq ($(TOOLCHAIN), llvm)
    # LLVM / Clang configuration
    CXX = clang++
    CC  = clang
    LD  = clang++

    LLVM_TARGET = $(XE_LLVM_TARGET)

    CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 -fno-exceptions -fno-rtti $(LLVM_TARGET) \
               $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS -DTHEME_DEFAULT \
               -Wno-error=incompatible-pointer-types -Wno-error=int-conversion \
               -Wno-implicit-function-declaration -Wno-c++11-narrowing \
               $(INCLUDES)

    LDFLAGS = $(LLVM_TARGET) -fuse-ld=lld -nostdlib -Wl,-entry:_aumain -Wl,-base:0x600000000 -Wl,-subsystem:native \
    -Wl,-filealign:0x1000
else
    # GCC configuration
    CXX = $(CROSS_COMPILE)g++
    CC = $(CROSS_COMPILE)gcc
    LD = $(CROSS_COMPILE)ld
    OBJCOPY = $(CROSS_COMPILE)objcopy

    CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 -fPIE -fno-exceptions -fno-rtti \
               $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS -DTHEME_DEFAULT \
               $(INCLUDES)
endif

# Triggered when you run "make llvm"
.PHONY: all clean llvm
llvm:
	@$(MAKE) TOOLCHAIN=llvm all

all: $(XE_BINDIR)calc.exe blocks/calceq.mbk

# Maibra element block for the "=" button: a PE DLL with no imports
BLOCK_CFLAGS = $(XE_LLVM_TARGET) -ffreestanding -fno-builtin -fno-stack-protector \
               -fno-stack-check -O2 -Wall -Wextra
blocks/calceq.mbk: blocks/calceq.c ../../Libs/Maibra/maibra_block.h
	clang $(BLOCK_CFLAGS) -c blocks/calceq.c -o blocks/calceq.o
	clang $(XE_LLVM_TARGET) -fuse-ld=lld -nostdlib -shared -Wl,-entry:MaibraCodePointer \
	      -Wl,-base:0x180000000 -Wl,-noimplib blocks/calceq.o -o $@

ifeq ($(TOOLCHAIN), llvm)
$(XE_BINDIR)calc.exe: $(OBJS)
	@echo "Linking calc.exe (LLVM)..."
	$(LD) $(LDFLAGS) $(OBJS) ../../Libs/Chitralekha/$(XE_LIBDIR)libChitralekha.a ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a -o $@
else
$(XE_BINDIR)calc.exe: $(TARGET)
	@echo "Converting ELF to PE32+ (calc.exe)..."
	$(OBJCOPY) -O pei-aarch64-little $(TARGET) $(XE_BINDIR)calc.exe

$(TARGET): $(OBJS)
	@echo "Linking calc.elf..."
	$(LD) -nostdlib -T linker.ld $(OBJS) ../../Libs/Chitralekha/$(XE_LIBDIR)libChitralekha.a ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a -o $@
endif

$(OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/%.o: %.s
	@mkdir -p $(dir $@)
	$(CC) $(CXXFLAGS) -Wno-unused-command-line-argument -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(XE_BINDIR)calc.exe $(TARGET) blocks/calceq.o blocks/calceq.mbk

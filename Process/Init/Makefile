# XenevaOS init.exe Makefile (GCC/LLVM Build)

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TARGET = init.elf
CROSS_COMPILE ?= aarch64-linux-gnu-

INCLUDES = -I../../Libs/XEClib/includes -I../../Libs/XEClib/includes/c++ -I../../BaseHdr
OBJDIR = obj$(XE_OBJSUFFIX)
BLEED ?= 0
ifeq ($(BLEED),1)
    BLEED_FLAGS = -D__XENEVA_BLEED__
endif

UNIKERNEL ?= 0
ifeq ($(UNIKERNEL),1)
    BLEED_FLAGS += -D__XENEVA_UNIKERNEL__
endif

CPP_SRCS = _init.cpp splash.cpp
S_SRCS = crt0arm64.s

CPP_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(CPP_SRCS))
S_OBJS = $(patsubst %.s,$(OBJDIR)/%.o,$(S_SRCS))

OBJS = $(CPP_OBJS) $(S_OBJS)

.PHONY: all clean llvm
llvm:
	@$(MAKE) TOOLCHAIN=llvm all

ifeq ($(TOOLCHAIN), llvm)
    CXX = clang++
    CC = clang
    LD = clang++
    OBJCOPY = llvm-objcopy
    LLVM_TARGET = $(XE_LLVM_TARGET)

    CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 $(LLVM_TARGET) \
               $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS $(BLEED_FLAGS) \
               -Wno-error=incompatible-pointer-types -Wno-error=int-conversion \
               -Wno-implicit-function-declaration -Wno-c++11-narrowing \
               $(INCLUDES)

    LDFLAGS = $(LLVM_TARGET) -fuse-ld=lld -nostdlib -Wl,-entry:_aumain -Wl,-base:0x600000000 -Wl,-subsystem:native

    all: $(XE_BINDIR)init.exe

    $(XE_BINDIR)init.exe: $(OBJS)
	@echo "Linking init.exe (LLVM)..."
	$(LD) $(LDFLAGS) $(OBJS) ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a -o $@

    $(OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

    $(OBJDIR)/%.o: %.s
	@mkdir -p $(dir $@)
	$(CC) $(CXXFLAGS) -c $< -o $@

    clean:
	rm -rf $(OBJDIR) $(XE_BINDIR)init.exe
else
    CXX = $(CROSS_COMPILE)g++
    CC = $(CROSS_COMPILE)gcc
    LD = $(CROSS_COMPILE)ld
    OBJCOPY = $(CROSS_COMPILE)objcopy

    CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 -fPIE \
               $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS $(BLEED_FLAGS) \
               $(INCLUDES)

    all: $(XE_BINDIR)init.exe

    $(XE_BINDIR)init.exe: $(TARGET)
	@echo "Converting ELF to PE32+ (init.exe)..."
	$(OBJCOPY) -O pei-aarch64-little $(TARGET) $(XE_BINDIR)init.exe

    $(TARGET): $(OBJS)
	@echo "Linking init.elf..."
	$(LD) -nostdlib -T linker.ld $(OBJS) ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a -o $@

    $(OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

    $(OBJDIR)/%.o: %.s
	@mkdir -p $(dir $@)
	$(CC) $(CXXFLAGS) -c $< -o $@

    clean:
	rm -rf $(OBJDIR) $(TARGET) $(XE_BINDIR)init.exe
endif

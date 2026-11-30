# XenevaOS Telnet Makefile (LLVM Build, AArch64)

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TOOLCHAIN ?= llvm

TARGET = $(XE_BINDIR)gopher.exe
CROSS_COMPILE ?= aarch64-linux-gnu-

INCLUDES = -I. -I../../Libs/XEClib/includes -I../../Libs/XEClib/includes/c++ -I../../BaseHdr

CPP_SRCS = main.cpp

OBJDIR = obj$(XE_OBJSUFFIX)
CPP_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(CPP_SRCS))
CRT_OBJ = $(OBJDIR)/crt0_arm64.o
OBJS = $(CPP_OBJS) $(call XE_ARM_ONLY,$(CRT_OBJ))

COMMON_DEFS = $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS -D__bool_true_false_are_defined

ifeq ($(TOOLCHAIN), llvm)
    CXX = clang++
    CC  = clang
    LD  = clang++
    LLVM_TARGET = $(XE_LLVM_TARGET)
    CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 -fno-exceptions -fno-rtti $(LLVM_TARGET) \
               $(COMMON_DEFS) \
               -U_WIN32 \
               -include stdbool.h \
               -Wno-error=incompatible-pointer-types -Wno-error=int-conversion \
               -Wno-implicit-function-declaration -Wno-c++11-narrowing \
               -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable \
               -Wno-macro-redefined \
               $(INCLUDES)
    LDFLAGS = $(LLVM_TARGET) -fuse-ld=lld -nostdlib -Wl,-entry:_aumain -Wl,-base:0x600000000 -Wl,-subsystem:native -Wl,-filealign:0x1000
endif

.PHONY: all clean llvm

all: $(TARGET)

llvm:
	@$(MAKE) TOOLCHAIN=llvm all

$(OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(CRT_OBJ): ../../Process/Init/crt0arm64.s
	@mkdir -p $(dir $@)
	$(CC) $(CXXFLAGS) -Wno-unused-command-line-argument -c $< -o $@

$(TARGET): $(OBJS)
	@echo "Linking $@ (LLVM)..."
	$(LD) $(LDFLAGS) $(OBJS) ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET)

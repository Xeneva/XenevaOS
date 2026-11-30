XE_ARCH_KEEP_ASM = 1
# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TOOLCHAIN ?= gcc
TARGET = $(XE_LIBDIR)xecrt.a
INCLUDES ?= -I../XEClib/includes -I../XEClib/includes/c++ -I../../BaseHdr
ifeq ($(TOOLCHAIN), llvm)
	# LLVM / Clang configuration
	CXX = clang++
	CC  = clang
	AR  = llvm-ar

	LLVM_TARGET = $(XE_LLVM_TARGET)

	CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check \
	           -fno-strict-aliasing -fno-rtti -fno-exceptions -O2 $(LLVM_TARGET) \
	           $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS \
	           -Wno-error=incompatible-pointer-types -Wno-error=int-conversion \
	           -Wno-implicit-function-declaration -Wno-c++11-narrowing \
	           $(INCLUDES)

else
	# GCC configuration
	CROSS_COMPILE ?= aarch64-linux-gnu-
	CXX = $(CROSS_COMPILE)g++
	CC  = $(CROSS_COMPILE)gcc
	AR  = $(CROSS_COMPILE)ar

	CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
	           -O2 -fPIE \
	           $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS \
	           $(INCLUDES)
endif

OBJDIR = obj$(XE_OBJSUFFIX)
# Source files for ARM64
CPP_SRCS = crt.cpp

ifeq ($(ARCH),x86_64)
S_SRCS = crt0_x86_64.S
else
S_SRCS = crt0_arm64.s
endif

CPP_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(CPP_SRCS))
S_OBJS = $(patsubst %.s,$(OBJDIR)/%.o,$(filter %.s,$(S_SRCS))) $(patsubst %.S,$(OBJDIR)/%.o,$(filter %.S,$(S_SRCS)))

OBJS = $(CPP_OBJS) $(S_OBJS)

# Triggered when you run "make llvm"
.PHONY: all clean llvm 
llvm:
	@$(MAKE) TOOLCHAIN=llvm all

all: $(TARGET)

$(TARGET): $(OBJS)
	@echo "Archiving $(TARGET)..."
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $(OBJS)

$(OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/%.o: %.s
	@mkdir -p $(dir $@)
	$(CC) $(CXXFLAGS) -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET)

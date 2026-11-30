# libMaibra.a -- user-space side of Maibra (Docs/Development/Maibra.md):
# /dev/maibra calls, the parcel container and the device-to-device wire format.
# Build: make llvm

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TOOLCHAIN ?= gcc
TARGET = $(XE_LIBDIR)libMaibra.a
INCLUDES = -I../XEClib/includes -I../XEClib/includes/c++ -I../../BaseHdr
OBJDIR = obj$(XE_OBJSUFFIX)
OBJS = $(OBJDIR)/maibra.o $(OBJDIR)/mbrparcel.o $(OBJDIR)/mbrwire.o

ifeq ($(TOOLCHAIN), llvm)
    CXX = clang++
    AR  = llvm-ar
    LLVM_TARGET = $(XE_LLVM_TARGET)
    CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 -fno-exceptions -fno-rtti $(LLVM_TARGET) \
               $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS \
               -Wno-error=incompatible-pointer-types -Wno-error=int-conversion \
               -Wno-implicit-function-declaration -Wno-c++11-narrowing \
               $(INCLUDES)
endif

.PHONY: all clean llvm
llvm:
	@$(MAKE) TOOLCHAIN=llvm all

all: $(TARGET)

$(TARGET): $(OBJS)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $(OBJS)

$(OBJDIR)/%.o: %.cpp maibra.h mbrparcel.h mbrwire.h ../../BaseHdr/aumaibra.h
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET)

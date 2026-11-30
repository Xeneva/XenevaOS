# NVMe host driver for AArch64 (nvme.dll), loaded by the driver manager for
# PCI class 01/08 (audrv.cnf). Same PE/COFF DLL recipe as Drivers/virtioblk.

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TARGET = $(XE_BINDIR)nvme.dll
SRC = nvme.cpp namespace.cpp

CXX = clang++
TARGET_TRIPLE = $(XE_LLVM_TARGET)

INCLUDES = -I../../BaseHdr

KERNEL_LIB = ../../KernelAA64/$(XE_KERNEL_LIB_NAME)

CXXFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin -fno-exceptions -fno-rtti \
           -nostdinc $(XE_ARCH_DEFINES) $(INCLUDES) $(TARGET_TRIPLE)

LDFLAGS = -shared -fuse-ld=lld -nostdlib $(TARGET_TRIPLE) \
          -Wl,-noentry \
          -Wl,-force:unresolved

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRC) nvme.h namespace.h
	$(CXX) $(CXXFLAGS) $(SRC) $(LDFLAGS) $(KERNEL_LIB) -o $@

clean:
	rm -f $(TARGET) nvme.lib

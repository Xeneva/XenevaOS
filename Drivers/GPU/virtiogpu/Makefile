# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../../Libs/arch.mk

TARGET = $(XE_BINDIR)virtgpu.dll
SRC = virtgpu.cpp virtscreen.cpp cmd2d.cpp

CXX = clang++
TARGET_TRIPLE = $(XE_LLVM_TARGET)

#Root include directories
INCLUDES = -I../../../BaseHdr

KERNEL_LIB = ../../../KernelAA64/$(XE_KERNEL_LIB_NAME)

CXXFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin \
           -nostdinc $(XE_ARCH_DEFINES) $(INCLUDES) $(TARGET_TRIPLE)

#Linker flags for freestanding PE/COFF DLL
LDFLAGS = -shared -fuse-ld=lld -nostdlib $(TARGET_TRIPLE) \
          -Wl,-noentry \
		  -Wl,-force:unresolved

.PHONY: all clean

all: $(TARGET)

$(TARGET):$(SRC)
	$(CXX) $(CXXFLAGS) $(SRC) $(LDFLAGS) $(KERNEL_LIB) -o $@

clean:
	rm -f $(TARGET)

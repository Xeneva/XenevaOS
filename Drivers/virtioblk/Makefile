# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TARGET = $(XE_BINDIR)virtblk.dll
IMPLIB = $(XE_BINDIR)virtblk.lib
SRC = virtioblk.cpp
BOARD_STAMP = $(XE_BINDIR).virtblk-board

ifeq ($(ARCH),x86_64)
BOARD ?= pc
BOARD_FLAG = -D__TARGET_BOARD_PC__
else
BOARD ?= qemu_virt
ifeq ($(BOARD),qemu_virt)
BOARD_FLAG = -D__TARGET_BOARD_QEMU_VIRT__
endif
endif

CXX = clang++
TARGET_TRIPLE = $(XE_LLVM_TARGET)

#Root include directories
INCLUDES = -I../../BaseHdr 

KERNEL_LIB = ../../KernelAA64/$(XE_KERNEL_LIB_NAME) 

CXXFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin \
           -nostdinc $(XE_ARCH_DEFINES) $(BOARD_FLAG) $(INCLUDES) $(TARGET_TRIPLE)

#Linker flags for freestanding PE/COFF DLL
LDFLAGS = -shared -fuse-ld=lld -nostdlib $(TARGET_TRIPLE) \
          -Wl,-noentry \
		  -Wl,-implib:$(IMPLIB) \
		  -Wl,-force:unresolved

.PHONY: all clean FORCE

all: $(TARGET) $(IMPLIB)

# Use a phony prerequisite on mismatch so even same-tick board changes relink
# both artifacts. Missing either artifact also forces direct-target rebuilds.
ifneq ($(file <$(BOARD_STAMP)),$(BOARD))
RELINK = FORCE
endif
ifneq ($(words $(wildcard $(TARGET) $(IMPLIB))),2)
RELINK = FORCE
endif

$(TARGET) $(IMPLIB) &: $(SRC) virtioblk.h Makefile ../../Libs/arch.mk $(KERNEL_LIB) $(RELINK)
	rm -f $(TARGET) $(IMPLIB)
	$(CXX) $(CXXFLAGS) $(SRC) $(LDFLAGS) $(KERNEL_LIB) -o $(TARGET) && \
		test -f $(TARGET) && test -f $(IMPLIB) && \
		printf '%s\n' '$(BOARD)' > $(BOARD_STAMP).tmp && \
		mv -f $(BOARD_STAMP).tmp $(BOARD_STAMP) || \
		{ rm -f $(TARGET) $(IMPLIB) $(BOARD_STAMP).tmp; exit 1; }

clean:
	rm -f $(TARGET) $(IMPLIB) $(BOARD_STAMP) $(BOARD_STAMP).tmp
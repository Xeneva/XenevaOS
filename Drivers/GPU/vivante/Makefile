# Vivante GPU driver for the i.MX8M Plus (vivante.dll)
#
# GC520L 2D and GC7000UL 3D cores: reset, identification, command streams,
# 2D engine operations, /dev/vivante. Built against the BOARD=imx8mp
# kernel's import library; the driver manager loads it from /board.cnf
# (Scripts/Linux/build_imx8mp.sh).

TARGET = vivante.dll
SRCS = main.cpp gc_core.cpp gc_cmd.cpp gc_mmu.cpp gc_2d.cpp gc_user.cpp gc_irq.cpp gc_3d.cpp gc_3dapi.cpp
OBJS = $(SRCS:.cpp=.o)

CXX = clang++
TARGET_TRIPLE = -target aarch64-unknown-windows

INCLUDES = -I../../../BaseHdr
KERNEL_LIB ?= ../../../KernelAA64/KernelAA64_imx8mp.lib

CXXFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin -nostdinc \
           -fno-exceptions -fno-rtti -mgeneral-regs-only \
           -DARCH_ARM64 -D__TARGET_BOARD_IMX8MP_VERDIN_DAHLIA__ $(INCLUDES) $(TARGET_TRIPLE)

# no -force:unresolved: a symbol the kernel does not export fails the link
LDFLAGS = -shared -fuse-ld=lld -nostdlib $(TARGET_TRIPLE) -Wl,-noentry

.PHONY: all clean llvm

all: $(TARGET)

llvm: all

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) $(OBJS) "$(KERNEL_LIB)" -o $@

%.o: %.cpp vivante.h ../../../BaseHdr/Drivers/vivante_ioctl.h Makefile
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(TARGET) $(OBJS) vivante.lib

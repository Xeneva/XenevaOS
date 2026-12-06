# i.MX8M Plus video decoders (vpu.dll): Hantro G1 (H.264), G2 (identified)
#
# /dev/vpu: contiguous decoder buffers mapped into their process and a
# stateless H.264 decode (BaseHdr/Drivers/vpu_ioctl.h). Built against the
# BOARD=imx8mp kernel's import library; the driver manager loads it from
# /board.cnf (Scripts/Linux/build_imx8mp.sh).

TARGET = vpu.dll
SRCS = main.cpp g1_h264.cpp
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

%.o: %.cpp vpu.h cabac_init.h g1_test_stream.h ../../../BaseHdr/Drivers/vpu_ioctl.h Makefile
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(TARGET) $(OBJS) vpu.lib

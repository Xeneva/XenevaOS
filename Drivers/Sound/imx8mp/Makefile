# Verdin iMX8M Plus / Dahlia headphone jack audio driver (imx8snd.dll)
#
# WM8904 codec (I2C4) + SAI1 (I2S) + SDMA2 (ROM scripts). Built against
# the BOARD=imx8mp kernel's import library; the driver manager loads it
# from /board.cnf (Scripts/Linux/build_imx8mp.sh).

TARGET = imx8snd.dll
SRCS = main.cpp sai.cpp sdma.cpp i2c_imx.cpp wm8904.cpp
OBJS = $(SRCS:.cpp=.o)

CXX = clang++
TARGET_TRIPLE = -target aarch64-unknown-windows

INCLUDES = -I../../../BaseHdr
# the kernel the driver is loaded into; build_imx8mp.sh passes its copy
KERNEL_LIB ?= ../../../KernelAA64/KernelAA64_imx8mp.lib

CXXFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin -nostdinc \
           -fno-exceptions -fno-rtti -mgeneral-regs-only \
           -DARCH_ARM64 -D__TARGET_BOARD_IMX8MP_VERDIN_DAHLIA__ $(INCLUDES) $(TARGET_TRIPLE)

# no -force:unresolved: a symbol the kernel does not export fails the link
LDFLAGS = -shared -fuse-ld=lld -nostdlib $(TARGET_TRIPLE) \
          -Wl,-noentry

.PHONY: all clean llvm

all: $(TARGET)

llvm: all

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) $(OBJS) "$(KERNEL_LIB)" -o $@

%.o: %.cpp imx8snd.h Makefile
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(TARGET) $(OBJS) imx8snd.lib

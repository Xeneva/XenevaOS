# SD memory card driver (rpisd.dll), board neutral
#
# The controller is the board's: the kernel registers it on the SDIO bus
# (KernelAA64/Drivers/sdio.c) as the SD card slot, the Pi 3 its Arasan
# EMMC (Board/Rpi3bp/rpi3sdhci.c), the Pi 5 its sdio1
# (Board/Rpi5/rpi5sdhci.c). This driver only speaks the SD protocol.
# BOARD still picks the kernel headers' board flag and must match the
# kernel the driver links against.
#
# Polled PIO. Every MBR partition becomes a vdisk. Built against the
# matching kernel's import library (KERNEL_LIB); the driver manager loads
# it from /board.cnf (Scripts/Linux/build_rpi3.sh, build_rpi5.sh). The card
# is read-only unless built with WRITE=1.

TARGET = rpisd.dll
SRCS = rpi_sd.cpp
OBJS = $(SRCS:.cpp=.o)

CXX = clang++
TARGET_TRIPLE = -target aarch64-unknown-windows

INCLUDES = -I../../../BaseHdr
KERNEL_LIB ?= ../../../KernelAA64/KernelAA64.lib

BOARD ?= rpi3
ifeq ($(BOARD),rpi5)
    BOARD_FLAG = -D__TARGET_BUILD_RPI5__
else ifeq ($(BOARD),rpi3)
    BOARD_FLAG = -D__TARGET_BOARD_RPI3__
else
    $(error BOARD must be rpi3 or rpi5, got "$(BOARD)")
endif

WRITE ?= 0
ifeq ($(WRITE),1)
SD_FLAGS = -DRPISD_WRITE
endif

CXXFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin -nostdinc \
           -fno-exceptions -fno-rtti -mgeneral-regs-only \
           -DARCH_ARM64 $(BOARD_FLAG) $(SD_FLAGS) $(INCLUDES) $(TARGET_TRIPLE)

LDFLAGS = -shared -fuse-ld=lld -nostdlib $(TARGET_TRIPLE) \
          -Wl,-noentry \
          -Wl,-force:unresolved

.PHONY: all clean llvm

all: $(TARGET)

llvm: all

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) $(OBJS) "$(KERNEL_LIB)" -o $@

%.o: %.cpp rpi_sd.h Makefile
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(TARGET) $(OBJS) rpisd.lib

# CYW43455 WLAN driver (cyw43455.dll), the Wi-Fi of the Raspberry Pi 5
# and Pi 3B+ (the same chip on both)
#
# The SDIO controller, the chip's power (WL_ON) and its pins belong to the
# kernel, which registers the slot on the SDIO bus as SDIO_ROLE_WLAN:
# KernelAA64/Board/Rpi5/rpi5sdhci.c (BCM2712 sdio2) or
# KernelAA64/Board/Rpi3bp/rpi3sdhci.c (the EMMC controller, RPI3_WIFI=1).
# This driver only talks to the chip through the bus
# (BaseHdr/Drivers/sdio.h). Built against the matching kernel's import
# library (KERNEL_LIB); the driver manager loads it from /board.cnf
# (Scripts/Linux/build_rpi5.sh, build_rpi3.sh).

TARGET = cyw43455.dll
SRCS = main.c sdio_bus.c chip.c fw.c sdpcm.c bcdc.c wlan.c join.c eapol.c net.c
# SHA-1, PBKDF2, the PRF and AES key wrap, shared with the QEMU simulation
# (../wifi.dll); built here under its own object name
OBJS = $(SRCS:.c=.o) wcrypto.o

CC = clang
TARGET_TRIPLE = -target aarch64-unknown-windows

INCLUDES = -I../../../../BaseHdr
KERNEL_LIB ?= ../../../../KernelAA64/KernelAA64.lib

BOARD ?= rpi5
ifeq ($(BOARD),rpi5)
    BOARD_FLAG = -D__TARGET_BUILD_RPI5__
else ifeq ($(BOARD),rpi3)
    BOARD_FLAG = -D__TARGET_BOARD_RPI3__
else
    $(error BOARD must be rpi5 or rpi3, got "$(BOARD)")
endif

CFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin -nostdinc \
         -mgeneral-regs-only -DARCH_ARM64 $(BOARD_FLAG) $(INCLUDES) $(TARGET_TRIPLE)

LDFLAGS = -shared -fuse-ld=lld -nostdlib $(TARGET_TRIPLE) \
          -Wl,-noentry \
          -Wl,-force:unresolved

.PHONY: all clean llvm

all: $(TARGET)

llvm: all

$(TARGET): $(OBJS)
	$(CC) $(LDFLAGS) $(OBJS) "$(KERNEL_LIB)" -o $@

%.o: %.c cyw43455.h Makefile
	$(CC) $(CFLAGS) -c $< -o $@

wcrypto.o: ../crypto.c ../crypto.h Makefile
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(TARGET) $(OBJS) cyw43455.lib

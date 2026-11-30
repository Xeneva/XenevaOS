# USB Video Class driver (uvc.dll) for the kernel's xHCI driver (QEMU virt)
#
# uvc.cpp is the host independent class driver; it is also built into
# dwc2.dll (Pi 3) and dwc3.dll (Pi 5) against those hosts. Here kxhci.cpp
# puts it on the cameras KernelAA64/Usb/xhci.c enumerates. The driver
# manager loads it from /board.cnf (Scripts/Linux/build_and_run_qemu.sh).

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../../Libs/arch.mk

TARGET = $(XE_BINDIR)uvc.dll
SRCS = uvc.cpp kxhci.cpp
OBJS = $(SRCS:.cpp=.o)

CXX = clang++
TARGET_TRIPLE = $(XE_LLVM_TARGET)

INCLUDES = -I../../../BaseHdr
# the kernel the driver is loaded into
KERNEL_LIB ?= ../../../KernelAA64/$(XE_KERNEL_LIB_NAME)

CXXFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin -nostdinc \
           -fno-exceptions -fno-rtti -mgeneral-regs-only \
           $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ $(INCLUDES) $(TARGET_TRIPLE)

LDFLAGS = -shared -fuse-ld=lld -nostdlib $(TARGET_TRIPLE) \
          -Wl,-noentry

HEADERS = uvc.h ../dwc2-otg/usb.h ../../../BaseHdr/Drivers/video.h \
          ../../../BaseHdr/Drivers/usb_video_host.h Makefile

.PHONY: all clean llvm

all: $(TARGET)

llvm: all

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) $(OBJS) "$(KERNEL_LIB)" -o $@

%.o: %.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(TARGET) $(OBJS) uvc.lib

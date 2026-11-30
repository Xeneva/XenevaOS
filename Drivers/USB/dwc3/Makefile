# Synopsys DWC3 USB host driver for the Raspberry Pi 5 (dwc3.dll)
#
# The two USB hosts in RP1, run as polled xHCI controllers. HID class
# support is the DWC2 driver's (../dwc2-otg/usb_hid.cpp) and cameras the
# UVC driver's (../usb-uvc/uvc.cpp), both built here against this host.
# Built against the BOARD=rpi5 kernel's import library; the driver
# manager loads it from /board.cnf on the Pi 5 image
# (Scripts/Linux/build_rpi5.sh).

TARGET = dwc3.dll
SRCS = main.cpp dwc3_core.cpp xhci_hcd.cpp xhci_enum.cpp
SHARED_SRCS = ../dwc2-otg/usb_hid.cpp ../dwc2-otg/usb_midi.cpp ../dwc2-otg/usb_string.cpp \
              ../usb-uvc/uvc.cpp ../usb-msc/msc.cpp ../usb-audio/uac.cpp
OBJS = $(SRCS:.cpp=.o) usb_hid.o usb_midi.o usb_string.o uvc.o msc.o uac.o

CXX = clang++
TARGET_TRIPLE = -target aarch64-unknown-windows

INCLUDES = -I../../../BaseHdr
# the kernel the driver is loaded into; build_rpi5.sh passes its stashed copy
KERNEL_LIB ?= ../../../KernelAA64/KernelAA64.lib

CXXFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin -nostdinc \
           -fno-exceptions -fno-rtti -mgeneral-regs-only \
           -DARCH_ARM64 -D__TARGET_BUILD_RPI5__ -DUSB_HOST_AUDIO -DUSB_HOST_XHCI $(INCLUDES) $(TARGET_TRIPLE)

# USB disks are writable (logs on /b); USB_MSC_WRITE=0 makes them read only
# (build_rpi5.sh --no-usb-write)
USB_MSC_WRITE ?= 1
ifeq ($(USB_MSC_WRITE),1)
CXXFLAGS += -DUSB_MSC_WRITE
endif

LDFLAGS = -shared -fuse-ld=lld -nostdlib $(TARGET_TRIPLE) \
          -Wl,-noentry

HEADERS = xhci.h xhci_hw.h ../dwc2-otg/usb.h ../dwc2-otg/usb_hid.h ../dwc2-otg/dwc2_hw.h \
          ../dwc2-otg/usb_midi.h ../../../BaseHdr/Drivers/midi.h ../usb-audio/uac.h \
          ../usb-uvc/uvc.h ../usb-msc/msc.h ../../../BaseHdr/Drivers/video.h Makefile

.PHONY: all clean llvm xhcitest

all: $(TARGET)

llvm: all

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) $(OBJS) "$(KERNEL_LIB)" -o $@

%.o: %.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) -c $< -o $@

usb_hid.o: ../dwc2-otg/usb_hid.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) -c $< -o $@

usb_midi.o: ../dwc2-otg/usb_midi.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) -c $< -o $@

usb_string.o: ../dwc2-otg/usb_string.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) -c $< -o $@

uvc.o: ../usb-uvc/uvc.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# USB disks (Bulk-Only mass storage); add -DUSB_MSC_WRITE to allow writes
msc.o: ../usb-msc/msc.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) -c $< -o $@

uac.o: ../usb-audio/uac.cpp $(HEADERS)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# xhcitest.dll: the same host and class drivers on QEMU virt, against a
# second (NEC) xHCI controller; see qemu_main.cpp. Links against the QEMU
# kernel's import library.
QEMU_OBJS = $(addprefix qemu/,qemu_main.o xhci_hcd.o xhci_enum.o usb_hid.o usb_midi.o usb_string.o uvc.o msc.o uac.o)
QEMU_CXXFLAGS = $(filter-out -D__TARGET_BUILD_RPI5__,$(CXXFLAGS)) -D__TARGET_BOARD_QEMU_VIRT__

xhcitest: xhcitest.dll

xhcitest.dll: $(QEMU_OBJS)
	$(CXX) $(LDFLAGS) $(QEMU_OBJS) "$(KERNEL_LIB)" -o $@

qemu/%.o: %.cpp $(HEADERS)
	@mkdir -p qemu
	$(CXX) $(QEMU_CXXFLAGS) -c $< -o $@

qemu/usb_hid.o: ../dwc2-otg/usb_hid.cpp $(HEADERS)
	@mkdir -p qemu
	$(CXX) $(QEMU_CXXFLAGS) -c $< -o $@

qemu/usb_midi.o: ../dwc2-otg/usb_midi.cpp $(HEADERS)
	@mkdir -p qemu
	$(CXX) $(QEMU_CXXFLAGS) -c $< -o $@

qemu/usb_string.o: ../dwc2-otg/usb_string.cpp $(HEADERS)
	@mkdir -p qemu
	$(CXX) $(QEMU_CXXFLAGS) -c $< -o $@

qemu/uvc.o: ../usb-uvc/uvc.cpp $(HEADERS)
	@mkdir -p qemu
	$(CXX) $(QEMU_CXXFLAGS) -c $< -o $@

qemu/msc.o: ../usb-msc/msc.cpp $(HEADERS)
	@mkdir -p qemu
	$(CXX) $(QEMU_CXXFLAGS) -c $< -o $@

qemu/uac.o: ../usb-audio/uac.cpp $(HEADERS)
	@mkdir -p qemu
	$(CXX) $(QEMU_CXXFLAGS) -c $< -o $@

clean:
	rm -f $(TARGET) $(OBJS) dwc3.lib xhcitest.dll xhcitest.lib
	rm -rf qemu

# i.MX8M Plus HDMI driver (hdmi.dll): LCDIF3 -> PVI -> DesignWare HDMI TX
# -> Samsung HDMI PHY
#
# The kernel powers HDMIMIX and runs the HDMI clocks at boot
# (KernelAA64/Board/imx8mp/imx8mp_board.c); this driver locks the PHY PLL
# at the mode's pixel clock, scans out a framebuffer and hands it to the
# kernel console (AuConsoleAttachFramebuffer). Loaded from /board.cnf
# (Scripts/Linux/build_imx8mp.sh). Built against the imx8mp kernel's
# import library: a symbol it does not export only warns at link time
# (-force:unresolved) and becomes a call to address 0, so check the link
# output for "undefined symbol".

TARGET = hdmi.dll
SRCS = main.cpp imx8mp-samsung-phy.cpp imx8mp_lcdif.cpp synopsys/dw_hdmi.cpp \
       edid/edid.cpp edid/modes.cpp edid/displays.cpp edid/ddc_imx8mp.cpp
OBJS = $(SRCS:.cpp=.o)

CXX = clang++
TARGET_TRIPLE = -target aarch64-unknown-windows

INCLUDES = -I../../BaseHdr
KERNEL_LIB ?= ../../KernelAA64/KernelAA64_imx8mp.lib

CXXFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin -nostdinc \
           -fno-exceptions -fno-rtti -mgeneral-regs-only \
           -DARCH_ARM64 -D__TARGET_BOARD_IMX8MP_VERDIN_DAHLIA__ $(INCLUDES) $(TARGET_TRIPLE) \
           -DHDMI_DISPLAY_PROFILE=\"$(HDMI_DISPLAY)\"

# HDMI_DEBUG=1: register dumps, PHY divider values and the full EDID
# (hex and decoded) on the serial port
HDMI_DEBUG ?= 0
ifeq ($(HDMI_DEBUG),1)
CXXFLAGS += -DHDMI_DEBUG
endif

LDFLAGS = -shared -fuse-ld=lld -nostdlib $(TARGET_TRIPLE) \
          -Wl,-noentry \
          -Wl,-force:unresolved

.PHONY: all clean llvm

all: $(TARGET)

llvm: all

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) $(OBJS) "$(KERNEL_LIB)" -o $@

HDRS = imx8mp_hdmi_tx_c.h imx8mp_display.h hdmi_log.h synopsys/dw_hdmi.h edid/edid.h edid/displays.h

# Display profile (edid/displays.cpp): "auto" matches the attached display
# by its EDID; an id (e.g. waveshare35) forces that profile.
HDMI_DISPLAY ?= auto

%.o: %.cpp $(HDRS) Makefile
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(TARGET) $(OBJS) hdmi.lib

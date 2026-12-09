# Tests/httpbench/Makefile -- one HTTP server source, three targets.
#
#   make host          x86-64 Linux load generator (build/httpsrv-host)
#   make linux-guest   static aarch64 Linux guest (build/httpsrv-linux-aarch64)
#   make xeneva        XenevaOS PE binary (build/httpsrv.exe)
#
# The Xeneva target uses the same LLVM/COFF recipe as the Process/ apps.

ARCH ?= arm64
include ../../Libs/arch.mk

BUILD = build
SRC = httpsrv.c
CRT0 = ../../Process/Init/crt0arm64.s
XELIB = ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a

XEFLAGS = $(XE_LLVM_TARGET) -ffreestanding -fno-stack-protector \
          -fno-stack-check -fno-strict-aliasing -O2 $(XE_ARCH_DEFINES) \
          -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -DXE_HTTP_XENEVA \
          -I../../Libs/XEClib/includes -I../../BaseHdr \
          -Wall -Wextra -Wno-unused-parameter

XELDFLAGS = $(XE_LLVM_TARGET) -fuse-ld=lld -nostdlib -Wl,-entry:_aumain \
            -Wl,-base:0x600000000 -Wl,-subsystem:native

CC_HOST ?= cc
CC_ARM ?= aarch64-linux-gnu-gcc

.PHONY: all host linux-guest xeneva clean
all: host

host: $(BUILD)/httpsrv-host

linux-guest: $(BUILD)/httpsrv-linux-aarch64

xeneva: $(BUILD)/httpsrv.exe

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/httpsrv-host: $(SRC) | $(BUILD)
	$(CC_HOST) -O2 -Wall -Wextra -o $@ $<

$(BUILD)/httpsrv-linux-aarch64: $(SRC) | $(BUILD)
	$(CC_ARM) -O2 -static -Wall -Wextra -o $@ $<

$(BUILD)/httpsrv.o: $(SRC) | $(BUILD)
	clang $(XEFLAGS) -c $< -o $@

$(BUILD)/crt0_arm64.o: $(CRT0) | $(BUILD)
	clang $(XEFLAGS) -Wno-unused-command-line-argument -c $< -o $@

$(BUILD)/httpsrv.exe: $(BUILD)/httpsrv.o $(BUILD)/crt0_arm64.o $(XELIB)
	clang $(XELDFLAGS) $(BUILD)/httpsrv.o $(BUILD)/crt0_arm64.o $(XELIB) -o $@

clean:
	rm -rf $(BUILD)

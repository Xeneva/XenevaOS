# XenevaOS AIPool ("scan to chat": QR code for llmchat --serve) Makefile, LLVM only

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TARGET = $(XE_BINDIR)aipool.exe
INCLUDES = -I../../Libs/XEClib/includes -I../../Libs/XEClib/includes/c++ -I../../BaseHdr -I../../Libs/Chitralekha \
           -I../../Ports/freetype2/include -I../../Libs/XEQr
OBJDIR = obj$(XE_OBJSUFFIX)
OBJS = $(OBJDIR)/main.o $(OBJDIR)/xeqr.o $(call XE_ARM_ONLY,$(OBJDIR)/crt_arm64.o)

CXX = clang++
CC  = clang
LD  = clang++
LLVM_TARGET = $(XE_LLVM_TARGET)
COMMON = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing -O2 $(LLVM_TARGET) \
         $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS -DTHEME_DEFAULT $(INCLUDES)
CXXFLAGS = $(COMMON) -fno-exceptions -fno-rtti -Wno-c++11-narrowing
CFLAGS = $(COMMON) -std=gnu11
LDFLAGS = $(LLVM_TARGET) -fuse-ld=lld -nostdlib -Wl,-entry:_aumain -Wl,-base:0x600000000 -Wl,-subsystem:native \
          -Wl,-filealign:0x1000

.PHONY: all clean llvm
llvm all: $(TARGET)

$(TARGET): $(OBJS)
	$(LD) $(LDFLAGS) $(OBJS) ../../Libs/Chitralekha/$(XE_LIBDIR)libChitralekha.a ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a -o $@

$(OBJDIR)/main.o: main.cpp ../../Libs/XEQr/xeqr.h
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/xeqr.o: ../../Libs/XEQr/xeqr.c ../../Libs/XEQr/xeqr.h
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/crt_arm64.o: crt_arm64.s
	@mkdir -p $(OBJDIR)
	$(CC) $(CFLAGS) -Wno-unused-command-line-argument -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET)

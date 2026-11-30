# LLVM netsock.exe -- native socket conformance, real-network and timing suite.
#
# Covers SYS_CREATE_SOCKET(46), SYS_NET_CONNECT(47), SYS_NET_SEND(48),
# SYS_NET_RECEIVE(49), SYS_SOCKET_SET_OPT(50), SYS_NET_ACCEPT(52), plus the
# supporting getsockopt(180)/accept4(188) ABI. Every assertion prints its
# wall-clock time so a semantic fix cannot silently regress into a slow path.
#
# The suite also resolves, connects to and fetches http://example.com/ to
# exercise the resolver, default route, ARP and external TCP path, and it
# enforces explicit performance budgets (1 MiB TCP, 100 connect/accept
# cycles, 512 batched datagrams, poll wakeup, DNS cache). Real-network tests
# skip when the guest has no non-loopback IPv4; pass --no-real on an offline
# host.

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TOOLCHAIN ?= gcc
TARGET = $(XE_BINDIR)netsock.exe
INCLUDES = -I../../Libs/XEClib/includes -I../../Libs/XEClib/includes/c++ -I../../BaseHdr \
           -I../../Ports/mbedtls/port -I../../Ports/mbedtls/include \
           -I../../Ports/zlib -I../../Ports/brotli/c/include
OBJDIR = obj$(XE_OBJSUFFIX)
CPP_OBJS = $(OBJDIR)/main.o
S_OBJS = $(OBJDIR)/crt0_arm64.o
OBJS = $(CPP_OBJS) $(S_OBJS)

ifeq ($(TOOLCHAIN), llvm)
    CXX = clang++
    CC  = clang
    LD  = clang++
    LLVM_TARGET = $(XE_LLVM_TARGET)
    CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 -fno-exceptions -fno-rtti $(LLVM_TARGET) \
               $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS \
               -DMBEDTLS_CONFIG_FILE=\"xeneva_mbedtls_config.h\" \
               -DMBEDTLS_PSA_CRYPTO_CONFIG_FILE=\"xeneva_psa_config.h\" \
               -U_WIN32 -U_WIN64 -U__WIN32__ -U_MSC_VER \
               -Wno-error=incompatible-pointer-types -Wno-error=int-conversion \
               -Wno-implicit-function-declaration -Wno-c++11-narrowing \
               $(INCLUDES)
    LDFLAGS = $(LLVM_TARGET) -fuse-ld=lld -nostdlib -Wl,-entry:_aumain -Wl,-base:0x600000000 -Wl,-subsystem:native
endif

MBEDLIB = ../../Ports/mbedtls/$(XE_LIBDIR)libmbedtls.a
ZLIB = ../../Ports/zlib/$(XE_LIBDIR)libz.a
BROTLILIB = ../../Ports/brotli/$(XE_LIBDIR)libbrotlidec.a
CRTLIB = ../../Ports/compiler-rt/$(XE_LIBDIR)libclang_rt.builtins-aarch64.a

.PHONY: all clean llvm
llvm:
	@$(MAKE) TOOLCHAIN=llvm all

all: $(TARGET)

$(MBEDLIB):
	$(MAKE) -C ../../Ports/mbedtls llvm

$(ZLIB):
	$(MAKE) -C ../../Ports/zlib llvm

$(BROTLILIB):
	$(MAKE) -C ../../Ports/brotli llvm

$(CRTLIB):
	$(MAKE) -C ../../Ports/compiler-rt llvm

ifeq ($(TOOLCHAIN), llvm)
$(TARGET): $(OBJS) $(MBEDLIB) $(ZLIB) $(BROTLILIB) $(CRTLIB)
	$(LD) $(LDFLAGS) $(OBJS) $(MBEDLIB) $(ZLIB) $(BROTLILIB) \
		../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a $(CRTLIB) -o $@
endif

$(OBJDIR)/main.o: main.cpp
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/crt0_arm64.o: ../../Process/Init/crt0arm64.s
	@mkdir -p $(OBJDIR)
	$(CC) $(CXXFLAGS) -Wno-unused-command-line-argument -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET)

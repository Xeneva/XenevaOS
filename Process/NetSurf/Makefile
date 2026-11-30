# XenevaOS NetSurf Makefile (LLVM Build, AArch64)

# Bootstrap browser frontend for XenevaOS: Chitralekha GUI + XEClib sockets,
# HTTP/1.0 fetch with crude HTML-to-text rendering. Follows the Doomgeneric
# LLVM pattern (PE32+, entry _aumain, base 0x600000000).
#
# This is the staging frontend, not upstream NetSurf core yet: real NetSurf
# (libcss/libdom/libparserutils + TLS) lands once the musl shim + mbedTLS
# ports exist. See README.md.
#
# Like doom.exe, the built binary is a local artifact: *.exe is git-ignored
# and Scripts/Linux/build_and_run_qemu.sh packs/excludes it via --no-netsurf.

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TOOLCHAIN ?= llvm

TARGET = $(XE_BINDIR)netsurf.exe
CROSS_COMPILE ?= aarch64-linux-gnu-

INCLUDES = -I. -I../../Libs/XEClib/includes -I../../Libs/XEClib/includes/c++ -I../../BaseHdr -I../../Libs/Chitralekha -I../../Ports/freetype2/include \
           -I../../Ports/CssLibs/libcss/include -I../../Ports/CssLibs/libparserutils/include -I../../Ports/CssLibs/libwapcaplet/include \
           -I../../Ports/CssLibs/libdom/include -I../../Ports/CssLibs/libhubbub/include \
           -I../../Ports/mbedtls/port -I../../Ports/quickjs/include -Iminiz -DMINIZ_EXPORT=

CPP_SRCS = main.cpp
C_SRCS = css.c dom.c layout.c js.c pngdec.c svgdec.c miniz/miniz_tinfl.c
S_SRCS =

OBJDIR = obj$(XE_OBJSUFFIX)
CPP_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(CPP_SRCS))
C_OBJS = $(patsubst %.c,$(OBJDIR)/%.o,$(C_SRCS))
S_OBJS = $(patsubst %.s,$(OBJDIR)/%.o,$(S_SRCS))
CRT_OBJ = $(OBJDIR)/crt0_arm64.o
OBJS = $(CPP_OBJS) $(C_OBJS) $(S_OBJS) $(call XE_ARM_ONLY,$(CRT_OBJ))

COMMON_DEFS = $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS -D__bool_true_false_are_defined

ifeq ($(TOOLCHAIN), llvm)
    CXX = clang++
    CC  = clang
    LD  = clang++
    LLVM_TARGET = $(XE_LLVM_TARGET)
    CXXFLAGS = -Wall -Wextra -D_FORTIFY=0 -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 -fno-exceptions -fno-rtti $(LLVM_TARGET) \
               $(COMMON_DEFS) \
               -U_WIN32 \
               -include stdbool.h \
               -Wno-error=incompatible-pointer-types -Wno-error=int-conversion \
               -Wno-implicit-function-declaration -Wno-c++11-narrowing \
               -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable \
               -Wno-unused-parameter \
               -Wno-macro-redefined \
               $(INCLUDES)
    LDFLAGS = $(LLVM_TARGET) -fuse-ld=lld -nostdlib -Wl,-entry:_aumain -Wl,-base:0x600000000 -Wl,-subsystem:native -Wl,-filealign:0x1000
endif

CSSLIB = ../../Ports/CssLibs/$(XE_LIBDIR)libcssport.a
QJSLIB = ../../Ports/quickjs/$(XE_LIBDIR)libquickjs.a
MBEDLIB = ../../Ports/mbedtls/$(XE_LIBDIR)libmbedtls.a
ZLIB = ../../Ports/zlib/$(XE_LIBDIR)libz.a
BROTLILIB = ../../Ports/brotli/$(XE_LIBDIR)libbrotlidec.a
CRTLIB = ../../Ports/compiler-rt/$(XE_LIBDIR)libclang_rt.builtins-aarch64.a

# Sources under Ports/. A newer file rebuilds that archive from this makefile.
CSS_INPUTS := $(shell find ../../Ports/CssLibs \( -name '*.c' -o -name '*.h' -o -name 'Makefile' \) ! -path '*/obj*/*')
QJS_INPUTS := $(shell find ../../Ports/quickjs \( -name '*.c' -o -name '*.h' -o -name 'Makefile' \) ! -path '*/obj*/*')
MBED_INPUTS := $(shell find ../../Ports/mbedtls \( -name '*.c' -o -name '*.cpp' -o -name '*.h' -o -name '*.pem' -o -name 'Makefile' \) ! -path '*/obj*/*')

.PHONY: all clean llvm

all: $(TARGET)

# Ports archives this binary links. One `make` here builds any that are missing
# or older than their sources.
$(CSSLIB): $(CSS_INPUTS)
	$(MAKE) -C ../../Ports/CssLibs llvm

$(QJSLIB): $(QJS_INPUTS)
	$(MAKE) -C ../../Ports/quickjs llvm

$(MBEDLIB): $(MBED_INPUTS)
	$(MAKE) -C ../../Ports/mbedtls llvm

$(ZLIB):
	$(MAKE) -C ../../Ports/zlib llvm

$(BROTLILIB):
	$(MAKE) -C ../../Ports/brotli llvm

$(CRTLIB):
	$(MAKE) -C ../../Ports/compiler-rt llvm

llvm:
	@$(MAKE) TOOLCHAIN=llvm all

$(OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CXXFLAGS) -Wno-unused-command-line-argument -c $< -o $@

$(CRT_OBJ): ../../Process/Init/crt0arm64.s
	@mkdir -p $(dir $@)
	$(CC) $(CXXFLAGS) -Wno-unused-command-line-argument -c $< -o $@

$(TARGET): $(OBJS) $(CSSLIB) $(QJSLIB) $(MBEDLIB) $(ZLIB) $(BROTLILIB) $(CRTLIB)
	@echo "Linking $@ (LLVM)..."
	$(LD) $(LDFLAGS) $(OBJS) $(CSSLIB) $(QJSLIB) ../../Libs/Chitralekha/$(XE_LIBDIR)libChitralekha.a \
		$(MBEDLIB) $(ZLIB) $(BROTLILIB) ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a $(CRTLIB) -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET)

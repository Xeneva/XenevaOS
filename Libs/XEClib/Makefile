# XenevaOS XEClib Makefile (GCC / LLVM Build)

XE_ARCH_KEEP_ASM = 1
# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

DLLTARGET = $(XE_BINDIR)XEClib.dll 
IMPLIB = libXEClib.a 
DEFFILE = XEClib.def 
TARGET = $(XE_LIBDIR)libXEClib.a
# Default toolchain is GCC
TOOLCHAIN ?= gcc

# Triggered when you run "make llvm"
.PHONY: all clean llvm dll dll-internal
llvm:
	@$(MAKE) TOOLCHAIN=llvm all

dll:
	@$(MAKE) TOOLCHAIN=llvm dll-internal

INCLUDES = -I./includes -I./includes/c++ -I../../BaseHdr

ifeq ($(TOOLCHAIN), llvm)
	# LLVM / Clang configuration
	CXX = clang++
	CC  = clang
	AR  = llvm-ar

	LLVM_TARGET = $(XE_LLVM_TARGET)

	CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check \
	           -fno-strict-aliasing -fno-rtti -fno-exceptions -O2 $(LLVM_TARGET) \
	           $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS \
	           -Wno-error=incompatible-pointer-types -Wno-error=int-conversion \
	           -Wno-implicit-function-declaration -Wno-c++11-narrowing \
	           $(INCLUDES)

dll-internal: $(DLLTARGET)

else
	# GCC configuration
	CROSS_COMPILE ?= aarch64-linux-gnu-
	CXX = $(CROSS_COMPILE)g++
	CC  = $(CROSS_COMPILE)gcc
	AR  = $(CROSS_COMPILE)ar

	CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
	           -O2 -fPIE \
	           $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS \
	           $(INCLUDES)
endif

OBJDIR = obj$(XE_OBJSUFFIX)
# Source files for ARM64
CPP_SRCS = acosf.cpp arpa/inet.cpp atan2f.cpp atanf.cpp c++/ios.cpp c++/iostream.cpp \
           c++/istream.cpp c++/memory.cpp c++/new.cpp c++/ostream.cpp c++/_string.cpp \
           ceilf.cpp ctype.cpp errno.cpp fenv.cpp fmodf.cpp math.cpp qsort.cpp roundf.cpp pthread.cpp \
           stat.cpp stdio.cpp stdlib.cpp string.cpp sys/xenet.cpp sys/hosts.cpp sys/ctrlsettings.cpp \
           net/if.cpp sys/_heap.cpp sys/_procheap.cpp            sys/_xeneva.cpp sys/_xeprint.cpp time.cpp \
           _xeinput.cpp _xeprint.cpp cxx_abi.cpp

ifeq ($(ARCH),x86_64)
# x86_64: generated syscall stubs (gen_callbase_x86_64.py), setjmp, and the
# entry/helpers user programs carry as AArch64 assembly (xe_x86_64_rt.S)
S_SRCS = _callbase_x86_64.S setjmp_x86_64.S xe_x86_64_rt.S
else
S_SRCS = _callbase_arm64.S setjmp_arm64.s store_stack_arm64.s
endif

# Vendored musl double-precision math (C99).  Kept in C so designated
# initialisers in the data tables compile without C++ extensions.
C_SRCS = $(wildcard math/*.c)

CPP_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(CPP_SRCS))
C_OBJS = $(patsubst %.c,$(OBJDIR)/%.o,$(C_SRCS))
S_OBJS = $(patsubst %.s,$(OBJDIR)/%.o,$(filter %.s,$(S_SRCS))) \
         $(patsubst %.S,$(OBJDIR)/%.o,$(filter %.S,$(S_SRCS)))

OBJS = $(CPP_OBJS) $(C_OBJS) $(S_OBJS)

# C sources cannot take the C++-only flags from CXXFLAGS.
CFLAGS = $(filter-out -fno-rtti -fno-exceptions,$(CXXFLAGS)) \
         -Wno-unused-command-line-argument -Wno-unknown-warning-option

all: $(TARGET)

$(DEFFILE): $(OBJS)
	@echo "Generating export list..."
	@( echo "EXPORTS"; \
	for obj in $(OBJS); do \
		llvm-nm --defined-only -g $$obj | awk '{print $$3}'; \
	done; \
	grep -vE '^(EXPORTS|LIBRARY)' _export_arm64.def ) | awk '!seen[$$0]++' > $@

$(DLLTARGET): $(OBJS) $(DEFFILE)
	@echo "Linking $(DLLTARGET)..."
	$(CXX) $(CXXFLAGS) -fuse-ld=lld-link -nostdlib -shared -o $(DLLTARGET) $(OBJS) \
	-Wl,/DEF:$(DEFFILE) -Wl,/IMPLIB:$(IMPLIB) -Wl,-noentry -Wl,-nodefaultlib -Wl,-filealign:0x1000 \
	-Wl,-base:0x0000000400000000


$(TARGET): $(OBJS)
	@echo "Archiving $(TARGET)..."
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $(OBJS)

$(OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/%.o: %.s
	@mkdir -p $(dir $@)
	$(CC) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(CXXFLAGS) -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET)

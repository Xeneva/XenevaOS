# XenevaOS Intel High Definition Audio driver (ihda.dll), LLVM build.
#
#   make llvm                 AArch64
#   make ARCH=x86_64 llvm     x86_64 (Libs/arch.mk)

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../../Libs/arch.mk

TARGET = $(XE_BINDIR)ihda.dll
CPP_SRCS = ihda.cpp codec.cpp
OBJDIR = obj$(XE_OBJSUFFIX)
INCLUDES = -I../../../BaseHdr
KERNEL_LIB = ../../../KernelAA64/$(XE_KERNEL_LIB_NAME)

CXX = clang++
CXXFLAGS = -Wall -Wextra -O2 -ffreestanding -fno-builtin \
           -fno-exceptions -fno-rtti -nostdinc $(XE_ARCH_DEFINES) \
           $(INCLUDES) $(XE_LLVM_TARGET)
LDFLAGS = -shared -fuse-ld=lld -nostdlib $(XE_LLVM_TARGET) \
          -Wl,-noentry -Wl,-force:unresolved

OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(CPP_SRCS))

.PHONY: all clean llvm
all: $(TARGET)
llvm: all

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) $(OBJS) $(LDFLAGS) $(KERNEL_LIB) -o $@

$(OBJDIR)/%.o: %.cpp ihda.h codec.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET) $(TARGET:.dll=.lib)

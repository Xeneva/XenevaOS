# XenevaOS Phulbari (cut-motion demo) Makefile (GCC / LLVM Build)

# Default toolchain is GCC
# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TOOLCHAIN ?= gcc

TARGET = phlbari.elf
CROSS_COMPILE ?= aarch64-linux-gnu-

INCLUDES = -I../../Libs/XEClib/includes -I../../Libs/XEClib/includes/c++ -I../../BaseHdr -I../../Libs/Chitralekha -I../../Ports/freetype2/include

CPP_SRCS = main.cpp scene.cpp
S_SRCS = crt_arm64.s

OBJDIR = obj$(XE_OBJSUFFIX)
CPP_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(CPP_SRCS))
S_OBJS = $(patsubst %.s,$(OBJDIR)/%.o,$(S_SRCS))
OBJS = $(CPP_OBJS) $(S_OBJS)

ifeq ($(TOOLCHAIN), llvm)
    # LLVM / Clang configuration
    CXX = clang++
    CC  = clang
    LD  = clang++

    LLVM_TARGET = $(XE_LLVM_TARGET)

    CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 -fno-exceptions -fno-rtti $(LLVM_TARGET) \
               $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS -DTHEME_DEFAULT \
               -Wno-error=incompatible-pointer-types -Wno-error=int-conversion \
               -Wno-implicit-function-declaration -Wno-c++11-narrowing \
               $(INCLUDES)

    LDFLAGS = $(LLVM_TARGET) -fuse-ld=lld -nostdlib -Wl,-entry:_aumain -Wl,-base:0x600000000 -Wl,-subsystem:native \
    -Wl,-filealign:0x1000
else
    # GCC configuration
    CXX = $(CROSS_COMPILE)g++
    CC = $(CROSS_COMPILE)gcc
    LD = $(CROSS_COMPILE)ld
    OBJCOPY = $(CROSS_COMPILE)objcopy

    CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 -fPIE -fno-exceptions -fno-rtti \
               $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS -DTHEME_DEFAULT \
               $(INCLUDES)
endif

# Triggered when you run "make llvm"
.PHONY: all clean llvm
llvm:
	@$(MAKE) TOOLCHAIN=llvm all

all: $(XE_BINDIR)phlbari.exe blocks/pbframe.mbk

# Maibra element block: a frame of the film, the engine (scene.cpp) built a
# second time, freestanding, into a PE DLL with no imports
BLOCK_FLAGS = $(XE_LLVM_TARGET) -ffreestanding -fno-builtin -fno-stack-protector \
              -fno-stack-check -fno-exceptions -fno-rtti -O2 -Wall -Wextra -I../../Libs/XEClib/includes
blocks/pbframe.mbk: blocks/pbframe.cpp scene.cpp phulbari.h ../../Libs/Maibra/maibra_block.h
	clang++ $(BLOCK_FLAGS) -c blocks/pbframe.cpp -o blocks/pbframe.o
	clang++ $(BLOCK_FLAGS) -c scene.cpp -o blocks/scene.o
	clang $(XE_LLVM_TARGET) -fuse-ld=lld -nostdlib -shared -Wl,-entry:MaibraCodePointer \
	      -Wl,-base:0x180000000 -Wl,-noimplib blocks/pbframe.o blocks/scene.o -o $@

ifeq ($(TOOLCHAIN), llvm)
$(XE_BINDIR)phlbari.exe: $(OBJS)
	@echo "Linking phlbari.exe (LLVM)..."
	$(LD) $(LDFLAGS) $(OBJS) ../../Libs/Chitralekha/$(XE_LIBDIR)libChitralekha.a ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a -o $@
else
$(XE_BINDIR)phlbari.exe: $(TARGET)
	@echo "Converting ELF to PE32+ (phlbari.exe)..."
	$(OBJCOPY) -O pei-aarch64-little $(TARGET) $(XE_BINDIR)phlbari.exe

$(TARGET): $(OBJS)
	@echo "Linking phlbari.elf..."
	$(LD) -nostdlib -T linker.ld $(OBJS) ../../Libs/Chitralekha/$(XE_LIBDIR)libChitralekha.a ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a -o $@
endif

$(OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/%.o: %.s
	@mkdir -p $(dir $@)
	$(CC) $(CXXFLAGS) -Wno-unused-command-line-argument -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(XE_BINDIR)phlbari.exe $(TARGET) blocks/*.o blocks/pbframe.mbk

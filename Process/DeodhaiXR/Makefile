# XenevaOS DeodhaiXR Makefile (GCC / LLVM Build)

# Default toolchain is GCC
# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

TOOLCHAIN ?= gcc

BLEED ?= 0
ifeq ($(BLEED),1)
    BLEED_FLAGS = -D__XENEVA_BLEED__
endif

DIRECT_SCANOUT ?= 0
ifeq ($(DIRECT_SCANOUT),1)
    DIRECT_SCANOUT_FLAGS = -D__XENEVA_DIRECT_SCANOUT__
endif

UNIKERNEL ?= 0
ifeq ($(UNIKERNEL),1)
    UNIKERNEL_FLAGS = -D__XENEVA_UNIKERNEL__
endif

OPENXR ?= 0
ifeq ($(OPENXR),1)
    OPENXR_FLAGS = -D__XENEVA_OPENXR__
endif

TARGET = deodxr.elf
CROSS_COMPILE ?= aarch64-linux-gnu-

INCLUDES = -I../../Libs/XEClib/includes -I../../Libs/XEClib/includes/c++ -I../../BaseHdr -I../../Libs/Chitralekha -I../../Ports/freetype2/include -I../../Libs/OpenXR -I../../Libs/GLES

CPP_SRCS = alpha.cpp animation.cpp backdirty.cpp clip.cpp compose.cpp cursor.cpp \
           dirty.cpp main.cpp rect.cpp resize.cpp surface.cpp window.cpp keybind.cpp compose3d.cpp paperfly.cpp \
           paperash.cpp maibradrag.cpp wallpaper.cpp maximize.cpp render.cpp shadow.cpp compose3d_gpu.cpp \
           screenshot.cpp
ifeq ($(OPENXR),1)
CPP_SRCS += xr_qemu.cpp xr_present.cpp
endif
S_SRCS = crt_arm64.s _fastcpy_arm64.s

OBJDIR = obj$(XE_OBJSUFFIX)
CPP_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(CPP_SRCS))
S_OBJS = $(patsubst %.s,$(OBJDIR)/%.o,$(S_SRCS))
OBJS = $(CPP_OBJS) $(S_OBJS)

ifeq ($(UNIKERNEL),1)
UK_XE_SRCS = anim.cpp applist.cpp bento.cpp cards.cpp gamusa.cpp lconfig.cpp livetile.cpp \
             luitflow.cpp main.cpp text.cpp xlicon.cpp xlui.cpp wlanview.cpp
UK_NM_SRCS = NamdaphaButton.cpp _gettime.cpp gomenu.cpp namdapha.cpp nmGoButton.cpp section.cpp
UK_XE_OBJS = $(patsubst %.cpp,$(OBJDIR)/uk_xe_%.o,$(UK_XE_SRCS))
UK_NM_OBJS = $(patsubst %.cpp,$(OBJDIR)/uk_nm_%.o,$(UK_NM_SRCS))
OBJS += $(UK_XE_OBJS) $(UK_NM_OBJS)
INCLUDES += -I../XELnch -I../Namdapha
endif

ifeq ($(TOOLCHAIN), llvm)
    # LLVM / Clang configuration
    CXX = clang++
    CC  = clang
    LD  = clang++

    LLVM_TARGET = $(XE_LLVM_TARGET)

    CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 -fno-exceptions -fno-rtti $(LLVM_TARGET) \
	               $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS -DTHEME_DEFAULT -DCOLOR_RGBA $(BLEED_FLAGS) $(DIRECT_SCANOUT_FLAGS) $(UNIKERNEL_FLAGS) $(OPENXR_FLAGS) \
               -DDEO_GLES \
               -Wno-error=incompatible-pointer-types -Wno-error=int-conversion \
               -Wno-implicit-function-declaration -Wno-c++11-narrowing \
               $(INCLUDES)

    LDFLAGS = $(LLVM_TARGET) -fuse-ld=lld -nostdlib -Wl,-entry:_aumain -Wl,-base:0x600000000 -Wl,-subsystem:native, -Wl,-filealign:0x1000
else
    # GCC configuration
    CXX = $(CROSS_COMPILE)g++
    CC = $(CROSS_COMPILE)gcc
    LD = $(CROSS_COMPILE)ld
    OBJCOPY = $(CROSS_COMPILE)objcopy

    CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
               -O2 -fPIE -fno-exceptions -fno-rtti \
	               $(XE_ARCH_DEFINES) -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS -DTHEME_DEFAULT -DCOLOR_RGBA $(BLEED_FLAGS) $(DIRECT_SCANOUT_FLAGS) $(UNIKERNEL_FLAGS) $(OPENXR_FLAGS) \
               $(INCLUDES)
endif

# Triggered when you run "make llvm"
.PHONY: all clean llvm
llvm:
	@$(MAKE) TOOLCHAIN=llvm all

all: $(XE_BINDIR)deodxr.exe

ifeq ($(TOOLCHAIN), llvm)
$(XE_BINDIR)deodxr.exe: $(OBJS)
	@echo "Linking deodxr.exe (LLVM)..."
	$(LD) $(LDFLAGS) $(OBJS) ../../Libs/GLES/$(XE_LIBDIR)libGLES.a ../../Libs/Chitralekha/$(XE_LIBDIR)libChitralekha.a ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a -o $@
else
$(XE_BINDIR)deodxr.exe: $(TARGET)
	@echo "Converting ELF to PE32+ (deodxr.exe)..."
	$(OBJCOPY) -O pei-aarch64-little $(TARGET) $(XE_BINDIR)deodxr.exe

$(TARGET): $(OBJS)
	@echo "Linking deodxr.elf..."
	$(LD) -nostdlib -T linker.ld $(OBJS) ../../Libs/Chitralekha/$(XE_LIBDIR)libChitralekha.a ../../Libs/XEClib/$(XE_LIBDIR)libXEClib.a -o $@
endif

# -MMD: every object also records the headers it read (obj/*.d), so a
# change to a header (the Window struct in window.h, say) rebuilds every
# file that uses it instead of leaving them on the old layout
$(OBJDIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@

-include $(CPP_OBJS:.o=.d)

$(OBJDIR)/%.o: %.s
	@mkdir -p $(dir $@)
	$(CC) $(CXXFLAGS) -Wno-unused-command-line-argument -c $< -o $@

ifeq ($(UNIKERNEL),1)
$(OBJDIR)/uk_xe_%.o: ../XELnch/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -include ../XELnch/unikernel_syms.h -c $< -o $@

$(OBJDIR)/uk_nm_%.o: ../Namdapha/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -DNAMDAPHA_HORIZONTAL -include ../Namdapha/unikernel_syms.h -c $< -o $@
endif

clean:
	rm -rf $(OBJDIR) $(XE_BINDIR)deodxr.exe $(TARGET)

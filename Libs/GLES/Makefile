# OpenGL ES 1.1 for XenevaOS (libGLES.a): the API, the CPU renderer and
# the GL table (GPU backends first, the CPU last). LLVM only.

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../arch.mk

TARGET = $(XE_LIBDIR)libGLES.a
OBJDIR = obj$(XE_OBJSUFFIX)
SRCS = gl_state.cpp gl_cpu.cpp gl_vivante.cpp xegl.cpp
OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(SRCS))

INCLUDES = -I./ -I../XEClib/includes -I../XEClib/includes/c++ -I../../BaseHdr -I../Chitralekha
CXX = clang++
CXXFLAGS = -Wall -Wextra -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
           -O2 -fno-exceptions -fno-rtti $(XE_LLVM_TARGET) $(XE_ARCH_DEFINES) \
           -D__TARGET_BOARD_QEMU_VIRT__ -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS $(INCLUDES) -MMD -MP

.PHONY: all clean llvm
all llvm: $(TARGET)

$(TARGET): $(OBJS)
	@mkdir -p $(dir $@)
	llvm-ar rcs $@ $(OBJS)

$(OBJDIR)/%.o: %.cpp
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

-include $(OBJS:.o=.d)

clean:
	rm -rf $(OBJDIR) $(TARGET)

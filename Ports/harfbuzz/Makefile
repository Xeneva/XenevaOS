# HarfBuzz 10.1.0 (text shaping) for XenevaOS AArch64, used by Chitralekha.
# One translation unit (src/harfbuzz.cc). compat/ holds the few freestanding
# C++ headers it needs (type traits, move/forward, initializer_list, hash) and
# global-scope wrappers for XEClib's C headers. Threads, locale, getenv,
# atexit and file access are compiled out: fonts are shaped from memory.

# target architecture: ARCH=arm64 (default) or ARCH=x86_64, see Libs/arch.mk
include ../../Libs/arch.mk

HB = harfbuzz-10.1.0/src
TARGET = $(XE_LIBDIR)libharfbuzz.a
OBJDIR = obj$(XE_OBJSUFFIX)
CXX = clang++
CXXFLAGS = $(XE_LLVM_TARGET) -std=c++11 -ffreestanding -fno-exceptions -fno-rtti \
           -fno-threadsafe-statics -O2 -Wno-everything \
           -U_WIN32 -U_WIN64 -U_MSC_VER -U_MSC_FULL_VER -U_MSC_BUILD -U_MSC_EXTENSIONS \
           $(XE_ARCH_DEFINES) -D_USE_DLMALLOC -D__STDC_LIMIT_MACROS -DNDEBUG \
           -DHB_NO_MT -DHB_NO_SETLOCALE -DHB_NO_GETENV -DHB_NO_ATEXIT -DHB_NO_OPEN \
           -DHB_NO_BUFFER_SERIALIZE -DHB_NO_BUFFER_MESSAGE -DHB_LEAN \
           -Icompat -I../../Libs/XEClib/includes/c++ -I../../Libs/XEClib/includes -I../../BaseHdr

OBJS = $(OBJDIR)/harfbuzz.o $(OBJDIR)/hb-xeneva.o

.PHONY: all llvm clean
all llvm: $(TARGET)

$(TARGET): $(OBJS)
	llvm-ar rcs $@ $(OBJS)

$(OBJDIR)/harfbuzz.o: $(HB)/harfbuzz.cc
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/hb-xeneva.o: hb-xeneva.cc
	@mkdir -p $(OBJDIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -rf $(OBJDIR) $(TARGET)

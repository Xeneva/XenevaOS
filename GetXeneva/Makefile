# Get Xeneva -- the Xeneva installer
#
#   make            Linux binary    build/linux/getxeneva     (needs libX11)
#   make windows    Windows binary  build/windows/GetXeneva.exe
#                   cross built with clang + lld-link, no Windows SDK or
#                   MinGW needed: win32/ has the few headers and import
#                   libraries it uses (works the same from a Windows host
#                   with LLVM installed)
#   make all-os     both
#   ./package.sh    both, plus the images from ../Build, in dist/
#
# Version strings: version.h. Screenshots: assets/screens/*.jpg|png, shown
# in file name order (captions in src/ui.c, else from the file name).
#
# Paths stay relative: the repository lives under a path with a space.

CC		?= cc
CLANG	?= clang
LLD		?= lld-link
DLLTOOL ?= llvm-dlltool
RC		?= llvm-rc
PYTHON	?= python3

B		= build
SCREENS = $(sort $(wildcard assets/screens/*.jpg assets/screens/*.jpeg assets/screens/*.png))
ASSETS	= $(SCREENS) assets/fonts/RoLight.ttf
COMMON	= src/ui.c src/canvas.c src/font.c src/targets.c
HDRS	= src/gx.h version.h

CFLAGS	?= -O2
CFLAGS	+= -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-missing-field-initializers -Wno-sign-compare

.PHONY: linux windows all-os clean
linux: $(B)/linux/getxeneva
windows: $(B)/windows/GetXeneva.exe
all-os: linux windows

$(B)/assets.c: $(ASSETS) tools/bin2c.py
	@mkdir -p $(B)
	$(PYTHON) tools/bin2c.py $@ $(ASSETS)

# ---------------------------------------------------------------- Linux

$(B)/linux/getxeneva: $(COMMON) src/plat_linux.c $(B)/assets.c $(HDRS)
	@mkdir -p $(B)/linux
	$(CC) $(CFLAGS) -Isrc -o $@ $(COMMON) src/plat_linux.c $(B)/assets.c -lX11 -lpthread -lm

# -------------------------------------------------------------- Windows

WIN_TARGET = --target=x86_64-pc-windows-msvc
WIN_CFLAGS = $(WIN_TARGET) -O2 -ffreestanding -nostdinc -isystem $(shell $(CLANG) -print-resource-dir)/include \
			 -isystem win32/crt -Isrc -D_WIN32 -fno-stack-protector -mno-stack-arg-probe -fno-builtin-printf \
			 -Wall -Wno-unused-parameter -Wno-unused-function -Wno-missing-field-initializers -Wno-sign-compare
WIN_LIBS   = kernel32 user32 gdi32 msvcrt
WIN_SRCS   = $(COMMON) src/plat_win32.c $(B)/assets.c
WIN_OBJS   = $(patsubst %.c,$(B)/windows/obj/%.obj,$(notdir $(WIN_SRCS)))

$(B)/windows/obj/%.obj: src/%.c $(HDRS) src/win32.h
	@mkdir -p $(B)/windows/obj
	$(CLANG) $(WIN_CFLAGS) -c $< -o $@

$(B)/windows/obj/assets.obj: $(B)/assets.c src/gx.h
	@mkdir -p $(B)/windows/obj
	$(CLANG) $(WIN_CFLAGS) -c $< -o $@

$(B)/windows/lib/%.lib: win32/%.def
	@mkdir -p $(B)/windows/lib
	$(DLLTOOL) -m i386:x86-64 -d $< -l $@

$(B)/windows/getxeneva.res: win32/getxeneva.rc win32/getxeneva.manifest win32/getxeneva.ico
	@mkdir -p $(B)/windows
	$(RC) -FO $@ win32/getxeneva.rc

$(B)/windows/GetXeneva.exe: $(WIN_OBJS) $(patsubst %,$(B)/windows/lib/%.lib,$(WIN_LIBS)) $(B)/windows/getxeneva.res
	$(LLD) -nologo -subsystem:windows -entry:GxWinMain -nodefaultlib -out:$@ \
		$(WIN_OBJS) $(B)/windows/getxeneva.res $(patsubst %,$(B)/windows/lib/%.lib,$(WIN_LIBS))

clean:
	rm -rf $(B)

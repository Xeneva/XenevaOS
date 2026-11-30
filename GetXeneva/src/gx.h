/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
* All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are met:
*
* 1. Redistributions of source code must retain the above copyright notice, this
*    list of conditions and the following disclaimer.
*
* 2. Redistributions in binary form must reproduce the above copyright notice,
*    this list of conditions and the following disclaimer in the documentation
*    and/or other materials provided with the distribution.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
* AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
* IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
* DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
* FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
* DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
* SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
* CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
* OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*
**/

/*
 * gx.h -- Get Xeneva: the pieces shared by the UI, the install worker and
 * the two platform layers (plat_linux.c / plat_win32.c).
 */

#ifndef __GX_H__
#define __GX_H__

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

#define GX_PATH_MAX 1024

/* ---------------------------------------------------------------- canvas */

typedef struct {
	uint32_t* px; /* 0xAARRGGBB, row major */
	int w, h;
	int cx0, cy0, cx1, cy1; /* clip, [cx0,cx1) x [cy0,cy1) */
} GxCanvas;

typedef struct {
	int w, h;
	uint32_t* px;
} GxImage;

/* Gamusa palette (Process/XELnch/launcher.h) */
#define GX_BG		  0xFFFAF7F0u /* cotton */
#define GX_PAPER	  0xFFFFFEFAu
#define GX_INK		  0xFF231F1Cu
#define GX_INK_SOFT	  0xFF6B6259u
#define GX_RED		  0xFFC8102Eu
#define GX_RED_DEEP	  0xFF8E1A22u
#define GX_MUGA		  0xFFC99A2Eu
#define GX_MUGA_DEEP  0xFF7A5A12u
#define GX_CHARCOAL	  0xFF2B2622u
#define GX_IVORY	  0xFFEDE3CFu
#define GX_EDGE		  0xFFDCCFB4u
#define GX_SHADOW	  0xFFE4DBCBu
#define GX_WHITE	  0xFFFFFFFFu
#define GX_WEAVE	  0xFFF3DAD6u
#define GX_WEAVE_LINE 0xFFE6A9AEu
#define GX_FAINT	  0xFFF6E9E5u
#define GX_LINEN	  0xFFF5EFE4u
#define GX_HOVER	  0xFFF6EEE4u
#define GX_SAND		  0xFFE2D6C0u
#define GX_GREEN	  0xFF2E7D4Fu

void gx_clip(GxCanvas* c, int x, int y, int w, int h);
void gx_unclip(GxCanvas* c);
uint32_t gx_blend(uint32_t dst, uint32_t src, uint32_t a);
void gx_fill(GxCanvas* c, int x, int y, int w, int h, uint32_t col);
void gx_fill_a(GxCanvas* c, int x, int y, int w, int h, uint32_t col, uint32_t a);
void gx_frame(GxCanvas* c, int x, int y, int w, int h, int t, uint32_t col);
void gx_round(GxCanvas* c, int x, int y, int w, int h, int r, uint32_t col);
void gx_round_frame(GxCanvas* c, int x, int y, int w, int h, int r, uint32_t fill, uint32_t edge);
void gx_shadow(GxCanvas* c, int x, int y, int w, int h, int r);
void gx_lozenge(GxCanvas* c, int cx, int cy, int r, uint32_t col);
void gx_disc(GxCanvas* c, int cx, int cy, int r, uint32_t col);
void gx_phul_band(GxCanvas* c, int x, int y, int w, uint32_t bg, uint32_t fg, uint32_t line);
void gx_pari(GxCanvas* c, int x, int y, int w);
void gx_check(GxCanvas* c, int x, int y, int s, uint32_t col);
void gx_blit(GxCanvas* c, const GxImage* img, int x, int y, uint32_t a);

/* images: decode (png/jpg) and fit into w x h, cover-cropped */
int gx_image_load(GxImage* out, const unsigned char* data, size_t len, int w, int h);
void gx_image_free(GxImage* img);

/* ----------------------------------------------------------------- fonts */

int gx_font_init(const unsigned char* ttf);
int gx_text(GxCanvas* c, int x, int y, int px, uint32_t col, const char* s);		 /* y = top */
int gx_text_bold(GxCanvas* c, int x, int y, int px, uint32_t col, const char* s);
int gx_text_w(int px, const char* s);
int gx_text_wrap(GxCanvas* c, int x, int y, int w, int px, int lh, uint32_t col, const char* s); /* returns height */

/* ----------------------------------------------------------- formatting */

void gx_fmt(char* out, size_t n, const char* f, ...);
void gx_vfmt(char* out, size_t n, const char* f, va_list ap);
void gx_strcpy(char* dst, size_t n, const char* src);
void gx_size_str(char* out, size_t n, uint64_t bytes);

/* ---------------------------------------------------------------- events */

enum {
	GX_EV_NONE,
	GX_EV_MOVE,
	GX_EV_DOWN,
	GX_EV_UP,
	GX_EV_WHEEL,
	GX_EV_KEY,
	GX_EV_CHAR,
	GX_EV_LEAVE,
	GX_EV_QUIT,
};

enum {
	GX_KEY_LEFT = 1,
	GX_KEY_RIGHT,
	GX_KEY_UP,
	GX_KEY_DOWN,
	GX_KEY_HOME,
	GX_KEY_END,
	GX_KEY_BACKSPACE,
	GX_KEY_DELETE,
	GX_KEY_ENTER,
	GX_KEY_ESCAPE,
	GX_KEY_TAB,
};

typedef struct {
	int type;
	int x, y;
	int wheel; /* +1 up, -1 down */
	int key;
	uint32_t ch; /* GX_EV_CHAR: unicode code point */
} GxEvent;

/* -------------------------------------------------------------- platform */

int plat_open(const char* title, int w, int h);
uint32_t* plat_pixels(void);
void plat_present(void);
int plat_next_event(GxEvent* ev, int timeout_ms); /* 1: got one */
void plat_cursor(int hand);
uint64_t plat_ms(void);
void plat_thread(void (*fn)(void*), void* arg);
void plat_sleep(int ms);

/* storage devices the image can go to */
typedef struct {
	char path[128];	 /* /dev/sdb, \\.\PhysicalDrive2 */
	char name[128];	 /* vendor + model */
	char bus[24];	 /* USB, SD card, NVMe, SATA */
	uint64_t size;	 /* bytes */
	int removable;	 /* USB / SD / removable media */
	int system;		 /* holds the running OS: never offered */
	int mounted;	 /* has a mounted volume (unmounted before writing) */
} GxDrive;

int plat_list_drives(GxDrive* out, int max);

/* files; paths are UTF-8 */
int plat_exe_dir(char* out, size_t n);
int plat_home_dir(char* out, size_t n);
char plat_sep(void);
int plat_exists(const char* path);
int64_t plat_file_size(const char* path);
int plat_mkdirs(const char* path);
int plat_write_text(const char* path, const char* text, int executable);
int plat_have_program(const char* name); /* on PATH */
int plat_launch(const char* dir, const char* script);

/*
 * long running work, called on the install thread. `prog` is advanced as
 * bytes are copied; returns 0 or fills err.
 */
typedef struct {
	volatile uint64_t done;
	volatile uint64_t total;
	volatile int cancel;
} GxProgress;

int plat_copy_file(const char* src, const char* dst, GxProgress* prog, char* err, size_t errn);
/*
 * write img raw to the drive. With store (an LLM weight store, may be
 * NULL), the store follows the image at the offset gx_store_layout gives
 * and the image's MBR gets a second partition for it.
 */
int plat_write_image(const char* img, const char* store, const GxDrive* d, GxProgress* prog, char* err, size_t errn);

/* the elevated helper half of plat_write_image (Linux: run through pkexec) */
int plat_helper_main(int argc, char** argv);

/* --------------------------------------------------------------- targets */

enum { GX_ARCH_X86_64, GX_ARCH_ARM64, GX_ARCH_COUNT };
enum { GX_KIND_DRIVE, GX_KIND_QEMU };

typedef struct {
	int arch;
	const char* id;	  /* folder under images/ */
	const char* name; /* drop down */
	const char* blurb;
	int kind;
	const char* files[4]; /* [0] is the image written to a drive */
	const char* needs;	  /* what the user needs to run it */
} GxTarget;

extern const GxTarget gx_targets[];
extern const int gx_target_count;
extern const char* gx_arch_name[GX_ARCH_COUNT];

/* run.sh / run.bat for a QEMU install; with_model attaches model.wstore */
void gx_qemu_script(const GxTarget* t, int windows, int with_model, char* out, size_t n);

/* ---------------------------------------------------------------- models */

/*
 * The AI assistant: llmchat plus one language model. A target's AI build
 * (images/<id>/llm/<files[0]>) is its system image with the LLM kernel and
 * llmchat.exe; the model is a weight store (Tools/wstore/mkwstore) in
 * images/models/. A QEMU install attaches it as an NVMe disk, a drive
 * install writes it to a second partition after the system.
 */
#define GX_LLM_DIR		"llm"
#define GX_MODELS_DIR	"models"
#define GX_MODEL_STORE	"model.wstore" /* its name in a QEMU folder */
#define GX_LLM_CACHE_MB 504			   /* weight cache of the AI build's kernel */

typedef struct {
	const char* file;  /* images/models/<file> */
	const char* name;  /* shown */
	const char* quant; /* weight format */
	const char* blurb;
} GxModel;

extern const GxModel gx_models[];
extern const int gx_model_count;

/* where a weight store goes on a drive: after the system image, 4 MiB aligned */
void gx_store_layout(uint64_t img_size, uint64_t store_size, uint64_t* store_off, uint64_t* store_span);
/* add the store's partition (slot 2, type 0xda) to the image's first sector;
 * -1 when the sector has no MBR or slot 2 is taken */
int gx_mbr_add_store(uint8_t* sector0, uint64_t store_off, uint64_t store_span);

/* ---------------------------------------------------------------- assets */

typedef struct {
	const char* name;
	const unsigned char* data;
	size_t size;
} GxAsset;

extern const GxAsset gx_assets[];
extern const int gx_asset_count;

#endif

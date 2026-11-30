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
 * ui.c -- the Get Xeneva wizard.
 *
 *   Welcome -> Architecture -> Hardware -> AI assistant -> Destination -> Ready
 *   -> Installing -> Done
 *
 * Immediate mode: every event redraws the whole window into the
 * platform's pixel buffer; widgets test the pointer as they draw. The
 * install itself runs on a worker thread that only advances a GxProgress
 * and a few ints the UI polls.
 */

#include "gx.h"
#include "../version.h"
#include <stdlib.h>
#include <string.h>

#define WIN_W 960
#define WIN_H 640

#define TOP_H	 36 /* red thread + woven band + thread */
#define SIDE_W	 232
#define FOOT_H	 66
#define CX		 (SIDE_W + 36) /* content left */
#define CW		 (WIN_W - CX - 36)
#define CY		 (TOP_H + 26)
#define BODY_PX	 15
#define SMALL_PX 13

enum { PG_WELCOME, PG_ARCH, PG_HW, PG_AI, PG_DEST, PG_READY, PG_INSTALL, PG_DONE, PG_COUNT };
static const char* _step_name[PG_COUNT] = { "Welcome", "Architecture", "Hardware", "AI assistant", "Destination", "Ready", "Installing", "Finish" };

/* ------------------------------------------------------------ screenshots */

#define MAX_SHOTS 16
typedef struct {
	const char* file;
	char caption[96];
	GxImage hero;  /* welcome, 600 x 300 */
	GxImage slide; /* installing, 640 x 300 */
	GxImage thumb; /* cards, 296 x 150 */
} GxShot;

static GxShot _shots[MAX_SHOTS];
static int _nshots;

static const struct {
	const char* file;
	const char* caption;
} _captions[] = {
	{ "01-desktop.jpg", "The Xeneva desktop" },
	{ "02-deodhaixr.jpg", "DeodhaiXR, the 3D compositor" },
	{ "03-apptray.jpg", "The app tray" },
	{ "04-apptray-xr.jpg", "The app tray in DeodhaiXR" },
	{ "05-firstlook.jpg", "Where it started: Xeneva's first look" },
	{ "06-accent-player.jpg", "Accent Player on x86_64 with Intel HD Audio" },
};

/* "07-my-new-app.png" -> "My new app" */
static void _caption_for(const char* file, char* out, size_t n) {
	for (size_t i = 0; i < sizeof(_captions) / sizeof(_captions[0]); i++)
		if (!strcmp(_captions[i].file, file)) {
			gx_strcpy(out, n, _captions[i].caption);
			return;
		}
	const char* s = file;
	while (*s >= '0' && *s <= '9')
		s++;
	if (*s == '-' || *s == '_')
		s++;
	gx_strcpy(out, n, s);
	char* dot = strrchr(out, '.');
	if (dot)
		*dot = 0;
	for (char* p = out; *p; p++)
		if (*p == '-' || *p == '_')
			*p = ' ';
	if (out[0] >= 'a' && out[0] <= 'z')
		out[0] -= 32;
}

static int _is_image(const char* name) {
	const char* dot = strrchr(name, '.');
	return dot && (!strcmp(dot, ".jpg") || !strcmp(dot, ".jpeg") || !strcmp(dot, ".png"));
}

static void _load_shots(void) {
	for (int i = 0; i < gx_asset_count && _nshots < MAX_SHOTS; i++) {
		const GxAsset* a = &gx_assets[i];
		if (!_is_image(a->name))
			continue;
		GxShot* s = &_shots[_nshots];
		s->file = a->name;
		_caption_for(a->name, s->caption, sizeof(s->caption));
		if (gx_image_load(&s->hero, a->data, a->size, 600, 300) ||
			gx_image_load(&s->slide, a->data, a->size, 640, 300) ||
			gx_image_load(&s->thumb, a->data, a->size, 296, 150))
			continue;
		_nshots++;
	}
}

static const GxAsset* _asset(const char* name) {
	for (int i = 0; i < gx_asset_count; i++)
		if (!strcmp(gx_assets[i].name, name))
			return &gx_assets[i];
	return NULL;
}

/* ----------------------------------------------------------------- state */

#define MAX_DRIVES 32

typedef struct {
	const GxTarget* t;
	GxDrive drive;
	char pkg[GX_PATH_MAX];	 /* images/<id> */
	char sys[GX_PATH_MAX];	 /* the system image: files[0], or its AI build */
	char model[GX_PATH_MAX]; /* weight store to add, "" for none */
	char dest[GX_PATH_MAX];	 /* QEMU folder */
	GxProgress prog;
	char cur[64];		   /* file being copied or written */
	volatile int file;	   /* index being copied */
	volatile int finished; /* 1 ok, -1 failed */
	char err[512];
	uint64_t t0;
} GxJob;

static struct {
	GxCanvas c;
	int page;
	int arch;
	int target; /* index in gx_targets */
	int dd_open;
	GxDrive drives[MAX_DRIVES];
	int ndrives;
	char drive_sel[128]; /* path */
	int show_all;
	uint64_t drives_at;
	char dest[GX_PATH_MAX];
	int dest_focus, dest_caret;
	int confirm;
	char images[GX_PATH_MAX];
	GxJob job;
	int qemu_found;
	char launch_msg[160];
	int llm;   /* add llmchat and a model */
	int model; /* index in gx_models */

	/* pointer */
	int mx, my;
	int press_x, press_y, pressed;
	int click; /* a press + release this event */
	int hand;
	int animating;
	uint64_t now;
} ui;

static int _in(int x, int y, int w, int h) {
	return ui.mx >= x && ui.mx < x + w && ui.my >= y && ui.my < y + h;
}

/* released inside the rect the press started in */
static int _clicked(int x, int y, int w, int h) {
	if (!ui.click)
		return 0;
	int px = ui.press_x, py = ui.press_y;
	return _in(x, y, w, h) && px >= x && px < x + w && py >= y && py < y + h;
}

static const GxTarget* _tgt(void) {
	return ui.target >= 0 ? &gx_targets[ui.target] : NULL;
}

static void _join(char* out, size_t n, const char* a, const char* b) {
	gx_fmt(out, n, "%s%c%s", a, plat_sep(), b);
}

static void _pkg_dir(const GxTarget* t, char* out, size_t n) {
	_join(out, n, ui.images, t->id);
}

/* bytes of a target's files in the package, 0 if any is missing */
static uint64_t _pkg_size(const GxTarget* t) {
	char dir[GX_PATH_MAX], p[GX_PATH_MAX];
	uint64_t total = 0;
	_pkg_dir(t, dir, sizeof(dir));
	for (int i = 0; i < 4 && t->files[i]; i++) {
		_join(p, sizeof(p), dir, t->files[i]);
		int64_t s = plat_file_size(p);
		if (s < 0)
			return 0;
		total += (uint64_t)s;
		if (t->kind == GX_KIND_DRIVE)
			break;
	}
	return total;
}

/* size of the target's normal system image (files[0]) */
static int64_t _base_sys_size(const GxTarget* t) {
	char dir[GX_PATH_MAX], p[GX_PATH_MAX];
	_pkg_dir(t, dir, sizeof(dir));
	_join(p, sizeof(p), dir, t->files[0]);
	return plat_file_size(p);
}

/* images/<id>/llm/<files[0]>: the system image with the LLM kernel and llmchat */
static void _llm_image(const GxTarget* t, char* out, size_t n) {
	char dir[GX_PATH_MAX], llm[GX_PATH_MAX];
	_pkg_dir(t, dir, sizeof(dir));
	_join(llm, sizeof(llm), dir, GX_LLM_DIR);
	_join(out, n, llm, t->files[0]);
}

static void _model_path(int i, char* out, size_t n) {
	char dir[GX_PATH_MAX];
	_join(dir, sizeof(dir), ui.images, GX_MODELS_DIR);
	_join(out, n, dir, gx_models[i].file);
}

/* 0 when the package has no AI build for the target */
static uint64_t _llm_size(const GxTarget* t) {
	char p[GX_PATH_MAX];
	_llm_image(t, p, sizeof(p));
	int64_t s = plat_file_size(p);
	return s > 0 ? (uint64_t)s : 0;
}

static uint64_t _model_size(int i) {
	char p[GX_PATH_MAX];
	_model_path(i, p, sizeof(p));
	int64_t s = plat_file_size(p);
	return s > 0 ? (uint64_t)s : 0;
}

/* the AI assistant is chosen and everything it needs is in the package */
static int _llm_on(const GxTarget* t) {
	return ui.llm && t && _llm_size(t) && ui.model >= 0 && ui.model < gx_model_count && _model_size(ui.model);
}

/* bytes the install needs: copied to a folder, or written to a drive */
static uint64_t _install_size(const GxTarget* t) {
	uint64_t base = _pkg_size(t);
	if (!base || !_llm_on(t))
		return base;
	uint64_t sys = _llm_size(t), model = _model_size(ui.model);
	if (t->kind == GX_KIND_QEMU)
		return base - (uint64_t)_base_sys_size(t) + sys + model;
	uint64_t off, span;
	gx_store_layout(sys, model, &off, &span);
	return off + span;
}

static void _default_dest(void) {
	char home[GX_PATH_MAX], base[GX_PATH_MAX];
	const GxTarget* t = _tgt();
	if (plat_home_dir(home, sizeof(home)))
		gx_strcpy(home, sizeof(home), ".");
	_join(base, sizeof(base), home, "Xeneva");
	_join(ui.dest, sizeof(ui.dest), base, t ? t->id : "qemu");
	ui.dest_caret = (int)strlen(ui.dest);
}

static void _refresh_drives(void) {
	ui.ndrives = plat_list_drives(ui.drives, MAX_DRIVES);
	ui.drives_at = ui.now;
}

static const GxDrive* _sel_drive(void) {
	for (int i = 0; i < ui.ndrives; i++)
		if (!strcmp(ui.drives[i].path, ui.drive_sel))
			return &ui.drives[i];
	return NULL;
}

/* ---------------------------------------------------------------- worker */

static void _install_thread(void* arg) {
	GxJob* j = (GxJob*)arg;
	const GxTarget* t = j->t;
	char src[GX_PATH_MAX], dst[GX_PATH_MAX];

	if (t->kind == GX_KIND_DRIVE) {
		j->prog.total = (uint64_t)plat_file_size(j->sys);
		j->file = 0;
		gx_strcpy(j->cur, sizeof(j->cur), t->files[0]);
		if (plat_write_image(j->sys, j->model[0] ? j->model : NULL, &j->drive, &j->prog, j->err, sizeof(j->err))) {
			j->finished = -1;
			return;
		}
		j->finished = 1;
		return;
	}

	/* QEMU: copy the images and leave a launcher */
	uint64_t total = 0;
	for (int i = 0; i < 4 && t->files[i]; i++) {
		_join(src, sizeof(src), j->pkg, t->files[i]);
		total += (uint64_t)plat_file_size(i ? src : j->sys);
	}
	if (j->model[0])
		total += (uint64_t)plat_file_size(j->model);
	j->prog.total = total;
	if (plat_mkdirs(j->dest)) {
		gx_fmt(j->err, sizeof(j->err), "Could not create the folder %s", j->dest);
		j->finished = -1;
		return;
	}
	for (int i = 0; i < 4 && t->files[i]; i++) {
		j->file = i;
		gx_strcpy(j->cur, sizeof(j->cur), t->files[i]);
		_join(src, sizeof(src), j->pkg, t->files[i]);
		_join(dst, sizeof(dst), j->dest, t->files[i]);
		if (plat_copy_file(i ? src : j->sys, dst, &j->prog, j->err, sizeof(j->err))) {
			j->finished = -1;
			return;
		}
	}
	_join(dst, sizeof(dst), j->dest, GX_MODEL_STORE);
	if (j->model[0]) {
		gx_strcpy(j->cur, sizeof(j->cur), GX_MODEL_STORE);
		if (plat_copy_file(j->model, dst, &j->prog, j->err, sizeof(j->err))) {
			j->finished = -1;
			return;
		}
	}
	j->file = 4;
	j->cur[0] = 0;
	static char script[8192];
#ifdef _WIN32
	gx_qemu_script(t, 1, j->model[0] != 0, script, sizeof(script));
	_join(dst, sizeof(dst), j->dest, "run.bat");
#else
	gx_qemu_script(t, 0, j->model[0] != 0, script, sizeof(script));
	_join(dst, sizeof(dst), j->dest, "run.sh");
#endif
	if (plat_write_text(dst, script, 1)) {
		gx_fmt(j->err, sizeof(j->err), "Could not write %s", dst);
		j->finished = -1;
		return;
	}
	char readme[1536], ai[384] = "";
	if (j->model[0])
		gx_fmt(ai, sizeof(ai),
			   "AI assistant: llmchat with %s. Open Terminal in Xeneva and run llmchat;\n"
			   "the model is %s in this folder, attached as an NVMe disk.\n\n",
			   gx_models[ui.model].name, GX_MODEL_STORE);
	gx_fmt(readme, sizeof(readme),
		   "%s %s (%s) for %s\n\nStart it with %s in this folder.\n"
		   "Guest serial output goes to serial.log.\n\n%sInstalled by %s %s\n%s\n",
		   XENEVA_NAME, XENEVA_VERSION, XENEVA_CODENAME, t->name,
#ifdef _WIN32
		   "run.bat",
#else
		   "./run.sh",
#endif
		   ai, GETXENEVA_NAME, GETXENEVA_VERSION, XENEVA_WEBSITE);
	_join(dst, sizeof(dst), j->dest, "README.txt");
	plat_write_text(dst, readme, 0);
	j->finished = 1;
}

static void _start_install(void) {
	GxJob* j = &ui.job;
	memset(j, 0, sizeof(*j));
	j->t = _tgt();
	_pkg_dir(j->t, j->pkg, sizeof(j->pkg));
	if (_llm_on(j->t)) {
		_llm_image(j->t, j->sys, sizeof(j->sys));
		_model_path(ui.model, j->model, sizeof(j->model));
	} else {
		_join(j->sys, sizeof(j->sys), j->pkg, j->t->files[0]);
		j->model[0] = 0;
	}
	if (j->t->kind == GX_KIND_DRIVE) {
		const GxDrive* d = _sel_drive();
		if (d)
			j->drive = *d;
	} else {
		gx_strcpy(j->dest, sizeof(j->dest), ui.dest);
	}
	j->t0 = ui.now;
	plat_thread(_install_thread, j);
}

/* --------------------------------------------------------------- widgets */

enum { BTN_PRIMARY, BTN_SECONDARY, BTN_GHOST };

static int _button(int x, int y, int w, int h, const char* label, int style, int enabled) {
	int hover = enabled && _in(x, y, w, h);
	uint32_t fill, edge, txt;
	if (style == BTN_PRIMARY) {
		fill = enabled ? (hover ? GX_RED_DEEP : GX_RED) : GX_SAND;
		edge = fill;
		txt = enabled ? GX_WHITE : GX_PAPER;
	} else if (style == BTN_SECONDARY) {
		fill = hover ? GX_HOVER : GX_PAPER;
		edge = enabled ? GX_EDGE : GX_SHADOW;
		txt = enabled ? GX_INK : GX_SAND;
	} else {
		fill = hover ? GX_HOVER : GX_BG;
		edge = fill;
		txt = enabled ? GX_INK_SOFT : GX_SAND;
	}
	if (style == BTN_PRIMARY && enabled)
		gx_shadow(&ui.c, x, y, w, h, 8);
	gx_round_frame(&ui.c, x, y, w, h, 8, fill, edge);
	int tw = gx_text_w(BODY_PX, label);
	gx_text_bold(&ui.c, x + (w - tw) / 2, y + (h - BODY_PX) / 2 - 2, BODY_PX, txt, label);
	if (hover)
		ui.hand = 1;
	return enabled && _clicked(x, y, w, h);
}

/* a square check box with a label; returns 1 when toggled */
static int _checkbox(int x, int y, const char* label, int on) {
	int w = 22 + 10 + gx_text_w(BODY_PX, label);
	int hover = _in(x, y - 2, w, 26);
	gx_round_frame(&ui.c, x, y, 20, 20, 5, on ? GX_RED : (hover ? GX_HOVER : GX_PAPER), on ? GX_RED : GX_EDGE);
	if (on)
		gx_check(&ui.c, x + 4, y + 3, 12, GX_WHITE);
	gx_text(&ui.c, x + 30, y + 1, BODY_PX, GX_INK, label);
	if (hover)
		ui.hand = 1;
	return _clicked(x, y - 2, w, 26);
}

static void _title(const char* t, const char* sub) {
	gx_text_bold(&ui.c, CX, CY, 28, GX_INK, t);
	if (sub)
		gx_text(&ui.c, CX, CY + 40, BODY_PX, GX_INK_SOFT, sub);
}

static void _card(int x, int y, int w, int h, int selected, int hover) {
	gx_shadow(&ui.c, x, y, w, h, 12);
	gx_round_frame(&ui.c, x, y, w, h, 12, hover && !selected ? GX_HOVER : GX_PAPER, selected ? GX_RED : GX_EDGE);
	if (selected)
		gx_round_frame(&ui.c, x + 1, y + 1, w - 2, h - 2, 11, hover ? GX_HOVER : GX_PAPER, GX_RED);
}

/* a framed screenshot with its caption strip */
static void _shot(const GxImage* img, int x, int y, const char* caption) {
	gx_shadow(&ui.c, x - 4, y - 4, img->w + 8, img->h + 8 + (caption ? 26 : 0), 10);
	gx_round(&ui.c, x - 4, y - 4, img->w + 8, img->h + 8 + (caption ? 26 : 0), 10, GX_PAPER);
	gx_blit(&ui.c, img, x, y, 255);
	if (caption)
		gx_text(&ui.c, x + 2, y + img->h + 7, SMALL_PX, GX_INK_SOFT, caption);
}

/* which screenshot a slideshow shows now, and how far into the fade */
static int _slide(uint64_t period, uint32_t* fade_a, int* next) {
	if (_nshots <= 1) {
		*fade_a = 0;
		*next = 0;
		return 0;
	}
	uint64_t t = ui.now / period;
	uint64_t in = ui.now % period;
	int cur = (int)(t % (uint64_t)_nshots);
	*next = (cur + 1) % _nshots;
	*fade_a = 0;
	const uint64_t fade = 600;
	if (in > period - fade)
		*fade_a = (uint32_t)((in - (period - fade)) * 255 / fade);
	ui.animating = 1;
	return cur;
}

/* ----------------------------------------------------------------- chrome */

static void _chrome(void) {
	GxCanvas* c = &ui.c;
	gx_fill(c, 0, 0, WIN_W, WIN_H, GX_BG);

	/* the gamusa's red end across the top */
	gx_fill(c, 0, 0, WIN_W, 5, GX_RED);
	gx_phul_band(c, 0, 5, WIN_W, GX_PAPER, GX_RED, GX_RED);
	gx_fill(c, 0, 31, WIN_W, 2, GX_RED);
	gx_fill(c, 0, 33, WIN_W, 3, GX_PAPER);

	/* sidebar */
	gx_fill(c, 0, TOP_H, SIDE_W, WIN_H - TOP_H, GX_LINEN);
	gx_fill(c, SIDE_W - 1, TOP_H, 1, WIN_H - TOP_H, GX_EDGE);
	gx_text_bold(c, 28, TOP_H + 26, 26, GX_RED, GETXENEVA_NAME);
	char v[96];
	gx_fmt(v, sizeof(v), "%s %s  \xE2\x80\xA2  %s", XENEVA_NAME, XENEVA_VERSION, XENEVA_CODENAME);
	gx_text(c, 28, TOP_H + 62, SMALL_PX, GX_INK_SOFT, v);
	gx_pari(c, 28, TOP_H + 88, SIDE_W - 56);

	int y = TOP_H + 124;
	for (int i = 0; i < PG_COUNT; i++, y += 40) {
		int cur = i == ui.page, done = i < ui.page;
		if (cur)
			gx_round(c, 16, y - 9, SIDE_W - 32, 34, 8, GX_PAPER);
		if (done) {
			gx_disc(c, 38, y + 8, 9, GX_MUGA);
			gx_check(c, 33, y + 3, 10, GX_WHITE);
		} else {
			gx_lozenge(c, 38, y + 8, 7, cur ? GX_RED : GX_SAND);
		}
		if (cur)
			gx_text_bold(c, 58, y, BODY_PX, GX_INK, _step_name[i]);
		else
			gx_text(c, 58, y, BODY_PX, done ? GX_INK : GX_INK_SOFT, _step_name[i]);
	}

	/* a small phul woven into the bottom of the sidebar */
	gx_text_wrap(c, 28, WIN_H - 62, SIDE_W - 48, SMALL_PX - 1, 18, GX_INK_SOFT, XENEVA_COPYRIGHT);

	/* footer */
	gx_fill(c, SIDE_W, WIN_H - FOOT_H, WIN_W - SIDE_W, FOOT_H, GX_BG);
	gx_pari(c, SIDE_W, WIN_H - FOOT_H, WIN_W - SIDE_W);
}

/* --------------------------------------------------------------- pages */

static void _page_welcome(void) {
	uint32_t fa;
	int next;
	int cur = _slide(4500, &fa, &next);
	char t[96];
	if (_nshots) {
		_shot(&_shots[cur].hero, CX + (CW - 600) / 2, CY + 4, NULL);
		if (fa)
			gx_blit(&ui.c, &_shots[next].hero, CX + (CW - 600) / 2, CY + 4, fa);
		gx_text(&ui.c, CX + (CW - 600) / 2 + 2, CY + 314, SMALL_PX, GX_INK_SOFT, _shots[fa > 128 ? next : cur].caption);
	}
	gx_fmt(t, sizeof(t), "Welcome to %s %s", XENEVA_NAME, XENEVA_VERSION);
	int y = CY + 344;
	gx_text_bold(&ui.c, CX, y, 28, GX_INK, t);
	gx_text(&ui.c, CX, y + 40, BODY_PX + 1, GX_RED_DEEP, XENEVA_TAGLINE);
	gx_text_wrap(&ui.c, CX, y + 70, CW, BODY_PX, 22, GX_INK_SOFT,
				 "This installer writes Xeneva to an SD card for a Raspberry Pi, or sets it up to run "
				 "in QEMU on this computer. Choose an architecture and your hardware on the next pages.");
}

static void _page_arch(void) {
	_title("Choose an architecture", "Which kind of processor will run Xeneva?");
	static const char* blurb[GX_ARCH_COUNT] = {
		"64-bit PCs. Runs in QEMU (q35 + UEFI) with KVM or WHPX acceleration.",
		"Raspberry Pi 3 and Pi 5 boards, and the QEMU AArch64 virt machine.",
	};
	/* a screenshot per card: the x86_64 desktop and DeodhaiXR on ARM */
	int shot_for[GX_ARCH_COUNT] = { _nshots > 5 ? 5 : 0, _nshots > 1 ? 1 : 0 };
	int w = 328, h = 300, gap = (CW - 2 * w);
	for (int a = 0; a < GX_ARCH_COUNT; a++) {
		int x = CX + a * (w + gap), y = CY + 84;
		int hover = _in(x, y, w, h), sel = ui.arch == a;
		_card(x, y, w, h, sel, hover);
		if (_nshots)
			gx_blit(&ui.c, &_shots[shot_for[a]].thumb, x + 16, y + 16, sel || hover ? 255 : 215);
		int ty = y + 184;
		gx_round_frame(&ui.c, x + 16, ty + 2, 20, 20, 10, GX_PAPER, sel ? GX_RED : GX_EDGE);
		if (sel)
			gx_disc(&ui.c, x + 26, ty + 12, 5, GX_RED);
		gx_text_bold(&ui.c, x + 46, ty, 22, GX_INK, gx_arch_name[a]);
		gx_text_wrap(&ui.c, x + 16, ty + 36, w - 32, SMALL_PX + 1, 20, GX_INK_SOFT, blurb[a]);
		if (hover)
			ui.hand = 1;
		if (_clicked(x, y, w, h) && ui.arch != a) {
			ui.arch = a;
			ui.target = -1;
		}
	}
}

/* targets of the chosen architecture */
static int _arch_targets(int* idx) {
	int n = 0;
	for (int i = 0; i < gx_target_count; i++)
		if (gx_targets[i].arch == ui.arch)
			idx[n++] = i;
	return n;
}

static void _page_hw(void) {
	_title("Choose your hardware", "Xeneva is built for each board it runs on.");
	int idx[16], n = _arch_targets(idx);
	if (ui.target < 0 || gx_targets[ui.target].arch != ui.arch)
		ui.target = idx[0];
	const GxTarget* t = _tgt();

	int x = CX, y = CY + 84, w = 340, h = 44;
	gx_text(&ui.c, x, y - 2, SMALL_PX, GX_INK_SOFT, "Hardware");
	y += 20;

	/* details under the drop down (drawn first: the open list covers it) */
	int dy = y + h + 24;
	_card(x, dy, CW, 214, 0, 0);
	gx_text_bold(&ui.c, x + 20, dy + 18, 20, GX_INK, t->name);
	gx_text_wrap(&ui.c, x + 20, dy + 52, CW - 360, BODY_PX, 22, GX_INK_SOFT, t->blurb);
	char line[GX_PATH_MAX + 64], sz[32];
	gx_text(&ui.c, x + 20, dy + 126, SMALL_PX, GX_INK_SOFT, "You need");
	gx_text(&ui.c, x + 20, dy + 144, BODY_PX, GX_INK, t->needs);
	uint64_t size = _pkg_size(t);
	gx_text(&ui.c, x + 20, dy + 172, SMALL_PX, GX_INK_SOFT, "In this package");
	if (size) {
		gx_size_str(sz, sizeof(sz), size);
		gx_fmt(line, sizeof(line), "%s  (%s)", t->files[0], sz);
		gx_text(&ui.c, x + 20, dy + 190, BODY_PX, GX_INK, line);
	} else {
		gx_fmt(line, sizeof(line), "Missing: images%c%s%c%s", plat_sep(), t->id, plat_sep(), t->files[0]);
		gx_text(&ui.c, x + 20, dy + 190, BODY_PX, GX_RED, line);
	}
	if (_nshots) {
		const GxImage* im = &_shots[t->arch == GX_ARCH_X86_64 ? (_nshots > 5 ? 5 : 0) : 0].thumb;
		gx_blit(&ui.c, im, x + CW - 316, dy + 32, 255);
	}

	/* the drop down */
	int hover = _in(x, y, w, h);
	gx_round_frame(&ui.c, x, y, w, h, 8, hover || ui.dd_open ? GX_HOVER : GX_PAPER, ui.dd_open ? GX_RED : GX_EDGE);
	gx_text(&ui.c, x + 16, y + 12, BODY_PX + 1, GX_INK, t->name);
	gx_text(&ui.c, x + w - 30, y + 11, BODY_PX + 2, GX_RED, "\xE2\x96\xBE");
	if (hover)
		ui.hand = 1;
	int toggled = _clicked(x, y, w, h);
	if (ui.dd_open) {
		int ly = y + h + 4, ih = 40;
		gx_shadow(&ui.c, x, ly, w, n * ih + 8, 10);
		gx_round_frame(&ui.c, x, ly, w, n * ih + 8, 10, GX_PAPER, GX_EDGE);
		for (int i = 0; i < n; i++) {
			int iy = ly + 4 + i * ih;
			const GxTarget* o = &gx_targets[idx[i]];
			int ih_hover = _in(x + 4, iy, w - 8, ih);
			if (ih_hover)
				gx_round(&ui.c, x + 4, iy, w - 8, ih, 6, GX_HOVER);
			if (idx[i] == ui.target)
				gx_lozenge(&ui.c, x + 18, iy + ih / 2, 5, GX_RED);
			gx_text(&ui.c, x + 34, iy + 11, BODY_PX, GX_INK, o->name);
			const char* k = o->kind == GX_KIND_QEMU ? "virtual machine" : "SD card";
			gx_text(&ui.c, x + w - 16 - gx_text_w(SMALL_PX, k), iy + 13, SMALL_PX, GX_INK_SOFT, k);
			if (ih_hover)
				ui.hand = 1;
			if (_clicked(x + 4, iy, w - 8, ih)) {
				ui.target = idx[i];
				ui.dd_open = 0;
				_default_dest();
			}
		}
		if (ui.click && !toggled && !_in(x, ly, w, n * ih + 8))
			ui.dd_open = 0;
	}
	if (toggled)
		ui.dd_open = !ui.dd_open;
}

static void _page_ai(void) {
	const GxTarget* t = _tgt();
	char line[256], sz[32];
	_title("Add the AI assistant?", "llmchat runs a language model on the device itself, with no internet connection.");
	int x = CX, y = CY + 78;
	uint64_t llm = _llm_size(t);
	if (!llm) {
		_card(x, y, CW, 104, 0, 0);
		gx_lozenge(&ui.c, x + 28, y + 30, 9, GX_SAND);
		gx_fmt(line, sizeof(line), "This package has no AI build for %s.", t->name);
		gx_text_bold(&ui.c, x + 52, y + 20, BODY_PX + 1, GX_INK, line);
		gx_text_wrap(&ui.c, x + 52, y + 48, CW - 76, BODY_PX, 22, GX_INK_SOFT,
					 "Xeneva installs without llmchat. Press Next to go on.");
		ui.llm = 0;
		return;
	}
	if (_checkbox(x, y, "Include llmchat and a language model", ui.llm))
		ui.llm = !ui.llm;
	gx_fmt(line, sizeof(line), "The AI build sets aside %d MiB of memory for the model.%s", GX_LLM_CACHE_MB,
		   !strcmp(t->id, "rpi3") ? " That is about half of a Pi 3." : "");
	gx_text(&ui.c, x + 30, y + 28, SMALL_PX, GX_INK_SOFT, line);

	int cy = y + 58, ch = 78;
	for (int i = 0; i < gx_model_count; i++, cy += ch + 10) {
		const GxModel* m = &gx_models[i];
		uint64_t ms = _model_size(i);
		int ok = ui.llm && ms;
		int sel = ui.llm && ui.model == i, hover = ok && _in(x, cy, CW, ch);
		_card(x, cy, CW, ch, sel, hover);
		gx_round_frame(&ui.c, x + 18, cy + 16, 20, 20, 10, GX_PAPER, sel ? GX_RED : GX_EDGE);
		if (sel)
			gx_disc(&ui.c, x + 28, cy + 26, 5, GX_RED);
		uint32_t ink = ok ? GX_INK : GX_SAND;
		gx_text_bold(&ui.c, x + 50, cy + 14, BODY_PX + 1, ink, m->name);
		if (ms) {
			gx_size_str(sz, sizeof(sz), ms);
			gx_fmt(line, sizeof(line), "%s  \xE2\x80\xA2  %s", sz, m->quant);
		} else {
			gx_fmt(line, sizeof(line), "not in this package");
		}
		gx_text(&ui.c, x + CW - 20 - gx_text_w(SMALL_PX, line), cy + 17, SMALL_PX, ms ? GX_INK_SOFT : GX_RED, line);
		gx_clip(&ui.c, x + 50, cy, CW - 70, ch);
		gx_text(&ui.c, x + 50, cy + 44, SMALL_PX + 1, ok ? GX_INK_SOFT : GX_SAND, m->blurb);
		gx_unclip(&ui.c);
		if (hover)
			ui.hand = 1;
		if (ok && _clicked(x, cy, CW, ch))
			ui.model = i;
	}
	if (ui.llm)
		gx_text(&ui.c, x, cy + 2, SMALL_PX, GX_INK_SOFT, "After installing, open Terminal in Xeneva and type llmchat to start a chat.");
}

static int _drive_ok(const GxDrive* d, uint64_t need) {
	return !d->system && d->size >= need;
}

static void _page_dest_drive(void) {
	const GxTarget* t = _tgt();
	uint64_t need = _install_size(t);
	_title("Where should Xeneva go?", "Choose the SD card or USB drive to write. Everything on it will be erased.");
	if (ui.now > ui.drives_at + 2000)
		_refresh_drives();
	ui.animating = 1; /* keep polling for cards being inserted */

	int x = CX, y = CY + 84, rh = 62, shown = 0;
	for (int i = 0; i < ui.ndrives; i++) {
		const GxDrive* d = &ui.drives[i];
		if (d->system || (!d->removable && !ui.show_all))
			continue;
		if (shown >= 5)
			break;
		int ry = y + shown * (rh + 10);
		int ok = _drive_ok(d, need);
		int sel = !strcmp(ui.drive_sel, d->path), hover = ok && _in(x, ry, CW, rh);
		_card(x, ry, CW, rh, sel, hover);
		gx_lozenge(&ui.c, x + 28, ry + rh / 2, 9, ok ? (sel ? GX_RED : GX_MUGA) : GX_SAND);
		gx_text_bold(&ui.c, x + 52, ry + 12, BODY_PX + 1, ok ? GX_INK : GX_INK_SOFT, d->name[0] ? d->name : "Storage device");
		char sz[32], info[256];
		gx_size_str(sz, sizeof(sz), d->size);
		gx_fmt(info, sizeof(info), "%s  \xE2\x80\xA2  %s  \xE2\x80\xA2  %s%s%s", d->bus, sz, d->path,
			   d->mounted ? "  \xE2\x80\xA2  mounted (will be unmounted)" : "", ok ? "" : "  \xE2\x80\xA2  too small");
		gx_text(&ui.c, x + 52, ry + 36, SMALL_PX, GX_INK_SOFT, info);
		if (hover)
			ui.hand = 1;
		if (ok && _clicked(x, ry, CW, rh))
			gx_strcpy(ui.drive_sel, sizeof(ui.drive_sel), d->path);
		shown++;
	}
	if (!_sel_drive())
		ui.drive_sel[0] = 0;
	if (!shown) {
		_card(x, y, CW, 120, 0, 0);
		gx_text_bold(&ui.c, x + 24, y + 30, 18, GX_INK, "No removable drive found");
		gx_text(&ui.c, x + 24, y + 64, BODY_PX, GX_INK_SOFT, "Insert an SD card or USB drive. The list refreshes on its own.");
	}
	int by = WIN_H - FOOT_H - 52;
	if (_button(x, by, 120, 38, "Refresh", BTN_SECONDARY, 1))
		_refresh_drives();
	if (_checkbox(x + 140, by + 9, "Show internal disks", ui.show_all))
		ui.show_all = !ui.show_all;
}

static void _page_dest_qemu(void) {
	const GxTarget* t = _tgt();
	_title("Where should the virtual machine live?", "Nothing is written to a drive: the images are copied to a folder with a launcher.");
	int x = CX, y = CY + 84, w = CW, h = 44;
	gx_text(&ui.c, x, y - 2, SMALL_PX, GX_INK_SOFT, "Folder");
	y += 20;
	int hover = _in(x, y, w, h);
	gx_round_frame(&ui.c, x, y, w, h, 8, ui.dest_focus ? GX_PAPER : (hover ? GX_HOVER : GX_PAPER), ui.dest_focus ? GX_RED : GX_EDGE);
	gx_clip(&ui.c, x + 12, y, w - 24, h);
	gx_text(&ui.c, x + 14, y + 12, BODY_PX + 1, GX_INK, ui.dest);
	if (ui.dest_focus && (ui.now / 530) % 2 == 0) {
		char pre[GX_PATH_MAX];
		memcpy(pre, ui.dest, (size_t)ui.dest_caret);
		pre[ui.dest_caret] = 0;
		gx_fill(&ui.c, x + 14 + gx_text_w(BODY_PX + 1, pre), y + 10, 2, h - 20, GX_RED);
	}
	if (ui.dest_focus)
		ui.animating = 1;
	gx_unclip(&ui.c);
	if (ui.click)
		ui.dest_focus = _clicked(x, y, w, h);

	char sz[32], line[256];
	gx_size_str(sz, sizeof(sz), _install_size(t));
	gx_fmt(line, sizeof(line), "Needs %s of free space.", sz);
	gx_text(&ui.c, x, y + h + 14, BODY_PX, GX_INK_SOFT, line);

	int cy = y + h + 54;
	_card(x, cy, w, 150, 0, 0);
	const char* prog = t->arch == GX_ARCH_X86_64 ? "qemu-system-x86_64" : "qemu-system-aarch64";
	gx_fmt(line, sizeof(line), "%s %s", prog, ui.qemu_found ? "is installed" : "was not found on PATH");
	if (ui.qemu_found) {
		gx_disc(&ui.c, x + 30, cy + 32, 10, GX_GREEN);
		gx_check(&ui.c, x + 24, cy + 26, 12, GX_WHITE);
	} else {
		gx_lozenge(&ui.c, x + 30, cy + 32, 9, GX_MUGA);
	}
	gx_text_bold(&ui.c, x + 52, cy + 22, BODY_PX + 1, GX_INK, line);
	gx_text_wrap(&ui.c, x + 52, cy + 52, w - 76, BODY_PX, 22, GX_INK_SOFT,
#ifdef _WIN32
				 "The folder gets the disk images, the UEFI firmware and run.bat. Install QEMU for Windows "
				 "from qemu.org if you have not yet; run.bat also looks in C:\\Program Files\\qemu."
#else
				 "The folder gets the disk images, the UEFI firmware and run.sh. Install QEMU with your "
				 "package manager if you have not yet (qemu-full / qemu-system)."
#endif
	);
}

static void _summary_row(int x, int* y, const char* k, const char* v) {
	gx_text(&ui.c, x, *y, SMALL_PX, GX_INK_SOFT, k);
	gx_text(&ui.c, x + 140, *y - 1, BODY_PX, GX_INK, v);
	*y += 30;
}

static void _page_ready(void) {
	const GxTarget* t = _tgt();
	const GxDrive* d = _sel_drive();
	char v[GX_PATH_MAX + 64], sz[32];
	_title("Ready to install", "Check the choices below, then press Install.");
	int x = CX, y = CY + 84;
	_card(x, y, CW, 186, 0, 0);
	int ry = y + 22;
	gx_fmt(v, sizeof(v), "%s %s (%s)", XENEVA_NAME, XENEVA_VERSION, XENEVA_CODENAME);
	_summary_row(x + 24, &ry, "System", v);
	_summary_row(x + 24, &ry, "Architecture", gx_arch_name[t->arch]);
	_summary_row(x + 24, &ry, "Hardware", t->name);
	if (_llm_on(t))
		gx_fmt(v, sizeof(v), "llmchat with %s", gx_models[ui.model].name);
	else
		gx_strcpy(v, sizeof(v), "Not included");
	_summary_row(x + 24, &ry, "AI assistant", v);
	if (t->kind == GX_KIND_DRIVE && d) {
		gx_size_str(sz, sizeof(sz), d->size);
		gx_fmt(v, sizeof(v), "%s, %s (%s)", d->name, sz, d->path);
		_summary_row(x + 24, &ry, "Write to", v);
	} else {
		_summary_row(x + 24, &ry, "Copy to", ui.dest);
	}

	int wy = y + 208;
	if (t->kind == GX_KIND_DRIVE && d) {
		gx_round_frame(&ui.c, x, wy, CW, 92, 10, GX_FAINT, GX_WEAVE_LINE);
		gx_fill(&ui.c, x, wy + 10, 4, 72, GX_RED);
		gx_text_bold(&ui.c, x + 22, wy + 14, BODY_PX + 1, GX_RED_DEEP, "This erases the whole drive");
		gx_fmt(v, sizeof(v), "All partitions and files on %s will be replaced by Xeneva.", d->name);
		gx_text(&ui.c, x + 22, wy + 38, BODY_PX, GX_INK, v);
		if (_checkbox(x + 22, wy + 62, "I understand, erase it", ui.confirm))
			ui.confirm = !ui.confirm;
	} else {
		gx_text_wrap(&ui.c, x, wy + 4, CW, BODY_PX, 22, GX_INK_SOFT,
					 "Existing files with the same names in that folder are replaced. The data disk is "
					 "fresh, so anything saved in an earlier install there is reset.");
	}
}

static void _page_install(void) {
	GxJob* j = &ui.job;
	char t[128], line[256], a[32], b[32];
	gx_fmt(t, sizeof(t), "Installing %s %s", XENEVA_NAME, XENEVA_VERSION);
	_title(t, NULL);
	uint32_t fa;
	int next, cur = _slide(5000, &fa, &next);
	int sx = CX + (CW - 640) / 2, sy = CY + 50;
	if (_nshots) {
		_shot(&_shots[cur].slide, sx, sy, NULL);
		if (fa)
			gx_blit(&ui.c, &_shots[next].slide, sx, sy, fa);
		gx_text(&ui.c, sx + 2, sy + 308, SMALL_PX, GX_INK_SOFT, _shots[fa > 128 ? next : cur].caption);
	}

	uint64_t done = j->prog.done, total = j->prog.total ? j->prog.total : 1;
	if (done > total)
		done = total;
	int py = sy + 340, pw = CW;
	gx_round(&ui.c, CX, py, pw, 14, 7, GX_WEAVE);
	int fw = (int)((uint64_t)pw * done / total);
	if (fw > 0)
		gx_round(&ui.c, CX, py, fw < 14 ? 14 : fw, 14, 7, GX_RED);
	/* lozenges woven along the filled part */
	for (int lx = CX + 14; lx < CX + fw - 8; lx += 22)
		gx_lozenge(&ui.c, lx, py + 7, 3, GX_RED_DEEP);

	const char* what;
	if (j->t->kind == GX_KIND_DRIVE)
		what = j->prog.total && done < total ? "Writing" : "Finishing";
	else
		what = j->cur[0] ? "Copying" : "Writing the launcher";
	const char* file = j->t->kind == GX_KIND_DRIVE ? (j->model[0] ? "Xeneva and the model" : j->t->files[0]) : j->cur;
	gx_size_str(a, sizeof(a), done);
	gx_size_str(b, sizeof(b), total);
	gx_fmt(line, sizeof(line), "%s %s  \xE2\x80\x94  %s of %s", what, file, a, b);
	gx_text(&ui.c, CX, py + 26, BODY_PX, GX_INK, line);
	uint64_t el = ui.now - j->t0;
	if (el > 1500 && done) {
		double mbs = done / 1e6 / (el / 1000.0);
		uint64_t left = (uint64_t)((total - done) / 1e6 / (mbs > 0.01 ? mbs : 0.01));
		gx_fmt(line, sizeof(line), "%.1f MB/s  \xE2\x80\xA2  about %d:%02d left", mbs, (int)(left / 60), (int)(left % 60));
		gx_text(&ui.c, CX + CW - gx_text_w(SMALL_PX, line), py + 28, SMALL_PX, GX_INK_SOFT, line);
	}
	ui.animating = 1;
	if (j->finished)
		ui.page = PG_DONE;
}

static void _page_done(void) {
	GxJob* j = &ui.job;
	const GxTarget* t = j->t;
	int x = CX, y = CY + 4;
	char line[GX_PATH_MAX + 64];
	if (j->finished > 0) {
		gx_disc(&ui.c, x + 26, y + 26, 26, GX_MUGA);
		gx_check(&ui.c, x + 13, y + 13, 26, GX_WHITE);
		gx_fmt(line, sizeof(line), "%s is ready", XENEVA_NAME);
		gx_text_bold(&ui.c, x + 72, y + 6, 28, GX_INK, line);
		if (t->kind == GX_KIND_DRIVE) {
			gx_fmt(line, sizeof(line), "Remove %s, put it in your %s and power it on.", j->drive.name, t->name);
			gx_text(&ui.c, x + 72, y + 44, BODY_PX, GX_INK_SOFT, line);
			if (j->model[0])
				gx_text(&ui.c, x + 72, y + 70, BODY_PX, GX_INK_SOFT, "To chat with the AI assistant, open Terminal in Xeneva and type llmchat.");
		} else {
			gx_text(&ui.c, x + 72, y + 44, BODY_PX, GX_INK_SOFT, "Start it any time with the launcher in its folder:");
			char p[GX_PATH_MAX];
#ifdef _WIN32
			_join(p, sizeof(p), j->dest, "run.bat");
#else
			_join(p, sizeof(p), j->dest, "run.sh");
#endif
			gx_round_frame(&ui.c, x + 72, y + 72, CW - 72, 40, 8, GX_PAPER, GX_EDGE);
			gx_clip(&ui.c, x + 80, y + 72, CW - 88, 40);
			gx_text(&ui.c, x + 86, y + 83, BODY_PX, GX_INK, p);
			gx_unclip(&ui.c);
			if (_button(x + 72, y + 126, 170, 40, "Launch Xeneva", BTN_PRIMARY, 1)) {
				if (plat_launch(j->dest,
#ifdef _WIN32
								"run.bat"
#else
								"run.sh"
#endif
								))
					gx_strcpy(ui.launch_msg, sizeof(ui.launch_msg), "Could not start the launcher; is QEMU installed?");
				else
					gx_strcpy(ui.launch_msg, sizeof(ui.launch_msg), "Started. The QEMU window opens in a moment.");
			}
			if (ui.launch_msg[0])
				gx_text(&ui.c, x + 260, y + 137, BODY_PX, GX_INK_SOFT, ui.launch_msg);
			if (j->model[0])
				gx_text(&ui.c, x + 72, y + 180, BODY_PX, GX_INK_SOFT, "To chat with the AI assistant, open Terminal in Xeneva and type llmchat.");
		}
	} else {
		gx_lozenge(&ui.c, x + 26, y + 26, 24, GX_RED);
		gx_fill(&ui.c, x + 24, y + 12, 4, 18, GX_WHITE);
		gx_fill(&ui.c, x + 24, y + 34, 4, 4, GX_WHITE);
		gx_text_bold(&ui.c, x + 72, y + 6, 28, GX_INK, j->prog.cancel ? "Installation cancelled" : "Installation failed");
		gx_text_wrap(&ui.c, x + 72, y + 46, CW - 72, BODY_PX, 22, GX_INK_SOFT, j->err[0] ? j->err : "Unknown error.");
	}
	if (_nshots > 1) {
		const GxImage* im = &_shots[0].slide;
		_shot(im, CX + (CW - 640) / 2, WIN_H - FOOT_H - 330 + 8, NULL);
	}
}

/* ---------------------------------------------------------------- footer */

static int _can_next(void) {
	const GxTarget* t = _tgt();
	switch (ui.page) {
	case PG_WELCOME:
	case PG_ARCH:
		return 1;
	case PG_HW:
		return t && _pkg_size(t) > 0;
	case PG_AI:
		return !ui.llm || !_llm_size(t) || _llm_on(t);
	case PG_DEST:
		return t->kind == GX_KIND_QEMU ? ui.dest[0] != 0 : _sel_drive() != NULL;
	case PG_READY:
		return t->kind == GX_KIND_QEMU || (ui.confirm && _sel_drive());
	}
	return 0;
}

static void _enter(int page) {
	ui.page = page;
	ui.dd_open = 0;
	ui.dest_focus = 0;
	if (page == PG_DEST) {
		const GxTarget* t = _tgt();
		if (t->kind == GX_KIND_DRIVE)
			_refresh_drives();
		else
			ui.qemu_found = plat_have_program(t->arch == GX_ARCH_X86_64 ? "qemu-system-x86_64" : "qemu-system-aarch64");
	}
	if (page == PG_READY)
		ui.confirm = 0;
	if (page == PG_INSTALL)
		_start_install();
}

static int _footer(void) {
	int by = WIN_H - FOOT_H + 16, bw = 120, bh = 38;
	int nx = WIN_W - 36 - bw, bx = nx - 12 - bw;
	if (ui.page == PG_INSTALL) {
		if (_button(nx, by, bw, bh, "Cancel", BTN_SECONDARY, !ui.job.prog.cancel))
			ui.job.prog.cancel = 1;
		return 0;
	}
	if (ui.page == PG_DONE)
		return _button(nx, by, bw, bh, "Finish", BTN_PRIMARY, 1);
	if (ui.page > PG_WELCOME && _button(bx, by, bw, bh, "Back", BTN_SECONDARY, 1)) {
		_enter(ui.page - 1);
		return 0;
	}
	if (_button(CX, by, bw, bh, "Quit", BTN_GHOST, 1))
		return 1;
	const char* label = ui.page == PG_READY ? "Install" : "Next";
	if (_button(nx, by, bw, bh, label, BTN_PRIMARY, _can_next()))
		_enter(ui.page + 1);
	return 0;
}

/* ----------------------------------------------------------------- frame */

static int _frame(void) {
	ui.hand = 0;
	ui.animating = 0;
	_chrome();
	/* the drop down list must take the click before the footer sees it */
	int quit = 0;
	switch (ui.page) {
	case PG_WELCOME: _page_welcome(); break;
	case PG_ARCH: _page_arch(); break;
	case PG_HW: _page_hw(); break;
	case PG_AI: _page_ai(); break;
	case PG_DEST:
		if (_tgt()->kind == GX_KIND_DRIVE)
			_page_dest_drive();
		else
			_page_dest_qemu();
		break;
	case PG_READY: _page_ready(); break;
	case PG_INSTALL: _page_install(); break;
	case PG_DONE: _page_done(); break;
	}
	quit = _footer();
	plat_cursor(ui.hand);
	return quit;
}

static void _text_key(const GxEvent* ev) {
	int len = (int)strlen(ui.dest);
	if (ev->type == GX_EV_CHAR) {
		if (ev->ch < 0x20 || ev->ch > 0x7E || len >= GX_PATH_MAX - 2)
			return;
		memmove(ui.dest + ui.dest_caret + 1, ui.dest + ui.dest_caret, (size_t)(len - ui.dest_caret + 1));
		ui.dest[ui.dest_caret++] = (char)ev->ch;
		return;
	}
	switch (ev->key) {
	case GX_KEY_LEFT: if (ui.dest_caret > 0) ui.dest_caret--; break;
	case GX_KEY_RIGHT: if (ui.dest_caret < len) ui.dest_caret++; break;
	case GX_KEY_HOME: ui.dest_caret = 0; break;
	case GX_KEY_END: ui.dest_caret = len; break;
	case GX_KEY_BACKSPACE:
		if (ui.dest_caret > 0) {
			memmove(ui.dest + ui.dest_caret - 1, ui.dest + ui.dest_caret, (size_t)(len - ui.dest_caret + 1));
			ui.dest_caret--;
		}
		break;
	case GX_KEY_DELETE:
		if (ui.dest_caret < len)
			memmove(ui.dest + ui.dest_caret, ui.dest + ui.dest_caret + 1, (size_t)(len - ui.dest_caret));
		break;
	case GX_KEY_ENTER:
	case GX_KEY_ESCAPE: ui.dest_focus = 0; break;
	}
}

#ifndef _WIN32
/*
 * --snapshot DIR: render every page with sample state to DIR/NN-page.ppm
 * without opening a window (for checking the layout and for docs).
 */
#include <stdio.h>
static void _snap_write(const char* dir, int n, const char* name) {
	char p[GX_PATH_MAX];
	gx_fmt(p, sizeof(p), "%s/%02d-%s.ppm", dir, n, name);
	FILE* f = fopen(p, "wb");
	if (!f)
		return;
	fprintf(f, "P6\n%d %d\n255\n", WIN_W, WIN_H);
	for (int i = 0; i < WIN_W * WIN_H; i++) {
		uint32_t v = ui.c.px[i];
		unsigned char rgb[3] = { (unsigned char)(v >> 16), (unsigned char)(v >> 8), (unsigned char)v };
		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
}

static int _snapshot(const char* dir) {
	static uint32_t px[WIN_W * WIN_H];
	ui.c.px = px;
	ui.c.w = WIN_W;
	ui.c.h = WIN_H;
	gx_unclip(&ui.c);
	ui.now = plat_ms();
	_load_shots();
	ui.mx = ui.my = -1;
	int n = 0;

	ui.page = PG_WELCOME; _frame(); _snap_write(dir, n++, "welcome");
	ui.page = PG_ARCH; ui.arch = GX_ARCH_ARM64; ui.mx = CX + 100; ui.my = CY + 200; _frame(); _snap_write(dir, n++, "arch");
	ui.mx = ui.my = -1;
	ui.page = PG_HW; ui.target = 0; _default_dest(); _frame(); _snap_write(dir, n++, "hardware");
	ui.dd_open = 1; _frame(); _snap_write(dir, n++, "hardware-open"); ui.dd_open = 0;
	ui.page = PG_AI; ui.llm = 0; _frame(); _snap_write(dir, n++, "ai-off");
	ui.llm = 1; ui.model = 0; _frame(); _snap_write(dir, n++, "ai-qwen3");

	GxDrive* d = &ui.drives[0];
	memset(ui.drives, 0, sizeof(ui.drives));
	gx_strcpy(d->path, sizeof(d->path), "/dev/sdb"); gx_strcpy(d->name, sizeof(d->name), "SanDisk Ultra");
	gx_strcpy(d->bus, sizeof(d->bus), "USB"); d->size = 31914983424ull; d->removable = 1; d->mounted = 1;
	d = &ui.drives[1];
	gx_strcpy(d->path, sizeof(d->path), "/dev/mmcblk0"); gx_strcpy(d->name, sizeof(d->name), "SD SC16G");
	gx_strcpy(d->bus, sizeof(d->bus), "SD card"); d->size = 15931539456ull; d->removable = 1;
	ui.ndrives = 2; ui.drives_at = ui.now;
	gx_strcpy(ui.drive_sel, sizeof(ui.drive_sel), "/dev/sdb");
	ui.page = PG_DEST; _frame(); _snap_write(dir, n++, "drive");
	ui.page = PG_READY; ui.confirm = 1; _frame(); _snap_write(dir, n++, "ready");

	ui.job.t = _tgt(); ui.job.drive = ui.drives[0]; ui.job.prog.total = 624951296ull; ui.job.prog.done = 262144000ull;
	ui.job.t0 = ui.now - 14000;
	ui.page = PG_INSTALL; _frame(); _snap_write(dir, n++, "installing");
	ui.job.finished = 1; ui.page = PG_DONE; _frame(); _snap_write(dir, n++, "done");

	ui.arch = GX_ARCH_X86_64; ui.target = 3; _default_dest(); ui.qemu_found = plat_have_program("qemu-system-x86_64");
	ui.page = PG_HW; _frame(); _snap_write(dir, n++, "hardware-x86");
	ui.page = PG_DEST; ui.dest_focus = 1; _frame(); _snap_write(dir, n++, "qemu-folder"); ui.dest_focus = 0;
	ui.page = PG_READY; _frame(); _snap_write(dir, n++, "ready-qemu");
	ui.job.t = _tgt(); gx_strcpy(ui.job.dest, sizeof(ui.job.dest), ui.dest); ui.job.finished = 1;
	ui.page = PG_DONE; _frame(); _snap_write(dir, n++, "done-qemu");
	ui.job.finished = -1; gx_strcpy(ui.job.err, sizeof(ui.job.err), "Permission to write /dev/sdb was not granted.");
	ui.job.t = &gx_targets[0]; ui.page = PG_DONE; _frame(); _snap_write(dir, n++, "failed");
	return 0;
}
#endif

int gx_main(int argc, char** argv) {
	char exe[GX_PATH_MAX];
	memset(&ui, 0, sizeof(ui));
	ui.target = -1;
	ui.arch = GX_ARCH_X86_64;

	if (plat_exe_dir(exe, sizeof(exe)))
		gx_strcpy(exe, sizeof(exe), ".");
	_join(ui.images, sizeof(ui.images), exe, "images");
	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "--images") && i + 1 < argc)
			gx_strcpy(ui.images, sizeof(ui.images), argv[++i]);

	const GxAsset* font = _asset("RoLight.ttf");
	if (!font || gx_font_init(font->data))
		return 1;

#ifndef _WIN32
	/* --test-install ID DEST: run a QEMU target's install without a window */
	for (int i = 1; i + 2 < argc; i++)
		if (!strcmp(argv[i], "--test-install")) {
			for (int k = 0; k < gx_target_count; k++)
				if (!strcmp(gx_targets[k].id, argv[i + 1])) {
					ui.target = k;
					gx_strcpy(ui.dest, sizeof(ui.dest), argv[i + 2]);
					GxJob* j = &ui.job;
					memset(j, 0, sizeof(*j));
					j->t = _tgt();
					_pkg_dir(j->t, j->pkg, sizeof(j->pkg));
					gx_strcpy(j->dest, sizeof(j->dest), ui.dest);
					if (j->t->kind != GX_KIND_QEMU)
						return 2;
					/* an optional fourth argument: model index, AI build */
					ui.llm = i + 3 < argc && argv[i + 3][0] >= '0' && argv[i + 3][0] <= '9';
					ui.model = ui.llm ? atoi(argv[i + 3]) : 0;
					if (ui.llm && !_llm_on(j->t)) {
						printf("failed: no AI build or model %d in the package\n", ui.model);
						return 1;
					}
					if (ui.llm) {
						_llm_image(j->t, j->sys, sizeof(j->sys));
						_model_path(ui.model, j->model, sizeof(j->model));
					} else {
						_join(j->sys, sizeof(j->sys), j->pkg, j->t->files[0]);
					}
					_install_thread(j);
					printf("%s: %llu of %llu bytes%s%s\n", j->finished > 0 ? "ok" : "failed",
						   (unsigned long long)j->prog.done, (unsigned long long)j->prog.total, j->err[0] ? ", " : "", j->err);
					return j->finished > 0 ? 0 : 1;
				}
			return 2;
		}
	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "--snapshot") && i + 1 < argc) {
			_default_dest();
			return _snapshot(argv[i + 1]);
		}
#endif

	if (plat_open(GETXENEVA_NAME, WIN_W, WIN_H))
		return 1;
	ui.c.px = plat_pixels();
	ui.c.w = WIN_W;
	ui.c.h = WIN_H;
	gx_unclip(&ui.c);

	ui.now = plat_ms();
	_load_shots();
	_default_dest();

	GxEvent ev;
	for (;;) {
		ui.now = plat_ms();
		if (_frame())
			break;
		plat_present();
		ui.click = 0;

		int got = plat_next_event(&ev, ui.animating ? 33 : 1000);
		if (!got)
			continue;
		if (ev.type == GX_EV_QUIT) {
			if (ui.page == PG_INSTALL && !ui.job.finished) {
				/* closing mid write: stop the worker first */
				ui.job.prog.cancel = 1;
				while (!ui.job.finished)
					plat_sleep(20);
			}
			break;
		}
		switch (ev.type) {
		case GX_EV_MOVE:
			ui.mx = ev.x;
			ui.my = ev.y;
			break;
		case GX_EV_LEAVE:
			ui.mx = ui.my = -1;
			break;
		case GX_EV_DOWN:
			ui.mx = ui.press_x = ev.x;
			ui.my = ui.press_y = ev.y;
			ui.pressed = 1;
			break;
		case GX_EV_UP:
			ui.mx = ev.x;
			ui.my = ev.y;
			if (ui.pressed)
				ui.click = 1;
			ui.pressed = 0;
			break;
		case GX_EV_KEY:
		case GX_EV_CHAR:
			if (ui.page == PG_DEST && ui.dest_focus)
				_text_key(&ev);
			else if (ev.type == GX_EV_KEY && ev.key == GX_KEY_ESCAPE)
				ui.dd_open = 0;
			break;
		}
	}
	return 0;
}

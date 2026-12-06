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
 * Screenshot -- freeze the screen, crop it with the mouse, save a PNG.
 *
 *   scrnshot.exe [SECONDS]     (SECONDS: wait that long before the capture)
 *
 * 1. The frame: DeodhaiXR is asked for the frame on screen
 *    (DEODHAI_MESSAGE_SCREENSHOT): what it composed, in 2D or in the 3D
 *    space alike, without the pointer. It arrives in shared memory.
 * 2. The freeze: a full-screen, always-on-top window shows that frame, so
 *    the desktop stands still under the crop tool (always-on-top windows
 *    stay flat on the screen in 3D mode too). It is DeodhaiXR's screen
 *    overlay (DEODHAI_MESSAGE_SET_OVERLAY): drawn over the taskbar and
 *    every other window, the pointer and the keys come to it alone.
 * 3. The crop: outside the selection the frame is dimmed. Drag on the
 *    frame for a new selection (the whole screen is selected at first),
 *    drag inside it to move it, drag its corners and edges to resize it.
 *    A toolbar follows the selection: Cancel, Done. Enter is Done, Esc is
 *    Cancel.
 * 4. The file: Done writes the selection as a PNG (png.cpp) to a disk that
 *    is not the RAM disk -- the first mounted partition other than "/",
 *    a data disk preferred -- as SCRSHOTS/SHOTnnnn.PNG (the FAT driver
 *    makes 8.3 names), shows where it went, and ends.
 */

#include <stdint.h>
#include <_xeneva.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/_keproc.h>
#include <sys/_kefile.h>
#include <sys/_ketime.h>
#include <sys/_keipcpostbox.h>
#include <sys/mman.h>
#include <chitralekha.h>
#include <widgets/base.h>
#include <widgets/window.h>
#include <font.h>
#include "png.h"

/* ---- look ---- */

#define SS_ACCENT	   0xFF4F8CFF
#define SS_ACCENT_HOT  0xFF6FA2FF
#define SS_PILL		   0xE0181B24 /* translucent dark: labels, toolbar */
#define SS_PILL_EDGE   0xFF3A3F4E
#define SS_TEXT		   0xFFFFFFFF
#define SS_TEXT_DIM	   0xFFB8BDCC
#define SS_BTN		   0xFF2A2F3C
#define SS_BTN_HOT	   0xFF384052
#define SS_BORDER	   0xFFFFFFFF
#define SS_HANDLE	   10 /* corner / edge handle, pixels */
#define SS_GRAB		   9  /* how far from an edge a press still grabs it */
#define SS_TB_H		   40
#define SS_BTN_W	   92
#define SS_BTN_H	   28
#define SS_FONT		   13
#define SS_KEY_ESC	   0x01
#define SS_KEY_ENTER   0x1C
#define SS_KEY_NUMPAD_ENTER 0x1C

enum {
	DRAG_NONE,
	DRAG_NEW,
	DRAG_MOVE,
	DRAG_N,
	DRAG_S,
	DRAG_E,
	DRAG_W,
	DRAG_NE,
	DRAG_NW,
	DRAG_SE,
	DRAG_SW,
};

enum { BTN_NONE, BTN_CANCEL, BTN_DONE };

typedef struct {
	int x, y, w, h;
} SsRect;

static struct {
	ChitralekhaApp* app;
	ChWindow* win;
	uint32_t* fb; /* the window's pixels (shared with DeodhaiXR) */
	uint32_t* shot;
	uint32_t* dim;
	uint16_t shotKey;
	int W, H;

	SsRect sel;
	bool wholeScreen; /* nothing chosen yet: the whole frame */
	int drag;
	int ax, ay;	   /* where the drag started */
	SsRect start;  /* the selection then */
	bool down;
	int hover, pressed;

	/* what the overlays covered when last drawn (repainted under them) */
	SsRect lastOverlay;
	bool dirty;

	char status[160];
	uint32_t statusColor;
	bool busy;
} g;

/* ---- rectangles ---- */

static SsRect rect_union(SsRect a, SsRect b) {
	if (a.w <= 0 || a.h <= 0)
		return b;
	if (b.w <= 0 || b.h <= 0)
		return a;
	int x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
	int x1 = (a.x + a.w) > (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
	int y1 = (a.y + a.h) > (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);
	SsRect r = {x0, y0, x1 - x0, y1 - y0};
	return r;
}

static SsRect rect_clip(SsRect r) {
	if (r.x < 0) {
		r.w += r.x;
		r.x = 0;
	}
	if (r.y < 0) {
		r.h += r.y;
		r.y = 0;
	}
	if (r.x + r.w > g.W)
		r.w = g.W - r.x;
	if (r.y + r.h > g.H)
		r.h = g.H - r.y;
	if (r.w < 0)
		r.w = 0;
	if (r.h < 0)
		r.h = 0;
	return r;
}

static SsRect rect_grow(SsRect r, int by) {
	SsRect o = {r.x - by, r.y - by, r.w + 2 * by, r.h + 2 * by};
	return o;
}

static bool rect_has(SsRect r, int x, int y) {
	return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

/* ---- pixels ---- */

static int clampi(int v, int lo, int hi) {
	return v < lo ? lo : v > hi ? hi : v;
}


static inline uint32_t blend(uint32_t dst, uint32_t src) {
	uint32_t a = src >> 24;
	if (a == 255)
		return src;
	uint32_t ia = 255 - a;
	uint32_t r = (((src >> 16) & 0xFF) * a + ((dst >> 16) & 0xFF) * ia) / 255;
	uint32_t gg = (((src >> 8) & 0xFF) * a + ((dst >> 8) & 0xFF) * ia) / 255;
	uint32_t b = ((src & 0xFF) * a + (dst & 0xFF) * ia) / 255;
	return 0xFF000000u | (r << 16) | (gg << 8) | b;
}

static void fill(int x, int y, int w, int h, uint32_t c) {
	SsRect r = rect_clip((SsRect){x, y, w, h});
	for (int j = 0; j < r.h; j++) {
		uint32_t* p = g.fb + (size_t)(r.y + j) * g.W + r.x;
		for (int i = 0; i < r.w; i++)
			p[i] = blend(p[i], c);
	}
}

/* a rectangle with round corners of radius rad (alpha blended) */
static void fill_round(int x, int y, int w, int h, int rad, uint32_t c) {
	if (rad * 2 > h)
		rad = h / 2;
	for (int j = 0; j < h; j++) {
		int inset = 0;
		int dy = j < rad ? rad - j : (j >= h - rad ? j - (h - rad - 1) : 0);
		if (dy > 0) {
			int k = 0;
			while (k < rad && (rad - k) * (rad - k) + dy * dy > rad * rad)
				k++;
			inset = k;
		}
		fill(x + inset, y + j, w - 2 * inset, 1, c);
	}
}

static int text_w(const char* s) {
	ChFontSetSize(g.app->baseFont, SS_FONT);
	return (int)ChFontGetWidth(g.app->baseFont, (char*)s);
}

static void text(const char* s, int x, int baseline, uint32_t c) {
	ChFontSetSize(g.app->baseFont, SS_FONT);
	ChFontDrawText(g.win->canv, g.app->baseFont, (char*)s, x, baseline, SS_FONT, c);
}

/* ---- layout ---- */

static SsRect toolbar_rect(void) {
	int w = 12 + SS_BTN_W + 8 + SS_BTN_W + 12;
	int x = g.sel.x + g.sel.w - w;
	int y = g.sel.y + g.sel.h + 10;
	if (y + SS_TB_H > g.H - 8)
		y = g.sel.y + g.sel.h - SS_TB_H - 10; /* no room below: inside */
	if (y < 8)
		y = 8;
	if (x < 8)
		x = 8;
	if (x + w > g.W - 8)
		x = g.W - 8 - w;
	SsRect r = {x, y, w, SS_TB_H};
	return r;
}

static SsRect button_rect(int which) {
	SsRect t = toolbar_rect();
	SsRect r = {t.x + 12 + (which == BTN_DONE ? SS_BTN_W + 8 : 0), t.y + (SS_TB_H - SS_BTN_H) / 2, SS_BTN_W,
				SS_BTN_H};
	return r;
}

static SsRect label_rect(void) {
	char s[32];
	snprintf(s, sizeof(s), "%d x %d", g.sel.w, g.sel.h);
	int w = text_w(s) + 20, h = 24;
	int x = g.sel.x, y = g.sel.y - h - 8;
	if (y < 6)
		y = g.sel.y + 8; /* no room above: inside */
	if (x + w > g.W - 6)
		x = g.W - 6 - w;
	SsRect r = {x, y, w, h};
	return r;
}

static const char* hint_text(void) {
	return "Drag to select an area  -  Enter or Done to save  -  Esc to cancel";
}

static SsRect hint_rect(void) {
	int w = text_w(hint_text()) + 32, h = 30;
	SsRect r = {(g.W - w) / 2, 14, w, h};
	return r;
}

static SsRect status_rect(void) {
	int w = text_w(g.status) + 40, h = 40;
	SsRect r = {(g.W - w) / 2, (g.H - h) / 2, w, h};
	return r;
}

/* everything drawn over the frame, as one bounding box */
static SsRect overlay_bounds(void) {
	SsRect r = rect_grow(g.sel, SS_HANDLE);
	r = rect_union(r, rect_grow(toolbar_rect(), 2));
	r = rect_union(r, label_rect());
	r = rect_union(r, hint_rect());
	if (g.status[0])
		r = rect_union(r, status_rect());
	return rect_clip(r);
}

/* ---- painting ---- */

/* the frame under area: bright inside the selection, dimmed outside */
static void paint_frame(SsRect area) {
	area = rect_clip(area);
	int x0 = area.x, x1 = area.x + area.w;
	for (int y = area.y; y < area.y + area.h; y++) {
		uint32_t* dst = g.fb + (size_t)y * g.W;
		const uint32_t* dim = g.dim + (size_t)y * g.W;
		const uint32_t* lit = g.shot + (size_t)y * g.W;
		int a = x0, b = x0; /* [a, b): the bright part of this row */
		if (y >= g.sel.y && y < g.sel.y + g.sel.h) {
			a = clampi(g.sel.x, x0, x1);
			b = clampi(g.sel.x + g.sel.w, x0, x1);
		}
		if (a > x0)
			memcpy(dst + x0, (void*)(dim + x0), (size_t)(a - x0) * 4);
		if (b > a)
			memcpy(dst + a, (void*)(lit + a), (size_t)(b - a) * 4);
		if (x1 > b)
			memcpy(dst + b, (void*)(dim + b), (size_t)(x1 - b) * 4);
	}
}

static void paint_button(int which, const char* label) {
	SsRect r = button_rect(which);
	bool hot = g.hover == which || g.pressed == which;
	uint32_t bg = which == BTN_DONE ? (hot ? SS_ACCENT_HOT : SS_ACCENT) : (hot ? SS_BTN_HOT : SS_BTN);
	fill_round(r.x, r.y, r.w, r.h, 8, bg);
	int tw = text_w(label);
	text(label, r.x + (r.w - tw) / 2, r.y + r.h / 2 + 5, SS_TEXT);
}

static void paint_overlays(void) {
	SsRect s = g.sel;
	/* the border: white, with a dark line outside it for light frames */
	fill(s.x - 2, s.y - 2, s.w + 4, 1, 0x80000000);
	fill(s.x - 2, s.y + s.h + 1, s.w + 4, 1, 0x80000000);
	fill(s.x - 2, s.y - 1, 1, s.h + 2, 0x80000000);
	fill(s.x + s.w + 1, s.y - 1, 1, s.h + 2, 0x80000000);
	fill(s.x - 1, s.y - 1, s.w + 2, 2, SS_BORDER);
	fill(s.x - 1, s.y + s.h - 1, s.w + 2, 2, SS_BORDER);
	fill(s.x - 1, s.y - 1, 2, s.h + 2, SS_BORDER);
	fill(s.x + s.w - 1, s.y - 1, 2, s.h + 2, SS_BORDER);
	/* rule-of-thirds guides while it is being drawn or moved */
	if (g.drag != DRAG_NONE && s.w > 30 && s.h > 30) {
		for (int k = 1; k < 3; k++) {
			fill(s.x + s.w * k / 3, s.y, 1, s.h, 0x60FFFFFF);
			fill(s.x, s.y + s.h * k / 3, s.w, 1, 0x60FFFFFF);
		}
	}
	/* handles: corners and edge middles */
	int hx[3] = {s.x, s.x + s.w / 2, s.x + s.w}, hy[3] = {s.y, s.y + s.h / 2, s.y + s.h};
	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 3; j++) {
			if (i == 1 && j == 1)
				continue;
			int x = hx[i] - SS_HANDLE / 2, y = hy[j] - SS_HANDLE / 2;
			fill(x - 1, y - 1, SS_HANDLE + 2, SS_HANDLE + 2, 0xFF1A1D26);
			fill(x, y, SS_HANDLE, SS_HANDLE, SS_BORDER);
		}

	/* size */
	char sz[32];
	snprintf(sz, sizeof(sz), "%d x %d", s.w, s.h);
	SsRect l = label_rect();
	fill_round(l.x, l.y, l.w, l.h, 8, SS_PILL);
	text(sz, l.x + 10, l.y + 17, SS_TEXT);

	/* toolbar */
	SsRect t = toolbar_rect();
	fill_round(t.x - 1, t.y - 1, t.w + 2, t.h + 2, 13, SS_PILL_EDGE);
	fill_round(t.x, t.y, t.w, t.h, 12, SS_PILL);
	paint_button(BTN_CANCEL, "Cancel");
	paint_button(BTN_DONE, "Done");

	/* what to do */
	if (!g.status[0] && g.drag == DRAG_NONE) {
		SsRect h = hint_rect();
		fill_round(h.x, h.y, h.w, h.h, 15, SS_PILL);
		text(hint_text(), h.x + 16, h.y + 20, SS_TEXT_DIM);
	}
	if (g.status[0]) {
		SsRect r = status_rect();
		fill_round(r.x - 1, r.y - 1, r.w + 2, r.h + 2, 13, g.statusColor);
		fill_round(r.x, r.y, r.w, r.h, 12, 0xF0181B24);
		text(g.status, r.x + 20, r.y + 25, SS_TEXT);
	}
}

/* repaint what the overlays covered before and cover now */
static void repaint(void) {
	SsRect now = overlay_bounds();
	SsRect area = rect_clip(rect_union(g.lastOverlay, now));
	/* the selection itself changes brightness where it moved */
	paint_frame(area);
	paint_overlays();
	g.lastOverlay = now;
	ChWindowUpdate(g.win, area.x, area.y, area.w, area.h, false, true);
	g.dirty = false;
}

static void repaint_all(void) {
	SsRect all = {0, 0, g.W, g.H};
	paint_frame(all);
	paint_overlays();
	g.lastOverlay = overlay_bounds();
	ChWindowUpdate(g.win, 0, 0, g.W, g.H, true, false);
	g.dirty = false;
}

/* ---- saving ---- */

static bool name_has(const char* s, const char* word) {
	for (; *s; s++) {
		const char* a = s;
		const char* b = word;
		while (*a && *b && ((*a | 0x20) == (*b | 0x20)))
			a++, b++;
		if (!*b)
			return true;
	}
	return false;
}

/* the disk to save on: a mounted partition other than the root (the RAM
 * disk); one named like a data disk first */
static bool find_disk(char* out, size_t cap) {
	char first[40] = "";
	XEVDiskInfo disk;
	XEVDiskPartitionInfo part;
	for (int i = 0; i < XE_MAX_STORAGE_DEVICE; i++) {
		memset(&disk, 0, sizeof(disk));
		if (_KeGetStorageDiskInfo((uint8_t)i, &disk) == -1)
			break;
		int parts = disk.num_partition > 0 ? disk.num_partition : 1;
		for (int j = 0; j < parts; j++) {
			memset(&part, 0, sizeof(part));
			if (_KeGetStoragePartitionInfo((uint8_t)i, (uint8_t)j, &part) == -1)
				break;
			part.mountedName[sizeof(part.mountedName) - 1] = 0;
			const char* m = part.mountedName;
			if (!m[0] || !strcmp(m, "/"))
				continue;
			char path[40];
			snprintf(path, sizeof(path), "%s%s", m[0] == '/' ? "" : "/", m);
			int dfd = _KeOpenDir(path);
			if (dfd < 0)
				continue;
			_KeCloseFile(dfd);
			if (name_has(path, "data") || name_has(disk.diskname, "data")) {
				snprintf(out, cap, "%s", path);
				return true;
			}
			if (!first[0])
				snprintf(first, sizeof(first), "%s", path);
		}
	}
	if (!first[0])
		return false;
	snprintf(out, cap, "%s", first);
	return true;
}

static bool file_exists(const char* path) {
	int fd = _KeOpenFile((char*)path, FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return false;
	XEFileStatus st;
	memset(&st, 0, sizeof(st));
	_KeFileStat(fd, &st);
	_KeCloseFile(fd);
	return !(st.filemode & FILE_INVALID);
}

static void set_status(const char* s, uint32_t edge) {
	snprintf(g.status, sizeof(g.status), "%s", s);
	g.statusColor = edge;
	repaint();
}

/* Done: the selection to a PNG on a disk */
static bool save(void) {
	g.busy = true;
	char disk[40];
	if (!find_disk(disk, sizeof(disk))) {
		set_status("No disk to save on: only the RAM disk is mounted. Plug in a USB stick.", 0xFFE5484D);
		g.busy = false;
		return false;
	}
	set_status("Saving...", SS_ACCENT);

	uint8_t* png = NULL;
	size_t len = 0;
	if (XePngEncode(g.shot + (size_t)g.sel.y * g.W + g.sel.x, g.W, g.sel.w, g.sel.h, &png, &len) != 0) {
		set_status("Not enough memory to encode the picture.", 0xFFE5484D);
		g.busy = false;
		return false;
	}

	char dir[64], path[96];
	snprintf(dir, sizeof(dir), "%s/SCRSHOTS", disk);
	int mk = _KeCreateDir(dir); /* already there is fine */
	int n = 1;
	for (; n < 10000; n++) {
		snprintf(path, sizeof(path), "%s/SHOT%04d.PNG", dir, n);
		if (!file_exists(path))
			break;
	}
	int fd = _KeOpenFile(path, FILE_OPEN_CREAT | FILE_OPEN_WRITE);
	bool ok = fd >= 0;
	size_t done = 0;
	while (ok && done < len) {
		size_t chunk = len - done > 65536 ? 65536 : len - done;
		size_t w = _KeWriteFile(fd, png + done, chunk);
		if (w == 0 || w == (size_t)-1)
			ok = false;
		else
			done += w < chunk ? w : chunk;
	}
	if (!ok)
		_KePrint("[screenshot]: %s: mkdir %d, open %d, wrote %d\r\n", path, mk, fd, (int)done);
	if (fd >= 0)
		_KeCloseFile(fd);
	free(png);

	char msg[160];
	if (ok) {
		snprintf(msg, sizeof(msg), "Saved %s  (%d x %d, %u KB)", path, g.sel.w, g.sel.h, (unsigned)((len + 1023) / 1024));
		_KePrint("[screenshot]: %s\r\n", msg);
		set_status(msg, 0xFF30A46C);
	} else {
		snprintf(msg, sizeof(msg), "Could not write %s", path);
		set_status(msg, 0xFFE5484D);
	}
	g.busy = false;
	return ok;
}

/* ---- the end ---- */

static void finish(void) {
	if (g.shotKey)
		_KeUnmapSharedMem(g.shotKey);
	ChWindowCloseWindow(g.win);
	_KeProcessExit();
	while (1)
		_KeProcessSleep(1000);
}

/* ---- input ---- */

static int hit_handle(int x, int y) {
	SsRect s = g.sel;
	bool nearL = x >= s.x - SS_GRAB && x <= s.x + SS_GRAB;
	bool nearR = x >= s.x + s.w - SS_GRAB && x <= s.x + s.w + SS_GRAB;
	bool nearT = y >= s.y - SS_GRAB && y <= s.y + SS_GRAB;
	bool nearB = y >= s.y + s.h - SS_GRAB && y <= s.y + s.h + SS_GRAB;
	bool inX = x >= s.x - SS_GRAB && x <= s.x + s.w + SS_GRAB;
	bool inY = y >= s.y - SS_GRAB && y <= s.y + s.h + SS_GRAB;
	if (nearT && nearL)
		return DRAG_NW;
	if (nearT && nearR)
		return DRAG_NE;
	if (nearB && nearL)
		return DRAG_SW;
	if (nearB && nearR)
		return DRAG_SE;
	if (nearT && inX)
		return DRAG_N;
	if (nearB && inX)
		return DRAG_S;
	if (nearL && inY)
		return DRAG_W;
	if (nearR && inY)
		return DRAG_E;
	return DRAG_NONE;
}

static void drag_to(int x, int y) {
	x = clampi(x, 0, g.W);
	y = clampi(y, 0, g.H);
	SsRect s = g.start;
	int x0 = s.x, y0 = s.y, x1 = s.x + s.w, y1 = s.y + s.h;
	switch (g.drag) {
	case DRAG_NEW:
		x0 = g.ax, y0 = g.ay, x1 = x, y1 = y;
		break;
	case DRAG_MOVE: {
		int dx = x - g.ax, dy = y - g.ay;
		x0 = clampi(s.x + dx, 0, g.W - s.w);
		y0 = clampi(s.y + dy, 0, g.H - s.h);
		x1 = x0 + s.w;
		y1 = y0 + s.h;
		break;
	}
	default:
		if (g.drag == DRAG_N || g.drag == DRAG_NE || g.drag == DRAG_NW)
			y0 = y;
		if (g.drag == DRAG_S || g.drag == DRAG_SE || g.drag == DRAG_SW)
			y1 = y;
		if (g.drag == DRAG_W || g.drag == DRAG_NW || g.drag == DRAG_SW)
			x0 = x;
		if (g.drag == DRAG_E || g.drag == DRAG_NE || g.drag == DRAG_SE)
			x1 = x;
		break;
	}
	if (x1 < x0) {
		int t = x0;
		x0 = x1;
		x1 = t;
	}
	if (y1 < y0) {
		int t = y0;
		y0 = y1;
		y1 = t;
	}
	if (x1 - x0 < 1)
		x1 = x0 + 1;
	if (y1 - y0 < 1)
		y1 = y0 + 1;
	g.sel = (SsRect){x0, y0, x1 - x0, y1 - y0};
	g.dirty = true;
}

static void on_button(int which) {
	if (which == BTN_CANCEL)
		finish();
	if (which == BTN_DONE && save()) {
		_KeProcessSleep(1600);
		finish();
	}
}

static void on_mouse(int x, int y, int buttons) {
	if (g.busy)
		return;
	bool down = (buttons & 1) != 0;
	int over = rect_has(button_rect(BTN_DONE), x, y) ? BTN_DONE
			   : rect_has(button_rect(BTN_CANCEL), x, y) ? BTN_CANCEL
														  : BTN_NONE;
	if (over != g.hover) {
		g.hover = over;
		g.dirty = true;
	}

	if (down && !g.down) { /* press */
		if (g.status[0]) {
			g.status[0] = 0; /* a message goes on the next press */
			g.dirty = true;
		}
		if (over != BTN_NONE) {
			g.pressed = over;
			g.dirty = true;
		} else {
			int h = g.wholeScreen ? DRAG_NONE : hit_handle(x, y);
			if (h != DRAG_NONE)
				g.drag = h;
			else if (!g.wholeScreen && rect_has(g.sel, x, y))
				g.drag = DRAG_MOVE;
			else
				g.drag = DRAG_NEW;
			g.ax = x;
			g.ay = y;
			g.start = g.sel;
		}
	} else if (down && g.drag != DRAG_NONE) { /* drag */
		if (g.drag == DRAG_NEW && abs(x - g.ax) < 3 && abs(y - g.ay) < 3)
			; /* not a drag yet */
		else
			drag_to(x, y);
	} else if (!down && g.down) { /* release */
		int pressed = g.pressed;
		g.pressed = BTN_NONE;
		if (g.drag != DRAG_NONE) {
			if (g.drag == DRAG_NEW && g.sel.w < 4 && g.sel.h < 4)
				g.sel = g.start; /* a click, not a selection */
			else if (g.drag == DRAG_NEW)
				g.wholeScreen = false;
			g.drag = DRAG_NONE;
			g.dirty = true;
		}
		if (pressed != BTN_NONE) {
			g.dirty = true;
			repaint();
			if (pressed == over)
				on_button(pressed);
		}
	}
	g.down = down;
}

static void on_key(int code) {
	if (code & 0x80 || g.busy)
		return; /* releases */
	if ((code & 0x7F) == SS_KEY_ESC)
		on_button(BTN_CANCEL);
	else if ((code & 0x7F) == SS_KEY_ENTER)
		on_button(BTN_DONE);
}

/* ---- the frame ---- */

static void request_frame(void) {
	PostEvent e;
	memset(&e, 0, sizeof(e));
	e.type = DEODHAI_MESSAGE_SCREENSHOT;
	e.from_id = g.app->currentID;
	e.to_id = POSTBOX_ROOT_ID;
	_KeFileIoControl(g.app->postboxfd, POSTBOX_PUT_EVENT, &e);
}

/* ask DeodhaiXR for the frame on screen; false: none came. A desktop
 * still starting up (windows being created, one message per compose
 * pass) can take seconds to get to it: the request is repeated */
static bool capture(void) {
	PostEvent e;
	request_frame();
	uint64_t start = _KeGetCurrentMS(), again = start + 5000;
	while (_KeGetCurrentMS() < start + 20000) {
		if (_KeGetCurrentMS() >= again) {
			request_frame();
			again += 5000;
		}
		memset(&e, 0, sizeof(e));
		int err = _KeFileIoControl(g.app->postboxfd, POSTBOX_GET_EVENT, &e);
		if (err == POSTBOX_NO_EVENT) {
			_KeProcessSleep(5);
			continue;
		}
		if (e.type != DEODHAI_REPLY_SCREENSHOT)
			continue;
		if (!e.dword || !e.dword2 || !e.dword3)
			return false;
		uint16_t key = (uint16_t)e.dword;
		int id = _KeCreateSharedMem(key, 0, 0);
		void* p = id >= 0 ? _KeObtainSharedMem((uint16_t)id, NULL, 0) : NULL;
		/* mapped (or not): DeodhaiXR may let go of its own mapping */
		PostEvent d;
		memset(&d, 0, sizeof(d));
		d.type = DEODHAI_MESSAGE_SCREENSHOT_DONE;
		d.dword = key;
		d.from_id = g.app->currentID;
		d.to_id = POSTBOX_ROOT_ID;
		_KeFileIoControl(g.app->postboxfd, POSTBOX_PUT_EVENT, &d);
		if (!p)
			return false;
		g.shot = (uint32_t*)p;
		g.shotKey = key;
		g.W = (int)e.dword2;
		g.H = (int)e.dword3;
		return true;
	}
	return false;
}

/* the frame outside the selection: darker, a little cooler */
static void make_dim(void) {
	size_t n = (size_t)g.W * g.H;
	g.dim = (uint32_t*)malloc(n * 4);
	if (!g.dim)
		return;
	for (size_t i = 0; i < n; i++) {
		uint32_t p = g.shot[i];
		uint32_t r = ((p >> 16) & 0xFF) * 92 / 256 + 4;
		uint32_t gg = ((p >> 8) & 0xFF) * 92 / 256 + 6;
		uint32_t b = (p & 0xFF) * 92 / 256 + 14;
		g.dim[i] = 0xFF000000u | (r << 16) | (gg << 8) | b;
	}
}

int main(int argc, char* argv[]) {
	memset(&g, 0, sizeof(g));
	g.app = ChitralekhaStartApp(argc, argv);

	/* a delay on the command line, then a moment for the launcher (or
	 * whatever started us) to get off the screen */
	int delay = 0;
	for (int i = 1; i < argc; i++)
		if (argv[i] && argv[i][0] >= '0' && argv[i][0] <= '9')
			delay = atoi(argv[i]);
	_KeProcessSleep((uint64_t)delay * 1000 + 600);

	if (!capture()) {
		_KePrint("[screenshot]: DeodhaiXR gave no frame\r\n");
		_KeProcessExit();
		return 1;
	}
	_KePrint("[screenshot]: frame %dx%d captured\r\n", g.W, g.H);
	make_dim();
	if (!g.dim) {
		_KePrint("[screenshot]: out of memory\r\n");
		_KeUnmapSharedMem(g.shotKey);
		_KeProcessExit();
		return 1;
	}

	g.win = ChCreateWindow(g.app, WINDOW_FLAG_STATIC | WINDOW_FLAG_ALWAYS_ON_TOP, (char*)"Screenshot", 0, 0,
						   g.W, g.H);
	g.win->info->alpha = false;
	/* draw straight into the compositor's copy, like the launcher */
	if (g.win->canv->buffer != g.win->buffer) {
		ChDeAllocateBuffer(g.win->canv);
		g.win->canv->buffer = g.win->buffer;
		g.win->canv->bufferSz = 0;
	}
	g.fb = g.win->buffer;
	ChWindowBroadcastIcon(g.app, (char*)"/icons/shotl.bmp");

	/* above every window (the taskbar, the launcher), all input to us */
	PostEvent o;
	memset(&o, 0, sizeof(o));
	o.type = DEODHAI_MESSAGE_SET_OVERLAY;
	o.dword = g.win->handle;
	o.from_id = g.app->currentID;
	o.to_id = POSTBOX_ROOT_ID;
	_KeFileIoControl(g.app->postboxfd, POSTBOX_PUT_EVENT, &o);

	g.sel = (SsRect){0, 0, g.W, g.H};
	g.wholeScreen = true;
	repaint_all();

	PostEvent e;
	memset(&e, 0, sizeof(e));
	while (1) {
		int handled = 0;
		/* everything queued, then one repaint */
		while (_KeFileIoControl(g.app->postboxfd, POSTBOX_GET_EVENT, &e) != POSTBOX_NO_EVENT) {
			handled++;
			switch (e.type) {
			case DEODHAI_REPLY_MOUSE_EVENT:
				on_mouse((int)e.dword, (int)e.dword2, (int)e.dword3);
				break;
			case DEODHAI_REPLY_KEY_EVENT:
				on_key((int)e.dword);
				break;
			case DEODHAI_REPLY_MOUSE_LEAVE:
				if (g.hover != BTN_NONE) {
					g.hover = BTN_NONE;
					g.dirty = true;
				}
				break;
			case DEODHAI_REPLY_FOCUS_CHANGED:
				ChWindowHandleFocus(g.win, e.dword, e.dword2);
				break;
			default:
				break;
			}
			memset(&e, 0, sizeof(e));
			if (handled > 64)
				break;
		}
		if (g.dirty)
			repaint();
		if (!handled)
			_KeProcessSleep(8);
	}
}

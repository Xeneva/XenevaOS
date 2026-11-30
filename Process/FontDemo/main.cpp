/**
 * BSD 2-Clause License
 *
 * Copyright (c) 2022-2026, Manas Kamal Choudhury
 * All rights reserved.
 *
 * fontdemo -- one sentence in several Indian scripts, shaped by HarfBuzz
 * (Chitralekha font.cpp) and drawn with the Noto fonts in /ftlst.cnf.
 * The script fonts have no Latin letters, so each line is split into
 * runs: Latin words in Calibri, everything else in the script's font.
 * Scroll with the wheel, the arrow / page keys or by dragging the bar.
 */
#include <stdint.h>
#include <_xeneva.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/_keproc.h>
#include <sys/_kefile.h>
#include <sys/_ketime.h>
#include <sys/iocodes.h>
#include <chitralekha.h>
#include <font.h>
#include <draw.h>
#include <keycode.h>
#include <sys/mman.h>
#include <widgets/base.h>
#include <widgets/window.h>

#define WIN_W 660
#define WIN_H 420
#define TOP 30          /* below the title bar */
#define PAD 18
#define BAR_W 8
#define ROW_H 86
#define STEP 40         /* pixels per wheel step / arrow key */

#define COL_BG    0xFFF6F3ECu
#define COL_CARD  0xFFFFFFFFu
#define COL_LINE  0xFFE2DCCFu
#define COL_FG    0xFF1D1B18u
#define COL_MUTED 0xFF7A746Au
#define COL_ACC   0xFF1F4E5Fu
#define COL_BAR   0xFFC9C1B2u

extern void ChWindowPaintTitlebar(ChWindow* win);
extern void ChWindowPaintMainActivity(ChWindow* win);

typedef struct {
	const char* language;   /* English name */
	const char* native;     /* its own name, in its script */
	const char* fontName;   /* Chitralekha font for the script */
	const char* text;       /* "Hello all, from XenevaOS" */
	ChFont* font;
} Sample;

static Sample samples[] = {
	{ "English", "English", CALIBRI, "Hello all, from XenevaOS", NULL },
	{ "Hindi", "हिन्दी", "Noto-Devanagari", "XenevaOS की ओर से सभी को नमस्ते", NULL },
	{ "Assamese", "অসমীয়া", NOTO_BENGALI, "XenevaOS-ৰ পৰা সকলোকে নমস্কাৰ", NULL },
	{ "Tamil", "தமிழ்", "Noto-Tamil", "XenevaOS இலிருந்து அனைவருக்கும் வணக்கம்", NULL },
	{ "Telugu", "తెలుగు", "Noto-Telugu", "XenevaOS నుండి అందరికీ నమస్కారం", NULL },
	{ "Malayalam", "മലയാളം", "Noto-Malayalam", "XenevaOS-ൽ നിന്ന് എല്ലാവർക്കും നമസ്കാരം", NULL },
	{ "Manipuri (Meetei Mayek)", "ꯃꯤꯇꯩꯂꯣꯟ", "Noto-MeeteiMayek", "XenevaOS ꯗꯒꯤ ꯄꯨꯝꯅꯃꯛꯇ ꯈꯨꯔꯨꯝꯖꯔꯤ", NULL },
	{ "Punjabi", "ਪੰਜਾਬੀ", "Noto-Gurmukhi", "XenevaOS ਵੱਲੋਂ ਸਾਰਿਆਂ ਨੂੰ ਸਤ ਸ੍ਰੀ ਅਕਾਲ", NULL },
};
#define NSAMPLES (int)(sizeof(samples) / sizeof(samples[0]))

static ChitralekhaApp* app;
static ChWindow* mainWin;
static ChFont* latin;
static int scrollY;
static int dragging, dragOffset;

static int contentHeight(void) { return 70 + NSAMPLES * ROW_H + PAD; }

static int viewHeight(ChWindow* w) { return (int)w->info->height - TOP; }

static int maxScroll(ChWindow* w) {
	int m = contentHeight() - viewHeight(w);
	return m > 0 ? m : 0;
}

static void setScroll(ChWindow* w, int y) {
	int m = maxScroll(w);
	if (y < 0)
		y = 0;
	if (y > m)
		y = m;
	if (y != scrollY) {
		scrollY = y;
		ChWindowPaint(w);
	}
}

/* Latin letters and digits go to Calibri; spaces and punctuation stay
 * with the run around them */
static int isLatin(unsigned char c) {
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

/* draw one line as runs of Latin and script text; y is the baseline */
static void drawMixed(ChWindow* w, Sample* s, int x, int y, int size, uint32_t col, ChRect* clip) {
	const char* p = s->text;
	char run[256];
	while (*p) {
		int latinRun = isLatin((unsigned char)*p) || !((unsigned char)*p & 0x80);
		int n = 0;
		while (*p && n < (int)sizeof(run) - 1) {
			unsigned char c = (unsigned char)*p;
			int l = isLatin(c);
			int script = (c & 0x80) != 0;
			if ((latinRun && script) || (!latinRun && l))
				break;
			run[n++] = *p++;
		}
		run[n] = 0;
		ChFont* f = (latinRun || !s->font) ? latin : s->font;
		if (!f)
			return;
		ChFontSetSize(f, size);
		ChFontDrawTextClipped(w->canv, f, run, x, y, col, clip);
		x += (int)ChFontGetWidth(f, run);
	}
}

/* a rect clipped to the content area (below the title bar) */
static void rect(ChWindow* w, int x, int y, int rw, int rh, uint32_t col) {
	if (y < TOP) {
		rh -= TOP - y;
		y = TOP;
	}
	if (rh > 0 && rw > 0)
		ChDrawRect(w->canv, x, y, rw, rh, col);
}

static void text(ChWindow* w, ChFont* f, const char* s, int x, int y, int size, uint32_t col, ChRect* clip) {
	if (!f)
		return;
	ChFontSetSize(f, size);
	ChFontDrawTextClipped(w->canv, f, (char*)s, x, y, col, clip);
}

static void FontDemoPaint(ChWindow* w) {
	int W = (int)w->info->width, H = (int)w->info->height;
	ChRect clip = { 0, TOP, W - BAR_W - 4, H - TOP };
	ChDrawRect(w->canv, 0, 0, W, H, COL_BG);

	int y = TOP + PAD - scrollY;
	text(w, latin, "Hello all, from XenevaOS", PAD, y + 26, 22, COL_FG, &clip);
	text(w, latin, "HarfBuzz shaping, Noto fonts, one line per script", PAD, y + 48, 12, COL_MUTED, &clip);
	y += 70;

	for (int i = 0; i < NSAMPLES; i++) {
		Sample* s = &samples[i];
		if (y + ROW_H > TOP && y < H) {
			rect(w, PAD, y, W - 2 * PAD - BAR_W, ROW_H - 10, COL_CARD);
			rect(w, PAD, y + ROW_H - 10, W - 2 * PAD - BAR_W, 1, COL_LINE);
			/* "Hindi · हिन्दी": English name in Calibri, own name in the script */
			char label[64];
			snprintf(label, sizeof(label), "%s", s->language);
			text(w, latin, label, PAD + 12, y + 20, 12, COL_ACC, &clip);
			if (s->font && strcmp(s->native, s->language)) {
				ChFontSetSize(latin, 12);
				int lx = PAD + 12 + (int)ChFontGetWidth(latin, label) + 10;
				text(w, s->font, s->native, lx, y + 20, 12, COL_MUTED, &clip);
			}
			if (!s->font && strcmp(s->fontName, CALIBRI))
				text(w, latin, "(font missing from /ftlst.cnf)", PAD + 12, y + 56, 13, COL_MUTED, &clip);
			else
				drawMixed(w, s, PAD + 12, y + 56, 20, COL_FG, &clip);
		}
		y += ROW_H;
	}

	/* scroll bar: track and thumb */
	int track = H - TOP - 8;
	int content = contentHeight();
	int view = viewHeight(w);
	if (content > view) {
		int thumb = track * view / content;
		if (thumb < 24)
			thumb = 24;
		int ty = TOP + 4 + (track - thumb) * scrollY / maxScroll(w);
		ChDrawRect(w->canv, W - BAR_W - 4, TOP + 4, BAR_W, track, COL_LINE);
		ChDrawRect(w->canv, W - BAR_W - 4, ty, BAR_W, thumb, COL_BAR);
	}

	ChWindowPaintTitlebar(w);
	ChWindowPaintMainActivity(w);
	ChWindowUpdate(w, 0, 0, w->info->width, w->info->height, 1, 0);
}

/* wheel, and dragging or clicking the scroll bar; x, y are window relative */
static void handleScrollMouse(ChWindow* w, int x, int y, int button) {
	int W = (int)w->info->width, H = (int)w->info->height;
	if (button == DEODHAI_MOUSE_MSG_SCROLL_UP) {
		setScroll(w, scrollY - STEP);
		return;
	}
	if (button == DEODHAI_MOUSE_MSG_SCROLL_DOWN) {
		setScroll(w, scrollY + STEP);
		return;
	}
	int track = H - TOP - 8, content = contentHeight(), view = viewHeight(w);
	if (content <= view)
		return;
	int thumb = track * view / content;
	if (thumb < 24)
		thumb = 24;
	int ty = TOP + 4 + (track - thumb) * scrollY / maxScroll(w);
	int down = (button & 1) != 0;
	if (!down) {
		dragging = 0;
		return;
	}
	if (!dragging && x >= W - BAR_W - 10 && y > TOP) {
		if (y >= ty && y < ty + thumb) {
			dragging = 1;
			dragOffset = y - ty;
		} else {
			setScroll(w, scrollY + (y < ty ? -view : view));   /* page */
			return;
		}
	}
	if (dragging && track > thumb)
		setScroll(w, (y - dragOffset - TOP - 4) * maxScroll(w) / (track - thumb));
}

static void WindowHandleMessage(PostEvent* e) {
	switch (e->type) {
	case DEODHAI_REPLY_MOUSE_EVENT: {
		int handle = e->dword4;
		if (e->dword5 == WINDOW_HANDLE_TYPE_NORMAL) {
			ChWindow* mw = ChGetWindowByHandle(mainWin, handle);
			if (mw == mainWin)
				handleScrollMouse(mainWin, e->dword - (int)mainWin->info->x, e->dword2 - (int)mainWin->info->y,
					e->dword3);
			ChWindowHandleMouse(mw, e->dword, e->dword2, e->dword3);
		} else if (e->dword5 == WINDOW_HANDLE_TYPE_POPUP) {
			ChWindow* pw = ChGetPopupWindowByHandle(mainWin, handle);
			ChPopupWindowHandleMouse(pw, e->dword, e->dword2, e->dword3);
		}
		break;
	}
	case DEODHAI_REPLY_KEY_EVENT: {
		int code = e->dword;
		int view = viewHeight(mainWin);
		if (code == KEY_UP)
			setScroll(mainWin, scrollY - STEP);
		else if (code == KEY_DOWN)
			setScroll(mainWin, scrollY + STEP);
		else if (code == KEY_PAGEUP)
			setScroll(mainWin, scrollY - view);
		else if (code == KEY_PAGEDOWN)
			setScroll(mainWin, scrollY + view);
		ChitralekhaProcessKey(e->dword);
		break;
	}
	case DEODHAI_REPLY_FOCUS_CHANGED: {
		ChWindow* fw = ChGetWindowByHandle(mainWin, e->dword2);
		ChWindowHandleFocus(fw, e->dword, e->dword2);
		break;
	}
	case DEODHAI_REPLY_DESTROY_BUFFER:
		ChWindowHandleDestroyBuffer(mainWin);
		break;
	case DEODHAI_REPLY_REINIT_BUFFER: {
		int key = e->dword;
		int id = _KeCreateSharedMem(key, 0, 0);
		void* buffer = _KeObtainSharedMem(id, 0, 0);
		mainWin->app->backbufkey = key;
		mainWin->app->fb = buffer;
		mainWin->buffer = (uint32_t*)buffer;
		mainWin->info->windowReady = 1;
		_KeProcessSleep(100);
		ChDeAllocateBuffer(mainWin->canv);
		mainWin->canv->canvasWidth = mainWin->info->width;
		mainWin->canv->canvasHeight = mainWin->info->height;
		ChAllocateBuffer(mainWin->canv);
		setScroll(mainWin, scrollY);
		ChWindowPaint(mainWin);
		break;
	}
	default:
		break;
	}
	memset(e, 0, sizeof(PostEvent));
}

int main(int argc, char* argv[]) {
	app = ChitralekhaStartApp(argc, argv);
	mainWin = ChCreateWindow(app, WINDOW_FLAG_MOVABLE | WINDOW_FLAG_STYLE_KNOT, (char*)"Font Demo", 70, 40, WIN_W,
							 WIN_H);
	mainWin->ChWinPaint = FontDemoPaint;
	latin = ChInitialiseFont((char*)CALIBRI);
	for (int i = 0; i < NSAMPLES; i++) {
		samples[i].font = ChInitialiseFont((char*)samples[i].fontName);
		if (!samples[i].font)
			_KePrint("[fontdemo] font %s is not loaded \r\n", samples[i].fontName);
	}
	_KePrint("[fontdemo] %d scripts \r\n", NSAMPLES);
	ChWindowPaint(mainWin);

	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));
	setjmp(mainWin->jump);
	while (1) {
		int err = _KeFileIoControl(app->postboxfd, POSTBOX_GET_EVENT, &e);
		WindowHandleMessage(&e);
		if (err == POSTBOX_NO_EVENT)
			_KeProcessSleep(30);
	}
}

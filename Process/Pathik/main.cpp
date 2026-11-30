/**
 * Pathik -- a little traveller for the Maibra demo (Docs/Development/Maibra.md)
 *
 * His home is a meadow in this window. He is not drawn by this app: he is a
 * Maibra element (blocks/pathik.mbk, placed here at start-up), so he can be
 * dragged out. Dragged out he moves: the meadow stays empty until he comes
 * back. Dropped on the desktop he walks along the bottom of the screen
 * (the compositor hosts the same block), dropped on a device portal he walks
 * on the other device's screen, and dropped back on this window he is home.
 *
 * BSD 2-Clause License, Copyright (c) 2022-2026, Manas Kamal Choudhury
 */
#include <stdint.h>
#include <_xeneva.h>
#include <stdio.h>
#include <string.h>
#include <sys/_keproc.h>
#include <sys/_kefile.h>
#include <sys/iocodes.h>
#include <chitralekha.h>
#include <font.h>
#include <keycode.h>
#include <sys/mman.h>
#include <widgets/base.h>
#include <widgets/window.h>
#include <maibra/chmaibra.h>
#include "art.h"

#define PATHIK_W 440
#define PATHIK_H 336
#define SCENE_X 8
#define SCENE_Y 34

/* Libs/Chitralekha/widgets/defaultwindow.cpp */
extern void ChWindowPaintTitlebar(ChWindow* win);
extern void ChWindowPaintMainActivity(ChWindow* win);

static ChitralekhaApp* app;
static ChWindow* mainWin;
static ChFont* font;
static int scene_w, scene_h;
static bool was_home = true;

/* the meadow straight into the window, and a word when he is away */
static void PathikPaint(ChWindow* win) {
	ChDrawRect(win->canv, 0, 0, win->info->width, win->info->height, 0xFF20303Cu);
	ChWindowPaintTitlebar(win);
	uint32_t* px = (uint32_t*)win->canv->buffer + SCENE_Y * win->canv->canvasWidth + SCENE_X;
	pk_draw_meadow(px, (int)win->canv->canvasWidth, scene_w, scene_h);
	bool home = ChMaibraHasElement(win, "pathik") > 0;
	if (!home && font) {
		const char* l1 = "Pathik is out wandering";
		const char* l2 = "drag him back here to bring him home";
		ChFontSetSize(font, 18);
		int w1 = (int)ChFontGetWidth(font, (char*)l1);
		ChFontDrawText(win->canv, font, (char*)l1, SCENE_X + (scene_w - w1) / 2, SCENE_Y + scene_h / 2 - 34, 18,
					   0xFF1E2A3Au);
		ChFontSetSize(font, 12);
		int w2 = (int)ChFontGetWidth(font, (char*)l2);
		ChFontDrawText(win->canv, font, (char*)l2, SCENE_X + (scene_w - w2) / 2, SCENE_Y + scene_h / 2 - 14, 12,
					   0xFF3A4A5Au);
	}
	ChWindowPaintMainActivity(win);
	ChWindowUpdate(win, 0, 0, win->info->width, win->info->height, 1, 0);
	if (home != was_home) {
		_KePrint("[pathik] %s\r\n", home ? "home again" : "out wandering");
		was_home = home;
	}
}

static void WindowHandleMessage(PostEvent* e) {
	/* Maibra: Pathik's frames, him leaving and coming back */
	if (ChMaibraHandleEvent(mainWin, e)) {
		/* he came back: the window repaints with him in it */
		if (!was_home && ChMaibraHasElement(mainWin, "pathik") > 0)
			ChWindowPaint(mainWin);
		memset(e, 0, sizeof(PostEvent));
		return;
	}
	switch (e->type) {
	case DEODHAI_REPLY_MOUSE_EVENT: {
		int handle = e->dword4;
		if (e->dword5 == WINDOW_HANDLE_TYPE_NORMAL) {
			ChWindow* mouseWin = ChGetWindowByHandle(mainWin, handle);
			ChWindowHandleMouse(mouseWin, e->dword, e->dword2, e->dword3);
		} else if (e->dword5 == WINDOW_HANDLE_TYPE_POPUP) {
			ChWindow* pw = ChGetPopupWindowByHandle(mainWin, handle);
			ChPopupWindowHandleMouse(pw, e->dword, e->dword2, e->dword3);
		}
		break;
	}
	case DEODHAI_REPLY_KEY_EVENT:
		ChitralekhaProcessKey(e->dword);
		break;
	case DEODHAI_REPLY_FOCUS_CHANGED: {
		ChWindow* focWin = ChGetWindowByHandle(mainWin, e->dword2);
		ChWindowHandleFocus(focWin, e->dword, e->dword2);
		break;
	}
	case DEODHAI_REPLY_DESTROY_BUFFER:
		ChWindowHandleDestroyBuffer(mainWin);
		break;
	case DEODHAI_REPLY_REINIT_BUFFER:
		ChWindowHandleReinitBuffer(mainWin, e->dword);
		break;
	default:
		break;
	}
	memset(e, 0, sizeof(PostEvent));
}

int main(int argc, char* argv[]) {
	app = ChitralekhaStartApp(argc, argv);
	mainWin = ChCreateWindow(app, WINDOW_FLAG_MOVABLE | WINDOW_FLAG_STYLE_KNOT, "Pathik", 120, 140, PATHIK_W,
							 PATHIK_H);
	mainWin->ChWinPaint = PathikPaint;
	font = ChInitialiseFont((char*)XENEVA_DEFAULT_FONT);
	scene_w = mainWin->info->width - SCENE_X * 2;
	scene_h = mainWin->info->height - SCENE_Y - 8;

	/* he can come back: drops land on the path, wherever on the window */
	ChMaibraAcceptDrops(mainWin);
	ChMaibraSetHome(mainWin, "pathik", SCENE_X, SCENE_Y, scene_w, scene_h);
	/* one Pathik in the world: on the second device (/pathik.cnf "away",
	 * PATHIK_AWAY=1) the meadow waits for him to come */
	bool away = false;
	int cf = _KeOpenFile((char*)"/pathik.cnf", FILE_OPEN_READ_ONLY);
	if (cf >= 0) {
		char c[32];
		memset(c, 0, sizeof(c));
		_KeReadFile(cf, c, sizeof(c) - 1);
		_KeCloseFile(cf);
		away = strstr(c, "away") != NULL;
	}
	if (away)
		was_home = false;
	else if (ChMaibraPlaceElement(mainWin, "/pathik.mbk", SCENE_X, SCENE_Y, scene_w, scene_h) != 0)
		_KePrint("[pathik] /pathik.mbk missing: an empty meadow\r\n");
	ChWindowPaint(mainWin);
	_KePrint("[pathik] window at (%d,%d) %dx%d\r\n", mainWin->info->x, mainWin->info->y, mainWin->info->width,
			 mainWin->info->height);

	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));
	setjmp(mainWin->jump);
	while (1) {
		int err = _KeFileIoControl(app->postboxfd, POSTBOX_GET_EVENT, &e);
		WindowHandleMessage(&e);
		if (err == POSTBOX_NO_EVENT)
			_KePauseThread();
	}
}

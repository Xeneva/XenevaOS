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
 * GLScene: a moving 3D scene through OpenGL ES 1.1 (Libs/GLES) in a
 * Chitralekha window. The GL context draws straight into the window's
 * canvas below the title bar; each frame is GL calls, glFinish, a line of
 * text over it and one dirty-rectangle window update. Whatever renderer
 * the GL table picked (the Vivante 3D core once its backend exists, the
 * CPU renderer until then) the program is the same.
 *
 * Space pauses and resumes. The frame rate and the renderer are shown
 * over the scene and logged every five seconds.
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
#include <sys/_keipcpostbox.h>
#include <chitralekha.h>
#include <keycode.h>
#include <widgets/base.h>
#include <widgets/window.h>
#include "../../Libs/GLES/xegl.h"
#include "scene.h"

#define PAD_X CHITRALEKHA_WINDOW_DEFAULT_PAD_X
#define PAD_Y CHITRALEKHA_WINDOW_DEFAULT_PAD_Y
/* the view sits 16 pixels in from the window's sides: with a view width
 * that is a multiple of 16 every row of it starts on 64 bytes, so a GPU
 * renderer draws straight into the canvas instead of into a buffer of its
 * own that glFinish copies over */
#define VIEW_X 16

static ChitralekhaApp* app;
static ChWindow* mainWin;
static ChFont* font;
static XEGLContext* gl;
static int view_w = 480, view_h = 320;
static bool paused;
static float paused_at;
static uint64_t start_ms, pause_ms;
static int fps_tenths;
static char hud[96];

/* the view's size from the screen's: small screens get a small view */
static void view_size() {
	int fd = _KeOpenFile((char*)"/dev/graph", FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return;
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	_KeFileIoControl(fd, SCREEN_GETWIDTH, &io);
	uint32_t sw = io.uint_1;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	_KeFileIoControl(fd, SCREEN_GETHEIGHT, &io);
	uint32_t sh = io.uint_1;
	_KeCloseFile(fd);
	if (sw >= 1280 && sh >= 720) {
		view_w = 640;
		view_h = 400;
	} else if (sw && sh && (sw < 640 || sh < 480)) {
		view_w = 320;
		view_h = 200;
	}
}

static uint32_t* view_pixels() {
	return mainWin->canv->buffer + PAD_Y * mainWin->canv->canvasWidth + VIEW_X;
}

static float now_seconds() {
	uint64_t ms = (paused ? pause_ms : _KeGetCurrentMS()) - start_ms;
	return (float)ms / 1000.0f;
}

static void frame() {
	SceneDraw(now_seconds());
	glFinish();
	if (font) {
		ChFontSetSize(font, 12);
		ChFontDrawText(mainWin->canv, font, hud, VIEW_X + 8, PAD_Y + 18, 12, 0xFFFFFFFF);
	}
	ChWindowUpdate(mainWin, VIEW_X, PAD_Y, view_w, view_h, false, true);
}

static void toggle_pause() {
	if (!paused) {
		pause_ms = _KeGetCurrentMS();
		paused = true;
	} else {
		start_ms += _KeGetCurrentMS() - pause_ms;
		paused = false;
	}
	(void)paused_at;
}

static void window_close(ChWindow* win, ChWinGlobalControl* ctl) {
	(void)ctl;
	XEGLDestroyContext(gl);
	gl = NULL;
	ChWindowCloseWindow(win);
}

static void handle_message(PostEvent* e) {
	switch (e->type) {
	case DEODHAI_REPLY_MOUSE_EVENT: {
		if (e->dword5 == WINDOW_HANDLE_TYPE_NORMAL) {
			ChWindow* mw = ChGetWindowByHandle(mainWin, e->dword4);
			ChWindowHandleMouse(mw, e->dword, e->dword2, e->dword3);
		}
		break;
	}
	case DEODHAI_REPLY_KEY_EVENT:
		if (e->dword == KEY_SPACE)
			toggle_pause();
		break;
	case DEODHAI_REPLY_FOCUS_CHANGED: {
		ChWindow* fw = ChGetWindowByHandle(mainWin, e->dword2);
		ChWindowHandleFocus(fw, e->dword, e->dword2);
		break;
	}
	default:
		break;
	}
	memset(e, 0, sizeof(PostEvent));
}

int main(int argc, char* argv[]) {
	app = ChitralekhaStartApp(argc, argv);
	view_size();
	mainWin = ChCreateWindow(app, WINDOW_FLAG_MOVABLE, (char*)"3D Scene", 60, 40, view_w + 2 * VIEW_X,
							 view_h + PAD_Y + VIEW_X);
	mainWin->color = 0xFF202020;
	for (int i = 0; i < mainWin->GlobalControls->pointer; i++) {
		ChWinGlobalControl* ctl = (ChWinGlobalControl*)list_get_at(mainWin->GlobalControls, i);
		if (ctl->type == WINDOW_GLOBAL_CONTROL_CLOSE) {
			ctl->ChGlobalActionEvent = window_close;
			break;
		}
	}
	font = ChInitialiseFont((char*)CALIBRI);
	ChWindowPaint(mainWin);

	gl = XEGLCreateContext(view_pixels(), view_w, view_h, (int)mainWin->canv->canvasWidth,
						   XEGL_DEPTH | XEGL_OPAQUE);
	if (!gl) {
		_KePrint("[glscene]: no OpenGL ES context \r\n");
		return 1;
	}
	XEGLMakeCurrent(gl);
	if (!SceneInit()) {
		_KePrint("[glscene]: the scene did not load (GL error %x) \r\n", glGetError());
		return 1;
	}
	SceneResize(view_w, view_h);
	_KePrint("[glscene]: %dx%d, renderer %s, %s \r\n", view_w, view_h, XEGLRendererName(gl),
			 (const char*)glGetString(GL_VERSION));
	snprintf(hud, sizeof(hud), "%s", XEGLRendererName(gl));

	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));
	setjmp(mainWin->jump);
	start_ms = _KeGetCurrentMS();
	uint64_t stat_ms = start_ms;
	int stat_frames = 0;
	while (1) {
		while (_KeFileIoControl(app->postboxfd, POSTBOX_GET_EVENT, &e) != POSTBOX_NO_EVENT)
			handle_message(&e);
		if (!gl || paused) {
			_KeProcessSleep(30);
			continue;
		}
		uint64_t t0 = _KeGetCurrentMS();
		frame();
		stat_frames++;
		uint64_t now = _KeGetCurrentMS();
		if (now - stat_ms >= 1000) {
			fps_tenths = (int)((uint64_t)stat_frames * 10000 / (now - stat_ms));
			snprintf(hud, sizeof(hud), "%s  %d.%d fps  %d triangles", XEGLRendererName(gl),
					 fps_tenths / 10, fps_tenths % 10, SceneTriangles());
			static int logged;
			if ((logged++ % 5) == 0)
				_KePrint("[glscene]: %s \r\n", hud);
			stat_ms = now;
			stat_frames = 0;
		}
		/* about 60 frames a second at most; the compositor gets its turn */
		uint64_t spent = now - t0;
		_KeProcessSleep(spent < 16 ? (int)(16 - spent) : 1);
	}
	return 0;
}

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
 * xewin: DeodhaiXR's window protocol from a Linux program. The message and
 * shared structure layouts are DeodhaiXR's and Chitralekha's
 * (BaseHdr/Ipc/postbox.h PostEvent, Libs/Chitralekha/widgets/window.h
 * ChSharedWinInfo), restated in plain C.
 */

#include "xewin.h"

#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

/* the kernel's native gate: XenevaOS call n is Linux syscall 0x8000 + n */
#define XE_GATE					  0x8000
#define XE_SYS_GET_THREAD_ID	  3
#define XE_SYS_CREATE_SHARED_MEM  9
#define XE_SYS_OBTAIN_SHARED_MEM  10
#define XE_SYS_UNMAP_SHARED_MEM	  11
#define XE_SYS_FILE_IO_CONTROL	  21

#define POSTBOX_CREATE	  401
#define POSTBOX_PUT_EVENT 403
#define POSTBOX_GET_EVENT 404
#define POSTBOX_ROOT_ID	  1

#define DEODHAI_MESSAGE_CREATEWIN	 50
#define DEODHAI_MESSAGE_CLOSE_WINDOW 56
#define DEODHAI_MESSAGE_MOVE_WINDOW	 60
#define DEODHAI_REPLY_WINCREATED	 150
#define DEODHAI_REPLY_MOUSE_EVENT	 151
#define DEODHAI_REPLY_KEY_EVENT		 152
#define DEODHAI_REPLY_WINDOW_CLOSED	 156
#define DEODHAI_REPLY_MOUSE_LEAVE	 157

#define WINDOW_FLAG_MOVABLE (1 << 0)

typedef struct {
	uint8_t type;
	uint16_t to_id;
	uint16_t from_id;
	uint32_t dword, dword2, dword3, dword4, dword5, dword6, dword7, dword8;
	uint32_t* pValue;
	uint32_t* pValue1;
	char* charValue;
	unsigned char* charValue2;
	char charValue3[100];
} PostEvent;

typedef struct __attribute__((packed)) {
	int32_t x, y, w, h;
} XeRect;

typedef struct {
	XeRect rect[256];
	uint32_t rect_count;
	bool dirty;
	bool updateEntireWindow;
	int x, y, width, height;
	bool alpha;
	bool hide;
	double alphaValue;
	bool windowReady;
	bool zoomed;
	bool maximized;
} XeSharedWinInfo;

struct xewin {
	int postbox;
	uint16_t tid;
	uint32_t handle;
	uint16_t shkey;
	uint32_t backkey;
	XeSharedWinInfo* info;
	uint32_t* pixels;
	int w, h;
};

static long xe(long n, long a, long b, long c) {
	return syscall(XE_GATE + n, a, b, c, 0, 0, 0);
}

static void sleep_ms(long ms) {
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

static void put(xewin_t* win, PostEvent* e) {
	e->to_id = POSTBOX_ROOT_ID;
	e->from_id = win->tid;
	xe(XE_SYS_FILE_IO_CONTROL, win->postbox, POSTBOX_PUT_EVENT, (long)e);
}

xewin_t* xewin_create(const char* title, int x, int y, int w, int h) {
	xewin_t* win = (xewin_t*)calloc(1, sizeof(xewin_t));
	if (!win)
		return NULL;
	win->postbox = open("/dev/postbox", O_RDONLY | O_CLOEXEC);
	if (win->postbox < 0) {
		free(win);
		return NULL;
	}
	xe(XE_SYS_FILE_IO_CONTROL, win->postbox, POSTBOX_CREATE, 0);
	win->tid = (uint16_t)xe(XE_SYS_GET_THREAD_ID, 0, 0, 0);
	win->w = w;
	win->h = h;

	PostEvent e;
	memset(&e, 0, sizeof(e));
	e.type = DEODHAI_MESSAGE_CREATEWIN;
	e.dword = (uint32_t)x;
	e.dword2 = (uint32_t)y;
	e.dword3 = (uint32_t)w;
	e.dword4 = (uint32_t)h;
	e.dword5 = WINDOW_FLAG_MOVABLE;
	e.dword6 = 0;
	strncpy(e.charValue3, title ? title : "", sizeof(e.charValue3) - 1);
	put(win, &e);

	/* the compositor may still be starting (a desktop's autorun): wait up
	 * to 30 s for its answer, by the clock. The gate passes the kernel's
	 * int results in a 64-bit register, so -1 (no event) can arrive as
	 * 0xffffffff: anything but our answer means sleep and ask again (a
	 * count of tries alone ran out in milliseconds on real hardware). */
	struct timespec t0, now;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	while (1) {
		memset(&e, 0, sizeof(e));
		xe(XE_SYS_FILE_IO_CONTROL, win->postbox, POSTBOX_GET_EVENT, (long)&e);
		if (e.type == DEODHAI_REPLY_WINCREATED) {
			win->shkey = (uint16_t)e.dword;
			win->backkey = e.dword2;
			win->handle = e.dword3;
			long shid = xe(XE_SYS_CREATE_SHARED_MEM, win->shkey, 0, 0);
			long backid = xe(XE_SYS_CREATE_SHARED_MEM, win->backkey, 0, 0);
			win->info = (XeSharedWinInfo*)xe(XE_SYS_OBTAIN_SHARED_MEM, shid, 0, 0);
			win->pixels = (uint32_t*)xe(XE_SYS_OBTAIN_SHARED_MEM, backid, 0, 0);
			if (!win->info || !win->pixels)
				break;
			win->info->x = x;
			win->info->y = y;
			win->info->width = w;
			win->info->height = h;
			win->info->rect_count = 0;
			win->info->updateEntireWindow = 0;
			win->info->hide = 0;
			return win;
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		if ((now.tv_sec - t0.tv_sec) * 1000L + (now.tv_nsec - t0.tv_nsec) / 1000000L > 30000L)
			break;
		sleep_ms(20);
	}
	close(win->postbox);
	free(win);
	return NULL;
}

uint32_t* xewin_pixels(xewin_t* win) {
	return win->pixels;
}

int xewin_width(xewin_t* win) {
	return win->w;
}

int xewin_height(xewin_t* win) {
	return win->h;
}

void xewin_update(xewin_t* win, int x, int y, int w, int h) {
	XeSharedWinInfo* in = win->info;
	if (x < 0) {
		w += x;
		x = 0;
	}
	if (y < 0) {
		h += y;
		y = 0;
	}
	if (x + w > win->w)
		w = win->w - x;
	if (y + h > win->h)
		h = win->h - y;
	if (w <= 0 || h <= 0)
		return;
	bool whole = x == 0 && y == 0 && w == win->w && h == win->h;
	uint32_t i = __atomic_load_n(&in->rect_count, __ATOMIC_ACQUIRE);
	if (i < 256) {
		in->rect[i].x = x;
		in->rect[i].y = y;
		in->rect[i].w = w;
		in->rect[i].h = h;
		__atomic_store_n(&in->rect_count, i + 1, __ATOMIC_RELEASE);
	}
	/* the pixels and rectangles first, then the flags the compositor reads */
	__atomic_store_n(&in->updateEntireWindow, whole, __ATOMIC_RELEASE);
	__atomic_store_n(&in->dirty, true, __ATOMIC_RELEASE);
}

int xewin_poll(xewin_t* win, xewin_event_t* ev) {
	PostEvent e;
	while (1) {
		memset(&e, 0, sizeof(e));
		long r = xe(XE_SYS_FILE_IO_CONTROL, win->postbox, POSTBOX_GET_EVENT, (long)&e);
		if (r == -1 || e.type == 0)
			return 0;
		memset(ev, 0, sizeof(*ev));
		switch (e.type) {
		case DEODHAI_REPLY_MOUSE_EVENT:
		case DEODHAI_REPLY_MOUSE_LEAVE:
			ev->type = e.type == DEODHAI_REPLY_MOUSE_EVENT ? XEWIN_EVENT_MOUSE : XEWIN_EVENT_LEAVE;
			/* screen coordinates in, window ones out */
			ev->x = (int)e.dword - win->info->x;
			ev->y = (int)e.dword2 - win->info->y;
			ev->buttons = (int)e.dword3;
			return 1;
		case DEODHAI_REPLY_KEY_EVENT:
			ev->type = XEWIN_EVENT_KEY;
			ev->key = (int)e.dword;
			return 1;
		case DEODHAI_REPLY_WINDOW_CLOSED:
			ev->type = XEWIN_EVENT_CLOSED;
			return 1;
		default:
			break; /* focus changes, broadcasts: not ours to act on */
		}
	}
}

void xewin_move(xewin_t* win, int x, int y) {
	PostEvent e;
	memset(&e, 0, sizeof(e));
	e.type = DEODHAI_MESSAGE_MOVE_WINDOW;
	e.dword = (uint32_t)x;
	e.dword2 = (uint32_t)y;
	put(win, &e);
}

void xewin_position(xewin_t* win, int* x, int* y) {
	*x = win->info->x;
	*y = win->info->y;
}

void xewin_close(xewin_t* win) {
	if (!win)
		return;
	PostEvent e;
	memset(&e, 0, sizeof(e));
	e.type = DEODHAI_MESSAGE_CLOSE_WINDOW;
	e.dword = win->handle;
	put(win, &e);
	xe(XE_SYS_UNMAP_SHARED_MEM, win->backkey, 0, 0);
	xe(XE_SYS_UNMAP_SHARED_MEM, win->shkey, 0, 0);
	close(win->postbox);
	free(win);
}

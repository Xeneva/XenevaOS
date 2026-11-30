/**
* BSD 2-Clause License
*
* Copyright (c) 2026, Manas Kamal Choudhury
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
 * maximize.cpp -- maximize and restore of application windows.
 */

#include "maximize.h"
#include "resize.h"
#include <string.h>
#include <sys/_ketime.h>

/* length of the scaling animation */
#define MAXIMIZE_ANIM_MS 220
/* longest time the window stays drawn at its new rectangle while the
 * client has not answered the resize request */
#define MAXIMIZE_HOLD_MS 1500
/* smallest size a restored window may have */
#define MAXIMIZE_MIN_W 160
#define MAXIMIZE_MIN_H 80

typedef struct _maximize_anim_ {
	Window* win;
	uint64_t start;
	Rect from;
	Rect to;
	Rect last;
} MaximizeAnim;

static MaximizeAnim maxAnim;

/**
 * @brief DeodhaiMaximizeUnion -- smallest rectangle holding two rectangles
 */
static Rect DeodhaiMaximizeUnion(const Rect* a, const Rect* b) {
	Rect r;
	int x1 = a->x + a->w > b->x + b->w ? a->x + a->w : b->x + b->w;
	int y1 = a->y + a->h > b->y + b->h ? a->y + a->h : b->y + b->h;
	r.x = a->x < b->x ? a->x : b->x;
	r.y = a->y < b->y ? a->y : b->y;
	r.w = x1 - r.x;
	r.h = y1 - r.y;
	return r;
}

/**
 * @brief DeodhaiMaximizeWorkArea -- the screen area a maximized window
 * fills: the whole screen minus the edge the Namdapha bar sits on
 */
void DeodhaiMaximizeWorkArea(Window* aotList, int screenW, int screenH, Rect* out) {
	out->x = 0;
	out->y = 0;
	out->w = screenW;
	out->h = screenH;
	for (Window* w = aotList; w != NULL; w = w->next) {
		if (!w->title || strcmp(w->title, "switcher") != 0)
			continue;
		WinSharedInfo* bar = (WinSharedInfo*)w->sharedInfo;
		if (bar->width <= 0 || bar->height <= 0)
			break;
		if (bar->height >= bar->width) {
			/* vertical bar on the left or the right edge */
			if (bar->x <= screenW / 2) {
				int edge = bar->x + bar->width;
				if (edge > 0 && edge < screenW) {
					out->x = edge;
					out->w = screenW - edge;
				}
			} else if (bar->x > 0) {
				out->w = bar->x;
			}
		} else {
			/* horizontal bar on the bottom or the top edge */
			if (bar->y >= screenH / 2) {
				if (bar->y > 0)
					out->h = bar->y;
			} else {
				int edge = bar->y + bar->height;
				if (edge > 0 && edge < screenH) {
					out->y = edge;
					out->h = screenH - edge;
				}
			}
		}
		break;
	}
}

/**
 * @brief DeodhaiMaximizeSetState -- record the maximize state on the
 * window and in the shared window information the client reads
 */
static void DeodhaiMaximizeSetState(Window* win, bool maximized) {
	WinSharedInfo* info = (WinSharedInfo*)win->sharedInfo;
	win->maximized = maximized;
	info->maximized = maximized;
}

/**
 * @brief DeodhaiMaximizeToggle -- maximize a window to the work area, or
 * restore a maximized window to the rectangle it had before
 */
bool DeodhaiMaximizeToggle(Window* win, int postbox, const Rect* area, bool animate) {
	if (!win || !area || area->w <= 0 || area->h <= 0)
		return false;
	if (win->flags & (WINDOW_FLAG_STATIC | WINDOW_FLAG_ALWAYS_ON_TOP | WINDOW_FLAG_POPUP |
					  WINDOW_FLAG_NON_RESIZABLE | WINDOW_FLAG_MESSAGEBOX |
					  WINDOW_FLAG_DIALOGBOX | WINDOW_FLAG_BLOCKED))
		return false;
	if (win->resizePending || maxAnim.win)
		return false;
	WinSharedInfo* info = (WinSharedInfo*)win->sharedInfo;
	if (info->hide || info->zoomed)
		return false;

	bool toMax = !win->maximized;
	Rect from;
	from.x = info->x;
	from.y = info->y;
	from.w = info->width;
	from.h = info->height;
	Rect to;
	if (toMax) {
		win->restoreX = from.x;
		win->restoreY = from.y;
		win->restoreW = from.w;
		win->restoreH = from.h;
		to = *area;
	} else {
		to.x = win->restoreX;
		to.y = win->restoreY;
		to.w = win->restoreW < MAXIMIZE_MIN_W ? MAXIMIZE_MIN_W : win->restoreW;
		to.h = win->restoreH < MAXIMIZE_MIN_H ? MAXIMIZE_MIN_H : win->restoreH;
	}

	win->maxPending = toMax ? MAXIMIZE_PENDING_MAXIMIZE : MAXIMIZE_PENDING_RESTORE;
	if (!DeodhaiBeginResize(win, postbox, to.x, to.y, to.w, to.h)) {
		win->maxPending = MAXIMIZE_PENDING_NONE;
		/* same size already: only the position changes */
		if (to.w != info->width || to.h != info->height)
			return false;
		info->x = to.x;
		info->y = to.y;
		DeodhaiMaximizeSetState(win, toMax);
	}

	if (animate) {
		maxAnim.win = win;
		maxAnim.start = _KeGetCurrentMS();
		maxAnim.from = from;
		maxAnim.to = to;
		maxAnim.last = from;
	}
	return true;
}

/**
 * @brief DeodhaiMaximizeResizeDone -- the client answered the resize
 * request: record the maximize state the request was for
 */
void DeodhaiMaximizeResizeDone(Window* win) {
	if (!win || win->maxPending == MAXIMIZE_PENDING_NONE)
		return;
	DeodhaiMaximizeSetState(win, win->maxPending == MAXIMIZE_PENDING_MAXIMIZE);
	win->maxPending = MAXIMIZE_PENDING_NONE;
}

/**
 * @brief DeodhaiMaximizeAnimWindow -- the window being animated
 */
Window* DeodhaiMaximizeAnimWindow() {
	return maxAnim.win;
}

/**
 * @brief DeodhaiMaximizeStep -- advance the animation for this frame
 */
bool DeodhaiMaximizeStep(uint64_t now, Rect* cur, Rect* dirty) {
	Window* win = maxAnim.win;
	if (!win)
		return false;
	uint64_t elapsed = now - maxAnim.start;

	/* the client has answered, or stopped answering (DeodhaiPollResize
	 * cleared the deadline): the window is drawn normally again */
	bool waiting = win->resizePending && win->resizeDeadline != 0;
	if (elapsed >= MAXIMIZE_ANIM_MS && (!waiting || elapsed >= MAXIMIZE_ANIM_MS + MAXIMIZE_HOLD_MS)) {
		*cur = maxAnim.to;
		*dirty = maxAnim.last;
		maxAnim.win = NULL;
		return false;
	}

	/* ease out: 1 - (1 - t)^3, t in 0..1024 */
	int t = elapsed >= MAXIMIZE_ANIM_MS ? 1024 : (int)((elapsed * 1024) / MAXIMIZE_ANIM_MS);
	int64_t inv = 1024 - t;
	int e = 1024 - (int)((inv * inv * inv) >> 20);
	cur->x = maxAnim.from.x + (int)(((int64_t)(maxAnim.to.x - maxAnim.from.x) * e) >> 10);
	cur->y = maxAnim.from.y + (int)(((int64_t)(maxAnim.to.y - maxAnim.from.y) * e) >> 10);
	cur->w = maxAnim.from.w + (int)(((int64_t)(maxAnim.to.w - maxAnim.from.w) * e) >> 10);
	cur->h = maxAnim.from.h + (int)(((int64_t)(maxAnim.to.h - maxAnim.from.h) * e) >> 10);
	if (cur->w < 1)
		cur->w = 1;
	if (cur->h < 1)
		cur->h = 1;
	*dirty = DeodhaiMaximizeUnion(&maxAnim.last, cur);
	maxAnim.last = *cur;
	return true;
}

/**
 * @brief DeodhaiMaximizeForget -- drop the animation of a window that
 * is being closed
 */
void DeodhaiMaximizeForget(Window* win) {
	if (maxAnim.win == win)
		maxAnim.win = NULL;
}

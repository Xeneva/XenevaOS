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
 * Drop shadows, see shadow.h.
 *
 * The shadow of a rectangle blurred by a separable kernel is separable
 * too: alpha(x, y) = A * fx(x) * fy(y), each factor the blurred edge of
 * the window's extent along that axis. fx and fy are smoothsteps over
 * 2 * radius from the image edge (close to a gaussian's integral), so an
 * image is two short tables and one multiply per pixel. Only the ring
 * around the window (reaching DEO_SHADOW_INSET under it, for rounded
 * corners) is ever drawn: four bands.
 *
 * Nine-slice: within K = 2R of an edge the profile ramps, beyond it it is
 * flat. The template T is the shadow of a window whose image is N = 2K + 1
 * square: any shadow pixel within K of two edges equals the T pixel at the
 * same distance from the same edges, and along the flat middle of a side
 * every row (column) of a band equals T's middle one. So a band is a
 * corner piece copied from T, a middle stretched from a one pixel slice of
 * T, and the other corner piece.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <_xeneva.h>
#include <sys/mman.h>
#include "backdirty.h"
#include "render.h"
#include "shadow.h"

extern Window* _get_root_window();

#define R DEO_SHADOW_RADIUS
#define K (2 * R)
#define N (2 * K + 1)
/* band depths in shadow image coordinates: top, bottom, left, right */
#define TB (R - DEO_SHADOW_OFFSET_Y + DEO_SHADOW_INSET)
#define BB (R + DEO_SHADOW_OFFSET_Y + DEO_SHADOW_INSET)
#define LB (R - DEO_SHADOW_OFFSET_X + DEO_SHADOW_INSET)
#define RB (R + DEO_SHADOW_OFFSET_X + DEO_SHADOW_INSET)

/* the shared template and its four edge slices. A slice is the
 * template's middle column (row) repeated S times: rows of 64 bytes, as
 * the 2D engine reads them best, and the same pixels stretched */
#define S 16
static uint32_t* tmpl;
static uint32_t* slice_top;		/* S x TB */
static uint32_t* slice_bottom;	/* S x BB */
static uint32_t* slice_left;	/* LB x S */
static uint32_t* slice_right;	/* RB x S */
static bool tmpl_failed;

static bool wants_shadow(Window* win, WinSharedInfo* info) {
	if (!DeoRenderAccelerated())
		return false;
	if (win->flags & (WINDOW_FLAG_STATIC | WINDOW_FLAG_POPUP | WINDOW_FLAG_ALWAYS_ON_TOP |
					  WINDOW_FLAG_ANIMATED))
		return false;
	if (info->hide || info->zoomed || info->maximized || win->maximized)
		return false;
	return info->width > 0 && info->height > 0;
}

void DeoShadowRelease(Window* win) {
	if (!win->dropShadow)
		return;
	DeoRender()->forget(win->dropShadow);
	_KeMemUnmap(win->dropShadow, (size_t)win->dropShadowImgW * win->dropShadowImgH * 4);
	win->dropShadow = NULL;
	win->dropShadowImgW = win->dropShadowImgH = 0;
}

/* the blurred edge across n pixels: 0 at both ends, 255 from 2R in */
static void edge_profile(uint8_t* p, int n) {
	for (int i = 0; i < n; i++) {
		int d = i < n - 1 - i ? i : n - 1 - i;
		float t = ((float)d + 0.5f) / (float)(2 * R);
		if (t >= 1.0f) {
			p[i] = 255;
			continue;
		}
		p[i] = (uint8_t)(t * t * (3.0f - 2.0f * t) * 255.0f + 0.5f);
	}
}

/* the shadow image of a w x h shadow rectangle into img */
static bool shadow_fill(uint32_t* img, int w, int h) {
	uint8_t* fx = (uint8_t*)malloc((size_t)w);
	uint8_t* fy = (uint8_t*)malloc((size_t)h);
	if (!fx || !fy) {
		free(fx);
		free(fy);
		return false;
	}
	edge_profile(fx, w);
	edge_profile(fy, h);
	for (int y = 0; y < h; y++) {
		uint32_t ay = (uint32_t)DEO_SHADOW_ALPHA * fy[y];
		uint32_t* row = img + (size_t)y * w;
		for (int x = 0; x < w; x++)
			row[x] = ((ay * fx[x] + 32512) / 65025) << 24;
	}
	free(fx);
	free(fy);
	return true;
}

static uint32_t* shadow_alloc(size_t pixels) {
	return (uint32_t*)_KeMemMap(NULL, pixels * 4, 0, 0, MEMMAP_NO_FILEDESC, 0);
}

/* the template and its slices, made on first use */
static bool template_ready() {
	if (tmpl)
		return true;
	if (tmpl_failed)
		return false;
	uint32_t* t = shadow_alloc((size_t)N * N);
	uint32_t* top = shadow_alloc((size_t)S * TB);
	uint32_t* bottom = shadow_alloc((size_t)S * BB);
	uint32_t* left = shadow_alloc((size_t)LB * S);
	uint32_t* right = shadow_alloc((size_t)RB * S);
	if (!t || !top || !bottom || !left || !right || !shadow_fill(t, N, N)) {
		tmpl_failed = true;
		return false;
	}
	for (int i = 0; i < S; i++) {
		for (int y = 0; y < TB; y++)
			top[y * S + i] = t[(size_t)y * N + K];
		for (int y = 0; y < BB; y++)
			bottom[y * S + i] = t[(size_t)(N - BB + y) * N + K];
		for (int x = 0; x < LB; x++)
			left[i * LB + x] = t[(size_t)K * N + x];
		for (int x = 0; x < RB; x++)
			right[i * RB + x] = t[(size_t)K * N + N - RB + x];
	}
	tmpl = t;
	slice_top = top;
	slice_bottom = bottom;
	slice_left = left;
	slice_right = right;
	return true;
}

/* the image for the window's current shadow size (small windows) */
static bool shadow_image(Window* win) {
	int w = win->dropShadowW, h = win->dropShadowH;
	if (win->dropShadow && win->dropShadowImgW == w && win->dropShadowImgH == h)
		return true;
	DeoShadowRelease(win);
	size_t bytes = (size_t)w * h * 4;
	uint32_t* img = shadow_alloc((size_t)w * h);
	if (!img)
		return false;
	if (!shadow_fill(img, w, h)) {
		_KeMemUnmap(img, bytes);
		return false;
	}
	win->dropShadow = img;
	win->dropShadowImgW = w;
	win->dropShadowImgH = h;
	return true;
}

/* the stacking order the shadows were last painted for */
static uint64_t painted_order;

bool DeoShadowTrack() {
	bool changed = false;
	uint64_t order = 1469598103934665603ULL;
	for (Window* win = _get_root_window(); win != NULL; win = win->next) {
		order = (order ^ (uint64_t)(uintptr_t)win) * 1099511628211ULL;
		WinSharedInfo* info = (WinSharedInfo*)win->sharedInfo;
		bool want = wants_shadow(win, info);
		int sx = info->x + DEO_SHADOW_OFFSET_X - R;
		int sy = info->y + DEO_SHADOW_OFFSET_Y - R;
		int sw = info->width + 2 * R;
		int sh = info->height + 2 * R;
		if (want == win->dropShadowOn &&
			(!want || (sx == win->dropShadowX && sy == win->dropShadowY &&
					   sw == win->dropShadowW && sh == win->dropShadowH)))
			continue;
		if (win->dropShadowOn)
			BackDirtyAdd(win->dropShadowX, win->dropShadowY, win->dropShadowW, win->dropShadowH);
		if (want)
			BackDirtyAdd(sx, sy, sw, sh);
		else
			DeoShadowRelease(win);
		win->dropShadowOn = want;
		win->dropShadowX = sx;
		win->dropShadowY = sy;
		win->dropShadowW = sw;
		win->dropShadowH = sh;
		changed = true;
	}
	/* a window raised or lowered: the shadows over windows change sides
	 * (the wallpaper keeps its own, the windows are recomposed) */
	if (order != painted_order) {
		painted_order = order;
		changed = true;
	}
	return changed;
}

void DeoShadowWindowGone(Window* win) {
	if (win->dropShadowOn)
		BackDirtyAdd(win->dropShadowX, win->dropShadowY, win->dropShadowW, win->dropShadowH);
	win->dropShadowOn = false;
	DeoShadowRelease(win);
}

/* one band of the shadow image (image coordinates), cut to the restored
 * rectangle and the canvas */
static void paint_band(DeoSurface* dst, const DeoSurface* img, int ox, int oy, int bx, int by,
					   int bw, int bh, int x, int y, int w, int h) {
	int x0 = ox + bx, y0 = oy + by, x1 = x0 + bw, y1 = y0 + bh;
	if (x0 < x)
		x0 = x;
	if (y0 < y)
		y0 = y;
	if (x1 > x + w)
		x1 = x + w;
	if (y1 > y + h)
		y1 = y + h;
	if (x0 < 0)
		x0 = 0;
	if (y0 < 0)
		y0 = 0;
	if (x1 > dst->width)
		x1 = dst->width;
	if (y1 > dst->height)
		y1 = dst->height;
	if (x1 <= x0 || y1 <= y0)
		return;
	DeoRender()->blit_over(dst, x0, y0, img, x0 - ox, y0 - oy, x1 - x0, y1 - y0);
}

/* a piece copied from the template: image rectangle (px, py, pw, ph) of a
 * shadow at (ox, oy), template origin (tx, ty), cut to the restored
 * rectangle and the canvas */
static void piece_copy(DeoSurface* dst, int ox, int oy, int px, int py, int pw, int ph, int tx,
					   int ty, int x, int y, int w, int h) {
	if (pw <= 0 || ph <= 0)
		return;
	DeoSurface t = {tmpl, N, N, N};
	int x0 = ox + px, y0 = oy + py;
	int x1 = x0 + pw, y1 = y0 + ph;
	int cx0 = x0 > x ? x0 : x, cy0 = y0 > y ? y0 : y;
	int cx1 = x1 < x + w ? x1 : x + w, cy1 = y1 < y + h ? y1 : y + h;
	if (cx0 < 0)
		cx0 = 0;
	if (cy0 < 0)
		cy0 = 0;
	if (cx1 > dst->width)
		cx1 = dst->width;
	if (cy1 > dst->height)
		cy1 = dst->height;
	if (cx1 <= cx0 || cy1 <= cy0)
		return;
	DeoRender()->blit_over(dst, cx0, cy0, &t, tx + (cx0 - x0), ty + (cy0 - y0), cx1 - cx0,
						   cy1 - cy0);
}

/* a piece stretched from an edge slice (sw x sh): along the side only,
 * the slice's depth maps one to one */
static void piece_stretch(DeoSurface* dst, int ox, int oy, int px, int py, int pw, int ph,
						  uint32_t* slice, int sw, int sh, int x, int y, int w, int h) {
	if (pw <= 0 || ph <= 0)
		return;
	DeoSurface s = {slice, sw, sh, sw};
	DeoRender()->stretch_over(dst, ox + px, oy + py, pw, ph, &s, x, y, w, h);
}

/* nine-slice shadow of a W x H shadow rectangle at (ox, oy) */
static void paint_nine(DeoSurface* dst, int ox, int oy, int W, int H, int x, int y, int w,
					   int h) {
	/* top band */
	piece_copy(dst, ox, oy, 0, 0, K, TB, 0, 0, x, y, w, h);
	piece_stretch(dst, ox, oy, K, 0, W - 2 * K, TB, slice_top, S, TB, x, y, w, h);
	piece_copy(dst, ox, oy, W - K, 0, K, TB, N - K, 0, x, y, w, h);
	/* bottom band */
	piece_copy(dst, ox, oy, 0, H - BB, K, BB, 0, N - BB, x, y, w, h);
	piece_stretch(dst, ox, oy, K, H - BB, W - 2 * K, BB, slice_bottom, S, BB, x, y, w, h);
	piece_copy(dst, ox, oy, W - K, H - BB, K, BB, N - K, N - BB, x, y, w, h);
	/* left band, between them */
	piece_copy(dst, ox, oy, 0, TB, LB, K - TB, 0, TB, x, y, w, h);
	piece_stretch(dst, ox, oy, 0, K, LB, H - 2 * K, slice_left, LB, S, x, y, w, h);
	piece_copy(dst, ox, oy, 0, H - K, LB, K - BB, 0, N - K, x, y, w, h);
	/* right band */
	piece_copy(dst, ox, oy, W - RB, TB, RB, K - TB, N - RB, TB, x, y, w, h);
	piece_stretch(dst, ox, oy, W - RB, K, RB, H - 2 * K, slice_right, RB, S, x, y, w, h);
	piece_copy(dst, ox, oy, W - RB, H - K, RB, K - BB, N - RB, N - K, x, y, w, h);
}

/* one window's shadow, the part inside (x, y, w, h) */
static void paint_window(DeoSurface* dst, Window* win, int x, int y, int w, int h) {
	int ox = win->dropShadowX, oy = win->dropShadowY;
	int W = win->dropShadowW, H = win->dropShadowH;
	if (ox >= x + w || oy >= y + h || ox + W <= x || oy + H <= y)
		return;
	/* the usual case: the shared template */
	if (W >= 2 * K && H >= 2 * K && template_ready()) {
		paint_nine(dst, ox, oy, W, H, x, y, w, h);
		return;
	}
	if (!shadow_image(win))
		return;
	DeoSurface img = {win->dropShadow, W, H, W};
	/* the window in image coordinates, less the inset: not drawn */
	int hx0 = LB, hy0 = TB, hx1 = W - RB, hy1 = H - BB;
	if (hx1 <= hx0 || hy1 <= hy0) {
		paint_band(dst, &img, ox, oy, 0, 0, W, H, x, y, w, h);
		return;
	}
	paint_band(dst, &img, ox, oy, 0, 0, W, hy0, x, y, w, h);
	paint_band(dst, &img, ox, oy, 0, hy1, W, H - hy1, x, y, w, h);
	paint_band(dst, &img, ox, oy, 0, hy0, hx0, hy1 - hy0, x, y, w, h);
	paint_band(dst, &img, ox, oy, hx1, hy0, W - hx1, hy1 - hy0, x, y, w, h);
}

void DeoShadowPaint(ChCanvas* canvas, int x, int y, int w, int h) {
	if (!DeoRenderAccelerated())
		return;
	DeoSurface dst = DeoCanvasSurface(canvas);
	DeoRenderBatchBegin();
	for (Window* win = _get_root_window(); win != NULL; win = win->next)
		if (win->dropShadowOn)
			paint_window(&dst, win, x, y, w, h);
	DeoRenderBatchEnd();
}

void DeoShadowPaintOver(ChCanvas* canvas, Window* below, int x, int y, int w, int h) {
	if (!DeoRenderAccelerated() || w <= 0 || h <= 0)
		return;
	DeoSurface dst;
	bool any = false;
	for (Window* win = below->next; win != NULL; win = win->next) {
		if (!win->dropShadowOn)
			continue;
		int ox = win->dropShadowX, oy = win->dropShadowY;
		if (ox >= x + w || oy >= y + h || ox + win->dropShadowW <= x ||
			oy + win->dropShadowH <= y)
			continue;
		if (!any) {
			dst = DeoCanvasSurface(canvas);
			DeoRenderBatchBegin();
			any = true;
		}
		paint_window(&dst, win, x, y, w, h);
	}
	if (any)
		DeoRenderBatchEnd();
}

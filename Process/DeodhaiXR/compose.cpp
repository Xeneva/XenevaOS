/**
* BSD 2-Clause License
*
* @file compose.cpp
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

#include "compose.h"
#include "_fastcpy.h"
#include "backdirty.h"
#include "render.h"
#include "shadow.h"
#include <color.h>
#include <string.h>
#include <xe_neon.h>

extern Window* _get_always_on_top();

#define WIN_MAX_DAMAGE 256

static uint32_t take_damage(WinSharedInfo* info, Rect* out) {
	uint32_t raw = __atomic_load_n(&info->rect_count, __ATOMIC_ACQUIRE);
	for (;;) {
		uint32_t n = raw > WIN_MAX_DAMAGE ? WIN_MAX_DAMAGE : raw;
		memcpy(out, info->rect, n * sizeof(Rect));
		if (__atomic_compare_exchange_n(
				&info->rect_count, &raw, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			return n;
	}
}

static void ack_damage(WinSharedInfo* info) {
	__atomic_store_n(&info->dirty, false, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&info->rect_count, __ATOMIC_SEQ_CST))
		__atomic_store_n(&info->dirty, true, __ATOMIC_RELEASE);
}

/**
 * @brief ClipSubtractAlwaysOnTop -- remove every visible always-on-top
 * window from a clip list, so a normal window never paints over them
 * @param list -- clip rectangles, room for 100 entries
 * @param count -- number of rectangles in list
 */
static void ClipSubtractAlwaysOnTop(Rect* list, int* count) {
	for (Window* top = _get_always_on_top(); top != NULL && *count > 0; top = top->next) {
		WinSharedInfo* topInfo = (WinSharedInfo*)top->sharedInfo;
		if (topInfo->hide)
			continue;
		Rect cut;
		cut.x = topInfo->x;
		cut.y = topInfo->y;
		cut.w = topInfo->width;
		cut.h = topInfo->height;
		ClipSubtractRectList(list, count, &cut);
	}
}

bool is_window_fully_overlapped(WinSharedInfo* curInfo, Window* alwaysOnTop) {
	for (Window* check = alwaysOnTop; check != NULL; check = check->next) {
		WinSharedInfo* info = (WinSharedInfo*)check->sharedInfo;
		if (info->hide)
			continue;
		if (curInfo->x >= info->x && (curInfo->x + curInfo->width <= info->x + info->width) &&
			curInfo->y >= info->y && (curInfo->y + curInfo->height <= info->y + info->height)) {
			return true;
		}
	}
	return false;
}

static bool clip_compose_rect(int* dst_x,
							  int* dst_y,
							  int* w,
							  int* h,
							  int* src_x,
							  int* src_y,
							  int canvas_w,
							  int canvas_h,
							  int src_w,
							  int src_h) {
	if (*dst_x < 0) {
		*w += *dst_x;
		*src_x -= *dst_x;
		*dst_x = 0;
	}
	if (*dst_y < 0) {
		*h += *dst_y;
		*src_y -= *dst_y;
		*dst_y = 0;
	}
	if (*src_x < 0) {
		*w += *src_x;
		*dst_x -= *src_x;
		*src_x = 0;
	}
	if (*src_y < 0) {
		*h += *src_y;
		*dst_y -= *src_y;
		*src_y = 0;
	}
	if (*dst_x >= canvas_w || *dst_y >= canvas_h || *src_x >= src_w || *src_y >= src_h)
		return false;
	if (*w > canvas_w - *dst_x)
		*w = canvas_w - *dst_x;
	if (*h > canvas_h - *dst_y)
		*h = canvas_h - *dst_y;
	if (*w > src_w - *src_x)
		*w = src_w - *src_x;
	if (*h > src_h - *src_y)
		*h = src_h - *src_y;
	return *w > 0 && *h > 0;
}

/* Blend one window rectangle onto the scanout. Glass uses the cached
 * full-window blur at window stride so clip fragments and dirty rects
 * cannot desynchronize blur width from blend width. --axiss */
static void compose_window_rect(ChCanvas* canvas,
								Window* win,
								WinSharedInfo* info,
								int dst_x,
								int dst_y,
								int w,
								int h,
								int src_x,
								int src_y,
								int clip_bottom) {
	int canvas_h = clip_bottom > 0 ? clip_bottom : (int)canvas->canvasHeight;
	if (!clip_compose_rect(&dst_x,
						   &dst_y,
						   &w,
						   &h,
						   &src_x,
						   &src_y,
						   (int)canvas->canvasWidth,
						   canvas_h,
						   info->width,
						   info->height))
		return;

	uint32_t* screen_blur = (win->flags & WINDOW_FLAG_GLASS) ? DeoGetScreenBlur() : NULL;
	if ((win->flags & WINDOW_FLAG_GLASS) && !screen_blur)
		glass_prepare_window(
			win, info, DeoGetBackSurface(), (int)canvas->canvasWidth, (int)canvas->canvasHeight);

	/* plain windows: one rectangle through the renderer (GPU or CPU);
	 * glass windows blend against the blurred backdrop, on the CPU */
	int glass_rows = h;
	if (!(win->flags & WINDOW_FLAG_GLASS)) {
		DeoSurface dsurf = {(uint32_t*)canvas->buffer, (int)canvas->canvasWidth,
							(int)canvas->canvasHeight, (int)canvas->canvasWidth};
		DeoSurface ssurf = {(uint32_t*)win->backBuffer, (int)info->width, (int)info->height,
							(int)info->width};
		DeoRender()->blit_over(&dsurf, dst_x, dst_y, &ssurf, src_x, src_y, w, h);
		glass_rows = 0;
	} else {
		/* the CPU blends onto the canvas: a batch's queue goes first */
		DeoRenderBatchFlush();
	}
	for (int i = 0; i < glass_rows; i++) {
		uint32_t* canvas_row =
			(uint32_t*)(canvas->buffer + (dst_y + i) * canvas->canvasWidth + dst_x);
		uint32_t* backbuff = (uint32_t*)(win->backBuffer + (src_y + i) * info->width + src_x);
		if (win->flags & WINDOW_FLAG_GLASS) {
			uint32_t* blur_row = NULL;
			if (screen_blur)
				blur_row = screen_blur + (dst_y + i) * canvas->canvasWidth + dst_x;
			else if (win->glassBlur)
				blur_row = win->glassBlur + (src_y + i) * info->width + src_x;
			if (blur_row)
				_blend_scanline_glass_neon(canvas_row, backbuff, blur_row, w);
			else
				__pixel_blend_neon(canvas_row, backbuff, w);
		} else {
			__pixel_blend_neon(canvas_row, backbuff, w);
		}
	}
	/* these pixels are the window's again: the shadows of the windows
	 * above fall on them */
	DeoShadowPaintOver(canvas, win, dst_x, dst_y, w, h);
	AddDirtyClip(dst_x, dst_y, w, h);
}

static int window_clip_bottom(ChCanvas* canvas, Window* win) {
	if (win->flags & WINDOW_FLAG_STATIC)
		return (int)canvas->screenHeight;
	return (int)canvas->screenHeight - 70;
}
/**
 * @brief Check for small area updates !! not entire window
*/
void _compose_dirty_area_(ChCanvas* canvas, Window* win, Window* focusedWin, WinSharedInfo* info) {
	Window* alwaysOnTop = _get_always_on_top();

	if (WinSharedFlagLoad(&info->dirty) && info->rect_count > 0) {
		if (is_window_fully_overlapped(info, alwaysOnTop)) {
			/* Defer, don't drop: clearing here loses the update forever
			 * if the occlusion ends (e.g. launcher grid closes). The client
			 * caps at 256 rects, so a persistently occluded window still
			 * bounds memory; transient occlusion replays correctly. */
			return;
		}

		Rect damage[WIN_MAX_DAMAGE];
		uint32_t damage_count = take_damage(info, damage);
		int clip_bottom = window_clip_bottom(canvas, win);
		for (int k = 0; k < damage_count; k++) {
			int r_x = damage[k].x;
			int r_y = damage[k].y;
			int r_w = damage[k].w;
			int r_h = damage[k].h;
			if (r_w <= 0 || r_h <= 0)
				continue;

			Rect r1;
			Rect r2;
			r1.x = info->x + r_x;
			r1.y = info->y + r_y;
			r1.w = r_w;
			r1.h = r_h;
			Rect clipRect[100];
			int clipCount = 0;
			Window* clipWin = NULL;
			WinSharedInfo* clipInfo = NULL;

			if (info->alpha) {
				clipRect[0] = r1;
				clipCount = 1;
				ClipSubtractAlwaysOnTop(clipRect, &clipCount);
				for (int l = 0; l < clipCount; l++) {
					int dst_x = clipRect[l].x, dst_y = clipRect[l].y;
					int w = clipRect[l].w, h = clipRect[l].h;
					int sx = dst_x - info->x, sy = dst_y - info->y;
					if (!clip_compose_rect(&dst_x,
										   &dst_y,
										   &w,
										   &h,
										   &sx,
										   &sy,
										   (int)canvas->canvasWidth,
										   clip_bottom,
										   info->width,
										   info->height))
						continue;
					DeoSurface dsurf = {(uint32_t*)canvas->buffer, (int)canvas->canvasWidth,
										(int)canvas->canvasHeight, (int)canvas->canvasWidth};
					DeoSurface ssurf = {(uint32_t*)win->backBuffer, (int)info->width,
										(int)info->height, (int)info->width};
					DeoRender()->blit_alpha(&dsurf, dst_x, dst_y, &ssurf, sx, sy, w, h,
											info->alphaValue);
					AddDirtyClip(dst_x, dst_y, w, h);
				}
			} else {
				clipRect[0] = r1;
				clipCount = 1;
				ClipSubtractAlwaysOnTop(clipRect, &clipCount);

				if (focusedWin != win) {
					for (clipWin = win; clipWin != NULL; clipWin = clipWin->next) {
						clipInfo = (WinSharedInfo*)clipWin->sharedInfo;
						if (clipWin == win)
							continue;
						if (clipInfo->hide)
							continue;
						r2.x = clipInfo->x;
						r2.y = clipInfo->y;
						r2.w = clipInfo->width;
						r2.h = clipInfo->height;

						ClipSubtractRectList(clipRect, &clipCount, &r2);
					}
				}

				for (int l = 0; l < clipCount; l++) {
					int k_x = clipRect[l].x;
					int k_y = clipRect[l].y;
					int k_w = clipRect[l].w;
					int k_h = clipRect[l].h;
					int src_x = k_x - info->x;
					int src_y = k_y - info->y;
					compose_window_rect(
						canvas, win, info, k_x, k_y, k_w, k_h, src_x, src_y, clip_bottom);
				}
			}
		}
		info->rect_count = 0;
		WinSharedFlagStore(&info->dirty, false);
		ack_damage(info);
	}
}

/**
 * @brief compose_window_zoomed -- stretched-fill upscale of a window
 * buffer into the compose canvas (the back surface the GPU flush
 * presents from), honoring WinSharedInfo->zoomed. Fullscreen dirty is
 * published by the caller so transfer moves the whole frame.
 * The whole buffer (titlebar chrome included) stretches: the bar stays
 * visible and its buttons stay clickable via remapped input.
 * Nearest-neighbor, through the renderer's stretch (GPU or NEON).
 */
void compose_window_zoomed(ChCanvas* canvas, Window* win, WinSharedInfo* info) {
	if (!canvas->buffer || !win->backBuffer || info->width <= 0 || info->height <= 0)
		return;
	DeoSurface dst = DeoCanvasSurface(canvas);
	DeoSurface src = {(uint32_t*)win->backBuffer, info->width, info->height, info->width};
	DeoRender()->stretch_over(&dst, 0, 0, dst.width, dst.height, &src, 0, 0, dst.width,
							  dst.height);
}

/**
 * @brief compose_window_scaled_to -- scales the window's own buffer
 * (src_w x src_h) to (dw x dh) and alpha-blends it onto the canvas at
 * (dst_x, dst_y), through the renderer (GPU stretch or the NEON loop).
 * @param src_w, src_h -- ORIGINAL size of win->backBuffer (not info->width/height,
 *                        those change while resizing)
 * @param dst_x, dst_y -- top-left of the scaled window on the canvas
 * @param dw, dh -- size to scale to
 */
void compose_window_scaled_to(
	ChCanvas* canvas, Window* win, int src_w, int src_h, int dst_x, int dst_y, int dw, int dh) {
	compose_window_scaled_to_clip(canvas, win, src_w, src_h, dst_x, dst_y, dw, dh, 0, 0,
								  (int)canvas->canvasWidth, (int)canvas->canvasHeight);
}

/**
 * @brief compose_window_scaled_to_clip -- as compose_window_scaled_to,
 * writing only inside (clip_x, clip_y, clip_w, clip_h)
 */
void compose_window_scaled_to_clip(ChCanvas* canvas,
								   Window* win,
								   int src_w,
								   int src_h,
								   int dst_x,
								   int dst_y,
								   int dw,
								   int dh,
								   int clip_x,
								   int clip_y,
								   int clip_w,
								   int clip_h) {
	if (dw <= 0 || dh <= 0 || src_w <= 0 || src_h <= 0 || !canvas->buffer || !win->backBuffer)
		return;
	DeoSurface dst = DeoCanvasSurface(canvas);
	DeoSurface src = {(uint32_t*)win->backBuffer, src_w, src_h, src_w};
	DeoRender()->stretch_over(&dst, dst_x, dst_y, dw, dh, &src, clip_x, clip_y, clip_w, clip_h);
}

/**
 * @brief _compose_entire_window_ -- composes an entire window to canvas
 * @param canvas -- Pointer to Deodhai canvas
 * @param win -- Pointer to main window to compose
 * @param  _window_update_all_ -- update all bit
 * @param info -- Pointer to main window info struct
 * @param focusedWin -- focused window pointer
 * @param _window_moving_ -- window moving bit
 * @param _shadow_update -- shadow update bit which tells if we need to update
 * shadows or not
 */
void _compose_entire_window(ChCanvas* canvas,
							Window* win,
							bool _window_update_all_,
							WinSharedInfo* info,
							Window* focusedWin,
							bool _window_moving_,
							bool _shadow_update) {
	Window* alwaysOnTop = _get_always_on_top();

	if ((win != NULL && _window_update_all_) ||
		(info->rect_count == 0 && WinSharedFlagLoad(&info->updateEntireWindow))) {
		if (is_window_fully_overlapped(info, alwaysOnTop)) {
			/* Same deferral: a dropped entire-window update (e.g. a new
			 * window opening under the open launcher grid) must survive
			 * until the occlusion ends, or the window stays blank until
			 * some later hover happens to repaint it. */
			return;
		}
		//int winx = info->x;
		//int winy = info->y;
		int width = info->width;
		int height = info->height;
		int shad_w = width + SHADOW_SIZE * 2;
		int shad_h = height + SHADOW_SIZE * 2;
		int clip_bottom = window_clip_bottom(canvas, win);

		/**if ((info->x - SHADOW_SIZE) <= 0) {
			info->x = 5 + SHADOW_SIZE;
			winx = info->x;
			glass_invalidate(win);
		}

		if ((info->y - SHADOW_SIZE) <= 0) {
			info->y = 5 + SHADOW_SIZE;
			winy = info->y;
			glass_invalidate(win);
		}**/
		int clampX = info->x, clampY = info->y;
		WindowClampToScreen(
			&clampX, &clampY, width, height, (int)canvas->screenWidth, (int)canvas->screenHeight);
		if (clampX != info->x || clampY != info->y) {
			info->x = clampX;
			info->y = clampY;
			glass_invalidate(win);
		}

		/**if ((info->x + 24) >= (int)canvas->screenWidth)
			info->x = canvas->screenWidth - 24;

		if ((info->y + 24) >= (int)canvas->screenHeight)
			info->y = canvas->screenHeight - 24;**/
		int winx = info->x;
		int winy = info->y;

#ifdef SHADOW_ENABLED
		if (((info->x - SHADOW_SIZE) + shad_w) >= canvas->screenWidth)
			shad_w = canvas->screenWidth - (info->x - SHADOW_SIZE);

		if (((info->y - SHADOW_SIZE) + shad_h) >= canvas->screenHeight)
			shad_h = canvas->screenHeight - (info->y - SHADOW_SIZE);
#endif
		if ((win->flags & WINDOW_FLAG_ANIMATED)) {
			/* the animations draw with the CPU */
			DeoRenderBatchFlush();
			if (win->flags & WINDOW_FLAG_ANIMATION_FADE_IN)
				FadeInAnimationWindow(canvas, win, info, winx, winy, shad_w, shad_h);

			if (win->flags & WINDOW_FLAG_ANIMATION_FADE_OUT)
				FadeOutAnimationWindow(canvas, win, info, winx, winy, shad_w, shad_h);
		} else {
			Rect r1;
			Rect r2;
			r1.x = winx - SHADOW_SIZE;
			r1.y = winy - SHADOW_SIZE;
			r1.w = width + SHADOW_SIZE * 2;
			r1.h = height + SHADOW_SIZE * 2;

			Rect clip[100];
			clip[0] = r1;
			int clipCount = 1;
			ClipSubtractAlwaysOnTop(clip, &clipCount);
			Window* clipWin = NULL;
			WinSharedInfo* clipInfo = NULL;

			for (clipWin = win; clipWin != NULL; clipWin = clipWin->next) {
				clipInfo = (WinSharedInfo*)clipWin->sharedInfo;

				if (clipWin == win)
					continue;
				if (clipInfo->hide)
					continue;

				r2.x = clipInfo->x;
				r2.y = clipInfo->y;
				r2.w = clipInfo->width;
				r2.h = clipInfo->height;

				ClipSubtractRectList(clip, &clipCount, &r2);
			}

			(void)focusedWin;
			(void)_shadow_update;
			(void)_window_moving_;

			for (int k = 0; k < clipCount; k++) {
				int k_x = clip[k].x;
				int k_y = clip[k].y;
				int k_w = clip[k].w;
				int k_h = clip[k].h;
				int diffx = k_x - info->x;
				int diffy = k_y - info->y;
				compose_window_rect(
					canvas, win, info, k_x, k_y, k_w, k_h, diffx, diffy, clip_bottom);
			}
		}
		if (!(win->flags & WINDOW_FLAG_ANIMATED)) {
			if (WinSharedFlagLoad(&info->updateEntireWindow))
				WinSharedFlagStore(&info->updateEntireWindow, false);
			if (!info->windowReady) {
				info->windowReady = 1;
			}
		}
	}
}

/**
 * @brief _compose_always_on_top_dirty -- compose always on top window's dirty rectangles
 * @param canvas -- Pointer to canvas
 * @param info -- Pointer to window's shared info
 * @param _window_moving_ -- window moving bit
 * @param focusedWin -- Pointer to focused Window
 * @param win -- Pointer to main window
 */
void _compose_always_on_top_dirty(
	ChCanvas* canvas, WinSharedInfo* info, bool _window_moving_, Window* focusedWin, Window* win) {
	if (WinSharedFlagLoad(&info->dirty) && info->rect_count > 0) {
		int clip_bottom = (int)canvas->canvasHeight;
		for (int k = 0; k < info->rect_count; k++) {
			int r_x = info->rect[k].x;
			int r_y = info->rect[k].y;
			int r_w = info->rect[k].w;
			int r_h = info->rect[k].h;
			if (r_w <= 0 || r_h <= 0)
				continue;

			Rect r1;
			Rect r2;
			r1.x = info->x + r_x;
			r1.y = info->y + r_y;
			r1.w = r_w;
			r1.h = r_h;
			Rect clipRect[100];
			int clipCount = 0;
			Window* clipWin = NULL;
			WinSharedInfo* clipInfo = NULL;
			uint32_t* surfaceBuffer = DeoGetBackSurface();
			if (info->alpha && !_window_moving_) {
				int dst_x = r1.x, dst_y = r1.y, w = r_w, h = r_h, sx = r_x, sy = r_y;
				if (clip_compose_rect(&dst_x,
									  &dst_y,
									  &w,
									  &h,
									  &sx,
									  &sy,
									  (int)canvas->canvasWidth,
									  clip_bottom,
									  info->width,
									  info->height)) {
					for (int j = 0; j < h; j++) {
						for (int i = 0; i < w; i++) {
							uint32_t* dst =
								(uint32_t*)(canvas->buffer + (dst_y + j) * canvas->canvasWidth +
											dst_x + i);
							uint32_t bg =
								*(surfaceBuffer + (dst_y + j) * canvas->canvasWidth + dst_x + i);
							uint32_t src =
								*((uint32_t*)(win->backBuffer + (sy + j) * info->width + sx + i));
							*dst = ChColorAlphaBlend2(bg, src);
						}
					}
					AddDirtyClip(dst_x, dst_y, w, h);
				}
			} else {
				clipRect[0] = r1;
				clipCount = 1;

				if (focusedWin != win) {
					for (clipWin = win; clipWin != NULL; clipWin = clipWin->next) {
						clipInfo = (WinSharedInfo*)clipWin->sharedInfo;
						if (clipWin == win)
							continue;
						if (clipInfo->hide)
							continue;
						r2.x = clipInfo->x;
						r2.y = clipInfo->y;
						r2.w = clipInfo->width;
						r2.h = clipInfo->height;

						ClipSubtractRectList(clipRect, &clipCount, &r2);
					}
				}

				for (int l = 0; l < clipCount; l++) {
					int k_x = clipRect[l].x;
					int k_y = clipRect[l].y;
					int k_w = clipRect[l].w;
					int k_h = clipRect[l].h;
					int src_x = k_x - info->x;
					int src_y = k_y - info->y;
					compose_window_rect(
						canvas, win, info, k_x, k_y, k_w, k_h, src_x, src_y, clip_bottom);
				}
			}
		}
		info->rect_count = 0;
		WinSharedFlagStore(&info->dirty, false);
	}
}

/**
 * @brief _compose_always_on_top_entire -- compose entire always on top window
 */
void _compose_always_on_top_entire(ChCanvas* canvas,
								   Window* win,
								   bool _always_on_top_update,
								   bool _window_moving_,
								   WinSharedInfo* info,
								   Window* rootWin) {
	(void)_window_moving_;
	(void)rootWin;
	if ((win != NULL && _always_on_top_update) ||
		(info->rect_count == 0 && WinSharedFlagLoad(&info->updateEntireWindow))) {
		int winx = info->x;
		int winy = info->y;
		int width = info->width;
		int height = info->height;
		int clip_bottom = (int)canvas->canvasHeight;

		if (info->x < 0) {
			info->x = 5;
			winx = info->x;
			glass_invalidate(win);
		}

		if (info->y < 0) {
			info->y = 5;
			winy = info->y;
			glass_invalidate(win);
		}

		uint32_t* surfaceBuffer = DeoGetBackSurface();
		if (info->alpha) {
			int dst_x = winx, dst_y = winy, w = width, h = height, sx = 0, sy = 0;
			if (clip_compose_rect(&dst_x,
								  &dst_y,
								  &w,
								  &h,
								  &sx,
								  &sy,
								  (int)canvas->canvasWidth,
								  clip_bottom,
								  info->width,
								  info->height)) {
				for (int j = 0; j < h; j++) {
					for (int i = 0; i < w; i++) {
						uint32_t* dst = (uint32_t*)(canvas->buffer +
													(dst_y + j) * canvas->canvasWidth + dst_x + i);
						uint32_t bg =
							*(surfaceBuffer + (dst_y + j) * canvas->canvasWidth + dst_x + i);
						uint32_t src =
							*((uint32_t*)(win->backBuffer + (sy + j) * info->width + sx + i));
						*dst = ChColorAlphaBlend2(bg, src);
					}
				}
				AddDirtyClip(dst_x, dst_y, w, h);
			}
		} else {
			/* Moving a lower window restores wallpaper at its old position.
			 * Redraw the entire overlay, not just its new overlap: otherwise
			 * the old dock/clock pixels remain erased or fragmented. Normal
			 * windows cannot occlude this layer, and the compositor must not
			 * append damage into the client's shared rectangle queue. */
			compose_window_rect(canvas, win, info, winx, winy, width, height, 0, 0, clip_bottom);
		}

		if (win->animFrameCount == 0)
			WinSharedFlagStore(&info->updateEntireWindow, false);

		if (!info->windowReady)
			info->windowReady = 1;
	}
}

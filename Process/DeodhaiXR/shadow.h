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

#ifndef __DEO_SHADOW_H__
#define __DEO_SHADOW_H__

#include <chitralekha.h>
#include "window.h"

/*
 * Drop shadows: a soft dark halo under every normal window, a little
 * lower than the window, so windows seem to float above the desktop.
 * Drawn only while a GPU composes (DeoRenderAccelerated()); with the CPU
 * renderer they are off and cost nothing.
 *
 * A shadow is blended onto the canvas, and blending twice darkens, so a
 * shadow is only ever painted right after the wallpaper under it was
 * restored (DeodhaiBackSurfaceUpdate -> DeoShadowPaint). Every frame
 * DeoShadowTrack compares each window's shadow rectangle with the one it
 * was painted at; when it changed (moved, resized, shown, hidden,
 * shadows switched off) the old and the new rectangle are given back to
 * the wallpaper restore and every window is recomposed over them.
 *
 * A shadow falls on the wallpaper and on every window below its window.
 * The same rule holds there: whenever composition rewrites part of a
 * window (compose_window_rect: an opaque window replaces what was there),
 * DeoShadowPaintOver blends the shadows of the windows above it onto just
 * that part. The pieces of a window composition draws leave out the
 * windows above it, so a shadow never lands on its own window or on one
 * higher up. A change of stacking order recomposes every window, like a
 * shadow that moved.
 *
 * Like the usual compositors (Mutter's MetaShadowFactory, KWin's shadow
 * tiles, DWM), shadows are nine-slice: one small template, the shadow of a
 * window just big enough to have a flat middle, made once and shared by
 * every window. Its corners are copied as they are, its edges are one
 * pixel slices stretched along the window's side. No window gets memory
 * of its own -- except one smaller than the template's corners, whose
 * shadow is made at its own size.
 */

#define DEO_SHADOW_RADIUS	20	/* blur reach, each side */
#define DEO_SHADOW_OFFSET_X 0
#define DEO_SHADOW_OFFSET_Y 8	/* light from above: the window floats */
#define DEO_SHADOW_ALPHA	140 /* darkest point, 0..255 */
#define DEO_SHADOW_INSET	10	/* reach under the window (rounded corners) */
/* every band drawn lies within 2 * radius of its edge (nine-slice) */
#if DEO_SHADOW_INSET + DEO_SHADOW_OFFSET_Y > DEO_SHADOW_RADIUS ||                                    \
	DEO_SHADOW_INSET + DEO_SHADOW_OFFSET_X > DEO_SHADOW_RADIUS ||                                    \
	DEO_SHADOW_INSET - DEO_SHADOW_OFFSET_X > DEO_SHADOW_RADIUS ||                                    \
	DEO_SHADOW_INSET - DEO_SHADOW_OFFSET_Y > DEO_SHADOW_RADIUS
#error "drop shadow inset + offset must stay within the radius"
#endif

/* per frame, before the wallpaper restore: true when shadows moved (the
 * caller recomposes every window) */
bool DeoShadowTrack();

/* after the wallpaper was restored in this rectangle */
void DeoShadowPaint(ChCanvas* canvas, int x, int y, int w, int h);

/* composition just rewrote (x, y, w, h) of window 'below': the shadows of
 * the windows above it, on that part */
void DeoShadowPaintOver(ChCanvas* canvas, Window* below, int x, int y, int w, int h);

/* a window is about to be freed: its shadow's place goes back to the
 * wallpaper */
void DeoShadowWindowGone(Window* win);

/* drop the shadow image (window effects released, resize) */
void DeoShadowRelease(Window* win);

#endif

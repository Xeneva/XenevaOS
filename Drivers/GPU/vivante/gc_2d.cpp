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
 * The 2D drawing engine (DE). Every operation programs the complete DE
 * state it depends on -- the engine keeps whatever the last operation left,
 * and fields an operation does not use (rotation, stretch, alpha, color
 * keys, dithering) still steer it.
 *
 * Clear: a solid filled rectangle. Even though no source or pattern is
 * read, the ROP must be programmed (the engine decides from it which inputs
 * an operation has); SRCCOPY with ROP4 type is what makes a clear take no
 * source. PE 1.0 cores take the color from CLEAR_VALUE_LOW/HIGH with a byte
 * mask, PE 2.0 cores (the GC520L) from CLEAR_VALUE32; both are written.
 *
 * Copy and blends: a BIT_BLT from a source surface. The source origin is
 * given either relative to the destination rectangle or as an absolute
 * position in the source; which one this core honours is settled by the
 * self test (gc_2d_set_relative).
 *
 * Blending (PE 2.0): result = source * Fs + destination * Fd per channel.
 *   over   source color premultiplied by its alpha, Fs = 1, Fd = 1 - As
 *   alpha  source color multiplied by the global alpha g, the source alpha
 *          replaced by g, Fs = 1, Fd = 1 - g
 * which are the compositor's CPU formulas for non-premultiplied windows.
 *
 * Stretch: a STRETCH_BLT of the whole source (absolute origin 0,0 and
 * SRC_SIZE) to the destination rectangle, nearest pixel. The factor per
 * axis is 16.16 fixed point: with GDI stretch (DEST_CONFIG.GDI_STRE)
 * (src << 16) / dst, the compositor's own stepping; otherwise
 * ((src - 1) << 16) / (dst - 1). The self test settles which one this
 * core follows. The clip registers limit what is written, so a stretched
 * window cut into pieces samples the same source pixels in every piece.
 */

#include <aurora.h>
#include "vivante.h"

/* source origin mode the core honours, see the self test */
AURORA_PRIVATE bool src_relative = true;

void gc_2d_set_relative(bool relative) {
	src_relative = relative;
}

/* stretch factor convention, see the self test */
AURORA_PRIVATE bool gdi_stretch = true;

void gc_2d_set_gdi_stretch(bool gdi) {
	gdi_stretch = gdi;
}

/* signed 16 bit x / y, as the source origin takes them */
#define DE_ORIGIN(x, y) (((uint32_t)(x) & 0xFFFF) | (((uint32_t)(y) & 0xFFFF) << 16))

/* destination and the states every operation resets */
AURORA_PRIVATE void de_dest(gc_cmdbuf_t* cb, const gc_surface_t* dst, uint32_t command) {
	gc_cmd_state(cb, GC_DE_DEST_ADDRESS, dst->addr);
	gc_cmd_state(cb, GC_DE_DEST_STRIDE, dst->stride);
	gc_cmd_state(cb, GC_DE_DEST_ROTATION, 0);
	gc_cmd_state(cb, GC_DE_DEST_CONFIG, GC_DE_FORMAT_A8R8G8B8 | command);
	gc_cmd_state(cb, GC_DE_CLIP_TOP_LEFT, GC_DE_XY(0, 0));
	gc_cmd_state(cb, GC_DE_CLIP_BOTTOM_RIGHT, GC_DE_XY(dst->width, dst->height));
	gc_cmd_state(cb, GC_DE_CONFIG, 0);
	gc_cmd_state(cb, GC_DE_SRC_FRACTION, 0);
	gc_cmd_state(cb, GC_DE_ALPHA_CONTROL, 0);
	gc_cmd_state(cb, GC_DE_ALPHA_MODES, 0);
	gc_cmd_state(cb, GC_DE_DEST_ROT_HEIGHT, 0);
	gc_cmd_state(cb, GC_DE_SRC_ROT_HEIGHT, 0);
	gc_cmd_state(cb, GC_DE_ROT_ANGLE, 0);
	gc_cmd_state(cb, GC_DE_DEST_COLOR_KEY, 0);
	gc_cmd_state(cb, GC_DE_GLOBAL_SRC_COLOR, 0);
	gc_cmd_state(cb, GC_DE_GLOBAL_DEST_COLOR, 0);
	gc_cmd_state(cb, GC_DE_COLOR_MULTIPLY, 0);
	gc_cmd_state(cb, GC_DE_PE_TRANSPARENCY, 0);
	gc_cmd_state(cb, GC_DE_PE_CONTROL, 0);
	gc_cmd_state(cb, GC_DE_PE_DITHER_LOW, 0xFFFFFFFFu);
	gc_cmd_state(cb, GC_DE_PE_DITHER_HIGH, 0xFFFFFFFFu);
}

/* no source */
AURORA_PRIVATE void de_no_source(gc_cmdbuf_t* cb) {
	gc_cmd_state(cb, GC_DE_SRC_ADDRESS, 0);
	gc_cmd_state(cb, GC_DE_SRC_STRIDE, 0);
	gc_cmd_state(cb, GC_DE_SRC_ROTATION, 0);
	gc_cmd_state(cb, GC_DE_SRC_CONFIG, 0);
	gc_cmd_state(cb, GC_DE_SRC_ORIGIN, 0);
	gc_cmd_state(cb, GC_DE_SRC_SIZE, 0);
	gc_cmd_state(cb, GC_DE_SRC_COLOR_BG, 0);
	gc_cmd_state(cb, GC_DE_SRC_COLOR_FG, 0);
	gc_cmd_state(cb, GC_DE_STRETCH_LOW, 0);
	gc_cmd_state(cb, GC_DE_STRETCH_HIGH, 0);
}

/* a source surface in memory, its (sx, sy) landing on the destination's
 * (dx, dy) */
AURORA_PRIVATE void
de_source(gc_cmdbuf_t* cb, const gc_surface_t* src, int dx, int dy, int sx, int sy, int w, int h) {
	uint32_t config = GC_DE_SRC_FORMAT(GC_DE_FORMAT_A8R8G8B8) | GC_DE_SRC_MEMORY;
	uint32_t origin = DE_ORIGIN(sx, sy);
	if (src_relative) {
		config |= GC_DE_SRC_RELATIVE;
		origin = DE_ORIGIN(sx - dx, sy - dy);
	}
	gc_cmd_state(cb, GC_DE_SRC_ADDRESS, src->addr);
	gc_cmd_state(cb, GC_DE_SRC_STRIDE, src->stride);
	gc_cmd_state(cb, GC_DE_SRC_ROTATION, 0);
	gc_cmd_state(cb, GC_DE_SRC_CONFIG, config);
	gc_cmd_state(cb, GC_DE_SRC_ORIGIN, origin);
	gc_cmd_state(cb, GC_DE_SRC_SIZE, GC_DE_XY(w, h));
	gc_cmd_state(cb, GC_DE_SRC_COLOR_BG, 0);
	gc_cmd_state(cb, GC_DE_SRC_COLOR_FG, 0);
	gc_cmd_state(cb, GC_DE_STRETCH_LOW, 0);
	gc_cmd_state(cb, GC_DE_STRETCH_HIGH, 0);
}

AURORA_PRIVATE void de_rop_copy(gc_cmdbuf_t* cb) {
	gc_cmd_state(cb,
				 GC_DE_ROP,
				 GC_DE_ROP_FG(GC_ROP_SRCCOPY) | GC_DE_ROP_BG(GC_ROP_SRCCOPY) | GC_DE_ROP_TYPE_ROP4);
}

/* one rectangle, bottom-right exclusive, then let the pixel engine write
 * it all out before anything else */
AURORA_PRIVATE void de_draw(gc_cmdbuf_t* cb, int x, int y, int w, int h) {
	gc_cmd_align(cb);
	gc_cmd_emit(cb, GC_CMD_DRAW_2D | (1u << 8));
	gc_cmd_emit(cb, 0);
	gc_cmd_emit(cb, GC_DE_XY(x, y));
	gc_cmd_emit(cb, GC_DE_XY(x + w, y + h));
	/* the engine takes a few more state loads to retire a draw */
	gc_cmd_state(cb, 0x0000, 0);
	gc_cmd_state(cb, 0x0000, 0);
	gc_cmd_state(cb, 0x0000, 0);
	gc_cmd_state(cb, GC_GL_FLUSH_CACHE, GC_FLUSH_PE2D);
}

AURORA_PUBLIC void
gc_2d_clear(gc_cmdbuf_t* cb, const gc_surface_t* dst, int x, int y, int w, int h, uint32_t argb) {
	de_no_source(cb);
	de_dest(cb, dst, GC_DE_CMD_CLEAR);
	de_rop_copy(cb);
	gc_cmd_state(cb, GC_DE_CLEAR_VALUE32, argb);
	gc_cmd_state(cb, GC_DE_CLEAR_BYTE_MASK, 0xFF);
	gc_cmd_state(cb, GC_DE_CLEAR_VALUE_LOW, argb);
	gc_cmd_state(cb, GC_DE_CLEAR_VALUE_HIGH, argb);
	de_draw(cb, x, y, w, h);
}

AURORA_PUBLIC void gc_2d_copy(gc_cmdbuf_t* cb,
							  const gc_surface_t* dst,
							  int dx,
							  int dy,
							  const gc_surface_t* src,
							  int sx,
							  int sy,
							  int w,
							  int h) {
	de_source(cb, src, dx, dy, sx, sy, w, h);
	de_dest(cb, dst, GC_DE_CMD_BIT_BLT);
	de_rop_copy(cb);
	de_draw(cb, dx, dy, w, h);
}

AURORA_PUBLIC void gc_2d_over(gc_cmdbuf_t* cb,
							  const gc_surface_t* dst,
							  int dx,
							  int dy,
							  const gc_surface_t* src,
							  int sx,
							  int sy,
							  int w,
							  int h) {
	de_source(cb, src, dx, dy, sx, sy, w, h);
	de_dest(cb, dst, GC_DE_CMD_BIT_BLT);
	de_rop_copy(cb);
	gc_cmd_state(cb, GC_DE_ALPHA_CONTROL, GC_DE_ALPHA_ENABLE);
	gc_cmd_state(
		cb, GC_DE_ALPHA_MODES, GC_DE_SRC_BLEND(GC_BLEND_ONE) | GC_DE_DST_BLEND(GC_BLEND_INVERSED));
	gc_cmd_state(cb, GC_DE_COLOR_MULTIPLY, GC_DE_SRC_PREMULTIPLY);
	de_draw(cb, dx, dy, w, h);
}

AURORA_PUBLIC void gc_2d_alpha(gc_cmdbuf_t* cb,
							   const gc_surface_t* dst,
							   int dx,
							   int dy,
							   const gc_surface_t* src,
							   int sx,
							   int sy,
							   int w,
							   int h,
							   uint8_t alpha) {
	de_source(cb, src, dx, dy, sx, sy, w, h);
	de_dest(cb, dst, GC_DE_CMD_BIT_BLT);
	de_rop_copy(cb);
	gc_cmd_state(cb, GC_DE_ALPHA_CONTROL, GC_DE_ALPHA_ENABLE);
	gc_cmd_state(cb,
				 GC_DE_ALPHA_MODES,
				 GC_DE_GLOBAL_SRC_ALPHA | GC_DE_SRC_BLEND(GC_BLEND_ONE) |
					 GC_DE_DST_BLEND(GC_BLEND_INVERSED));
	gc_cmd_state(cb, GC_DE_GLOBAL_SRC_COLOR, (uint32_t)alpha << 24);
	gc_cmd_state(cb, GC_DE_COLOR_MULTIPLY, GC_DE_SRC_GLOBAL_PREMUL);
	de_draw(cb, dx, dy, w, h);
}

AURORA_PRIVATE uint32_t stretch_factor(int src, int dst) {
	if (gdi_stretch)
		return (uint32_t)(((uint64_t)src << 16) / (uint64_t)dst);
	if (src <= 1 || dst <= 1)
		return 0;
	return (uint32_t)(((uint64_t)(src - 1) << 16) / (uint64_t)(dst - 1));
}

AURORA_PUBLIC void gc_2d_stretch(gc_cmdbuf_t* cb,
								 const gc_surface_t* dst,
								 int dx,
								 int dy,
								 int dw,
								 int dh,
								 const gc_surface_t* src,
								 int cx,
								 int cy,
								 int cw,
								 int ch,
								 bool blend) {
	gc_cmd_state(cb, GC_DE_SRC_ADDRESS, src->addr);
	gc_cmd_state(cb, GC_DE_SRC_STRIDE, src->stride);
	gc_cmd_state(cb, GC_DE_SRC_ROTATION, 0);
	gc_cmd_state(cb, GC_DE_SRC_CONFIG, GC_DE_SRC_FORMAT(GC_DE_FORMAT_A8R8G8B8) | GC_DE_SRC_MEMORY);
	gc_cmd_state(cb, GC_DE_SRC_ORIGIN, 0);
	gc_cmd_state(cb, GC_DE_SRC_SIZE, GC_DE_XY(src->width, src->height));
	gc_cmd_state(cb, GC_DE_SRC_COLOR_BG, 0);
	gc_cmd_state(cb, GC_DE_SRC_COLOR_FG, 0);
	gc_cmd_state(cb, GC_DE_STRETCH_LOW, stretch_factor((int)src->width, dw));
	gc_cmd_state(cb, GC_DE_STRETCH_HIGH, stretch_factor((int)src->height, dh));
	de_dest(cb, dst, GC_DE_CMD_STRETCH_BLT | (gdi_stretch ? GC_DE_GDI_STRETCH : 0));
	gc_cmd_state(cb, GC_DE_CLIP_TOP_LEFT, GC_DE_XY(cx, cy));
	gc_cmd_state(cb, GC_DE_CLIP_BOTTOM_RIGHT, GC_DE_XY(cx + cw, cy + ch));
	de_rop_copy(cb);
	if (blend) {
		gc_cmd_state(cb, GC_DE_ALPHA_CONTROL, GC_DE_ALPHA_ENABLE);
		gc_cmd_state(cb,
					 GC_DE_ALPHA_MODES,
					 GC_DE_SRC_BLEND(GC_BLEND_ONE) | GC_DE_DST_BLEND(GC_BLEND_INVERSED));
		gc_cmd_state(cb, GC_DE_COLOR_MULTIPLY, GC_DE_SRC_PREMULTIPLY);
	}
	de_draw(cb, dx, dy, dw, dh);
}

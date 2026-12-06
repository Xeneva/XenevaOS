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
 * The renderers: the CPU one (the NEON loops composition always used), and
 * the GPU one, which runs each operation through the GPU backend chosen
 * from the GPU table and hands back to the CPU what the backend lacks or
 * refuses.
 *
 * The GPU and its operations come from Chitralekha's GPU table
 * (chgpu.h), which applications use as well. Nothing in composition
 * depends on which GPU it is.
 */

#include <stdint.h>
#include <string.h>
#include <_xeneva.h>
#include <sys/_kefile.h>
#include <color.h>
#include <xe_neon.h>
#include "_fastcpy.h"
#include "alpha.h"
#include "render.h"

/* refusals in a row after which the GPU is given up */
#define GPU_REFUSAL_LIMIT 256

/* ---- CPU ---- */

static void cpu_fill(DeoSurface* dst, int x, int y, int w, int h, uint32_t argb) {
	for (int j = 0; j < h; j++) {
		uint32_t* row = dst->pixels + (y + j) * dst->pitch + x;
		for (int i = 0; i < w; i++)
			row[i] = argb;
	}
}

static void cpu_copy(DeoSurface* dst, int dx, int dy, const DeoSurface* src, int sx, int sy, int w,
					 int h) {
	for (int j = 0; j < h; j++)
		_fastcpy(dst->pixels + (dy + j) * dst->pitch + dx,
				 (void*)(src->pixels + (sy + j) * src->pitch + sx), (size_t)w * 4);
}

static void cpu_blit_over(DeoSurface* dst, int dx, int dy, const DeoSurface* src, int sx, int sy,
						  int w, int h) {
	for (int j = 0; j < h; j++)
		__pixel_blend_neon(dst->pixels + (dy + j) * dst->pitch + dx,
						   src->pixels + (sy + j) * src->pitch + sx, w);
}

static void cpu_blit_alpha(DeoSurface* dst, int dx, int dy, const DeoSurface* src, int sx,
						   int sy, int w, int h, double opacity) {
	for (int j = 0; j < h; j++) {
		uint32_t* d = dst->pixels + (dy + j) * dst->pitch + dx;
		const uint32_t* s = src->pixels + (sy + j) * src->pitch + sx;
		for (int i = 0; i < w; i++)
			d[i] = ChColorAlphaBlend(d[i], s[i], opacity);
	}
}

/* nearest pixel, 16.16 stepping from the scaled rectangle's corner, so
 * every clipped piece samples what the whole would; opaque groups of four
 * are stored, translucent pixels blended */
static void cpu_stretch_over(DeoSurface* dst, int dx, int dy, int dw, int dh, const DeoSurface* src,
							 int cx, int cy, int cw, int ch) {
	int src_w = src->width, src_h = src->height;
	if (dw <= 0 || dh <= 0 || src_w <= 0 || src_h <= 0)
		return;
	int x0 = dx > cx ? dx : cx, y0 = dy > cy ? dy : cy;
	int x1 = dx + dw < cx + cw ? dx + dw : cx + cw;
	int y1 = dy + dh < cy + ch ? dy + dh : cy + ch;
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

	uint32_t xstep = (uint32_t)(((uint64_t)(uint32_t)src_w << 16) / (uint32_t)dw);
	uint32_t ystep = (uint32_t)(((uint64_t)(uint32_t)src_h << 16) / (uint32_t)dh);
	for (int y = y0; y < y1; y++) {
		int sy = (int)(((uint64_t)(uint32_t)(y - dy) * ystep) >> 16);
		if (sy >= src_h)
			sy = src_h - 1;
		const uint32_t* srow = src->pixels + (size_t)sy * (size_t)src->pitch;
		uint32_t* drow = dst->pixels + (size_t)y * (size_t)dst->pitch;
		uint32_t xpos = (uint32_t)((uint64_t)(uint32_t)(x0 - dx) * xstep);
		int x = x0;
#ifdef XE_NEON
		for (; x <= x1 - 4; x += 4) {
			uint32_t tmp[4];
			for (int i = 0; i < 4; i++) {
				int sx = (int)(xpos >> 16);
				tmp[i] = srow[sx < src_w ? sx : src_w - 1];
				xpos += xstep;
			}
			uint32x4_t src4 = vld1q_u32(tmp);
			uint32x4_t alpha = vshrq_n_u32(src4, 24);
			uint64x2_t opaque = vreinterpretq_u64_u32(vceqq_u32(alpha, vdupq_n_u32(255)));
			if (vgetq_lane_u64(opaque, 0) == UINT64_MAX && vgetq_lane_u64(opaque, 1) == UINT64_MAX) {
				vst1q_u32(drow + x, src4);
				continue;
			}
			uint64x2_t clear = vreinterpretq_u64_u32(vceqq_u32(alpha, vdupq_n_u32(0)));
			if (vgetq_lane_u64(clear, 0) == UINT64_MAX && vgetq_lane_u64(clear, 1) == UINT64_MAX)
				continue;
			for (int i = 0; i < 4; i++)
				drow[x + i] = ChColorAlphaBlend2(drow[x + i], tmp[i]);
		}
#endif
		for (; x < x1; x++) {
			int sx = (int)(xpos >> 16);
			xpos += xstep;
			uint32_t f = srow[sx < src_w ? sx : src_w - 1];
			if ((f & 0xFF000000u) == 0xFF000000u)
				drow[x] = f;
			else if (f & 0xFF000000u)
				drow[x] = ChColorAlphaBlend2(drow[x], f);
		}
	}
}

static void cpu_forget(const uint32_t* pixels) {
	(void)pixels;
}

static DeoRenderer cpu_renderer = {
	"cpu", cpu_fill, cpu_copy, cpu_blit_over, cpu_blit_alpha, cpu_stretch_over, cpu_forget,
};

static DeoRenderer* current = &cpu_renderer;

/* ---- GPU ---- */

static const ChGpuNode* gpu_node;
static const ChGpuOps* gpu;
static uint32_t gpu_refusals;	/* in a row */
static uint64_t gpu_done, cpu_done;

/* worth a submit: big enough (inside a batch anything: its submit is
 * paid once), and inside 16 bit coordinates */
static bool gpu_wants(int x, int y, int w, int h) {
	return w > 0 && h > 0 && x >= 0 && y >= 0 && x + w <= 0xFFFF && y + h <= 0xFFFF &&
		   (ChGpuBatching() || (uint32_t)w * (uint32_t)h >= gpu_node->min_pixels);
}

/* before the CPU draws: what a batch queued goes first */
static void cpu_turn() {
	ChGpuBatchFlush();
}

static void gpu_count(bool drew) {
	if (drew) {
		gpu_refusals = 0;
		gpu_done++;
	} else {
		cpu_done++;
		if (++gpu_refusals == GPU_REFUSAL_LIMIT) {
			_KePrint("[deodhaiXR]: renderer: %s refused %d operations in a row, cpu (and no "
					 "drop shadows) from now on \r\n",
					 gpu->name, GPU_REFUSAL_LIMIT);
			/* the CPU renderer draws straight away: queued work first */
			ChGpuBatchFlush();
			current = &cpu_renderer;
		}
	}
	uint64_t n = gpu_done + cpu_done;
	if (n == 256 || (n & 0xFFFF) == 0)
		_KePrint("[deodhaiXR]: renderer: %s drew %d of %d operations (the rest on the cpu) \r\n",
				 gpu->name, (int)gpu_done, (int)n);
}

static void gpu_fill(DeoSurface* dst, int x, int y, int w, int h, uint32_t argb) {
	if (gpu->fill && gpu_wants(x, y, w, h)) {
		bool drew = gpu->fill(dst, x, y, w, h, argb);
		gpu_count(drew);
		if (drew)
			return;
	}
	cpu_turn();
	cpu_fill(dst, x, y, w, h, argb);
}

static void gpu_copy(DeoSurface* dst, int dx, int dy, const DeoSurface* src, int sx, int sy, int w,
					 int h) {
	if (gpu->copy && gpu_wants(dx, dy, w, h) && gpu_wants(sx, sy, w, h)) {
		bool drew = gpu->copy(dst, dx, dy, src, sx, sy, w, h);
		gpu_count(drew);
		if (drew)
			return;
	}
	cpu_turn();
	cpu_copy(dst, dx, dy, src, sx, sy, w, h);
}

static void gpu_blit_over(DeoSurface* dst, int dx, int dy, const DeoSurface* src, int sx, int sy,
						  int w, int h) {
	if (gpu->blit_over && gpu_wants(dx, dy, w, h) && gpu_wants(sx, sy, w, h)) {
		bool drew = gpu->blit_over(dst, dx, dy, src, sx, sy, w, h);
		gpu_count(drew);
		if (drew)
			return;
	}
	cpu_turn();
	cpu_blit_over(dst, dx, dy, src, sx, sy, w, h);
}

static void gpu_blit_alpha(DeoSurface* dst, int dx, int dy, const DeoSurface* src, int sx,
						   int sy, int w, int h, double opacity) {
	if (gpu->blit_alpha && gpu_wants(dx, dy, w, h) && gpu_wants(sx, sy, w, h)) {
		bool drew = gpu->blit_alpha(dst, dx, dy, src, sx, sy, w, h, opacity);
		gpu_count(drew);
		if (drew)
			return;
	}
	cpu_turn();
	cpu_blit_alpha(dst, dx, dy, src, sx, sy, w, h, opacity);
}

static void gpu_stretch_over(DeoSurface* dst, int dx, int dy, int dw, int dh, const DeoSurface* src,
							 int cx, int cy, int cw, int ch) {
	/* what would be written: clip, scaled rectangle and destination */
	int x0 = dx > cx ? dx : cx, y0 = dy > cy ? dy : cy;
	int x1 = dx + dw < cx + cw ? dx + dw : cx + cw;
	int y1 = dy + dh < cy + ch ? dy + dh : cy + ch;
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
	if (gpu->stretch_over && dw > 0 && dh > 0 && gpu_wants(dx, dy, dw, dh) &&
		gpu_wants(x0, y0, x1 - x0, y1 - y0)) {
		bool drew = gpu->stretch_over(dst, dx, dy, dw, dh, src, x0, y0, x1 - x0, y1 - y0);
		gpu_count(drew);
		if (drew)
			return;
	}
	cpu_turn();
	cpu_stretch_over(dst, dx, dy, dw, dh, src, x0, y0, x1 - x0, y1 - y0);
}

static void gpu_forget(const uint32_t* pixels) {
	if (gpu->forget)
		gpu->forget(pixels);
}

static DeoRenderer gpu_renderer = {
	"gpu", gpu_fill, gpu_copy, gpu_blit_over, gpu_blit_alpha, gpu_stretch_over, gpu_forget,
};

/* ---- choosing ---- */

DeoRenderer* DeoRender() {
	return current;
}

DeoRenderer* DeoRenderCPU() {
	return &cpu_renderer;
}

bool DeoRenderAccelerated() {
	return current == &gpu_renderer && gpu && gpu->blit_over;
}

void DeoRenderInit() {
	current = &cpu_renderer;
	const ChGpuNode* node = NULL;
	const ChGpuOps* ops = ChGpuOpen(&node);
	if (!ops || !node) {
		_KePrint("[deodhaiXR]: renderer: cpu (no usable GPU), drop shadows off \r\n");
		return;
	}
	gpu_node = node;
	gpu = ops;
	gpu_renderer.name = ops->name;
	current = &gpu_renderer;
	/* _KePrint carries five arguments at most */
	_KePrint("[deodhaiXR]: renderer: %s (%s), under %d pixels on the cpu \r\n", ops->name,
			 node->path, (int)node->min_pixels);
	_KePrint("[deodhaiXR]: fill %s, copy %s, over %s, alpha %s, stretch %s \r\n",
			 ops->fill ? "gpu" : "cpu", ops->copy ? "gpu" : "cpu", ops->blit_over ? "gpu" : "cpu",
			 ops->blit_alpha ? "gpu" : "cpu", ops->stretch_over ? "gpu" : "cpu");
	_KePrint("[deodhaiXR]: drop shadows %s \r\n", ops->blit_over ? "on" : "off");
}

/* ---- helpers ---- */

static int batch_depth;
static bool batch_gpu;	/* the outermost begin started a GPU batch */

void DeoRenderBatchBegin() {
	if (batch_depth++ > 0)
		return;
	batch_gpu = current == &gpu_renderer;
	if (batch_gpu)
		ChGpuBatchBegin();
}

void DeoRenderBatchEnd() {
	if (batch_depth == 0 || --batch_depth > 0)
		return;
	if (batch_gpu)
		ChGpuBatchEnd();
	batch_gpu = false;
}

void DeoRenderBatchFlush() {
	ChGpuBatchFlush();
}

DeoSurface DeoCanvasSurface(ChCanvas* canvas) {
	DeoSurface s = {(uint32_t*)canvas->buffer, (int)canvas->canvasWidth,
					(int)canvas->canvasHeight, (int)canvas->canvasWidth};
	return s;
}

void DeoPresentRect(ChCanvas* canvas, int x, int y, int w, int h) {
	if (!canvas || !canvas->framebuff || canvas->buffer == canvas->framebuff)
		return;
	if (current == &cpu_renderer || canvas->bpp != 32) {
		ChCanvasScreenUpdate(canvas, x, y, w, h);
		return;
	}
	/* the clipping ChCanvasScreenUpdate does, against the canvas too */
	int sw = (int)canvas->screenWidth, sh = (int)canvas->screenHeight;
	if ((int)canvas->canvasWidth < sw)
		sw = (int)canvas->canvasWidth;
	if ((int)canvas->canvasHeight < sh)
		sh = (int)canvas->canvasHeight;
	if (x < 0) {
		w += x;
		x = 0;
	}
	if (y < 0) {
		h += y;
		y = 0;
	}
	if (x + w > sw)
		w = sw - x;
	if (y + h > sh)
		h = sh - y;
	if (w <= 0 || h <= 0)
		return;
	DeoSurface fb = {canvas->framebuff, (int)canvas->screenWidth, (int)canvas->screenHeight,
					 canvas->pitch ? (int)(canvas->pitch / 4) : (int)canvas->screenWidth};
	DeoSurface cv = DeoCanvasSurface(canvas);
	current->copy(&fb, x, y, &cv, x, y, w, h);
}

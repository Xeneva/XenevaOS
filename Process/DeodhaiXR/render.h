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

#ifndef __DEO_RENDER_H__
#define __DEO_RENDER_H__

#include <stdint.h>
#include <chitralekha.h>
#include <chgpu.h>

/*
 * DeodhaiXR's renderer: the drawing operations composition is made of,
 * behind one table, so they run on a GPU when the machine has a usable one
 * and on the CPU otherwise.
 *
 *   DeoRenderInit()  once at start-up: takes the GPU Chitralekha's GPU
 *                    table finds (Libs/Chitralekha/chgpu.cpp, one entry
 *                    per GPU driver node, shared with every application);
 *                    with none, the CPU renderer
 *   DeoRender()      the renderer in use; every op works on any surface
 *
 * Composition does not know which GPU it runs on. A GPU backend
 * (Libs/Chitralekha/chgpu_<gpu>.cpp) only provides the operations its
 * driver says work (ChGpuOps, NULL for the rest) and answers each call with whether the
 * GPU drew it; the GPU renderer gives every refusal, every operation the
 * backend lacks and every rectangle too small to be worth a GPU submit to
 * the CPU renderer. A GPU that keeps refusing is dropped for the CPU.
 *
 * GPU operations are finished when they return (the backend keeps the CPU
 * caches coherent), so CPU drawing (cursor, shadows, glass blur, effects)
 * can follow any of them directly -- except inside a batch.
 *
 * Batches (DeoRenderBatchBegin / End, Chitralekha's ChGpuBatch*): the
 * renderer's operations between them go to the GPU in one submit when the
 * batch ends, small ones too (the submit is paid once), and whatever the
 * GPU refuses is drawn on the CPU in the same order. Inside a batch only
 * renderer operations may draw on the surfaces it writes: CPU drawing
 * there needs DeoRenderBatchFlush() first. The renderer's own CPU
 * fallbacks do that themselves.
 */

/* a pixel surface: Chitralekha's GPU surface (chgpu.h), the same for the
 * CPU renderer */
typedef ChGpuSurface DeoSurface;

typedef struct _deo_renderer_ {
	const char* name;
	/* solid fill */
	void (*fill)(DeoSurface* dst, int x, int y, int w, int h, uint32_t argb);
	/* plain copy */
	void (*copy)(DeoSurface* dst, int dx, int dy, const DeoSurface* src, int sx, int sy, int w,
				 int h);
	/* source over destination with the source's per-pixel alpha */
	void (*blit_over)(DeoSurface* dst, int dx, int dy, const DeoSurface* src, int sx, int sy,
					  int w, int h);
	/* source blended over destination at a constant opacity (0..1, as
	 * ChColorAlphaBlend takes it) */
	void (*blit_alpha)(DeoSurface* dst, int dx, int dy, const DeoSurface* src, int sx, int sy,
					   int w, int h, double opacity);
	/* the whole source scaled to (dw x dh) at (dx, dy), nearest pixel, and
	 * blended over the destination -- only inside the clip rectangle */
	void (*stretch_over)(DeoSurface* dst, int dx, int dy, int dw, int dh, const DeoSurface* src,
						 int cx, int cy, int cw, int ch);
	/* a buffer is about to be unmapped: drop what refers to it */
	void (*forget)(const uint32_t* pixels);
} DeoRenderer;

/* ---- use ---- */

/**
 * @brief DeoRenderInit -- choose the renderer: the first GPU in the table
 * that can compose, else the CPU
 */
void DeoRenderInit();

/**
 * @brief DeoRender -- the renderer in use (the CPU one before init)
 */
DeoRenderer* DeoRender();

/* the CPU renderer */
DeoRenderer* DeoRenderCPU();

/**
 * @brief DeoRenderAccelerated -- a GPU blends for composition: the
 * effects that only pay off on a GPU (drop shadows) are on
 */
bool DeoRenderAccelerated();

/**
 * @brief DeoRenderBatchBegin / DeoRenderBatchEnd -- one GPU submit for
 * every operation between them; nests; all is drawn when the outermost
 * end returns. Nothing with the CPU renderer.
 */
void DeoRenderBatchBegin();
void DeoRenderBatchEnd();

/* inside a batch: draw what is queued now */
void DeoRenderBatchFlush();

/* the canvas as a surface */
DeoSurface DeoCanvasSurface(ChCanvas* canvas);

/**
 * @brief DeoPresentRect -- canvas to scanout for one rectangle (what
 * ChCanvasScreenUpdate does), through the renderer
 */
void DeoPresentRect(ChCanvas* canvas, int x, int y, int w, int h);

#endif

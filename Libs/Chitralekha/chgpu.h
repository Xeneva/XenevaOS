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

#ifndef __CHGPU_H__
#define __CHGPU_H__

#include <stdint.h>
#include <_xeneva.h>

/*
 * GPU 2D drawing for every Chitralekha program -- applications and the
 * compositor alike.
 *
 * The GPU table (chgpu.cpp) lists the GPU driver nodes this system may
 * have, each with a probe that opens the node, asks the driver what works
 * and returns that GPU's operations (ChGpuOps; NULL for an operation the
 * GPU does not offer). The first entry that accepts is used, once per
 * process; without one everything stays on the CPU. Adding a GPU is one
 * backend file (chgpu_<gpu>.cpp) and one table line.
 *
 * Every operation answers whether the GPU drew it; on false the caller
 * draws with the CPU. Operations are complete when they return -- except
 * inside a batch.
 *
 * Batches (ChGpuBatchBegin / ChGpuBatchEnd): a GPU submit costs a system
 * call, cache maintenance and a wait for the GPU's interrupt, a few
 * hundred microseconds whatever it draws. Between begin and end the
 * operations of the table ChGpuOpen returns (and ChGpuFill, ChGpuCopy,
 * ...) are queued and answer true at once; end runs them all in one
 * submit, in order, and draws on the CPU whatever the GPU refused -- so
 * the result is the same as without the batch, and complete when end
 * returns. Inside a batch a surface the queue writes must not be touched
 * by the CPU: ChGpuBatchFlush() first (an operation that answers false has
 * already flushed). Batches nest; one thread batches at a time.
 *
 * Widget code calls ChGpuFill / ChGpuCopy: they take the GPU only for
 * areas large enough to win against the CPU (the table entry's
 * min_pixels) and stop asking after the GPU keeps refusing. The
 * compositor takes the table's ops directly (ChGpuOpen) and applies its
 * own policy.
 */

/* a 32 bit A8R8G8B8 pixel surface in this process's memory */
typedef struct _ch_gpu_surface_ {
	uint32_t* pixels;	/* top-left pixel */
	int width, height;	/* in pixels */
	int pitch;			/* pixels per row */
} ChGpuSurface;

/* what one GPU can do: NULL for an operation it leaves to the CPU; each
 * returns false when it did not draw */
typedef struct _ch_gpu_ops_ {
	const char* name;
	bool (*fill)(ChGpuSurface* dst, int x, int y, int w, int h, uint32_t argb);
	bool (*copy)(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx, int sy,
				 int w, int h);
	/* source over destination with the source's own alpha */
	bool (*blit_over)(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx, int sy,
					  int w, int h);
	/* source * a + destination * (1 - a), a = opacity 0..1 */
	bool (*blit_alpha)(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx,
					   int sy, int w, int h, double opacity);
	/* the whole source scaled to (dw x dh) at (dx, dy), nearest pixel,
	 * blended over; written only inside the clip, which must lie inside
	 * the destination and the scaled rectangle */
	bool (*stretch_over)(ChGpuSurface* dst, int dx, int dy, int dw, int dh,
						 const ChGpuSurface* src, int cx, int cy, int cw, int ch);
	/* a buffer is about to be freed or unmapped */
	void (*forget)(const uint32_t* pixels);
	/* batching, NULL when the GPU has none: after batch_begin (false: not
	 * now) the drawing operations above queue and answer true once
	 * queued; batch_submit runs everything queued in one go and returns
	 * how many, from the first, the GPU drew (the rest are the caller's,
	 * in order); batch_end leaves batching with nothing queued */
	bool (*batch_begin)();
	int (*batch_submit)();
	void (*batch_end)();
	int batch_max;	/* operations one submit takes */
} ChGpuOps;

/* one entry of the GPU table */
typedef struct _ch_gpu_node_ {
	const char* path;		/* device node its driver publishes */
	const char* name;		/* for the log */
	/* operations covering fewer pixels stay on the CPU: below this a GPU
	 * submit costs more than the CPU takes to draw */
	uint32_t min_pixels;
	/* the opened node: the backend's operations, or NULL (the node is
	 * then closed); keeps fd when it accepts */
	const ChGpuOps* (*probe)(int fd);
} ChGpuNode;

/* backends */
const ChGpuOps* ChGpuVivanteProbe(int fd);

#ifdef __cplusplus
XE_EXTERN {
#endif

/**
 * @brief ChGpuOpen -- the GPU this process draws with: walks the table on
 * the first call; NULL when there is none (node, if given, gets its
 * table entry)
 */
XE_LIB const ChGpuOps* ChGpuOpen(const ChGpuNode** node);

/**
 * @brief ChGpuFill -- fill on the GPU when it is worth it; false: the
 * caller fills with the CPU
 */
XE_LIB bool ChGpuFill(ChGpuSurface* dst, int x, int y, int w, int h, uint32_t argb);

/**
 * @brief ChGpuCopy -- copy on the GPU when it is worth it; false: the
 * caller copies with the CPU
 */
XE_LIB bool ChGpuCopy(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx, int sy,
					  int w, int h);

/**
 * @brief ChGpuBlitOver -- source over destination (source alpha) on the
 * GPU when it is worth it; false: the caller blends with the CPU
 */
XE_LIB bool ChGpuBlitOver(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx,
						  int sy, int w, int h);

/**
 * @brief ChGpuBlitAlpha -- source blended at a constant opacity (0..1)
 * on the GPU when it is worth it; false: the caller blends with the CPU
 */
XE_LIB bool ChGpuBlitAlpha(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx,
						   int sy, int w, int h, double opacity);

/**
 * @brief ChGpuStretchOver -- the whole source scaled to (dw x dh) at
 * (dx, dy), nearest pixel, blended over, written only inside the
 * destination; false: the caller scales with the CPU
 */
XE_LIB bool ChGpuStretchOver(ChGpuSurface* dst, int dx, int dy, int dw, int dh,
							 const ChGpuSurface* src);

/**
 * @brief ChGpuBatchBegin -- queue GPU operations until the matching
 * ChGpuBatchEnd (see above); nests
 */
XE_LIB void ChGpuBatchBegin();

/**
 * @brief ChGpuBatchEnd -- the outermost one runs what is queued in one
 * submit and draws on the CPU what the GPU refused; everything is drawn
 * when it returns
 */
XE_LIB void ChGpuBatchEnd();

/**
 * @brief ChGpuBatchFlush -- inside a batch, run what is queued now (before
 * the CPU draws on a surface the queue writes)
 */
XE_LIB void ChGpuBatchFlush();

/**
 * @brief ChGpuBatching -- a batch is queueing
 */
XE_LIB bool ChGpuBatching();

/**
 * @brief ChGpuForget -- a buffer is about to be freed or unmapped
 */
XE_LIB void ChGpuForget(const uint32_t* pixels);

/**
 * @brief ChGpuSetEnabled -- false keeps this process's widget drawing on
 * the CPU (ChGpuFill / ChGpuCopy say no); ChGpuOpen is not affected
 */
XE_LIB void ChGpuSetEnabled(bool enabled);

#ifdef __cplusplus
}
#endif

#endif

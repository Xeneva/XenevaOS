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
 * The GPU table, batching and the widget-side policy, see chgpu.h.
 *
 * ChGpuOpen hands out this file's own operation table (ops below), which
 * passes each call to the backend -- straight through, or, inside a batch,
 * queued: the backend queues the operation and it is recorded here, so
 * that what the GPU refuses when the batch runs is drawn on the CPU
 * (replay), in the order it was asked for.
 */

#include <stdint.h>
#include <string.h>
#include <_xeneva.h>
#include <sys/_kefile.h>
#include "chgpu.h"
#include "color.h"

/* ---- the GPU table: probed in order, the first that accepts is used ---- */

static const ChGpuNode gpu_table[] = {
	/* i.MX8M Plus: GC520L 2D core, Drivers/GPU/vivante */
	{"/dev/vivante", "Vivante GC520L 2D", 64 * 64, ChGpuVivanteProbe},
};

#define GPU_TABLE_SIZE (sizeof(gpu_table) / sizeof(gpu_table[0]))

/* widget drawing gives up after this many refusals in a row */
#define GPU_REFUSAL_LIMIT 64

/* batching is given up after this many batches in a row the GPU drew
 * nothing of */
#define BATCH_FAIL_LIMIT 16

#define BATCH_MAX 64

static bool probed;
static const ChGpuOps* backend;
static const ChGpuNode* gpu_node;
static bool widgets_on = true;
static uint32_t refusals;
static ChGpuOps ops;

/* ---- batching ---- */

enum { REC_FILL = 1, REC_COPY, REC_OVER, REC_ALPHA, REC_STRETCH };

/* one queued operation, enough to draw it on the CPU */
typedef struct {
	uint8_t kind;
	ChGpuSurface dst, src;
	int dx, dy, sx, sy, w, h;	/* stretch: dx, dy, dw (w), dh (h) */
	int cx, cy, cw, ch;			/* stretch clip */
	uint32_t color;
	double opacity;
} ChGpuRecord;

static ChGpuRecord rec[BATCH_MAX];
static int rec_n, rec_max;
static int batch_depth;
static bool batch_on;
static uint32_t batch_fails;
static bool batch_broken;
static uint64_t batch_submits, batch_ops, batch_cpu;

static uint32_t* px(const ChGpuSurface* s, int x, int y) {
	return s->pixels + (size_t)y * (size_t)s->pitch + x;
}

/* the CPU drawing of a refused operation, as the GPU would have drawn it */
static void replay(const ChGpuRecord* r) {
	switch (r->kind) {
	case REC_FILL:
		for (int j = 0; j < r->h; j++) {
			uint32_t* d = px(&r->dst, r->dx, r->dy + j);
			for (int i = 0; i < r->w; i++)
				d[i] = r->color;
		}
		break;
	case REC_COPY:
		for (int j = 0; j < r->h; j++)
			memcpy(px(&r->dst, r->dx, r->dy + j), px(&r->src, r->sx, r->sy + j),
				   (size_t)r->w * 4);
		break;
	case REC_OVER:
		for (int j = 0; j < r->h; j++) {
			uint32_t* d = px(&r->dst, r->dx, r->dy + j);
			const uint32_t* s = px(&r->src, r->sx, r->sy + j);
			for (int i = 0; i < r->w; i++)
				d[i] = ChColorAlphaBlend2(d[i], s[i]);
		}
		break;
	case REC_ALPHA:
		for (int j = 0; j < r->h; j++) {
			uint32_t* d = px(&r->dst, r->dx, r->dy + j);
			const uint32_t* s = px(&r->src, r->sx, r->sy + j);
			for (int i = 0; i < r->w; i++)
				d[i] = ChColorAlphaBlend(d[i], s[i], r->opacity);
		}
		break;
	case REC_STRETCH: {
		/* nearest pixel, (src << 16) / dst stepping from the scaled
		 * rectangle's corner: what the GPU and the compositor do */
		int sw = r->src.width, sh = r->src.height;
		uint32_t xstep = (uint32_t)(((uint64_t)(uint32_t)sw << 16) / (uint32_t)r->w);
		uint32_t ystep = (uint32_t)(((uint64_t)(uint32_t)sh << 16) / (uint32_t)r->h);
		for (int y = r->cy; y < r->cy + r->ch; y++) {
			int sy = (int)(((uint64_t)(uint32_t)(y - r->dy) * ystep) >> 16);
			if (sy >= sh)
				sy = sh - 1;
			const uint32_t* srow = px(&r->src, 0, sy);
			uint32_t* drow = px(&r->dst, 0, y);
			for (int x = r->cx; x < r->cx + r->cw; x++) {
				int sx = (int)(((uint64_t)(uint32_t)(x - r->dx) * xstep) >> 16);
				drow[x] = ChColorAlphaBlend2(drow[x], srow[sx < sw ? sx : sw - 1]);
			}
		}
		break;
	}
	}
}

/* run what is queued; the CPU draws what the GPU did not */
static void flush() {
	if (!rec_n)
		return;
	int done = backend->batch_submit();
	if (done < 0)
		done = 0;
	if (done > rec_n)
		done = rec_n;
	for (int i = done; i < rec_n; i++)
		replay(&rec[i]);
	batch_submits++;
	batch_ops += (uint64_t)rec_n;
	batch_cpu += (uint64_t)(rec_n - done);
	if (batch_submits == 64 || (batch_submits & 0x3FFF) == 0)
		_KePrint("[chitralekha]: %d gpu batches, %d operations, %d of them redrawn on the cpu \r\n",
				 (int)batch_submits, (int)batch_ops, (int)batch_cpu);
	if (done == 0) {
		if (++batch_fails == BATCH_FAIL_LIMIT) {
			_KePrint("[chitralekha]: the gpu refused %d batches in a row, no more batching \r\n",
					 BATCH_FAIL_LIMIT);
			batch_broken = true;
		}
	} else {
		batch_fails = 0;
	}
	rec_n = 0;
}

/* room for one more record (running the queue when it is full) */
static ChGpuRecord* rec_next() {
	if (rec_n >= rec_max)
		flush();
	ChGpuRecord* r = &rec[rec_n];
	memset(r, 0, sizeof(*r));
	return r;
}

void ChGpuBatchBegin() {
	if (batch_depth++ > 0)
		return;
	if (!ChGpuOpen(NULL) || !backend->batch_begin || batch_broken)
		return;
	rec_n = 0;
	rec_max = backend->batch_max < BATCH_MAX ? backend->batch_max : BATCH_MAX;
	if (rec_max > 0)
		batch_on = backend->batch_begin();
}

void ChGpuBatchEnd() {
	if (batch_depth == 0 || --batch_depth > 0 || !batch_on)
		return;
	flush();
	backend->batch_end();
	batch_on = false;
}

void ChGpuBatchFlush() {
	if (batch_on)
		flush();
}

bool ChGpuBatching() {
	return batch_on;
}

/* ---- the operation table ChGpuOpen hands out ---- */

/* a refusal while queueing: the queue runs first, so the caller's CPU
 * drawing lands after it */
static bool refused() {
	flush();
	return false;
}

static bool op_fill(ChGpuSurface* dst, int x, int y, int w, int h, uint32_t argb) {
	if (!batch_on)
		return backend->fill(dst, x, y, w, h, argb);
	ChGpuRecord* r = rec_next();
	if (!backend->fill(dst, x, y, w, h, argb))
		return refused();
	r->kind = REC_FILL;
	r->dst = *dst;
	r->dx = x;
	r->dy = y;
	r->w = w;
	r->h = h;
	r->color = argb;
	rec_n++;
	return true;
}

static void rec_blit(ChGpuRecord* r, uint8_t kind, ChGpuSurface* dst, int dx, int dy,
					 const ChGpuSurface* src, int sx, int sy, int w, int h) {
	r->kind = kind;
	r->dst = *dst;
	r->src = *src;
	r->dx = dx;
	r->dy = dy;
	r->sx = sx;
	r->sy = sy;
	r->w = w;
	r->h = h;
	rec_n++;
}

static bool op_copy(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx, int sy,
					int w, int h) {
	if (!batch_on)
		return backend->copy(dst, dx, dy, src, sx, sy, w, h);
	ChGpuRecord* r = rec_next();
	if (!backend->copy(dst, dx, dy, src, sx, sy, w, h))
		return refused();
	rec_blit(r, REC_COPY, dst, dx, dy, src, sx, sy, w, h);
	return true;
}

static bool op_over(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx, int sy,
					int w, int h) {
	if (!batch_on)
		return backend->blit_over(dst, dx, dy, src, sx, sy, w, h);
	ChGpuRecord* r = rec_next();
	if (!backend->blit_over(dst, dx, dy, src, sx, sy, w, h))
		return refused();
	rec_blit(r, REC_OVER, dst, dx, dy, src, sx, sy, w, h);
	return true;
}

static bool op_alpha(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx, int sy,
					 int w, int h, double opacity) {
	if (!batch_on)
		return backend->blit_alpha(dst, dx, dy, src, sx, sy, w, h, opacity);
	ChGpuRecord* r = rec_next();
	if (!backend->blit_alpha(dst, dx, dy, src, sx, sy, w, h, opacity))
		return refused();
	rec_blit(r, REC_ALPHA, dst, dx, dy, src, sx, sy, w, h);
	r->opacity = opacity;
	return true;
}

static bool op_stretch(ChGpuSurface* dst, int dx, int dy, int dw, int dh, const ChGpuSurface* src,
					   int cx, int cy, int cw, int ch) {
	if (!batch_on)
		return backend->stretch_over(dst, dx, dy, dw, dh, src, cx, cy, cw, ch);
	ChGpuRecord* r = rec_next();
	if (!backend->stretch_over(dst, dx, dy, dw, dh, src, cx, cy, cw, ch))
		return refused();
	rec_blit(r, REC_STRETCH, dst, dx, dy, src, 0, 0, dw, dh);
	r->cx = cx;
	r->cy = cy;
	r->cw = cw;
	r->ch = ch;
	return true;
}

static void op_forget(const uint32_t* pixels) {
	/* nothing queued may still use it */
	if (batch_on)
		flush();
	if (backend->forget)
		backend->forget(pixels);
}

const ChGpuOps* ChGpuOpen(const ChGpuNode** node) {
	if (!probed) {
		probed = true;
		for (uint32_t i = 0; i < GPU_TABLE_SIZE && !backend; i++) {
			int fd = _KeOpenFile((char*)gpu_table[i].path, FILE_OPEN_READ_ONLY);
			if (fd == -1)
				continue;
			const ChGpuOps* b = gpu_table[i].probe(fd);
			if (!b) {
				_KeCloseFile(fd);
				continue;
			}
			backend = b;
			gpu_node = &gpu_table[i];
			memset(&ops, 0, sizeof(ops));
			ops.name = b->name;
			ops.fill = b->fill ? op_fill : NULL;
			ops.copy = b->copy ? op_copy : NULL;
			ops.blit_over = b->blit_over ? op_over : NULL;
			ops.blit_alpha = b->blit_alpha ? op_alpha : NULL;
			ops.stretch_over = b->stretch_over ? op_stretch : NULL;
			ops.forget = op_forget;
			/* batching is this file's business, not the caller's */
			ops.batch_max = b->batch_begin ? b->batch_max : 0;
		}
	}
	if (node)
		*node = gpu_node;
	return backend ? &ops : NULL;
}

void ChGpuSetEnabled(bool enabled) {
	widgets_on = enabled;
}

/* worth it: big enough (inside a batch, anything: the submit is paid
 * once for all), inside 16 bit coordinates */
static bool worth(int x, int y, int w, int h) {
	if (!widgets_on || refusals >= GPU_REFUSAL_LIMIT || w <= 0 || h <= 0 || x < 0 || y < 0 ||
		x + w > 0xFFFF || y + h > 0xFFFF)
		return false;
	if (!ChGpuOpen(NULL))
		return false;
	return batch_on || (uint32_t)w * (uint32_t)h >= gpu_node->min_pixels;
}

static bool counted(bool drew) {
	refusals = drew ? 0 : refusals + 1;
	return drew;
}

bool ChGpuFill(ChGpuSurface* dst, int x, int y, int w, int h, uint32_t argb) {
	if (!worth(x, y, w, h) || !ops.fill)
		return false;
	return counted(ops.fill(dst, x, y, w, h, argb));
}

bool ChGpuCopy(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx, int sy, int w,
			   int h) {
	if (!worth(dx, dy, w, h) || !worth(sx, sy, w, h) || !ops.copy)
		return false;
	return counted(ops.copy(dst, dx, dy, src, sx, sy, w, h));
}

bool ChGpuBlitOver(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx, int sy,
				   int w, int h) {
	if (!worth(dx, dy, w, h) || !worth(sx, sy, w, h) || !ops.blit_over)
		return false;
	return counted(ops.blit_over(dst, dx, dy, src, sx, sy, w, h));
}

bool ChGpuBlitAlpha(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx, int sy,
					int w, int h, double opacity) {
	if (!worth(dx, dy, w, h) || !worth(sx, sy, w, h) || !ops.blit_alpha)
		return false;
	return counted(ops.blit_alpha(dst, dx, dy, src, sx, sy, w, h, opacity));
}

bool ChGpuStretchOver(ChGpuSurface* dst, int dx, int dy, int dw, int dh,
					  const ChGpuSurface* src) {
	if (dw <= 0 || dh <= 0 || !src || src->width <= 0 || src->height <= 0)
		return false;
	/* written: the scaled rectangle inside the destination */
	int x0 = dx < 0 ? 0 : dx, y0 = dy < 0 ? 0 : dy;
	int x1 = dx + dw < dst->width ? dx + dw : dst->width;
	int y1 = dy + dh < dst->height ? dy + dh : dst->height;
	if (x1 <= x0 || y1 <= y0 || dx < 0 || dy < 0 || !worth(x0, y0, x1 - x0, y1 - y0) ||
		!ops.stretch_over)
		return false;
	return counted(ops.stretch_over(dst, dx, dy, dw, dh, src, x0, y0, x1 - x0, y1 - y0));
}

void ChGpuForget(const uint32_t* pixels) {
	if (backend)
		op_forget(pixels);
}

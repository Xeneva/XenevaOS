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
 * GPU backend for Vivante 2D cores (/dev/vivante, Drivers/GPU/vivante).
 *
 * Surfaces are the calling process's own memory (for the compositor its
 * canvas, wallpaper, window buffers and scanout mapping; for an
 * application its canvas and window buffer). The driver makes each one GPU visible once
 * (VIVANTE_IOC_MAP) and returns a handle; handles are kept here by pixel
 * address and shape, the least recently used dropped when the table is
 * full. Every VIVANTE_IOC_DRAW is complete when it returns, and the driver
 * re-checks the pages behind a handle each time, so a handle kept after
 * its buffer moved is harmless -- forget() just gives the slot back early.
 *
 * Batching: between batch_begin and batch_end operations are queued here
 * as vivante_op_t and batch_submit hands the queue to the driver in one
 * VIVANTE_IOC_BATCH. A handle a queued operation uses is never given away
 * while the batch is open.
 *
 * Only the operations the driver's self tests passed are offered.
 */

#include <stdint.h>
#include <string.h>
#include <_xeneva.h>
#include <sys/_kefile.h>
#include <sys/iocodes.h>
#include <Drivers/vivante_ioctl.h>
#include "chgpu.h"

/* canvas, wallpaper, scanout, and per window its buffer and drop shadow */
#define VIV_SURFACES 28

typedef struct {
	const uint32_t* pixels;
	int width, height, pitch;
	uint64_t handle;	/* 0: free */
	uint64_t used;
} VivSurface;

static int viv_fd = -1;
/* the handle table is per process; a second thread finding it in use
 * draws that operation with the CPU */
static volatile uint32_t viv_inuse;

static bool viv_enter() {
	return !__atomic_exchange_n(&viv_inuse, 1, __ATOMIC_ACQUIRE);
}

static void viv_leave() {
	__atomic_store_n(&viv_inuse, 0, __ATOMIC_RELEASE);
}
static VivSurface surfaces[VIV_SURFACES];
static uint64_t viv_clock;

/* the batch: queued operations; the clock when it began (a surface used
 * since then is in the queue) */
static bool viv_batching;
static vivante_op_t viv_queue[VIVANTE_BATCH_MAX];
static int viv_queued;
static uint64_t viv_batch_clock;

/* the batch holds the table for its whole length */
static bool viv_lock() {
	return viv_batching || viv_enter();
}

static void viv_unlock() {
	if (!viv_batching)
		viv_leave();
}

static bool in_batch(const VivSurface* s) {
	return viv_batching && s->used > viv_batch_clock;
}

static void viv_unmap(VivSurface* s) {
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	io.ulong_1 = s->handle;
	_KeFileIoControl(viv_fd, VIVANTE_IOC_UNMAP, &io);
	s->handle = 0;
}

/* the handle for a surface, mapping it on first use; 0 when the driver
 * cannot reach it */
static uint64_t viv_handle(const ChGpuSurface* d) {
	if (!d->pixels || d->pitch <= 0 || d->pitch > 0xFFFF || d->width <= 0 || d->height <= 0)
		return 0;
	VivSurface* pick = NULL;
	for (int i = 0; i < VIV_SURFACES; i++) {
		VivSurface* s = &surfaces[i];
		if (!s->handle || s->pixels != d->pixels)
			continue;
		if (s->width == d->width && s->height == d->height && s->pitch == d->pitch) {
			s->used = ++viv_clock;
			return s->handle;
		}
		/* same buffer, new shape (a resize): map it again -- not while
		 * the queue still uses the old shape */
		if (in_batch(s))
			return 0;
		viv_unmap(s);
	}
	for (int i = 0; i < VIV_SURFACES && !pick; i++)
		if (!surfaces[i].handle)
			pick = &surfaces[i];
	if (!pick) {
		pick = &surfaces[0];
		for (int i = 1; i < VIV_SURFACES; i++)
			if (surfaces[i].used < pick->used)
				pick = &surfaces[i];
		if (in_batch(pick))
			return 0;
		viv_unmap(pick);
	}
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	io.ulong_1 = (uint64_t)d->pixels;
	io.uint_1 = (uint32_t)d->width;
	io.uint_2 = (uint32_t)d->height;
	io.ushort_1 = (uint16_t)d->pitch;
	if (_KeFileIoControl(viv_fd, VIVANTE_IOC_MAP, &io) != 0 || !io.ulong_2)
		return 0;
	pick->pixels = d->pixels;
	pick->width = d->width;
	pick->height = d->height;
	pick->pitch = d->pitch;
	pick->handle = io.ulong_2;
	pick->used = ++viv_clock;
	return pick->handle;
}

/* one operation: now, or into the batch's queue */
static bool viv_submit(uint8_t op, uint8_t alpha, uint64_t dst, uint64_t src, uint64_t xy4,
					   uint64_t whc) {
	if (viv_batching) {
		if (viv_queued >= VIVANTE_BATCH_MAX)
			return false;
		vivante_op_t* o = &viv_queue[viv_queued++];
		memset(o, 0, sizeof(*o));
		o->op = op;
		o->alpha = alpha;
		o->dst = (uint32_t)dst;
		o->src = (uint32_t)src;
		o->xy4 = xy4;
		o->whc = whc;
		return true;
	}
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	io.uchar_1 = op;
	io.uchar_2 = alpha;
	io.uint_1 = (uint32_t)dst;
	io.uint_2 = (uint32_t)src;
	io.ulong_1 = xy4;
	io.ulong_2 = whc;
	return _KeFileIoControl(viv_fd, VIVANTE_IOC_DRAW, &io) == 0;
}

static bool viv_draw_locked(uint8_t op, uint8_t alpha, const ChGpuSurface* dst, int dx, int dy,
							const ChGpuSurface* src, int sx, int sy, int w, int h,
							uint32_t color) {
	uint64_t dh = viv_handle(dst);
	if (!dh)
		return false;
	uint64_t sh = 0;
	if (src) {
		sh = viv_handle(src);
		if (!sh)
			return false;
	}
	return viv_submit(op, alpha, dh, sh, VIVANTE_XY4(dx, dy, sx, sy), VIVANTE_WHC(w, h, color));
}

static bool viv_draw(uint8_t op, uint8_t alpha, const ChGpuSurface* dst, int dx, int dy,
					 const ChGpuSurface* src, int sx, int sy, int w, int h, uint32_t color) {
	if (!viv_lock())
		return false;
	bool drew = viv_draw_locked(op, alpha, dst, dx, dy, src, sx, sy, w, h, color);
	viv_unlock();
	return drew;
}

static bool viv_fill(ChGpuSurface* dst, int x, int y, int w, int h, uint32_t argb) {
	return viv_draw(VIVANTE_OP_FILL, 0, dst, x, y, NULL, 0, 0, w, h, argb);
}

static bool viv_copy(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx, int sy, int w,
					 int h) {
	return viv_draw(VIVANTE_OP_COPY, 0, dst, dx, dy, src, sx, sy, w, h, 0);
}

static bool viv_over(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx, int sy, int w,
					 int h) {
	return viv_draw(VIVANTE_OP_OVER, 0, dst, dx, dy, src, sx, sy, w, h, 0);
}

static bool viv_alpha(ChGpuSurface* dst, int dx, int dy, const ChGpuSurface* src, int sx, int sy,
					  int w, int h, double opacity) {
	if (opacity < 0.0)
		opacity = 0.0;
	if (opacity > 1.0)
		opacity = 1.0;
	uint8_t a = (uint8_t)(opacity * 255.0 + 0.5);
	return viv_draw(VIVANTE_OP_ALPHA, a, dst, dx, dy, src, sx, sy, w, h, 0);
}

static bool viv_stretch(ChGpuSurface* dst, int dx, int dy, int dw, int dh, const ChGpuSurface* src,
						int cx, int cy, int cw, int ch) {
	if (!viv_lock())
		return false;
	uint64_t dh_ = viv_handle(dst);
	uint64_t sh = dh_ ? viv_handle(src) : 0;
	bool drew = dh_ && sh &&
				viv_submit(VIVANTE_OP_STRETCH, VIVANTE_STRETCH_BLEND, dh_, sh,
						   VIVANTE_XY4(dx, dy, dw, dh), VIVANTE_XY4(cx, cy, cw, ch));
	viv_unlock();
	return drew;
}

static void viv_forget(const uint32_t* pixels) {
	/* waits: a forgotten buffer must not stay in the table (inside a
	 * batch the caller has run the queue first) */
	while (!viv_lock())
		;
	for (int i = 0; i < VIV_SURFACES; i++)
		if (surfaces[i].handle && surfaces[i].pixels == pixels)
			viv_unmap(&surfaces[i]);
	viv_unlock();
}

static bool viv_batch_begin() {
	if (viv_batching || !viv_enter())
		return false;
	viv_batching = true;
	viv_queued = 0;
	viv_batch_clock = viv_clock;
	return true;
}

/* the queue in one submit: how many, from the first, were drawn */
static int viv_batch_submit() {
	int n = viv_queued;
	viv_queued = 0;
	viv_batch_clock = viv_clock;
	if (!n)
		return 0;
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	io.ulong_1 = (uint64_t)viv_queue;
	io.uint_1 = (uint32_t)n;
	_KeFileIoControl(viv_fd, VIVANTE_IOC_BATCH, &io);
	int done = (int)io.uint_2;
	return done < 0 ? 0 : (done > n ? n : done);
}

static void viv_batch_end() {
	viv_queued = 0;
	viv_batching = false;
	viv_leave();
}

static ChGpuOps viv_ops;

const ChGpuOps* ChGpuVivanteProbe(int fd) {
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	if (_KeFileIoControl(fd, VIVANTE_IOC_INFO, &io) != 0) {
		_KePrint("[chitralekha]: vivante: driver did not answer \r\n");
		return NULL;
	}
	uint32_t caps = io.uint_1;
	if (!(caps & VIVANTE_CAP_2D_CORE)) {
		_KePrint("[chitralekha]: vivante: no 2D core \r\n");
		return NULL;
	}
	if (!(caps & VIVANTE_CAP_USER_MEM)) {
		_KePrint("[chitralekha]: vivante: GC%x present but its MMU is off (caps %x): the GPU cannot "
				 "reach window buffers \r\n",
				 io.uint_2, caps);
		return NULL;
	}
	memset(&viv_ops, 0, sizeof(viv_ops));
	viv_ops.name = "vivante-2d";
	if (caps & VIVANTE_CAP_2D_FILL)
		viv_ops.fill = viv_fill;
	if (caps & VIVANTE_CAP_2D_BLIT)
		viv_ops.copy = viv_copy;
	if (caps & VIVANTE_CAP_2D_BLEND)
		viv_ops.blit_over = viv_over;
	if (caps & VIVANTE_CAP_2D_ALPHA)
		viv_ops.blit_alpha = viv_alpha;
	if (caps & VIVANTE_CAP_2D_STRETCH)
		viv_ops.stretch_over = viv_stretch;
	viv_ops.forget = viv_forget;
	viv_ops.batch_begin = viv_batch_begin;
	viv_ops.batch_submit = viv_batch_submit;
	viv_ops.batch_end = viv_batch_end;
	viv_ops.batch_max = VIVANTE_BATCH_MAX;
	if (!viv_ops.copy && !viv_ops.blit_over && !viv_ops.blit_alpha) {
		_KePrint("[chitralekha]: vivante: no 2D operation passed the driver's self tests (caps %x) "
				 "\r\n",
				 caps);
		return NULL;
	}
	viv_fd = fd;
	memset(surfaces, 0, sizeof(surfaces));
	_KePrint("[chitralekha]: vivante: GC%x rev %x, caps %x, rows aligned to %d bytes \r\n", io.uint_2,
			 (uint32_t)io.ulong_2, caps, (int)io.ushort_1);
	return &viv_ops;
}

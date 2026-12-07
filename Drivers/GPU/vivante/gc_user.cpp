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
 * Surfaces in process memory, for VIVANTE_IOC_MAP / UNMAP / DRAW.
 *
 * A mapping is a window onto the caller's address space: the pages behind
 * a pixel range, found by walking the caller's page tables (TTBR0) and
 * entered into the 2D core's MMU in a run of free 4 MiB chunks of the GPU
 * address window (GC_USER_VA_BASE), the least recently used mapping of
 * any process giving way when the window is full. Before
 * every operation the pages the rectangles touch are walked again: a page
 * that moved is re-entered, a page that is gone (or not writable for a
 * destination) refuses the operation. So a handle only ever reaches what
 * its address space maps now, and only from that address space.
 *
 * The GPU does not snoop the CPU caches. Around each operation the rows it
 * reads are cleaned (CPU writes reach memory) and the rows it writes are
 * cleaned and invalidated before (nothing dirty lands on top of the GPU's
 * result later) and invalidated again after (no line the CPU fetched
 * meanwhile hides the result). Pages mapped uncached (a scanout buffer)
 * skip all of that.
 *
 * One submit at a time, across all processes: a caller that finds the
 * core busy waits a little, then is told no and draws with the CPU. A
 * submit is one operation (VIVANTE_IOC_DRAW) or a batch of them
 * (VIVANTE_IOC_BATCH); its caller sleeps until the core's interrupt says
 * it is done (gc_irq.cpp).
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include <Drivers/vivante_ioctl.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <bordoisila_io.h>
#include <Hal/sched.h>
#include "vivante.h"

#define USER_LIMIT	   0x0000800000000000ULL
#define DESC_ADDR	   0x0000FFFFFFFFF000ULL
#define APTABLE_NO_EL0 (1ULL << 61)
#define APTABLE_RO	   (1ULL << 62)
#define AP_RO		   (1ULL << 7)
#define ATTR_NORMAL_WB 1

typedef struct {
	uint32_t handle; /* 0: slot free */
	uint32_t gva;	 /* GPU address of uva */
	uint32_t chunks; /* GC_USER_CHUNK units it occupies */
	uint64_t root;	 /* translation table of the address space that made it */
	uint64_t uva;	 /* page aligned start */
	uint32_t offset; /* first pixel - uva */
	uint32_t pages;
	uint32_t width, height, pitch; /* pitch in pixels */
	uint64_t last_use;
} gc_map_t;

typedef struct {
	uint64_t phys;
	bool writable;
	bool cached;
} upage_t;

AURORA_PRIVATE gc_map_t maps[GC_USER_MAPS];
AURORA_PRIVATE uint8_t chunk_used[GC_USER_CHUNKS];
AURORA_PRIVATE uint32_t generation;
AURORA_PRIVATE uint64_t use_clock;
AURORA_PRIVATE gc_core_t* core;
AURORA_PRIVATE gc_cmdbuf_t* cmd;
AURORA_PRIVATE uint32_t op_caps;
AURORA_PRIVATE uint32_t align_bytes = 4;
AURORA_PRIVATE volatile uint32_t busy;
AURORA_PRIVATE volatile uint64_t busy_since;
AURORA_PRIVATE uint32_t failures;
AURORA_PRIVATE uint64_t ops_done, ops_us, submits;

AURORA_PRIVATE bool lock_try();
AURORA_PRIVATE void lock_drop();

AURORA_PUBLIC void gc_user_init(gc_core_t* gc2d, gc_cmdbuf_t* cb, uint32_t caps, uint32_t align) {
	core = gc2d;
	cmd = cb;
	op_caps = caps;
	align_bytes = align ? align : 4;
}

AURORA_PRIVATE uint64_t current_root() {
	uint64_t ttbr0;
	__asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr0));
	return ttbr0 & DESC_ADDR;
}

/* the caller's page behind va: physical address and access */
AURORA_PRIVATE bool user_page(uint64_t va, upage_t* out) {
	if (va >= USER_LIMIT)
		return false;
	uint64_t* tbl = (uint64_t*)P2V(current_root());
	bool ro = false;
	for (int level = 0; level <= 3; level++) {
		unsigned shift = 39 - 9 * level;
		uint64_t d = tbl[(va >> shift) & 0x1FF];
		if (!(d & PTE_VALID))
			return false;
		if (level < 3 && (d & PTE_TABLE)) {
			if (d & APTABLE_NO_EL0)
				return false;
			if (d & APTABLE_RO)
				ro = true;
			tbl = (uint64_t*)P2V(d & DESC_ADDR);
			continue;
		}
		/* a block (levels 1, 2) or a page (level 3) */
		if (level == 0 || (level == 3 && !(d & PTE_TABLE)))
			return false;
		if (!(d & PTE_AF) || !(d & PTE_AP_RW_USER))
			return false;
		if (d & AP_RO)
			ro = true;
		uint64_t size = 1ULL << shift;
		out->phys = (d & DESC_ADDR & ~(size - 1)) + (va & (size - 1) & ~(uint64_t)PAGE_MASK);
		out->writable = !ro;
		out->cached = ((d >> 2) & 7) == ATTR_NORMAL_WB;
		return true;
	}
	return false;
}

AURORA_PRIVATE uint32_t slot_gva(int slot) {
	return maps[slot].gva;
}

AURORA_PRIVATE void slot_release(int slot) {
	gc_map_t* m = &maps[slot];
	for (uint32_t i = 0; i < m->pages; i++)
		gc_mmu_set(slot_gva(slot) + i * PAGE_SIZE, 0, false);
	uint32_t first = (m->gva - GC_USER_VA_BASE) / GC_USER_CHUNK;
	for (uint32_t c = 0; c < m->chunks && first + c < GC_USER_CHUNKS; c++)
		chunk_used[first + c] = 0;
	m->handle = 0;
	m->chunks = 0;
}

/* first run of n free chunks, -1 when there is none */
AURORA_PRIVATE int chunks_find(uint32_t n) {
	uint32_t run = 0;
	for (uint32_t c = 0; c < GC_USER_CHUNKS; c++) {
		run = chunk_used[c] ? 0 : run + 1;
		if (run == n)
			return (int)(c + 1 - n);
	}
	return -1;
}

/* the least recently used mapping, -1 when none is left */
AURORA_PRIVATE int slot_oldest() {
	int oldest = -1;
	for (int i = 0; i < GC_USER_MAPS; i++)
		if (maps[i].handle && (oldest < 0 || maps[i].last_use < maps[oldest].last_use))
			oldest = i;
	return oldest;
}

/* (re)enter the pages [first, last] of a mapping; false when one is not
 * mapped (or not writable when the GPU writes it). *cached: one of them is
 * write-back memory */
AURORA_PRIVATE bool slot_follow(int slot, uint32_t first, uint32_t last, bool write, bool* cached) {
	gc_map_t* m = &maps[slot];
	*cached = false;
	for (uint32_t i = first; i <= last && i < m->pages; i++) {
		upage_t pg;
		if (!user_page(m->uva + (uint64_t)i * PAGE_SIZE, &pg))
			return false;
		if (write && !pg.writable)
			return false;
		if (pg.cached)
			*cached = true;
		if (!gc_mmu_set(slot_gva(slot) + i * PAGE_SIZE, pg.phys, pg.writable))
			return false;
	}
	return true;
}

AURORA_PRIVATE int
map_locked(uint64_t pixels, uint32_t width, uint32_t height, uint32_t pitch, uint64_t* handle) {
	if (!core || !core->mmu_on || !width || !height || pitch < width || (pixels & 3) ||
		width > 0x7FFF || height > 0x7FFF)
		return -1;
	uint64_t uva = pixels & ~(uint64_t)PAGE_MASK;
	uint32_t offset = (uint32_t)(pixels - uva);
	uint64_t bytes = offset + ((uint64_t)pitch * (height - 1) + width) * 4;
	if (bytes > GC_USER_MAX || pixels >= USER_LIMIT || bytes > USER_LIMIT - uva)
		return -1;

	/* a free entry and a run of free GPU addresses; the mappings used
	 * longest ago give way for them */
	uint32_t n = (uint32_t)((bytes + GC_USER_CHUNK - 1) / GC_USER_CHUNK);
	int slot = -1;
	for (int i = 0; i < GC_USER_MAPS && slot < 0; i++)
		if (!maps[i].handle)
			slot = i;
	if (slot < 0) {
		slot = slot_oldest();
		slot_release(slot);
	}
	int first = chunks_find(n);
	while (first < 0) {
		int old = slot_oldest();
		if (old < 0)
			return -1;
		slot_release(old);
		first = chunks_find(n);
	}
	for (uint32_t c = 0; c < n; c++)
		chunk_used[first + c] = 1;
	gc_map_t* m = &maps[slot];
	m->gva = GC_USER_VA_BASE + (uint32_t)first * GC_USER_CHUNK;
	m->chunks = n;
	m->root = current_root();
	m->uva = uva;
	m->offset = offset;
	m->pages = (uint32_t)((bytes + PAGE_MASK) / PAGE_SIZE);
	m->width = width;
	m->height = height;
	m->pitch = pitch;
	m->last_use = ++use_clock;
	bool cached;
	if (!slot_follow(slot, 0, m->pages - 1, false, &cached)) {
		slot_release(slot);
		return -1;
	}
	generation = (generation + 1) & 0xFFFFFF;
	m->handle = (generation << 8) | (uint32_t)(slot + 1);
	*handle = m->handle;
	return 0;
}

AURORA_PUBLIC int
gc_user_map(uint64_t pixels, uint32_t width, uint32_t height, uint32_t pitch, uint64_t* handle) {
	if (!core || !lock_try())
		return -1;
	int r = map_locked(pixels, width, height, pitch, handle);
	lock_drop();
	return r;
}

AURORA_PRIVATE int slot_of(uint64_t handle) {
	int slot = (int)(handle & 0xFF) - 1;
	if (slot < 0 || slot >= GC_USER_MAPS || !handle || maps[slot].handle != handle ||
		maps[slot].root != current_root())
		return -1;
	return slot;
}

/* a process is done with /dev/vivante: every mapping its address space
 * made goes (the GPU is idle between operations: submits are synchronous) */
AURORA_PUBLIC int gc_user_release_root(uint64_t root) {
	if (!core || !lock_try())
		return -1;
	int n = 0;
	for (int i = 0; i < GC_USER_MAPS; i++)
		if (maps[i].handle && maps[i].root == root) {
			slot_release(i);
			n++;
		}
	lock_drop();
	return n;
}

AURORA_PUBLIC int gc_user_unmap(uint64_t handle) {
	if (!core || !lock_try())
		return -1;
	int slot = slot_of(handle);
	if (slot >= 0)
		slot_release(slot);
	lock_drop();
	return slot >= 0 ? 0 : -1;
}

AURORA_PRIVATE uint64_t dcache_line() {
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	return 4ULL << ((ctr >> 16) & 0xF);
}

/* clean (cvac) or clean + invalidate (civac) the rows of a rectangle, by
 * the caller's own addresses */
AURORA_PRIVATE void rows_maintain(gc_map_t* m, int x, int y, int w, int h, bool invalidate) {
	uint64_t line = dcache_line();
	uint64_t pitch = (uint64_t)m->pitch * 4;
	uint64_t base = m->uva + m->offset + (uint64_t)y * pitch + (uint64_t)x * 4;
	uint64_t len = (uint64_t)w * 4;
	/* rows close together: one sweep over the whole span */
	if (pitch - len < 256) {
		len = (uint64_t)(h - 1) * pitch + len;
		h = 1;
	}
	for (int j = 0; j < h; j++) {
		uint64_t a = (base + (uint64_t)j * pitch) & ~(line - 1);
		uint64_t end = base + (uint64_t)j * pitch + len;
		if (invalidate)
			for (; a < end; a += line)
				__asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
		else
			for (; a < end; a += line)
				__asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

/* the rectangle lies in the surface; its pages are current */
AURORA_PRIVATE bool rect_ready(int slot, int x, int y, int w, int h, bool write, bool* cached) {
	gc_map_t* m = &maps[slot];
	if (x + w > (int)m->width || y + h > (int)m->height)
		return false;
	uint64_t gaddr = (uint64_t)slot_gva(slot) + m->offset;
	if ((gaddr % align_bytes) || (((uint64_t)m->pitch * 4) % align_bytes))
		return false;
	uint64_t first = m->offset + ((uint64_t)y * m->pitch + x) * 4;
	uint64_t last = m->offset + ((uint64_t)(y + h - 1) * m->pitch + x + w) * 4 - 1;
	m->last_use = ++use_clock;
	return slot_follow(
		slot, (uint32_t)(first / PAGE_SIZE), (uint32_t)(last / PAGE_SIZE), write, cached);
}

AURORA_PRIVATE gc_surface_t slot_surface(int slot) {
	gc_surface_t s;
	s.addr = slot_gva(slot) + maps[slot].offset;
	s.stride = maps[slot].pitch * 4;
	s.width = maps[slot].width;
	s.height = maps[slot].height;
	return s;
}

/* after a failed operation: reset the core, set it up again, MMU on */
AURORA_PRIVATE void recover() {
	if (gc_mmu_restart(core, cmd))
		UARTDebugOut("[vivante]: 2D core reset after a failed operation \r\n");
	else
		UARTDebugOut("[vivante]: 2D core did not recover; 2D operations off \r\n");
}

/* run the stream built in cmd (operations, already pipe-selected and
 * flushed) to its end; recover the core when it failed */
AURORA_PRIVATE bool submit(uint32_t count) {
	gc_cmd_wait_idle(cmd);
	gc_cmd_event(cmd, 0);
	gc_cmd_end(cmd);
	uint64_t t0 = bordoisila_now_us();
	/* a batch of large blends takes a while */
	bool ok = gc_run_wait(core, cmd, 100 + 10 * count) && gc_mmu_check(core);
	uint64_t before = ops_done;
	ops_done += count;
	ops_us += bordoisila_now_us() - t0;
	submits++;
	if ((before < 256 && ops_done >= 256) || (before >> 14) != (ops_done >> 14))
		UARTDebugOut("[vivante]: %d 2D operations in %d submits, %d us per submit on average, "
					 "%d interrupts (%s) \r\n",
					 (int)ops_done,
					 (int)submits,
					 (int)(ops_us / submits),
					 (int)core->irq_count,
					 core->irq_live ? "waiting on the interrupt" : "polling");
	if (!ok) {
		if (++failures <= 8)
			UARTDebugOut("[vivante]: a submit of %d 2D operations failed \r\n", (int)count);
		recover();
	}
	return ok;
}

AURORA_PRIVATE void stream_begin() {
	gc_cmd_reset(cmd);
	gc_cmd_pipe(cmd, GC_PIPE_2D);
	gc_mmu_flush(cmd);
}

/* the destination rows an operation wrote, invalidated again once the
 * GPU is done (slot -1: none) */
typedef struct {
	int slot;
	int x, y, w, h;
} gc_after_t;

AURORA_PRIVATE void after_done(const gc_after_t* a) {
	if (a->slot >= 0)
		rows_maintain(&maps[a->slot], a->x, a->y, a->w, a->h, true);
}

/* fill / copy / over / alpha */
AURORA_PRIVATE bool draw_prepare(const vivante_op_t* o, gc_after_t* after) {
	uint8_t op = o->op;
	uint32_t need = op == VIVANTE_OP_FILL	 ? VIVANTE_CAP_2D_FILL
					: op == VIVANTE_OP_COPY	 ? VIVANTE_CAP_2D_BLIT
					: op == VIVANTE_OP_OVER	 ? VIVANTE_CAP_2D_BLEND
					: op == VIVANTE_OP_ALPHA ? VIVANTE_CAP_2D_ALPHA
											 : 0;
	if (!need || !(op_caps & need))
		return false;
	int dx = (int)(o->xy4 & 0xFFFF), dy = (int)((o->xy4 >> 16) & 0xFFFF);
	int sx = (int)((o->xy4 >> 32) & 0xFFFF), sy = (int)((o->xy4 >> 48) & 0xFFFF);
	int w = (int)(o->whc & 0xFFFF), h = (int)((o->whc >> 16) & 0xFFFF);
	uint32_t color = (uint32_t)(o->whc >> 32);
	if (w <= 0 || h <= 0)
		return false;

	int ds = slot_of(o->dst);
	int ss = op == VIVANTE_OP_FILL ? -1 : slot_of(o->src);
	if (ds < 0 || (op != VIVANTE_OP_FILL && ss < 0))
		return false;
	bool dst_cached = false, src_cached = false;
	if (!rect_ready(ds, dx, dy, w, h, true, &dst_cached))
		return false;
	if (ss >= 0 && !rect_ready(ss, sx, sy, w, h, false, &src_cached))
		return false;

	if (ss >= 0 && src_cached)
		rows_maintain(&maps[ss], sx, sy, w, h, false);
	if (dst_cached) {
		rows_maintain(&maps[ds], dx, dy, w, h, true);
		after->slot = ds;
		after->x = dx;
		after->y = dy;
		after->w = w;
		after->h = h;
	}

	gc_surface_t dst = slot_surface(ds);
	gc_surface_t src = ss >= 0 ? slot_surface(ss) : dst;
	switch (op) {
	case VIVANTE_OP_FILL:
		gc_2d_clear(cmd, &dst, dx, dy, w, h, color);
		break;
	case VIVANTE_OP_COPY:
		gc_2d_copy(cmd, &dst, dx, dy, &src, sx, sy, w, h);
		break;
	case VIVANTE_OP_OVER:
		gc_2d_over(cmd, &dst, dx, dy, &src, sx, sy, w, h);
		break;
	default:
		gc_2d_alpha(cmd, &dst, dx, dy, &src, sx, sy, w, h, o->alpha);
		break;
	}
	return true;
}

/* the whole source scaled to (dx, dy, dw, dh), written inside the clip */
AURORA_PRIVATE bool stretch_prepare(const vivante_op_t* o, gc_after_t* after) {
	uint8_t flags = o->alpha;
	if (!(op_caps & VIVANTE_CAP_2D_STRETCH))
		return false;
	if ((flags & VIVANTE_STRETCH_BLEND) && !(op_caps & VIVANTE_CAP_2D_BLEND))
		return false;
	uint64_t rect = o->xy4, clip = o->whc;
	int dx = (int)(rect & 0xFFFF), dy = (int)((rect >> 16) & 0xFFFF);
	int dw = (int)((rect >> 32) & 0xFFFF), dh = (int)((rect >> 48) & 0xFFFF);
	int cx = (int)(clip & 0xFFFF), cy = (int)((clip >> 16) & 0xFFFF);
	int cw = (int)((clip >> 32) & 0xFFFF), ch = (int)((clip >> 48) & 0xFFFF);
	if (dw <= 0 || dh <= 0 || dx + dw > 0x7FFF || dy + dh > 0x7FFF)
		return false;
	int ds = slot_of(o->dst), ss = slot_of(o->src);
	if (ds < 0 || ss < 0)
		return false;

	/* what is written: clip, scaled rectangle and destination in common */
	int x0 = cx > dx ? cx : dx, y0 = cy > dy ? cy : dy;
	int x1 = cx + cw < dx + dw ? cx + cw : dx + dw;
	int y1 = cy + ch < dy + dh ? cy + ch : dy + dh;
	if (x1 > (int)maps[ds].width)
		x1 = (int)maps[ds].width;
	if (y1 > (int)maps[ds].height)
		y1 = (int)maps[ds].height;
	if (x1 <= x0 || y1 <= y0)
		return true; /* nothing to write */

	bool dst_cached = false, src_cached = false;
	if (!rect_ready(ds, x0, y0, x1 - x0, y1 - y0, true, &dst_cached))
		return false;
	if (!rect_ready(ss, 0, 0, (int)maps[ss].width, (int)maps[ss].height, false, &src_cached))
		return false;
	if (src_cached)
		rows_maintain(&maps[ss], 0, 0, (int)maps[ss].width, (int)maps[ss].height, false);
	if (dst_cached) {
		rows_maintain(&maps[ds], x0, y0, x1 - x0, y1 - y0, true);
		after->slot = ds;
		after->x = x0;
		after->y = y0;
		after->w = x1 - x0;
		after->h = y1 - y0;
	}

	gc_surface_t dst = slot_surface(ds);
	gc_surface_t src = slot_surface(ss);
	gc_2d_stretch(cmd,
				  &dst,
				  dx,
				  dy,
				  dw,
				  dh,
				  &src,
				  x0,
				  y0,
				  x1 - x0,
				  y1 - y0,
				  (flags & VIVANTE_STRETCH_BLEND) != 0);
	return true;
}

/* checks one operation, keeps the CPU caches out of its way and appends
 * it to the stream; false: refused, nothing appended */
AURORA_PRIVATE bool op_prepare(const vivante_op_t* o, gc_after_t* after) {
	after->slot = -1;
	if (!core->mmu_on)
		return false;
	if (o->op == VIVANTE_OP_STRETCH)
		return stretch_prepare(o, after);
	return draw_prepare(o, after);
}

/* one operation at a time, across all processes. A caller that finds
 * the core busy sleeps a little (the holder is itself asleep until the
 * GPU's interrupt) and tries again, for up to GC_LOCK_WAIT_MS; then it is
 * told no and draws with the CPU. A caller killed while it slept on the
 * GPU never returns to let go: after two seconds the next one takes over */
#define GC_LOCK_WAIT_MS 20

AURORA_PRIVATE bool lock_try() {
	uint64_t start = gc_now_ms();
	while (1) {
		if (!__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) {
			busy_since = gc_now_ms();
			return true;
		}
		uint64_t now = gc_now_ms();
		if (now - busy_since > 2000) {
			UARTDebugOut("[vivante]: the previous caller never finished; taking over \r\n");
			core->waiting = false;
			busy_since = now;
			return true;
		}
		if (now - start >= GC_LOCK_WAIT_MS || AuSchedYieldMs(1) != 0)
			return false;
	}
}

AURORA_PRIVATE void lock_drop() {
	__atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}

AURORA_PUBLIC int
gc_user_draw(uint8_t op, uint8_t alpha, uint32_t dst, uint32_t src, uint64_t xy4, uint64_t whc) {
	if (!core || !lock_try())
		return -1;
	vivante_op_t o;
	o.op = op;
	o.alpha = alpha;
	o.reserved = 0;
	o.dst = dst;
	o.src = src;
	o.reserved2 = 0;
	o.xy4 = xy4;
	o.whc = whc;
	gc_after_t after;
	stream_begin();
	bool ok = op_prepare(&o, &after) && submit(1);
	after_done(&after);
	lock_drop();
	return ok ? 0 : -1;
}

/* the most one operation adds to a stream, with the stall before it */
#define GC_OP_STREAM_MAX 1024

/*
 * Several operations in one stream: one submit, one interrupt, one wake
 * up for all of them. Each runs after the one before has left the pixel
 * engine (a stall between them), so one may read what an earlier one
 * wrote. Every operation is checked as it is added; the first one refused
 * ends the batch there, and *done tells the caller how many, from the
 * first, the GPU drew.
 */
AURORA_PRIVATE vivante_op_t batch_ops[VIVANTE_BATCH_MAX];
AURORA_PRIVATE gc_after_t batch_after[VIVANTE_BATCH_MAX];

AURORA_PUBLIC int gc_user_batch(uint64_t ops, uint32_t count, uint32_t* done) {
	*done = 0;
	if (!count)
		return 0;
	if (!core || count > VIVANTE_BATCH_MAX || (ops & 7))
		return -1;
	/* the array is the caller's own, readable memory */
	uint64_t bytes = (uint64_t)count * sizeof(vivante_op_t);
	if (ops >= USER_LIMIT || bytes > USER_LIMIT - ops)
		return -1;
	for (uint64_t va = ops & ~(uint64_t)PAGE_MASK; va < ops + bytes; va += PAGE_SIZE) {
		upage_t pg;
		if (!user_page(va, &pg))
			return -1;
	}
	if (!lock_try())
		return -1;
	const uint64_t* from = (const uint64_t*)ops;
	uint64_t* to = (uint64_t*)batch_ops;
	for (uint64_t i = 0; i < bytes / 8; i++)
		to[i] = from[i];

	stream_begin();
	uint32_t n = 0;
	while (n < count) {
		if (cmd->size - cmd->pos < GC_OP_STREAM_MAX)
			break;
		if (n)
			gc_cmd_wait_idle(cmd);
		if (!op_prepare(&batch_ops[n], &batch_after[n]))
			break;
		n++;
	}
	bool ok = n == 0 || submit(n);
	for (uint32_t i = 0; i < n; i++)
		after_done(&batch_after[i]);
	lock_drop();
	*done = ok ? n : 0;
	return *done == count ? 0 : -1;
}

/* ---- 3D draws (VIVANTE_IOC_3D_SUBMIT) ----
 *
 * The same mappings, now read and written by the 3D core (both cores
 * translate through the same tables). Each draw's handles must be the
 * caller's; every rectangle is checked against its surface and its pages
 * followed, the caches kept out of the way exactly as for 2D operations.
 * The target and the depth buffer must start on 64 bytes with rows of a
 * multiple of 64 bytes (the pixel engine's lines); textures too. */

#include "gc_3d.h"

AURORA_PRIVATE gc_core_t* core3d;
AURORA_PRIVATE gc_cmdbuf_t* cmd3d;
AURORA_PRIVATE uint32_t failures3d;
AURORA_PRIVATE vivante_3d_draw_t draws3d[VIVANTE_3D_DRAWS_MAX];
AURORA_PRIVATE gc_after_t after3d[VIVANTE_3D_DRAWS_MAX][2];

AURORA_PUBLIC void gc_user_init_3d(gc_core_t* gc, gc_cmdbuf_t* cb) {
	core3d = gc;
	cmd3d = cb;
}

AURORA_PRIVATE bool aligned64(const gc_surface_t* s) {
	return !(s->addr & 63) && !(s->stride & 63);
}

/* the bands of this submit already checked and kept out of the caches: a
 * window texture read by several draws, or the screen rows they share,
 * is followed and cleaned once (nothing touches them between the draws) */
#define BANDS_MAX (VIVANTE_3D_DRAWS_MAX * 4)
typedef struct {
	int slot, y0, y1;
	bool write;
} band_t;
AURORA_PRIVATE band_t bands[BANDS_MAX];
AURORA_PRIVATE int band_count;

AURORA_PRIVATE bool band_done(int slot, int y, int h, bool write) {
	for (int i = 0; i < band_count; i++)
		if (bands[i].slot == slot && bands[i].y0 <= y && bands[i].y1 >= y + h &&
			(bands[i].write || !write))
			return true;
	return false;
}

AURORA_PRIVATE void band_note(int slot, int y, int h, bool write) {
	if (band_count < BANDS_MAX)
		bands[band_count++] = {slot, y, y + h, write};
}

/* a whole-width band of rows of a surface the GPU writes: checked, made
 * current, caches cleaned and invalidated; 'after' gets it for later (a
 * band inside one this submit already has needs neither: the earlier
 * one's 'after' covers it) */
AURORA_PRIVATE bool band_write(int slot, int y, int h, gc_after_t* after) {
	if (band_done(slot, y, h, true))
		return true;
	gc_map_t* m = &maps[slot];
	bool cached = false;
	if (!rect_ready(slot, 0, y, (int)m->width, h, true, &cached))
		return false;
	if (cached) {
		rows_maintain(m, 0, y, (int)m->width, h, true);
		after->slot = slot;
		after->x = 0;
		after->y = y;
		after->w = (int)m->width;
		after->h = h;
	}
	band_note(slot, y, h, true);
	return true;
}

AURORA_PRIVATE bool band_read(int slot, int y, int h) {
	if (band_done(slot, y, h, false))
		return true;
	gc_map_t* m = &maps[slot];
	bool cached = false;
	if (!rect_ready(slot, 0, y, (int)m->width, h, false, &cached))
		return false;
	if (cached)
		rows_maintain(m, 0, y, (int)m->width, h, false);
	band_note(slot, y, h, false);
	return true;
}

AURORA_PRIVATE bool resolve_3d(const vivante_3d_draw_t* d, gc3d_job_t* j, gc_after_t* after) {
	after[0].slot = after[1].slot = -1;
	if (!d->count || d->count % 3 || d->depth_func > 7 || d->blend_src > 10 || d->blend_dst > 10)
		return false;
	int ts = slot_of(d->target);
	if (ts < 0)
		return false;
	gc_surface_t t = slot_surface(ts);
	if (!aligned64(&t) || !d->vp_w || !d->vp_h || !d->sc_w || !d->sc_h)
		return false;
	/* the scissor bounds what is written: inside the target */
	if ((uint32_t)d->sc_x + d->sc_w > t.width || (uint32_t)d->sc_y + d->sc_h > t.height)
		return false;
	j->d = *d;
	j->rt = t.addr;
	j->rt_stride = t.stride;
	j->rt_w = t.width;
	j->rt_h = t.height;
	if (!band_write(ts, d->sc_y, d->sc_h, &after[0]))
		return false;

	j->depth = 0;
	if (d->depth) {
		int zs = slot_of(d->depth);
		if (zs < 0)
			return false;
		gc_surface_t z = slot_surface(zs);
		if (!aligned64(&z) || z.width < t.width || z.height < t.height)
			return false;
		/* the tiled depth layout is four rows at a time */
		int y0 = d->sc_y & ~3, y1 = ((d->sc_y + d->sc_h + 3) & ~3);
		if (y1 > (int)z.height)
			y1 = (int)z.height;
		if (!band_write(zs, y0, y1 - y0, &after[1]))
			return false;
		j->depth = z.addr;
		j->depth_stride = z.stride;
	}

	int vs = slot_of(d->vertices);
	if (vs < 0)
		return false;
	gc_surface_t v = slot_surface(vs);
	if (v.width != VIVANTE_3D_VERTEX_WORDS || (uint64_t)d->first + d->count > v.height ||
		v.stride != VIVANTE_3D_VERTEX_WORDS * 4)
		return false;
	if (!band_read(vs, (int)d->first, (int)d->count))
		return false;
	j->vb = v.addr;

	j->tex = 0;
	if (d->texture) {
		int xs = slot_of(d->texture);
		if (xs < 0)
			return false;
		gc_surface_t x = slot_surface(xs);
		if (!aligned64(&x) || x.width > 8192 || x.height > 8192)
			return false;
		if (!band_read(xs, 0, (int)x.height))
			return false;
		j->tex = x.addr;
		j->tex_w = x.width;
		j->tex_h = x.height;
		j->tex_stride = x.stride;
	}
	return true;
}

/* after a failed stream: the 3D core reset, its MMU on again */
AURORA_PRIVATE void recover3d() {
	core3d->mmu_on = false;
	if (gc_reset(core3d)) {
		gc_hw_init(core3d);
		if (gc_mmu_enable_secure(core3d, cmd3d)) {
			UARTDebugOut("[vivante]: 3D core reset after a failed submit \r\n");
			return;
		}
	}
	UARTDebugOut("[vivante]: 3D core did not recover; 3D draws off \r\n");
	core3d = 0;
}

AURORA_PRIVATE gc3d_job_t job3d;

AURORA_PUBLIC int gc_user_3d_submit(uint64_t ptr, uint32_t count, uint32_t* done) {
	*done = 0;
	if (!count)
		return 0;
	if (!core3d || !gc_3d_ready() || count > VIVANTE_3D_DRAWS_MAX || (ptr & 7))
		return -1;
	uint64_t bytes = (uint64_t)count * sizeof(vivante_3d_draw_t);
	if (ptr >= USER_LIMIT || bytes > USER_LIMIT - ptr)
		return -1;
	for (uint64_t va = ptr & ~(uint64_t)PAGE_MASK; va < ptr + bytes; va += PAGE_SIZE) {
		upage_t pg;
		if (!user_page(va, &pg))
			return -1;
	}
	if (!lock_try())
		return -1;
	const uint64_t* from = (const uint64_t*)ptr;
	uint64_t* to = (uint64_t*)draws3d;
	for (uint64_t i = 0; i < bytes / 8; i++)
		to[i] = from[i];

	gc_3d_stream_begin(cmd3d);
	band_count = 0;
	uint32_t n = 0;
	while (n < count) {
		if (cmd3d->size - cmd3d->pos < GC3D_JOB_STREAM_MAX + 256)
			break;
		if (!resolve_3d(&draws3d[n], &job3d, after3d[n]))
			break;
		gc_3d_emit_job(cmd3d, &job3d, n);
		n++;
	}
	bool ok = true;
	if (n) {
		gc_3d_stream_end(cmd3d);
		ok = gc_run(core3d, cmd3d, 500) && gc_mmu_check_secure(core3d);
	}
	for (uint32_t i = 0; i < n; i++) {
		after_done(&after3d[i][0]);
		after_done(&after3d[i][1]);
	}
	if (!ok) {
		if (++failures3d <= 8)
			UARTDebugOut("[vivante]: a 3D submit of %d draws failed \r\n", (int)n);
		recover3d();
	}
	lock_drop();
	*done = ok ? n : 0;
	return *done == count ? 0 : -1;
}

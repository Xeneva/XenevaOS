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
 * vivante.dll -- bring-up of the i.MX8M Plus GPUs and /dev/vivante.
 *
 * For each core: identify, reset, set up the host interface, and run a
 * minimal command stream (pipe select, END) to prove its front end fetches
 * and executes. On the 2D core a solid clear into a test surface is then
 * checked pixel by pixel from the CPU, its MMU is turned on, and every 2D
 * operation user space may ask for is run once on test surfaces reached
 * through the MMU and checked against what the CPU computes. Only what
 * passed is reported (VIVANTE_IOC_INFO) and accepted (VIVANTE_IOC_DRAW);
 * the compositor draws everything else with the CPU.
 * 
 * Reference driver project : ethna_viv
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include <Drivers/vivante_ioctl.h>
#include <Cred/group.h>
#include <Fs/vfs.h>
#include <Fs/Dev/devfs.h>
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <string.h>
#include <bordoisila_io.h>
#include <process.h>
#include "vivante.h"

#define TEST_W			64
#define TEST_H			64
#define TEST_PAGES		((TEST_W * TEST_H * 4 + PAGE_SIZE - 1) / PAGE_SIZE)
#define TEST_FILL		0xFF2080C0u
#define TEST_BACKGROUND 0xFF103050u
#define TEST_ALPHA		0x80
/* test surfaces through the MMU: above the process slots */
#define TEST_DST_VA 0xC0000000u
#define TEST_SRC_VA 0xC0100000u

typedef struct {
	uint64_t phys;
	volatile uint32_t* px; /* uncached: what the CPU writes, the GPU reads */
	uint32_t gva;
} test_buf_t;

static gc_core_t gc3d;
static gc_core_t gc2d;
static gc_cmdbuf_t cmd2d;
static gc_cmdbuf_t cmd3d;
static test_buf_t tdst, tsrc;
static uint32_t caps;
static uint32_t align_bytes = 4;
static AuVFSNode dev_node;

uint64_t gc_now_ms() {
	return bordoisila_now_us() / 1000ULL;
}

/* identify, reset, init: the core answers and is idle */
AURORA_PRIVATE bool core_bringup(gc_core_t* gc, const char* name, uint64_t phys) {
	if (!gc_core_init(gc, name, phys))
		return false;
	/* identity first: whether the core resets through its security block
	 * depends on which core it is */
	gc_identify(gc);
	if (gc->model == 0 || gc->model == 0xFFFFFFFFu) {
		UARTDebugOut("[vivante]: %s does not answer (model %x): GPUMIX powered? \r\n",
					 name,
					 (uint64_t)gc->model);
		gc->alive = false;
		return false;
	}
	if (!gc_reset(gc)) {
		gc->alive = false;
		return false;
	}
	gc_identify(gc);
	gc_hw_init(gc);
	UARTDebugOut("[vivante]: %s: GC%x rev %x (product %x, customer %x, eco %x, %x), features %x / "
				 "%x / %x%s \r\n",
				 name,
				 (uint64_t)gc->model,
				 (uint64_t)gc->revision,
				 (uint64_t)gc->product,
				 (uint64_t)gc->customer,
				 (uint64_t)gc->eco,
				 (uint64_t)gc->date,
				 (uint64_t)gc->features,
				 (uint64_t)gc->minor0,
				 (uint64_t)gc->minor1,
				 gc->secure ? ", secure" : "");
	return true;
}

/* select the pipe and stop: the front end fetched and executed */
AURORA_PRIVATE bool fe_selftest(gc_core_t* gc, gc_cmdbuf_t* cb, uint32_t pipe) {
	gc_cmd_reset(cb);
	gc_cmd_pipe(cb, pipe);
	gc_cmd_end(cb);
	gc->fe_ok = gc_run(gc, cb, 100);
	if (gc->fe_ok)
		UARTDebugOut("[vivante]: %s: front end runs command streams%s \r\n",
					 gc->name,
					 gc->mmu_on ? " (through the MMU)" : "");
	return gc->fe_ok;
}

AURORA_PRIVATE bool test_buf(test_buf_t* b, uint32_t gva) {
	b->phys = AuPmmngrAllocPages(TEST_PAGES, 1, GC_DMA_LIMIT, AURORA_PAGE_KERNEL);
	if (b->phys == PMM_INVALID_PHYS)
		return false;
	b->px = (volatile uint32_t*)AuMapMMIO(b->phys, TEST_PAGES);
	b->gva = gva;
	return b->px != 0;
}

/* ---- 2D self tests ----
 * The source pattern runs through every alpha class (transparent,
 * partial, opaque); the destination starts as an opaque background. The
 * operation goes from (5,3) in the source to (10,12) in the destination,
 * so a wrong origin shows. Inside the rectangle each pixel must match the
 * CPU's result (blends within 3 per color channel), outside it the
 * background must be untouched. */

#define T_DX 10
#define T_DY 12
#define T_SX 5
#define T_SY 3
#define T_W	 33
#define T_H	 29

AURORA_PRIVATE const uint8_t test_alphas[5] = {0x00, 0x40, 0x80, 0xC0, 0xFF};

AURORA_PRIVATE uint32_t test_pattern(int x, int y) {
	return ((uint32_t)test_alphas[x % 5] << 24) | ((uint32_t)(x * 4 & 0xFF) << 16) |
		   ((uint32_t)(y * 4 & 0xFF) << 8) | 0x80u;
}

AURORA_PRIVATE uint32_t mix(uint32_t s, uint32_t d, uint32_t a) {
	uint32_t out = 0;
	for (int c = 0; c < 24; c += 8) {
		uint32_t sc = (s >> c) & 0xFF, dc = (d >> c) & 0xFF;
		out |= ((sc * a + dc * (255 - a) + 127) / 255) << c;
	}
	return out;
}

AURORA_PRIVATE uint32_t test_expect(uint8_t op, uint32_t s, uint32_t d) {
	switch (op) {
	case VIVANTE_OP_FILL:
		return TEST_FILL;
	case VIVANTE_OP_COPY:
		return s;
	case VIVANTE_OP_OVER:
		return mix(s, d, s >> 24);
	default:
		return mix(s, d, TEST_ALPHA);
	}
}

AURORA_PRIVATE bool test_close(uint8_t op, uint32_t got, uint32_t want) {
	if (op == VIVANTE_OP_FILL || op == VIVANTE_OP_COPY)
		return got == want;
	for (int c = 0; c < 24; c += 8) {
		int g = (int)((got >> c) & 0xFF), w = (int)((want >> c) & 0xFF);
		if (g - w > 3 || w - g > 3)
			return false;
	}
	return true;
}

AURORA_PRIVATE const char* op_name(uint8_t op) {
	return op == VIVANTE_OP_FILL   ? "fill"
		   : op == VIVANTE_OP_COPY ? "copy"
		   : op == VIVANTE_OP_OVER ? "over"
								   : "alpha";
}

/* run one operation on the test surfaces (pitch in pixels) and check it */
AURORA_PRIVATE bool op_selftest(uint8_t op, int pitch, bool quiet) {
	for (int i = 0; i < pitch * TEST_H; i++) {
		tdst.px[i] = TEST_BACKGROUND;
		tsrc.px[i] = test_pattern(i % pitch, i / pitch);
	}
	gc_surface_t d = {tdst.gva, (uint32_t)pitch * 4, (uint32_t)pitch, TEST_H};
	gc_surface_t s = {tsrc.gva, (uint32_t)pitch * 4, (uint32_t)pitch, TEST_H};
	gc_cmd_reset(&cmd2d);
	gc_cmd_pipe(&cmd2d, GC_PIPE_2D);
	if (gc2d.mmu_on)
		gc_mmu_flush(&cmd2d);
	switch (op) {
	case VIVANTE_OP_FILL:
		gc_2d_clear(&cmd2d, &d, T_DX, T_DY, T_W, T_H, TEST_FILL);
		break;
	case VIVANTE_OP_COPY:
		gc_2d_copy(&cmd2d, &d, T_DX, T_DY, &s, T_SX, T_SY, T_W, T_H);
		break;
	case VIVANTE_OP_OVER:
		gc_2d_over(&cmd2d, &d, T_DX, T_DY, &s, T_SX, T_SY, T_W, T_H);
		break;
	default:
		gc_2d_alpha(&cmd2d, &d, T_DX, T_DY, &s, T_SX, T_SY, T_W, T_H, TEST_ALPHA);
		break;
	}
	gc_cmd_wait_idle(&cmd2d);
	gc_cmd_end(&cmd2d);
	if (!gc_run(&gc2d, &cmd2d, 200) || (gc2d.mmu_on && !gc_mmu_check(&gc2d))) {
		UARTDebugOut("[vivante]: 2D %s self test: the operation did not complete \r\n",
					 op_name(op));
		if (gc2d.mmu_on)
			gc_mmu_restart(&gc2d, &cmd2d);
		return false;
	}

	int wrong = 0, fx = 0, fy = 0;
	uint32_t got = 0, want = 0;
	for (int y = 0; y < TEST_H; y++)
		for (int x = 0; x < pitch; x++) {
			bool inside = x >= T_DX && x < T_DX + T_W && y >= T_DY && y < T_DY + T_H;
			uint32_t e = inside ? test_expect(op,
											  test_pattern(x - T_DX + T_SX, y - T_DY + T_SY),
											  TEST_BACKGROUND)
								: TEST_BACKGROUND;
			uint32_t g = tdst.px[y * pitch + x];
			if (inside ? !test_close(op, g, e) : g != e) {
				if (!wrong) {
					fx = x;
					fy = y;
					got = g;
					want = e;
				}
				wrong++;
			}
		}
	if (wrong) {
		if (!quiet)
			UARTDebugOut("[vivante]: 2D %s self test (pitch %d): %d pixels wrong, first at %d,%d: "
						 "%x, want %x \r\n",
						 op_name(op),
						 pitch,
						 wrong,
						 fx,
						 fy,
						 (uint64_t)got,
						 (uint64_t)want);
		return false;
	}
	return true;
}

/* ---- stretch self test ----
 * A 17x11 source with a different value in every pixel, scaled to 45x38
 * at (6,5). Each written pixel must be one of the source pixels around
 * the one the compositor's own stepping picks (src * 16.16 / dst): the
 * core may round the sampling phase differently. With blending, every
 * other source pixel is transparent (the background stays) or opaque
 * (the source pixel lands), and the clip rectangle must hold. */

#define S_SW 17
#define S_SH 11
#define S_DX 6
#define S_DY 5
#define S_DW 45
#define S_DH 38

AURORA_PRIVATE uint32_t stretch_pattern(int x, int y, bool blend) {
	uint32_t a = (!blend || ((x + y) & 1)) ? 0xFF000000u : 0;
	return a | ((uint32_t)x << 16) | ((uint32_t)y << 8) | ((uint32_t)(x * 13 + y * 7) & 0xFF);
}

AURORA_PRIVATE bool stretch_ok(uint32_t got, int u, int v, bool blend) {
	uint32_t fx = (S_SW << 16) / S_DW, fy = (S_SH << 16) / S_DH;
	int sxc = (int)((u * fx) >> 16), syc = (int)((v * fy) >> 16);
	for (int sy = syc - 1; sy <= syc + 1; sy++)
		for (int sx = sxc - 1; sx <= sxc + 1; sx++) {
			if (sx < 0 || sy < 0 || sx >= S_SW || sy >= S_SH)
				continue;
			uint32_t p = stretch_pattern(sx, sy, blend);
			if (got == ((p >> 24) ? p : TEST_BACKGROUND))
				return true;
		}
	return false;
}

AURORA_PRIVATE bool stretch_selftest(bool blend, bool quiet) {
	for (int i = 0; i < TEST_W * TEST_H; i++)
		tdst.px[i] = TEST_BACKGROUND;
	for (int y = 0; y < S_SH; y++)
		for (int x = 0; x < S_SW; x++)
			tsrc.px[y * S_SW + x] = stretch_pattern(x, y, blend);
	gc_surface_t d = {tdst.gva, TEST_W * 4, TEST_W, TEST_H};
	gc_surface_t s = {tsrc.gva, S_SW * 4, S_SW, S_SH};
	/* blending also checks the clip: only part of the scaled rectangle */
	int cx = blend ? 10 : 0, cy = blend ? 9 : 0;
	int cw = blend ? 30 : TEST_W, ch = blend ? 25 : TEST_H;
	gc_cmd_reset(&cmd2d);
	gc_cmd_pipe(&cmd2d, GC_PIPE_2D);
	gc_mmu_flush(&cmd2d);
	gc_2d_stretch(&cmd2d, &d, S_DX, S_DY, S_DW, S_DH, &s, cx, cy, cw, ch, blend);
	gc_cmd_wait_idle(&cmd2d);
	gc_cmd_end(&cmd2d);
	if (!gc_run(&gc2d, &cmd2d, 200) || !gc_mmu_check(&gc2d)) {
		UARTDebugOut("[vivante]: 2D stretch self test: the operation did not complete \r\n");
		gc_mmu_restart(&gc2d, &cmd2d);
		return false;
	}
	int wrong = 0, fx = 0, fy = 0;
	uint32_t got = 0;
	for (int y = 0; y < TEST_H; y++)
		for (int x = 0; x < TEST_W; x++) {
			bool inside = x >= S_DX && x < S_DX + S_DW && y >= S_DY && y < S_DY + S_DH && x >= cx &&
						  x < cx + cw && y >= cy && y < cy + ch;
			uint32_t g = tdst.px[y * TEST_W + x];
			if (inside ? !stretch_ok(g, x - S_DX, y - S_DY, blend) : g != TEST_BACKGROUND) {
				if (!wrong) {
					fx = x;
					fy = y;
					got = g;
				}
				wrong++;
			}
		}
	if (wrong) {
		if (!quiet)
			UARTDebugOut(
				"[vivante]: 2D stretch%s self test: %d pixels wrong, first at %d,%d: %x \r\n",
				blend ? " (blend, clip)" : "",
				wrong,
				fx,
				fy,
				(uint64_t)got);
		return false;
	}
	return true;
}

/* the 2D core's MMU on, then every operation once through it */
AURORA_PRIVATE void gpu2d_bringup() {
	if (!test_buf(&tdst, TEST_DST_VA) || !test_buf(&tsrc, TEST_SRC_VA)) {
		UARTDebugOut("[vivante]: no memory below 2 GiB for test surfaces \r\n");
		return;
	}
	/* first a clear at physical addresses, the MMU still off */
	uint32_t va_dst = tdst.gva, va_src = tsrc.gva;
	tdst.gva = (uint32_t)tdst.phys;
	tsrc.gva = (uint32_t)tsrc.phys;
	bool phys_clear = op_selftest(VIVANTE_OP_FILL, TEST_W, false);
	tdst.gva = va_dst;
	tsrc.gva = va_src;
	if (!phys_clear)
		return;
	UARTDebugOut("[vivante]: 2D clear self test passed \r\n");
	caps |= VIVANTE_CAP_2D_FILL;

	bool tables = gc_mmu_init() && gc_mmu_identity(cmd2d.phys, cmd2d.size / PAGE_SIZE);
	for (uint32_t i = 0; tables && i < TEST_PAGES; i++)
		tables = gc_mmu_set(tdst.gva + i * PAGE_SIZE, tdst.phys + i * PAGE_SIZE, true) &&
				 gc_mmu_set(tsrc.gva + i * PAGE_SIZE, tsrc.phys + i * PAGE_SIZE, false);
	if (!tables || !gc_mmu_enable(&gc2d, &cmd2d) || !fe_selftest(&gc2d, &cmd2d, GC_PIPE_2D)) {
		UARTDebugOut("[vivante]: 2D core: MMU did not come up; process memory stays out of "
					 "reach \r\n");
		gc2d.mmu_on = false;
		if (gc_reset(&gc2d))
			gc_hw_init(&gc2d);
		return;
	}

	/* a clear through translated addresses: the MMU works */
	if (!op_selftest(VIVANTE_OP_FILL, TEST_W, false)) {
		caps &= ~VIVANTE_CAP_2D_FILL;
		return;
	}
	caps |= VIVANTE_CAP_USER_MEM;

	/* source origin: relative to the destination, else absolute */
	if (op_selftest(VIVANTE_OP_COPY, TEST_W, true)) {
		caps |= VIVANTE_CAP_2D_BLIT;
	} else {
		gc_2d_set_relative(false);
		if (op_selftest(VIVANTE_OP_COPY, TEST_W, false)) {
			caps |= VIVANTE_CAP_2D_BLIT;
			UARTDebugOut("[vivante]: 2D core takes absolute source origins \r\n");
		} else {
			gc_2d_set_relative(true);
		}
	}
	if ((caps & VIVANTE_CAP_2D_BLIT) && op_selftest(VIVANTE_OP_OVER, TEST_W, false))
		caps |= VIVANTE_CAP_2D_BLEND;
	if ((caps & VIVANTE_CAP_2D_BLIT) && op_selftest(VIVANTE_OP_ALPHA, TEST_W, false))
		caps |= VIVANTE_CAP_2D_ALPHA;
	/* stretch: GDI factors (the compositor's stepping), else the classic
	 * ones; then blended and clipped */
	if (caps & VIVANTE_CAP_2D_BLIT) {
		bool scaled = stretch_selftest(false, true);
		if (!scaled) {
			gc_2d_set_gdi_stretch(false);
			scaled = stretch_selftest(false, false);
			if (scaled)
				UARTDebugOut(
					"[vivante]: 2D core stretches with (src - 1) / (dst - 1) factors \r\n");
			else
				gc_2d_set_gdi_stretch(true);
		}
		if (scaled && (caps & VIVANTE_CAP_2D_BLEND) && stretch_selftest(true, false))
			caps |= VIVANTE_CAP_2D_STRETCH;
	}
	/* a row pitch that is no multiple of 16 bytes (61 pixels) */
	if ((caps & VIVANTE_CAP_2D_BLIT) && !op_selftest(VIVANTE_OP_COPY, TEST_W - 3, false)) {
		align_bytes = 64;
		UARTDebugOut("[vivante]: 2D core needs 64 byte aligned rows \r\n");
	}
	gc_user_init(&gc2d, &cmd2d, caps, align_bytes);
	/* from here on, operations wait for the core's interrupt */
	gc_irq_init(&gc2d, GC2D_INTID);
}

/* ---- /dev/vivante ---- */

AURORA_PRIVATE int vivante_ioctl(AuVFSNode* node, int code, void* arg) {
	(void)node;
	AuFileIOControl* io = (AuFileIOControl*)arg;
	if (!io)
		return -1;
	switch (code) {
	case VIVANTE_IOC_INFO:
		io->uint_1 = caps;
		io->uint_2 = gc2d.alive ? gc2d.model : 0;
		io->ulong_1 = gc3d.alive ? ((uint64_t)gc3d.model | ((uint64_t)gc3d.revision << 32)) : 0;
		io->ulong_2 = gc2d.alive ? gc2d.revision : 0;
		io->ushort_1 = (uint16_t)align_bytes;
		return 0;
	case VIVANTE_IOC_MAP: {
		uint64_t handle = 0;
		if (gc_user_map(io->ulong_1, io->uint_1, io->uint_2, io->ushort_1, &handle) != 0)
			return -1;
		io->ulong_2 = handle;
		return 0;
	}
	case VIVANTE_IOC_UNMAP:
		return gc_user_unmap(io->ulong_1);
	case VIVANTE_IOC_DRAW:
		return gc_user_draw(
			io->uchar_1, io->uchar_2, io->uint_1, io->uint_2, io->ulong_1, io->ulong_2);
	case VIVANTE_IOC_3D_SUBMIT: {
		uint32_t done = 0;
		int r = gc_user_3d_submit(io->ulong_1, io->uint_1, &done);
		io->uint_2 = done;
		return r;
	}
	case VIVANTE_IOC_BATCH: {
		uint32_t done = 0;
		int r = gc_user_batch(io->ulong_1, io->uint_1, &done);
		io->uint_2 = done;
		return r;
	}
	default:
		return -1;
	}
}

AURORA_PRIVATE size_t vivante_read(AuVFSNode* fs, AuVFSNode* file, uint64_t* buf, uint32_t len) {
	(void)fs;
	(void)file;
	(void)buf;
	(void)len;
	return 0;
}

AURORA_PRIVATE size_t vivante_write(AuVFSNode* fs, AuVFSNode* file, uint64_t* buf, uint32_t len) {
	(void)fs;
	(void)file;
	(void)buf;
	(void)len;
	return 0;
}

/* a /dev/vivante descriptor closed (or its process exited): when it was
 * the process's last one, the mappings it made go now instead of waiting
 * to be evicted. Runs in the closing process (close() or its own exit);
 * its fd slot is already cleared. */
AURORA_PRIVATE int vivante_close(AuVFSNode* node, AuVFSNode* file) {
	(void)node;
	(void)file;
	AuProcess* proc = AuProcessCurrent();
	if (!proc || !proc->cr3)
		return 0;
	for (int i = 0; i < FILE_DESC_PER_PROCESS; i++)
		if (proc->fds[i] == &dev_node)
			return 0;
	uint64_t root = V2P((uint64_t)proc->cr3) & 0x0000FFFFFFFFF000ULL;
	int n = gc_user_release_root(root);
	if (n > 0)
		UARTDebugOut("[vivante]: %d mappings of %s released \r\n", n, proc->name);
	return 0;
}

AURORA_PRIVATE void vivante_publish() {
	AuVFSNode* devfs = AuVFSFind((char*)"/dev");
	if (!devfs)
		return;
	memset(&dev_node, 0, sizeof(dev_node));
	strcpy(dev_node.filename, "vivante");
	dev_node.flags = FS_FLAG_DEVICE;
	dev_node.device = devfs;
	dev_node.read = vivante_read;
	dev_node.write = vivante_write;
	dev_node.iocontrol = vivante_ioctl;
	dev_node.close = vivante_close;
	/* every application: the compositor runs as a normal user, and a
	 * mapping only ever reaches the caller's own memory */
	dev_node.mode = 0666;
	dev_node.gid = AuCredGetGroupID(AURORA_GID_MISC_WORLD);
	AuDevFSAddFile(devfs, (char*)"/", &dev_node);
}

AU_EXTERN AU_EXPORT int AuDriverMain(void* drv) {
	(void)drv;
	caps = 0;
	if (!gc_cmdbuf_alloc(&cmd2d, 16) || !gc_cmdbuf_alloc(&cmd3d, 16)) {
		UARTDebugOut("[vivante]: no memory below 2 GiB for command buffers \r\n");
		return 1;
	}

	if (core_bringup(&gc2d, "2D core", GC2D_PHYS)) {
		caps |= VIVANTE_CAP_2D_CORE;
		if (fe_selftest(&gc2d, &cmd2d, GC_PIPE_2D))
			gpu2d_bringup();
	}
	if (core_bringup(&gc3d, "3D core", GC3D_PHYS)) {
		caps |= VIVANTE_CAP_3D_CORE;
		/* the secure GC7000 fetches through its MMU once that is set up;
		 * with it off this tells whether the front end runs at all */
		if (fe_selftest(&gc3d, &cmd3d, GC_PIPE_3D))
			gc_3d_bringup(&gc3d, &cmd3d, &caps);
		if (caps & VIVANTE_CAP_3D_API)
			gc_user_init_3d(&gc3d, &cmd3d);
	}

	vivante_publish();
	UARTDebugOut("[vivante]: ready: %s%s%s%s%s%s%s%s, rows aligned to %d bytes%s \r\n",
				 (caps & VIVANTE_CAP_2D_CORE) ? "2D core" : "no 2D core",
				 (caps & VIVANTE_CAP_USER_MEM) ? " MMU" : "",
				 (caps & VIVANTE_CAP_2D_FILL) ? " fill" : "",
				 (caps & VIVANTE_CAP_2D_BLIT) ? " copy" : "",
				 (caps & VIVANTE_CAP_2D_BLEND) ? " over" : "",
				 (caps & VIVANTE_CAP_2D_ALPHA) ? " alpha" : "",
				 (caps & VIVANTE_CAP_2D_STRETCH) ? " stretch" : "",
				 (caps & VIVANTE_CAP_3D_API)	  ? ", 3D core textures (OpenGL ES)"
				 : (caps & VIVANTE_CAP_3D_SHADER) ? ", 3D core shaders"
				 : (caps & VIVANTE_CAP_3D_MMU)	  ? ", 3D core draws through its MMU"
				 : (caps & VIVANTE_CAP_3D_DRAW)	  ? ", 3D core draws"
				 : (caps & VIVANTE_CAP_3D_CORE)	  ? ", 3D core"
												  : "",
				 (int)align_bytes,
				 gc2d.irq_live ? ", interrupt driven" : "");
	return 0;
}

AU_EXTERN AU_EXPORT int AuDriverUnload(void* drv) {
	(void)drv;
	/** TODO */
	return 0;
}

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

#ifndef __VIVANTE_H__
#define __VIVANTE_H__

#include <stdint.h>
#include <stdbool.h>

/*
 * Vivante GPUs of the i.MX8M Plus (vivante.dll). Two separate cores, each
 * with its own register block and front end (FE, the command stream
 * processor):
 *
 *   GC7000UL  3D (and its BLT engine)   0x38000000
 *   GC520L    2D (the "DE" drawing engine: fill, blit, blend, stretch)
 *                                        0x38008000
 *
 * Written from the etnaviv register database (Linux drivers/gpu/drm/
 * etnaviv headers, etna_viv rnndb). The kernel powers GPUMIX and runs the
 * clocks (Board/imx8mp, imx8mp_board_gpu_power) before drivers load.
 *
 *   gc_core.cpp   reset, identification, front end
 *   gc_cmd.cpp    command stream building
 *   gc_mmu.cpp    the 2D core's MMU (MMUv2): page tables, enable, flush
 *   gc_2d.cpp     2D engine operations
 *   gc_user.cpp   surfaces in process memory, VIVANTE_IOC_MAP / DRAW
 *   gc_3d.cpp     the 3D pipeline (GC7000UL): draw self test
 *   main.cpp      bring-up, self tests, /dev/vivante
 *
 * Memory: a core starts with its MMU off and sees physical memory through
 * its linear window (memory base 0, 2 GiB), so the driver's own buffers
 * are allocated below 0x80000000. The 2D core then turns its MMU on, with
 * the driver's buffers mapped at their physical address and process
 * surfaces in a window above (GC_USER_VA_BASE). The 3D core keeps its MMU
 * off.
 */

#define GC3D_PHYS     0x38000000ULL
#define GC2D_PHYS     0x38008000ULL
#define GC_MMIO_PAGES 8				/* 0x8000 each */
#define GC2D_INTID    (32 + 25)		/* GIC SPI 25 */
#define GC3D_INTID    (32 + 3)		/* GIC SPI 3 */
#define GC_DMA_LIMIT  0x7FFFFFFFULL	/* linear window: below 2 GiB */

/* ---- host interface (HI), power (PM), memory controller (MC) ---- */
#define GC_HI_CLOCK_CONTROL   0x0000
#define GC_HI_IDLE_STATE      0x0004
#define GC_HI_AXI_CONFIG      0x0008
#define GC_HI_AXI_STATUS      0x000C
#define GC_HI_INTR_ACK        0x0010
#define GC_HI_INTR_ENBL       0x0014
#define GC_HI_CHIP_IDENTITY   0x0018
#define GC_HI_CHIP_FEATURE    0x001C
#define GC_HI_CHIP_MODEL      0x0020
#define GC_HI_CHIP_REV        0x0024
#define GC_HI_CHIP_DATE       0x0028
#define GC_HI_CHIP_TIME       0x002C
#define GC_HI_CHIP_CUSTOMER   0x0030
#define GC_HI_MINOR_FEATURE0  0x0034
#define GC_HI_MINOR_FEATURE1  0x0074
#define GC_HI_CHIP_PRODUCT    0x00A8
#define GC_HI_CHIP_ECO        0x00E8
#define GC_PM_POWER_CONTROLS  0x0100
#define GC_PM_PULSE_EATER     0x010C
#define GC_MMU2_SAFE_ADDRESS  0x0180
#define GC_MMU2_CONFIGURATION 0x0184
#define GC_MMU2_STATUS        0x0188
#define GC_MMU2_CONTROL       0x018C
#define GC_MMU2_EXCEPTION     0x0190
#define GC_MMU2_PTA_CONFIG    0x01AC	/* state: page table array entry to use */
#define GC_MMU2_SEC_EXCEPTION 0x0380
#define GC_MMU2_SEC_STATUS    0x0384
#define GC_MMU2_SEC_CONTROL   0x0388
#define GC_MMU2_PTA_ADDRESS_LOW  0x038C
#define GC_MMU2_PTA_ADDRESS_HIGH 0x0390
#define GC_MMU2_PTA_CONTROL   0x0394
#define GC_MMU2_NONSEC_SAFE_LOW 0x0398
#define GC_MMU2_SEC_SAFE_LOW  0x039C
#define GC_MMU2_SAFE_CONFIG   0x03A0
#define GC_MMU2_SEC_CMD_CTRL  0x03A4
#define GC_MMU2_AHB_CONTROL   0x03A8
#define GC_MC_BASE_RA         0x0418
#define GC_MC_BASE_FE         0x041C
#define GC_MC_BASE_TX         0x0420
#define GC_MC_BASE_PEZ        0x0424
#define GC_MC_BASE_PE         0x0428
#define GC_FE_CMD_ADDRESS     0x0654
#define GC_FE_CMD_CONTROL     0x0658
#define GC_FE_DMA_STATUS      0x065C
#define GC_FE_DMA_DEBUG_STATE 0x0660
#define GC_FE_DMA_ADDRESS     0x0664

/* HI_CLOCK_CONTROL */
#define GC_CLK_FSCALE(x)      (((uint32_t)(x) << 2) & 0x1FC)
#define GC_CLK_FSCALE_LOAD    (1u << 9)
#define GC_CLK_NO_DEBUG_REGS  (1u << 11)
#define GC_CLK_SOFT_RESET     (1u << 12)
#define GC_CLK_IDLE_3D        (1u << 16)
#define GC_CLK_IDLE_2D        (1u << 17)
#define GC_CLK_ISOLATE        (1u << 19)
/* HI_IDLE_STATE: one bit per module; FE is bit 0 */
#define GC_IDLE_FE            (1u << 0)
/* HI_AXI_CONFIG: cacheable, no allocate */
#define GC_AXI_CACHE_NOALLOC  ((2u << 8) | (2u << 12))
/* HI_INTR_ACK: bits 0..29 are the events a command stream sends */
#define GC_INTR_EVENT0        (1u << 0)
#define GC_INTR_MMU_EXCEPTION (1u << 30)
#define GC_INTR_AXI_ERROR     (1u << 31)
/* FE_CMD_CONTROL */
#define GC_FE_ENABLE          (1u << 16)
#define GC_FE_PREFETCH(n)     ((uint32_t)(n) & 0xFFFF)
/* HI_MINOR_FEATURE1 */
#define GC_MINOR1_MMU_VERSION (1u << 28)
/* MMUv2 */
#define GC_MMU2_ENABLE        (1u << 0)
/* MMUv2_CONFIGURATION, a masked register: a *_MASK bit keeps that field */
#define GC_MMU2_MODE_4K       (0u << 0)
#define GC_MMU2_MODE_MASK     (1u << 3)
#define GC_MMU2_FLUSH         (1u << 4)
#define GC_MMU2_FLUSH_MASK    (1u << 7)
#define GC_MMU2_ADDRESS_MASK  (1u << 8)
/* page table entries: master TLB (4 MiB each) and slave TLB (4 KiB) */
#define GC_PTE_PRESENT        (1u << 0)
#define GC_PTE_EXCEPTION      (1u << 1)
#define GC_PTE_WRITEABLE      (1u << 2)
#define GC_AHB_RESET          (1u << 0)
#define GC_AHB_NONSEC_ACCESS  (1u << 1)

/* ---- global (GL) states, written through the command stream ---- */
#define GC_GL_PIPE_SELECT     0x3800
#define GC_GL_EVENT           0x3804
#define GC_GL_SEMAPHORE       0x3808
#define GC_GL_FLUSH_CACHE     0x380C
#define GC_GL_STALL           0x3C00
#define GC_PIPE_3D            0
#define GC_PIPE_2D            1
#define GC_FLUSH_DEPTH        (1u << 0)
#define GC_FLUSH_COLOR        (1u << 1)
#define GC_FLUSH_PE2D         (1u << 3)
#define GC_EVENT_ID(n)        ((uint32_t)(n) & 0x1F)
#define GC_EVENT_FROM_PE      (1u << 6)
#define GC_SYNC_FE            1
#define GC_SYNC_PE            7

/* ---- 2D drawing engine (DE) states ---- */
#define GC_DE_SRC_ADDRESS       0x1200
#define GC_DE_SRC_STRIDE        0x1204
#define GC_DE_SRC_ROTATION      0x1208
#define GC_DE_SRC_CONFIG        0x120C
#define GC_DE_SRC_ORIGIN        0x1210
#define GC_DE_SRC_SIZE          0x1214
#define GC_DE_SRC_COLOR_BG      0x1218
#define GC_DE_SRC_COLOR_FG      0x121C
#define GC_DE_STRETCH_LOW       0x1220
#define GC_DE_STRETCH_HIGH      0x1224
#define GC_DE_DEST_ADDRESS      0x1228
#define GC_DE_DEST_STRIDE       0x122C
#define GC_DE_DEST_ROTATION     0x1230
#define GC_DE_DEST_CONFIG       0x1234
#define GC_DE_ROP               0x125C
#define GC_DE_CLIP_TOP_LEFT     0x1260
#define GC_DE_CLIP_BOTTOM_RIGHT 0x1264
#define GC_DE_CLEAR_BYTE_MASK   0x1268
#define GC_DE_CONFIG            0x126C
#define GC_DE_CLEAR_VALUE_LOW   0x1270
#define GC_DE_CLEAR_VALUE_HIGH  0x1274
#define GC_DE_SRC_FRACTION      0x1278
#define GC_DE_ALPHA_CONTROL     0x127C
#define GC_DE_ALPHA_MODES       0x1280
#define GC_DE_DEST_ROT_HEIGHT   0x12B4
#define GC_DE_SRC_ROT_HEIGHT    0x12B8
#define GC_DE_ROT_ANGLE         0x12BC
#define GC_DE_CLEAR_VALUE32     0x12C0
#define GC_DE_DEST_COLOR_KEY    0x12C4
#define GC_DE_GLOBAL_SRC_COLOR  0x12C8
#define GC_DE_GLOBAL_DEST_COLOR 0x12CC
#define GC_DE_COLOR_MULTIPLY    0x12D0
#define GC_DE_PE_TRANSPARENCY   0x12D4
#define GC_DE_PE_CONTROL        0x12D8
#define GC_DE_PE_DITHER_LOW     0x12E8
#define GC_DE_PE_DITHER_HIGH    0x12EC

/* DE_DEST_CONFIG / DE_SRC_CONFIG */
#define GC_DE_FORMAT_A8R8G8B8   6
#define GC_DE_SRC_FORMAT(f)     (((uint32_t)(f) & 0xF) | (((uint32_t)(f) & 0x1F) << 24))
#define GC_DE_SRC_RELATIVE      (1u << 6)	/* origin = offset from the destination */
#define GC_DE_SRC_MEMORY        (0u << 8)
#define GC_DE_CMD_CLEAR         (0u << 12)
#define GC_DE_CMD_BIT_BLT       (2u << 12)
#define GC_DE_CMD_STRETCH_BLT   (4u << 12)
#define GC_DE_GDI_STRETCH       (1u << 24)	/* factor = (src << 16) / dst */
/* DE_ROP: foreground / background codes and the ROP type */
#define GC_DE_ROP_FG(x)         ((uint32_t)(x) & 0xFF)
#define GC_DE_ROP_BG(x)         (((uint32_t)(x) & 0xFF) << 8)
#define GC_DE_ROP_TYPE_ROP4     (3u << 20)
#define GC_ROP_SRCCOPY          0xCC
/* DE_ALPHA_CONTROL / DE_ALPHA_MODES / DE_COLOR_MULTIPLY_MODES (PE 2.0) */
#define GC_DE_ALPHA_ENABLE      (1u << 0)
#define GC_DE_GLOBAL_SRC_ALPHA  (1u << 8)	/* source alpha = global alpha */
#define GC_DE_SRC_BLEND(m)      (((uint32_t)(m) & 7) << 24)
#define GC_DE_DST_BLEND(m)      (((uint32_t)(m) & 7) << 28)
#define GC_BLEND_ZERO           0
#define GC_BLEND_ONE            1
#define GC_BLEND_INVERSED       3	/* 1 - source alpha */
#define GC_DE_SRC_PREMULTIPLY   (1u << 0)	/* color * pixel alpha */
#define GC_DE_SRC_GLOBAL_PREMUL (1u << 8)	/* color * global alpha */
/* clip rectangle corners: x in 14..0, y in 30..16 */
#define GC_DE_XY(x, y)          (((uint32_t)(x) & 0x7FFF) | (((uint32_t)(y) & 0x7FFF) << 16))

/* ---- front end opcodes (command stream) ---- */
#define GC_CMD_LOAD_STATE  (1u << 27)
#define GC_CMD_END         (2u << 27)
#define GC_CMD_NOP         (3u << 27)
#define GC_CMD_DRAW_2D     (4u << 27)
#define GC_CMD_WAIT        (7u << 27)
#define GC_CMD_LINK        (8u << 27)
#define GC_CMD_STALL       (9u << 27)

/* one core */
typedef struct {
	const char* name;
	uint64_t phys;
	volatile uint8_t* mmio;
	uint32_t model, revision, product, customer, eco, date, features, minor0, minor1;
	bool secure;	/* resets and starts through the MMUv2 AHB / SEC registers */
	bool alive;		/* reset done and identified */
	bool fe_ok;		/* ran a command stream to its END */
	bool mmu_on;	/* addresses are translated by the MMU */
	/* interrupt: what the handler read from HI_INTR_ACK, and the thread
	 * waiting for it (by id: the thread may be gone when it fires) */
	bool irq_live;
	volatile uint32_t irq_bits;
	volatile uint64_t waiter_id;
	volatile bool waiting;
	uint64_t irq_count;
} gc_core_t;

/* a command buffer: physically contiguous, below 2 GiB, mapped uncached */
typedef struct {
	volatile uint32_t* va;
	uint32_t phys;
	uint32_t size;	/* bytes */
	uint32_t pos;	/* bytes written */
} gc_cmdbuf_t;

/* register access */
static inline uint32_t __read(gc_core_t* gc, uint32_t off) {
	return *(volatile uint32_t*)(gc->mmio + off);
}

static inline void __write(gc_core_t* gc, uint32_t off, uint32_t v) {
	*(volatile uint32_t*)(gc->mmio + off) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

/* gc_core.cpp */
bool gc_core_init(gc_core_t* gc, const char* name, uint64_t phys);
bool gc_reset(gc_core_t* gc);
void gc_identify(gc_core_t* gc);
void gc_hw_init(gc_core_t* gc);
bool gc_run(gc_core_t* gc, gc_cmdbuf_t* cb, uint32_t timeout_ms);
void gc_start(gc_core_t* gc, gc_cmdbuf_t* cb);
void gc_dump(gc_core_t* gc);

/* gc_cmd.cpp */
bool gc_cmdbuf_alloc(gc_cmdbuf_t* cb, uint32_t pages);
void gc_cmd_reset(gc_cmdbuf_t* cb);
void gc_cmd_emit(gc_cmdbuf_t* cb, uint32_t word);
void gc_cmd_align(gc_cmdbuf_t* cb);
void gc_cmd_state(gc_cmdbuf_t* cb, uint32_t reg, uint32_t value);
void gc_cmd_pipe(gc_cmdbuf_t* cb, uint32_t pipe);
void gc_cmd_wait_idle(gc_cmdbuf_t* cb);
void gc_cmd_end(gc_cmdbuf_t* cb);
void gc_cmd_event(gc_cmdbuf_t* cb, uint32_t id);

/* gc_irq.cpp: completion by interrupt */
void gc_irq_init(gc_core_t* gc, uint32_t intid);
/* run a stream that ends in gc_cmd_event(0) + END; sleeps until the
 * event's interrupt (polls when interrupts are not working) */
bool gc_run_wait(gc_core_t* gc, gc_cmdbuf_t* cb, uint32_t timeout_ms);

/* gc_mmu.cpp -- the MMUv2 page tables (4 KiB pages, one master table
 * covering the 4 GiB GPU address space) */
#define GC_USER_VA_BASE  0x80000000u	/* process surfaces: 1 GiB of GPU ... */
#define GC_USER_CHUNK    0x00400000u	/* ... addresses in 4 MiB chunks, ... */
#define GC_USER_CHUNKS   256			/* ... up to 0xC0000000 */
#define GC_USER_MAPS     128			/* surfaces mapped at once (all processes) */
#define GC_USER_MAX      0x04000000u	/* largest surface: 64 MiB */

bool gc_mmu_init();
/* point one GPU page at a physical page (or make it fault: phys 0) */
bool gc_mmu_set(uint32_t gva, uint64_t phys, bool writable);
uint64_t gc_mmu_get(uint32_t gva);	/* physical page, 0 when not mapped */
bool gc_mmu_identity(uint64_t phys, uint32_t pages);
bool gc_mmu_enable(gc_core_t* gc, gc_cmdbuf_t* cb);
/* start of every command stream: the MMU drops what changed since */
void gc_mmu_flush(gc_cmdbuf_t* cb);
bool gc_mmu_check(gc_core_t* gc);
bool gc_mmu_restart(gc_core_t* gc, gc_cmdbuf_t* cb);
bool gc_mmu_ready();
bool gc_mmu_enable_secure(gc_core_t* gc, gc_cmdbuf_t* cb);	/* the 3D core */
bool gc_mmu_check_secure(gc_core_t* gc);

/* gc_2d.cpp: addresses are GPU addresses */
typedef struct {
	uint32_t addr;
	uint32_t stride;	/* bytes */
	uint32_t width, height;
} gc_surface_t;

void gc_2d_set_relative(bool relative);
void gc_2d_clear(gc_cmdbuf_t* cb, const gc_surface_t* dst, int x, int y, int w, int h,
				 uint32_t argb);
void gc_2d_copy(gc_cmdbuf_t* cb, const gc_surface_t* dst, int dx, int dy,
				const gc_surface_t* src, int sx, int sy, int w, int h);
/* source over destination with the source's own alpha (not premultiplied) */
void gc_2d_over(gc_cmdbuf_t* cb, const gc_surface_t* dst, int dx, int dy,
				const gc_surface_t* src, int sx, int sy, int w, int h);
/* source * a + destination * (1 - a), a = alpha / 255 */
/* the whole source scaled to (dw x dh) at (dx, dy), nearest pixel, drawn
 * only inside the clip rectangle; blended (over) or copied */
void gc_2d_stretch(gc_cmdbuf_t* cb, const gc_surface_t* dst, int dx, int dy, int dw, int dh,
				   const gc_surface_t* src, int cx, int cy, int cw, int ch, bool blend);
void gc_2d_set_gdi_stretch(bool gdi);
void gc_2d_alpha(gc_cmdbuf_t* cb, const gc_surface_t* dst, int dx, int dy,
				 const gc_surface_t* src, int sx, int sy, int w, int h, uint8_t alpha);

/* gc_user.cpp */
void gc_user_init(gc_core_t* gc2d, gc_cmdbuf_t* cb, uint32_t caps, uint32_t align);
int gc_user_map(uint64_t pixels, uint32_t width, uint32_t height, uint32_t pitch,
				uint64_t* handle);
int gc_user_unmap(uint64_t handle);
/* drop every mapping of the address space whose translation table is at
 * 'root' (physical); how many went, -1 when busy */
int gc_user_release_root(uint64_t root);
int gc_user_draw(uint8_t op, uint8_t alpha, uint32_t dst, uint32_t src, uint64_t xy4,
				 uint64_t whc);
int gc_user_batch(uint64_t ops, uint32_t count, uint32_t* done);
void gc_user_init_3d(gc_core_t* gc, gc_cmdbuf_t* cb);
int gc_user_3d_submit(uint64_t draws, uint32_t count, uint32_t* done);

/* gc_3d.cpp: the 3D pipeline's self tests; *caps gets the VIVANTE_CAP_3D_*
 * bits of the tests that passed */
void gc_3d_bringup(gc_core_t* gc, gc_cmdbuf_t* cb, uint32_t* caps);

/* main.cpp */
uint64_t gc_now_ms();

#endif

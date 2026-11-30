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

#ifdef __TARGET_BUILD_RPI5__

#include <Board/Rpi5/rpi5.h>
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <Sync/spinlock.h>
#include <Drivers/uart.h>
#include <aucon.h>
#include <string.h>

/*
 * Desktop scaling for the Raspberry Pi 5.
 *
 * The Pi 5 firmware scans out the HDMI mode it reads from the display's
 * EDID and has no scaler for the framebuffer it hands out: hdmi_cvt is
 * ignored, and a framebuffer smaller than the mode shows 1:1 in the top
 * left corner. Small HDMI panels (Waveshare 3.5"/5"/7") ask for 1920x1080
 * and shrink that onto their 800x480 glass themselves, which leaves a
 * native-size desktop unreadably small.
 *
 * When LittleBoot passes a desktop override smaller than the framebuffer
 * (build_rpi5.sh --desktop-size), the console is repointed at a shadow
 * surface of the desktop size, the same way a GPU driver repoints it
 * (AuConsoleSetConInfo). Kernel text, init's splash and the compositor
 * (through /dev/graph) all draw into the shadow; the console present hook
 * stretches every damaged rectangle onto the real framebuffer, nearest
 * neighbour. The compositor reports its damage with SCREEN_UPDATE, the
 * text console through its own mirror flush.
 *
 * Both surfaces are mapped Normal non-cacheable, the attribute
 * SCREEN_GET_FB gives the user mapping of the shadow, so no CPU holds a
 * cached copy that disagrees with the other mappings.
 */

#define RPI5_DISPLAY_SCANOUT 0xFFFFD00010000000ULL /* real framebuffer, up to 64 MiB */
#define RPI5_DISPLAY_SHADOW	 0xFFFFD00014000000ULL /* desktop surface */
#define RPI5_DISPLAY_MAX_W	 4096
#define RPI5_DISPLAY_MIN_W	 320
#define RPI5_DISPLAY_MIN_H	 240

static uint32_t* scanout;
static uint32_t scanout_w;
static uint32_t scanout_h;
static uint32_t scanout_stride; /* pixels */
static uint32_t* shadow;
static uint32_t desk_w;
static uint32_t desk_h;
static Spinlock* display_lock;

/* desktop column shown in each scanout column */
static uint16_t display_xmap[RPI5_DISPLAY_MAX_W];
/* one desktop row read out of the uncached shadow, and its stretched copy */
static uint32_t display_src_row[RPI5_DISPLAY_MAX_W];
static uint32_t display_dst_row[RPI5_DISPLAY_MAX_W];
/* bumped whenever a present rebuilds the row buffers: another core's
 * present may have used them between two of our scanlines */
static uint64_t display_row_gen;

/**
 * @brief AuRPI5DisplayPresent -- console present hook: stretch a damaged
 * desktop rectangle onto the scanout
 * @param src -- console framebuffer
 * @param src_pitch -- its stride in bytes
 * @param x, y, w, h -- damaged rectangle in desktop pixels
 */
static void AuRPI5DisplayPresent(uint32_t* src, uint32_t src_pitch, int x, int y, int w, int h) {
	/* the console was moved back to the boot framebuffer (TERM mode), it
	 * is drawing on the scanout itself */
	if (!scanout || src != shadow)
		return;

	int right = x + w;
	int bottom = y + h;
	if (x < 0)
		x = 0;
	if (y < 0)
		y = 0;
	if (right > (int)desk_w)
		right = (int)desk_w;
	if (bottom > (int)desk_h)
		bottom = (int)desk_h;
	if (right <= x || bottom <= y)
		return;

	/* scanout pixels whose desktop source lies inside the rectangle:
	 * dx maps to dx * desk_w / scanout_w, so the range starts at the
	 * first dx at or past x and ends before the first one at or past right */
	uint32_t dx0 = ((uint32_t)x * scanout_w + desk_w - 1) / desk_w;
	uint32_t dx1 = ((uint32_t)right * scanout_w + desk_w - 1) / desk_w;
	uint32_t dy0 = ((uint32_t)y * scanout_h + desk_h - 1) / desk_h;
	uint32_t dy1 = ((uint32_t)bottom * scanout_h + desk_h - 1) / desk_h;
	if (dx1 > scanout_w)
		dx1 = scanout_w;
	if (dy1 > scanout_h)
		dy1 = scanout_h;
	if (dx1 <= dx0 || dy1 <= dy0)
		return;

	uint32_t src_stride = src_pitch / 4;
	uint32_t row = UINT32_MAX;
	uint64_t gen = 0;
	for (uint32_t dy = dy0; dy < dy1; dy++) {
		/* one scanline at a time with interrupts masked, never the whole
		 * rectangle: a large stretch (uncached reads and writes) takes tens
		 * of milliseconds, and for that long the timer tick, kernel timers
		 * and every device interrupt on this core would wait -- USB audio's
		 * refill pump ran dry ("ring underrun") at every big redraw */
		uint64_t daif = AuAcquireSpinlockIrqSave(display_lock);
		uint32_t sy = dy * desk_h / scanout_h;
		if (sy != row || gen != display_row_gen) {
			/* one sequential uncached read per desktop row, then the
			 * stretch runs from cached memory */
			memcpy(&display_src_row[x],
				   src + (size_t)sy * src_stride + x,
				   (size_t)(right - x) * sizeof(uint32_t));
			for (uint32_t dx = dx0; dx < dx1; dx++)
				display_dst_row[dx] = display_src_row[display_xmap[dx]];
			row = sy;
			gen = ++display_row_gen;
		}
		memcpy(scanout + (size_t)dy * scanout_stride + dx0,
			   &display_dst_row[dx0],
			   (size_t)(dx1 - dx0) * sizeof(uint32_t));
		AuReleaseSpinlockIrqRestore(display_lock, daif);
	}
}

/**
 * @brief AuRPI5DisplayInitialize -- stretch the desktop over the
 * framebuffer when LittleBoot asked for a smaller desktop, called right
 * after AuConsolePostInitialise
 * @param info -- kernel boot information
 */
void AuRPI5DisplayInitialize(KERNEL_BOOT_INFO* info) {
	uint32_t fw = info->X_Resolution;
	uint32_t fh = info->Y_Resolution;
	uint32_t dw = info->DesktopOverrideWidth;
	uint32_t dh = info->DesktopOverrideHeight;

	if (!info->graphics_framebuffer || !dw || !dh)
		return;
	if (dw < RPI5_DISPLAY_MIN_W || dh < RPI5_DISPLAY_MIN_H || dw > fw || dh > fh ||
		fw > RPI5_DISPLAY_MAX_W || info->pixels_per_line < fw) {
		AuTextOut("[rpi5]: desktop %dx%d does not fit the %dx%d framebuffer, not scaling \r\n",
				  dw,
				  dh,
				  fw,
				  fh);
		return;
	}
	if (dw == fw && dh == fh)
		return;

	size_t shadow_pages = ((size_t)dw * dh * sizeof(uint32_t) + PAGE_SIZE - 1) / PAGE_SIZE;
	/* contiguous: SCREEN_GET_FB maps the console framebuffer to user space
	 * as one physical run */
	uint64_t shadow_phys =
		(uint64_t)AuPmmngrAllocPages((uint32_t)shadow_pages, 1, 0, AURORA_PAGE_NORMAL);
	if (!shadow_phys || shadow_phys == UINT64_MAX) {
		AuTextOut("[rpi5]: no memory for a %dx%d desktop, not scaling \r\n", dw, dh);
		return;
	}
	for (size_t i = 0; i < shadow_pages; i++)
		AuMapPage(shadow_phys + i * PAGE_SIZE,
				  RPI5_DISPLAY_SHADOW + i * PAGE_SIZE,
				  PTE_NORMAL_NON_CACHEABLE);

	size_t fb_pages = (info->fb_size + PAGE_SIZE - 1) / PAGE_SIZE;
	for (size_t i = 0; i < fb_pages; i++)
		AuMapPage((uint64_t)info->graphics_framebuffer + i * PAGE_SIZE,
				  RPI5_DISPLAY_SCANOUT + i * PAGE_SIZE,
				  PTE_NORMAL_NON_CACHEABLE);

	shadow = (uint32_t*)RPI5_DISPLAY_SHADOW;
	for (size_t i = 0; i < (size_t)dw * dh; i++)
		shadow[i] = 0;

	scanout_w = fw;
	scanout_h = fh;
	scanout_stride = info->pixels_per_line;
	desk_w = dw;
	desk_h = dh;
	for (uint32_t dx = 0; dx < fw; dx++)
		display_xmap[dx] = (uint16_t)(dx * dw / fw);
	display_lock = AuCreateSpinlock(false);
	scanout = (uint32_t*)RPI5_DISPLAY_SCANOUT;

	AuConsoleSetConInfo(shadow_phys, RPI5_DISPLAY_SHADOW, dw, dh);
	AuConsoleSetPresentHook(AuRPI5DisplayPresent);
	AuRPI5DisplayPresent(shadow, dw * sizeof(uint32_t), 0, 0, (int)dw, (int)dh);
	AuTextOut("[rpi5]: desktop %dx%d stretched over the %dx%d HDMI mode \r\n", dw, dh, fw, fh);
}

#endif

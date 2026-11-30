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

#include <bootdiag.h>
#include <_null.h>
#include <Hal/lowlevel.h>
#include <Mm/vmmngr.h>

/*
 * The strip is LittleBoot's mapping of the framebuffer's top rows
 * (write-back, in TTBR1), so it works from the first instruction of
 * _AuMain, long before the kernel maps the framebuffer for its console.
 * Every paint is cleaned to memory for the display to scan it out.
 */
static volatile uint32_t* diag_strip;
static uint32_t diag_width;
static uint32_t diag_stride;
static uint32_t diag_red;

static void bootDiagFill(uint32_t x0, uint32_t x1, uint32_t color) {
	if (!diag_strip)
		return;
	if (x1 > diag_width)
		x1 = diag_width;
	for (uint32_t y = 0; y < AU_BOOT_DIAG_ROWS; y++)
		for (uint32_t x = x0; x < x1; x++)
			diag_strip[y * diag_stride + x] = color;
	aa64_data_cache_clean_range((void*)diag_strip,
								(size_t)AU_BOOT_DIAG_ROWS * diag_stride * sizeof(uint32_t));
}

/**
 * @brief AuBootDiagInitialize -- pick up LittleBoot's progress strip, if any
 * @param info -- kernel boot information
 */
void AuBootDiagInitialize(KERNEL_BOOT_INFO* info) {
	diag_strip = NULL;
	if (!info || info->boot_type != BOOT_LITTLEBOOT_ARM64 || !info->graphics_framebuffer)
		return;
	AuLittleBootProtocol* lb = (AuLittleBootProtocol*)info->driver_entry1;
	if (!lb || !lb->diagStrip)
		return;
	diag_width = info->X_Resolution;
	diag_stride = info->pixels_per_line;
	/* red as LittleBoot reported it; the bar's width says "fault" even if
	 * the colour comes out wrong */
	diag_red = info->redmask | 0xFF000000;
	diag_strip = (volatile uint32_t*)lb->diagStrip;
}

/**
 * @brief AuBootDiagStage -- paint the block of a kernel stage, white so it
 * reads the same whatever the framebuffer's channel order
 * @param stage -- AU_BOOT_DIAG_* stage
 */
void AuBootDiagStage(int stage) {
	uint32_t slot = (uint32_t)(AU_BOOT_DIAG_LB_STAGES + stage - 1);
	uint32_t x = slot * (AU_BOOT_DIAG_BLOCK_W + AU_BOOT_DIAG_GAP);
	bootDiagFill(x, x + AU_BOOT_DIAG_BLOCK_W, 0xFFFFFFFF);
}

/**
 * @brief AuBootDiagFail -- paint the whole strip red: the kernel faulted
 */
void AuBootDiagFail() {
	bootDiagFill(0, diag_width, diag_red);
}

/**
 * @brief AuBootDiagFinish -- stop using the strip, the console owns the
 * screen from here (and maps the framebuffer non-cacheable)
 */
void AuBootDiagFinish() {
	if (!diag_strip)
		return;
	/* drop LittleBoot's write-back alias of the framebuffer: the console
	 * maps it non-cacheable, the frames stay with the display */
	uint64_t start = (uint64_t)diag_strip & ~(PAGE_SIZE - 1);
	uint64_t end = (uint64_t)diag_strip + (uint64_t)AU_BOOT_DIAG_ROWS * diag_stride * sizeof(uint32_t);
	diag_strip = NULL;
	AuFreePages(start, false, end - start);
}

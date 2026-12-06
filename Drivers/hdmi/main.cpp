/**
* @file main.cpp
*
* BSD 2-Clause License
*
* Copyright (c) 2022-2023, Manas Kamal Choudhury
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

#include <aurora.h>
#include <Hal/lowlevel.h>
#include <Drivers/uart.h>
#include "hdmi_log.h"
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <aucon.h>
#include <bordoisila_io.h>
#include "imx8mp_hdmi_tx_c.h"
#include "imx8mp_display.h"
#include "edid/edid.h"
#include "edid/displays.h"

/*
 * i.MX8M Plus HDMI output: LCDIF3 -> PVI -> DesignWare HDMI TX -> Samsung
 * PHY. Reads the display's EDID (I2C5 on Verdin), picks a mode (display
 * profile, then EDID, then 1080p/720p/640x480; see edid/), scans out a
 * framebuffer, shows a test pattern for a few seconds and then hands the
 * framebuffer to the kernel console, which publishes it as /dev/graph for
 * the desktop.
 */

/* where the kernel console framebuffer lives on boards that boot without
 * one (same address AuConsolePostInitialise uses for a firmware one) */
#define HDMI_FB_VIRT 0xFFFFD00000200000ULL

/* how long the test pattern stays before the console takes the screen */
#define HDMI_TEST_PATTERN_US 3000000ULL

/* IOMUXC: route the HDMI_HPD pad to HDMIMIX (ALT0), as the Verdin device
 * tree does; the TX then reports hot plug in PHY_STAT0 */
#define IOMUXC_PHYS				0x30330000ULL
#define IOMUXC_MUX_HDMI_HPD		0x24C
#define IOMUXC_PAD_HDMI_HPD		0x4AC
#define IOMUXC_PAD_HDMI_HPD_CFG 0x180

/* largest mode driven: the framebuffer, the desktop and LCDIF3's bandwidth
 * are sized for 1080p */
#define HDMI_MAX_WIDTH	1920
#define HDMI_MAX_HEIGHT 1200

static uint8_t edid_raw[EDID_BLOCK_SIZE * EDID_MAX_BLOCKS];
static edid_info edid;

static uint64_t fb_phys;
static uint32_t* fb;

/*
 * hdmi_hpd_pad -- HDMI_HPD pad to HDMIMIX_HDMI_HPD
 */
static void hdmi_hpd_pad() {
	uint64_t iomuxc = (uint64_t)AuMapMMIO(IOMUXC_PHYS, 1);
	if (!iomuxc)
		return;
	_bordoisila_writel(0, iomuxc + IOMUXC_MUX_HDMI_HPD);
	_bordoisila_writel(IOMUXC_PAD_HDMI_HPD_CFG, iomuxc + IOMUXC_PAD_HDMI_HPD);
}

/*
 * hdmi_mode_ok -- can this pipeline drive the mode: progressive, within the
 * framebuffer budget, and a pixel clock the Samsung PHY makes to 0.5 %
 * (the tolerance VESA and CEA-861 allow)
 */
static bool hdmi_mode_ok(const hdmi_video_mode* m) {
	if (m->interlaced || !m->pixclk)
		return false;
	if (m->hactive > HDMI_MAX_WIDTH || m->vactive > HDMI_MAX_HEIGHT)
		return false;
	uint32_t r = samsung_phy_round_rate(m->pixclk);
	if (!r)
		return false;
	uint32_t d = r > m->pixclk ? r - m->pixclk : m->pixclk - r;
	return (uint64_t)d * 1000 <= (uint64_t)m->pixclk * 5;
}

/*
 * hdmi_fb_alloc -- one physically contiguous run for the scanout, mapped
 * non-cacheable (LCDIF reads DRAM directly, CPU writes go straight there)
 */
static bool hdmi_fb_alloc(uint32_t width, uint32_t height) {
	size_t bytes = (size_t)width * height * 4;
	uint32_t pages = (uint32_t)((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
	fb_phys = AuPmmngrAllocPages(pages, 1, 0, AURORA_PAGE_DMA);
	if (!fb_phys || fb_phys == UINT64_MAX) {
		UARTDebugOut(
			"[aurora_hdmi]: no contiguous memory for a %dx%d framebuffer \r\n", width, height);
		return false;
	}

	/* the same pages are also in the cacheable direct map: write back and
	 * drop any lines held there, so a late eviction cannot overwrite what
	 * the non-cacheable mapping writes */
	uint64_t va = P2V(fb_phys);
	for (uint64_t a = va; a < va + (uint64_t)pages * PAGE_SIZE; a += 64)
		asm volatile("dc civac, %0" ::"r"(a) : "memory");
	asm volatile("dsb sy" ::: "memory");

	for (uint32_t i = 0; i < pages; i++)
		AuMapPage(fb_phys + (uint64_t)i * PAGE_SIZE,
				  HDMI_FB_VIRT + (uint64_t)i * PAGE_SIZE,
				  PTE_NORMAL_NON_CACHEABLE);
	fb = (uint32_t*)HDMI_FB_VIRT;
	HDMI_DBG(
		"[aurora_hdmi]: framebuffer %dx%d at %x (%d pages) \r\n", width, height, fb_phys, pages);
	return true;
}

/*
 * hdmi_test_pattern -- colour bars over the top two thirds (white, yellow,
 * cyan, green, magenta, red, blue, black), a grey ramp below, and a one
 * pixel white frame to show the picture edges line up with the screen
 */
static void hdmi_test_pattern(uint32_t w, uint32_t h) {
	static const uint32_t bars[8] = {
		0xFFFFFF,
		0xFFFF00,
		0x00FFFF,
		0x00FF00,
		0xFF00FF,
		0xFF0000,
		0x0000FF,
		0x000000,
	};
	uint32_t bar_h = h * 2 / 3;
	for (uint32_t y = 0; y < h; y++) {
		uint32_t* row = fb + (size_t)y * w;
		for (uint32_t x = 0; x < w; x++) {
			uint32_t c;
			if (y < bar_h) {
				c = bars[x * 8 / w];
			} else {
				uint32_t g = x * 255 / (w - 1);
				c = (g << 16) | (g << 8) | g;
			}
			if (x == 0 || y == 0 || x == w - 1 || y == h - 1)
				c = 0xFFFFFF;
			row[x] = c;
		}
	}
	asm volatile("dsb sy" ::: "memory");
}

/*
 * AuDriverUnload -- deattach the driver from
 * aurora system
 */
AU_EXTERN AU_EXPORT int AuDriverUnload() {
	return 0;
}

/*
 * AuDriverMain -- Main entry for hdmi driver
 * the HDMI driver only drives the imx8mp for now,
 * TODO: we need to have a modular architecture so that
 * the driver could drive different hdmi controller and edid
 */
AU_EXTERN AU_EXPORT int AuDriverMain() {
	HDMI_DBG("[aurora_hdmi]: initializing tx controller \r\n");
	/* the HDMIMIX domains (blk-ctrl clocks/resets, GPC power) are up by
	 * now: the board code powered them before drivers load */
	uint64_t tx =
		(uint64_t)AuMapMMIO(IMX8MP_HDMI_TX_CONTROLLER_BASE, IMX8MP_HDMI_TX_CONTROLLER_PAGES);
	if (!tx || dw_hdmi_probe(tx) != 0) {
		UARTDebugOut("[aurora_hdmi]: no HDMI TX controller, giving up \r\n");
		return 1;
	}
	hdmi_hpd_pad();

	/* the PHY core reset lives in the TX; release it before the PHY PLL
	 * is programmed */
	dw_hdmi_phy_reset();
	if (fsl_samsung_hdmi_phy_init() != 0) {
		UARTDebugOut("[aurora_hdmi]: Samsung PHY not available, no display \r\n");
		return 1;
	}

	/* what the display says it wants */
	const edid_info* e = 0;
	int edid_len = imx8mp_ddc_read_edid(edid_raw);
	if (edid_len > 0) {
		edid_dump(edid_raw, edid_len);
		if (edid_parse(edid_raw, edid_len, &edid) == 0)
			e = &edid;
		edid_print(&edid);
		if (e)
			UARTDebugOut("[edid]: %s \"%s\", %s sink, preferred %s \r\n",
						 e->pnp,
						 e->name,
						 e->hdmi ? "HDMI" : "DVI",
						 e->n_dtd ? e->dtd[0].name : "none");
	}

	/* what we drive: a known display's profile, else the EDID */
	const hdmi_display_profile* profile = hdmi_display_lookup(e);
	static hdmi_video_mode chosen;
	if (hdmi_select_mode(e, profile, hdmi_mode_ok, &chosen) != 0) {
		UARTDebugOut("[aurora_hdmi]: no mode this pipeline can drive \r\n");
		return 1;
	}
	const hdmi_video_mode* mode = &chosen;
	hdmi_mode_print("[aurora_hdmi]: mode", mode);

	/* HDMI (with an AVI InfoFrame) unless the EDID says DVI-only, or the
	 * profile decides; without an EDID assume HDMI */
	bool hdmi_sink = e ? e->hdmi : true;
	if (profile && profile->sink != HDMI_SINK_FROM_EDID)
		hdmi_sink = profile->sink == HDMI_SINK_HDMI;
#ifdef IMX8MP_HDMI_DVI
	hdmi_sink = false;
#endif

	if (samsung_phy_set_rate(mode->pixclk) != 0) {
		UARTDebugOut("[aurora_hdmi]: PHY PLL did not lock for %s, no display \r\n", mode->name);
		return 1;
	}
	HDMI_DBG("[aurora_hdmi]: PHY locked at %d Hz for %s \r\n", samsung_phy_rate(), mode->name);

	if (!hdmi_fb_alloc(mode->hactive, mode->vactive))
		return 1;
	hdmi_test_pattern(mode->hactive, mode->vactive);

	if (imx8mp_lcdif_map() != 0) {
		UARTDebugOut("[aurora_hdmi]: LCDIF3/PVI mapping failed \r\n");
		return 1;
	}

	/* same order as a DRM modeset: the CRTC (LCDIF3) runs first, then the
	 * bridges downstream of it (PVI, then the TX) */
	imx8mp_lcdif_setup(mode, fb_phys, (uint32_t)mode->hactive * 4);
	imx8mp_lcdif_enable();
	imx8mp_pvi_enable(mode);
	dw_hdmi_setup(mode, hdmi_sink);

	/* a few frames in, the status bits say whether pixels are flowing */
	bordoisila_delay_us(100000);
	imx8mp_lcdif_dump();
	dw_hdmi_dump();

	HDMI_DBG("[aurora_hdmi]: test pattern on screen for %d s \r\n",
			 (uint32_t)(HDMI_TEST_PATTERN_US / 1000000));
	bordoisila_delay_us(HDMI_TEST_PATTERN_US);

	if (AuConsoleAttachFramebuffer(fb_phys, HDMI_FB_VIRT, mode->hactive, mode->vactive) != 0)
		UARTDebugOut(
			"[aurora_hdmi]: console already has a framebuffer, leaving the test pattern \r\n");

	UARTDebugOut("[aurora_hdmi]: %s %s, sink %s \r\n",
				 mode->name,
				 hdmi_sink ? "HDMI" : "DVI",
				 dw_hdmi_hpd() ? "connected" : "not detected (HPD low)");
	return 0;
}

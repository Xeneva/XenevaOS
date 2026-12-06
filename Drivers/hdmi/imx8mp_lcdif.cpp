/**
* @file imx8mp_lcdif.cpp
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

/*
 * LCDIF3 and the PVI of the i.MX8M Plus HDMIMIX.
 *
 * LCDIF3 is the "LCDIFv3" display controller (not the older eLCDIF of the
 * 8M Mini): one plane, fetched over AXI from a linear framebuffer, timing
 * generated from the pixel clock (the Samsung PHY output). Registers are
 * 32 bit; CTRL also has SET (+4) / CLR (+8) aliases.
 *
 * PVI (parallel video interface) sits between LCDIF3 and the HDMI TX and
 * only needs to know it is fed by an LCDIF and which sync polarities to
 * pass on.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include "hdmi_log.h"
#include <Mm/vmmngr.h>
#include <bordoisila_bits.h>
#include <bordoisila_io.h>
#include "imx8mp_display.h"

#define LCDIF3_PHYS 0x32FC6000ULL
#define PVI_PHYS    0x32FC4000ULL

/* LCDIFv3 register map */
#define LCDIF_CTRL              0x000
#define LCDIF_CTRL_SET          0x004
#define LCDIF_CTRL_CLR          0x008
#define LCDIF_DISP_PARA         0x010
#define LCDIF_DISP_SIZE         0x014
#define LCDIF_HSYN_PARA         0x018
#define LCDIF_VSYN_PARA         0x01C
#define LCDIF_VSYN_HSYN_WIDTH   0x020
#define LCDIF_INT_STATUS_D0     0x024
#define LCDIF_INT_ENABLE_D0     0x028
#define LCDIF_INT_STATUS_D1     0x030
#define LCDIF_INT_ENABLE_D1     0x034
#define LCDIF_CTRLDESCL0_1      0x200	/* layer height / width */
#define LCDIF_CTRLDESCL0_3      0x208	/* burst sizes, pitch */
#define LCDIF_CTRLDESCL_LOW0_4  0x20C	/* framebuffer address bits 31:0 */
#define LCDIF_CTRLDESCL_HIGH0_4 0x210	/* framebuffer address bits 35:32 */
#define LCDIF_CTRLDESCL0_5      0x214	/* enable, shadow load, pixel format */
#define LCDIF_CSC0_CTRL         0x21C
#define LCDIF_PANIC0_THRES      0x238

/* CTRL */
#define CTRL_SW_RESET           BORDOISILA_BIT(31)
#define CTRL_INV_PXCK           BORDOISILA_BIT(3)
#define CTRL_INV_DE             BORDOISILA_BIT(2)
#define CTRL_INV_VS             BORDOISILA_BIT(1)
#define CTRL_INV_HS             BORDOISILA_BIT(0)

/* DISP_PARA */
#define DISP_PARA_DISP_ON       BORDOISILA_BIT(31)
#define DISP_PARA_LINE_RGB888   (0x0u << 26)	/* 24 bit RGB on the output bus */

/* CTRLDESCL0_3: the burst fields are not in the reference manual; 2 is a
 * 256 byte AXI burst, which is what NXP's kernel uses */
#define DESCL0_3_P_SIZE(n)      (((uint32_t)(n) & 0x7) << 20)
#define DESCL0_3_T_SIZE(n)      (((uint32_t)(n) & 0x3) << 16)
#define DESCL0_3_PITCH(n)       ((uint32_t)(n) & 0xFFFF)

/* CTRLDESCL0_5 */
#define DESCL0_5_EN             BORDOISILA_BIT(31)
#define DESCL0_5_SHADOW_LOAD_EN BORDOISILA_BIT(30)
#define DESCL0_5_BPP_ARGB8888   (0x9u << 24)	/* memory: 32 bit B,G,R,X bytes */

#define CSC0_CTRL_BYPASS        BORDOISILA_BIT(0)

/* FIFO panic watermarks (raise the NoC priority of the read master when the
 * FIFO drains below them), out of 511 */
#define PANIC_THRES_MAX         511
#define INT_ENABLE_D1_PLANE_PANIC BORDOISILA_BIT(0)

/* INT_STATUS_D0 */
#define INT_D0_FIFO_EMPTY       BORDOISILA_BIT(24)
#define INT_D0_DMA_DONE         BORDOISILA_BIT(16)
#define INT_D0_DMA_ERR          BORDOISILA_BIT(8)
#define INT_D0_VS_BLANK         BORDOISILA_BIT(2)
#define INT_D0_UNDERRUN         BORDOISILA_BIT(1)
#define INT_D0_VSYNC            BORDOISILA_BIT(0)

/* PVI */
#define PVI_CTRL                0x0
#define PVI_CTRL_OP_VSYNC_POL   BORDOISILA_BIT(18)
#define PVI_CTRL_OP_HSYNC_POL   BORDOISILA_BIT(17)
#define PVI_CTRL_OP_DE_POL      BORDOISILA_BIT(16)
#define PVI_CTRL_INP_VSYNC_POL  BORDOISILA_BIT(14)
#define PVI_CTRL_INP_HSYNC_POL  BORDOISILA_BIT(13)
#define PVI_CTRL_INP_DE_POL     BORDOISILA_BIT(12)
#define PVI_CTRL_MODE_LCDIF     (2u << 1)
#define PVI_CTRL_EN             BORDOISILA_BIT(0)

static uint64_t lcdif;
static uint64_t pvi;

static inline uint32_t lcdif_rd(uint32_t off) {
	return _bordoisila_readl(lcdif + off);
}

static inline void lcdif_wr(uint32_t off, uint32_t val) {
	_bordoisila_writel(val, lcdif + off);
}

int imx8mp_lcdif_map() {
	lcdif = (uint64_t)AuMapMMIO(LCDIF3_PHYS, 1);
	pvi = (uint64_t)AuMapMMIO(PVI_PHYS, 1);
	return (lcdif && pvi) ? 0 : -1;
}

/**
 * @brief imx8mp_lcdif_setup -- reset LCDIF3 and program one mode and one
 * plane (XRGB8888 at fb_phys); scanout starts with imx8mp_lcdif_enable
 */
void imx8mp_lcdif_setup(const hdmi_video_mode* m, uint64_t fb_phys, uint32_t pitch) {
	/* the reference manual wants a block reset before every mode set */
	lcdif_wr(LCDIF_CTRL_SET, CTRL_SW_RESET);
	(void)lcdif_rd(LCDIF_CTRL);
	lcdif_wr(LCDIF_CTRL_CLR, CTRL_SW_RESET);
	(void)lcdif_rd(LCDIF_CTRL);

	/* output 24 bit RGB, fetch 32 bit pixels, no colour conversion */
	lcdif_wr(LCDIF_DISP_PARA, DISP_PARA_LINE_RGB888);
	lcdif_wr(LCDIF_CTRLDESCL0_5, DESCL0_5_BPP_ARGB8888);
	lcdif_wr(LCDIF_CSC0_CTRL, CSC0_CTRL_BYPASS);

	/* the timing generator's syncs are active high unless inverted here;
	 * DE stays active high, data changes on the rising edge */
	uint32_t ctrl = 0;
	if (!m->hsync_pos)
		ctrl |= CTRL_INV_HS;
	if (!m->vsync_pos)
		ctrl |= CTRL_INV_VS;
	lcdif_wr(LCDIF_CTRL, ctrl);

	uint32_t hfp = m->hsync_start - m->hactive;
	uint32_t hsw = m->hsync_end - m->hsync_start;
	uint32_t hbp = m->htotal - m->hsync_end;
	uint32_t vfp = m->vsync_start - m->vactive;
	uint32_t vsw = m->vsync_end - m->vsync_start;
	uint32_t vbp = m->vtotal - m->vsync_end;

	lcdif_wr(LCDIF_DISP_SIZE, ((uint32_t)m->vactive << 16) | m->hactive);
	lcdif_wr(LCDIF_HSYN_PARA, (hbp << 16) | hfp);
	lcdif_wr(LCDIF_VSYN_PARA, (vbp << 16) | vfp);
	lcdif_wr(LCDIF_VSYN_HSYN_WIDTH, (vsw << 16) | hsw);

	/* the plane covers the whole screen */
	lcdif_wr(LCDIF_CTRLDESCL0_1, ((uint32_t)m->vactive << 16) | m->hactive);
	lcdif_wr(LCDIF_CTRLDESCL0_3, DESCL0_3_P_SIZE(2) | DESCL0_3_T_SIZE(2) | DESCL0_3_PITCH(pitch));

	/* 36 bit address: low word, then bits 35:32 */
	lcdif_wr(LCDIF_CTRLDESCL_LOW0_4, (uint32_t)fb_phys);
	lcdif_wr(LCDIF_CTRLDESCL_HIGH0_4, (uint32_t)(fb_phys >> 32) & 0xF);

	HDMI_DBG("[lcdif3]: %s: h %d fp %d sw %d bp %d, v %d fp %d sw %d bp %d, CTRL %x \r\n",
				 m->name, m->hactive, hfp, hsw, hbp, m->vactive, vfp, vsw, vbp, ctrl);
}

/**
 * @brief imx8mp_lcdif_enable -- start scanout of the plane set up by
 * imx8mp_lcdif_setup
 */
void imx8mp_lcdif_enable() {
	/* NoC priority boost below 1/3 FIFO fill, released above 2/3 */
	lcdif_wr(LCDIF_PANIC0_THRES,
			 ((uint32_t)(PANIC_THRES_MAX / 3) << 16) | (uint32_t)(2 * PANIC_THRES_MAX / 3));
	lcdif_wr(LCDIF_INT_ENABLE_D1, INT_ENABLE_D1_PLANE_PANIC);

	/* no interrupts wanted (nothing is routed through the HDMI irqsteer),
	 * clear whatever the reset left */
	lcdif_wr(LCDIF_INT_ENABLE_D0, 0);
	lcdif_wr(LCDIF_INT_STATUS_D0, 0xFFFFFFFF);

	lcdif_wr(LCDIF_DISP_PARA, lcdif_rd(LCDIF_DISP_PARA) | DISP_PARA_DISP_ON);
	lcdif_wr(LCDIF_CTRLDESCL0_5, lcdif_rd(LCDIF_CTRLDESCL0_5) | DESCL0_5_EN);
	/* the layer registers are shadowed: latch them at the next frame */
	lcdif_wr(LCDIF_CTRLDESCL0_5, lcdif_rd(LCDIF_CTRLDESCL0_5) | DESCL0_5_SHADOW_LOAD_EN);
}

/**
 * @brief imx8mp_pvi_enable -- PVI takes LCDIF timing and passes the mode's
 * sync polarities on to the HDMI TX
 */
void imx8mp_pvi_enable(const hdmi_video_mode* m) {
	uint32_t val = PVI_CTRL_MODE_LCDIF | PVI_CTRL_EN;
	if (m->vsync_pos)
		val |= PVI_CTRL_OP_VSYNC_POL | PVI_CTRL_INP_VSYNC_POL;
	if (m->hsync_pos)
		val |= PVI_CTRL_OP_HSYNC_POL | PVI_CTRL_INP_HSYNC_POL;
	/* the TX asks for no particular DE level, so the DE bits stay 0 */
	_bordoisila_writel(val, pvi + PVI_CTRL);
	HDMI_DBG("[pvi]: CTRL %x \r\n", _bordoisila_readl(pvi + PVI_CTRL));
}

/**
 * @brief imx8mp_lcdif_dump -- scanout state, for the boot log: DMA_DONE
 * and VSYNC set mean frames are being fetched; UNDERRUN / FIFO_EMPTY mean
 * the AXI side cannot keep up (or is not clocked)
 */
void imx8mp_lcdif_dump() {
	uint32_t st = lcdif_rd(LCDIF_INT_STATUS_D0);
	HDMI_DBG("[lcdif3]: CTRL %x DISP_PARA %x DESCL0_5 %x INT_D0 %x (vsync %d done %d dma_err %d underrun %d fifo_empty %d) INT_D1 %x \r\n",
				 lcdif_rd(LCDIF_CTRL), lcdif_rd(LCDIF_DISP_PARA), lcdif_rd(LCDIF_CTRLDESCL0_5), st,
				 (st & INT_D0_VSYNC) ? 1 : 0, (st & INT_D0_DMA_DONE) ? 1 : 0,
				 (st & INT_D0_DMA_ERR) ? 1 : 0, (st & INT_D0_UNDERRUN) ? 1 : 0,
				 (st & INT_D0_FIFO_EMPTY) ? 1 : 0, lcdif_rd(LCDIF_INT_STATUS_D1));
}

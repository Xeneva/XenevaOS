/**
* @file dw_hdmi.cpp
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
 * Synopsys DesignWare HDMI TX controller, as found on the i.MX8M Plus
 * (v2.13a, byte registers at a 1 byte stride).
 *
 * The controller takes parallel RGB from the PVI, wraps it into an HDMI
 * (or DVI) stream in the frame composer, and hands TMDS characters to the
 * PHY. On the 8M Plus the PHY is the separate Samsung block, programmed
 * by its own driver; the only PHY control the TX keeps is MC_PHYRSTZ,
 * which is that PHY's core reset.
 *
 * Data path for 8 bit RGB in, 8 bit RGB out:
 *   video sampler (TX_INVID0)  -> video packetizer bypassed
 *   -> colour space converter bypassed -> frame composer (timing, AVI)
 *
 * No interrupt is used: HDMIMIX routes them through an irqsteer that is not
 * set up, so everything here is polled and the top-level mute stays on.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include "../hdmi_log.h"
#include <bordoisila_bits.h>
#include <bordoisila_io.h>
#include "dw_hdmi.h"
#include "../imx8mp_display.h"

static dw_hdmi _hdmi;
/* MC_CLKDIS shadow: every gate starts disabled, each path enables its own */
static uint8_t mc_clkdis = 0x7F;

static inline void hdmi_writeb(dw_hdmi* hdmi, uint8_t val, uint32_t offset) {
	_bordoisila_writeb(val, hdmi->hdmi_base + ((uint64_t)offset << hdmi->reg_shift));
}

static inline uint8_t hdmi_readb(dw_hdmi* hdmi, uint32_t offset) {
	return _bordoisila_readb(hdmi->hdmi_base + ((uint64_t)offset << hdmi->reg_shift));
}

/* read-modify-write of the bits in mask */
static inline void hdmi_modb(dw_hdmi* hdmi, uint8_t val, uint8_t mask, uint32_t offset) {
	uint8_t v = hdmi_readb(hdmi, offset);
	hdmi_writeb(hdmi, (uint8_t)((v & ~mask) | (val & mask)), offset);
}

/*
 * dw_hdmi_mute_interrupts -- every source masked at its block and at the
 * interrupt handler; the top-level mute stays set (nothing listens)
 */
static void dw_hdmi_mute_interrupts(dw_hdmi* hdmi) {
	hdmi_writeb(hdmi, hdmi_readb(hdmi, HDMI_IH_MUTE) | HDMI_IH_MUTE_MUTE_WAKEUP_INTERRUPT |
						  HDMI_IH_MUTE_MUTE_ALL_INTERRUPT, HDMI_IH_MUTE);

	static const uint32_t block_masks[] = {
		DW_HDMI_VP_MASK, HDMI_FC_MASK0, HDMI_FC_MASK1, HDMI_FC_MASK2,
		HDMI_PHY_MASK0, HDMI_PHY_I2CM_INT_ADDR, HDMI_PHY_I2CM_CTLINT_ADDR,
		HDMI_AUD_INT, HDMI_AUD_SPDIFINT, HDMI_AUD_HBR_MASK, HDMI_GP_MASK,
		HDMI_A_APIINTMSK, HDMI_I2CM_INT, HDMI_I2CM_CTLINT,
	};
	for (unsigned i = 0; i < sizeof(block_masks) / sizeof(block_masks[0]); i++)
		hdmi_writeb(hdmi, 0xFF, block_masks[i]);

	static const uint32_t ih_mutes[] = {
		HDMI_IH_MUTE_FC_STAT0, HDMI_IH_MUTE_FC_STAT1, HDMI_IH_MUTE_FC_STAT2,
		HDMI_IH_MUTE_AS_STAT0, HDMI_IH_MUTE_PHY_STAT0, HDMI_IH_MUTE_I2CM_STAT0,
		HDMI_IH_MUTE_CEC_STAT0, HDMI_IH_MUTE_VP_STAT0, HDMI_IH_MUTE_I2CMPHY_STAT0,
		HDMI_IH_MUTE_AHBDMAAUD_STAT0,
	};
	for (unsigned i = 0; i < sizeof(ih_mutes) / sizeof(ih_mutes[0]); i++)
		hdmi_writeb(hdmi, 0xFF, ih_mutes[i]);
}

/*
 * dw_hdmi_i2c_init -- put the internal DDC master in a known, quiet state.
 * Verdin wires DDC to the SoC's I2C5 instead, but the master still resets
 * to a state that can raise status bits.
 */
static void dw_hdmi_i2c_init(dw_hdmi* hdmi) {
	hdmi_writeb(hdmi, HDMI_PHY_I2CM_INT_ADDR_DONE_POL, HDMI_PHY_I2CM_INT_ADDR);
	hdmi_writeb(hdmi, HDMI_PHY_I2CM_CTLINT_ADDR_NAC_POL | HDMI_PHY_I2CM_CTLINT_ADDR_ARBITRATION_POL,
				HDMI_PHY_I2CM_CTLINT_ADDR);

	/* software reset, standard mode (100 kHz) */
	hdmi_writeb(hdmi, 0x00, HDMI_I2CM_SOFTRSTZ);
	hdmi_writeb(hdmi, 0x00, HDMI_I2CM_DIV);

	/* done, not acknowledged and arbitration polarities */
	hdmi_writeb(hdmi, HDMI_I2CM_INT_DONE_POL, HDMI_I2CM_INT);
	hdmi_writeb(hdmi, HDMI_I2CM_CTLINT_NAC_POL | HDMI_I2CM_CTLINT_ARB_POL, HDMI_I2CM_CTLINT);

	/* clear, then mute, done and error */
	hdmi_writeb(hdmi, HDMI_IH_I2CM_STAT0_ERROR | HDMI_IH_I2CM_STAT0_DONE, HDMI_IH_I2CM_STAT0);
	hdmi_writeb(hdmi, HDMI_IH_I2CM_STAT0_ERROR | HDMI_IH_I2CM_STAT0_DONE, HDMI_IH_MUTE_I2CM_STAT0);
}

/*
 * dw_hdmi_audio_regen -- audio clock regeneration N/CTS. No audio is sent,
 * but with these left at reset the frame composer reports overflows
 * (IH_FC_STAT2), so they get the 48 kHz values for the given TMDS clock
 * with N held at 0 (no ACR packets).
 */
static void dw_hdmi_audio_regen(dw_hdmi* hdmi, uint32_t tmds_hz) {
	const uint32_t fs = 48000;
	const uint32_t n = 128 * fs / 1000; /* 6144, the recommended N for 48 kHz */
	uint32_t cts = 0;
	uint8_t config3 = hdmi_readb(hdmi, HDMI_CONFIG3_ID);

	/* CTS has to be supplied by software only for the internal audio
	 * interfaces (AHB DMA / generic parallel); otherwise it is measured */
	if (config3 & (HDMI_CONFIG3_AHBAUDDMA | HDMI_CONFIG3_GPAUD))
		cts = (uint32_t)(((uint64_t)tmds_hz * n) / (128ULL * fs));

	hdmi_modb(hdmi, 0, HDMI_AUD_CTS3_CTS_MANUAL, HDMI_AUD_CTS3);
	hdmi_modb(hdmi, 0, HDMI_AUD_CTS3_N_SHIFT_MASK, HDMI_AUD_CTS3);
	if (cts)
		hdmi_writeb(hdmi, (uint8_t)(((cts >> 16) & HDMI_AUD_CTS3_AUDCTS19_16_MASK) |
									HDMI_AUD_CTS3_CTS_MANUAL), HDMI_AUD_CTS3);
	else
		hdmi_writeb(hdmi, 0, HDMI_AUD_CTS3);
	hdmi_writeb(hdmi, (uint8_t)(cts >> 8), HDMI_AUD_CTS2);
	hdmi_writeb(hdmi, (uint8_t)cts, HDMI_AUD_CTS1);

	/* audio disabled: N = 0 */
	hdmi_writeb(hdmi, 0, HDMI_AUD_N3);
	hdmi_writeb(hdmi, 0, HDMI_AUD_N2);
	hdmi_writeb(hdmi, 0, HDMI_AUD_N1);
}

/**
 * @brief dw_hdmi_probe -- identify the controller and quiet it down
 * @param base -- kernel mapping of the TX registers
 * @return 0 when the ID registers read back as a DesignWare HDMI TX
 */
int dw_hdmi_probe(uint64_t base) {
	_hdmi.hdmi_base = base;
	_hdmi.reg_shift = 0; /* reg-io-width 1 */
	_hdmi.version = (hdmi_readb(&_hdmi, HDMI_DESIGN_ID) << 8) | hdmi_readb(&_hdmi, HDMI_REVISION_ID);

	uint8_t prod_id0 = hdmi_readb(&_hdmi, HDMI_PRODUCT_ID0);
	uint8_t prod_id1 = hdmi_readb(&_hdmi, HDMI_PRODUCT_ID1);
	uint8_t config0 = hdmi_readb(&_hdmi, HDMI_CONFIG0_ID);
	uint8_t config3 = hdmi_readb(&_hdmi, HDMI_CONFIG3_ID);
	HDMI_DBG("[dw-hdmi]: version %x product %x %x config0 %x config3 %x \r\n",
				 _hdmi.version, prod_id0, prod_id1, config0, config3);

	/* product id 0 is 0xA0 for an HDMI TX; bit 0 of id 1 marks a TX */
	if (prod_id0 != 0xA0 || !(prod_id1 & 0x01)) {
		UARTDebugOut("[dw-hdmi]: not an HDMI TX (clock or power missing?) \r\n");
		return -1;
	}

	dw_hdmi_mute_interrupts(&_hdmi);
	dw_hdmi_i2c_init(&_hdmi);

	/* HPD and RX sense status read as "1 = present" */
	hdmi_writeb(&_hdmi, HDMI_PHY_HPD | HDMI_PHY_RX_SENSE0 | HDMI_PHY_RX_SENSE1 |
							HDMI_PHY_RX_SENSE2 | HDMI_PHY_RX_SENSE3, HDMI_PHY_POL0);
	hdmi_writeb(&_hdmi, 0xFF, HDMI_IH_PHY_STAT0);

	dw_hdmi_audio_regen(&_hdmi, 74250000);
	return 0;
}

/**
 * @brief dw_hdmi_phy_reset -- pulse MC_PHYRSTZ (active low). On the 8M
 * Plus this is the Samsung PHY's core reset, so it has to happen before the
 * PHY PLL is programmed, never after (it would drop the lock)
 */
void dw_hdmi_phy_reset() {
	hdmi_writeb(&_hdmi, 0, HDMI_MC_PHYRSTZ);
	hdmi_writeb(&_hdmi, HDMI_MC_PHYRSTZ_PHYRSTZ, HDMI_MC_PHYRSTZ);
	HDMI_DBG("[dw-hdmi]: PHY core out of reset, MC_PHYRSTZ %x \r\n",
				 hdmi_readb(&_hdmi, HDMI_MC_PHYRSTZ));
}

/*
 * frame composer input timing: what the PVI delivers. Delays are counted
 * from the end of active video to the sync edge.
 */
static void dw_hdmi_frame_composer(dw_hdmi* hdmi, const hdmi_video_mode* m, bool hdmi_mode) {
	uint8_t inv = HDMI_FC_INVIDCONF_HDCP_KEEPOUT_INACTIVE | HDMI_FC_INVIDCONF_DE_IN_POLARITY_ACTIVE_HIGH |
				  HDMI_FC_INVIDCONF_R_V_BLANK_IN_OSC_ACTIVE_LOW | HDMI_FC_INVIDCONF_IN_I_P_PROGRESSIVE;
	inv |= m->vsync_pos ? HDMI_FC_INVIDCONF_VSYNC_IN_POLARITY_ACTIVE_HIGH
						: HDMI_FC_INVIDCONF_VSYNC_IN_POLARITY_ACTIVE_LOW;
	inv |= m->hsync_pos ? HDMI_FC_INVIDCONF_HSYNC_IN_POLARITY_ACTIVE_HIGH
						: HDMI_FC_INVIDCONF_HSYNC_IN_POLARITY_ACTIVE_LOW;
	inv |= hdmi_mode ? HDMI_FC_INVIDCONF_DVI_MODEZ_HDMI_MODE : HDMI_FC_INVIDCONF_DVI_MODEZ_DVI_MODE;
	hdmi_writeb(hdmi, inv, HDMI_FC_INVIDCONF);

	uint32_t hblank = m->htotal - m->hactive;
	uint32_t hdelay = m->hsync_start - m->hactive;
	uint32_t hwidth = m->hsync_end - m->hsync_start;
	uint32_t vblank = m->vtotal - m->vactive;
	uint32_t vdelay = m->vsync_start - m->vactive;
	uint32_t vwidth = m->vsync_end - m->vsync_start;

	hdmi_writeb(hdmi, (uint8_t)(m->hactive >> 8), HDMI_FC_INHACTV1);
	hdmi_writeb(hdmi, (uint8_t)m->hactive, HDMI_FC_INHACTV0);
	hdmi_writeb(hdmi, (uint8_t)(m->vactive >> 8), HDMI_FC_INVACTV1);
	hdmi_writeb(hdmi, (uint8_t)m->vactive, HDMI_FC_INVACTV0);
	hdmi_writeb(hdmi, (uint8_t)(hblank >> 8), HDMI_FC_INHBLANK1);
	hdmi_writeb(hdmi, (uint8_t)hblank, HDMI_FC_INHBLANK0);
	hdmi_writeb(hdmi, (uint8_t)vblank, HDMI_FC_INVBLANK);
	hdmi_writeb(hdmi, (uint8_t)(hdelay >> 8), HDMI_FC_HSYNCINDELAY1);
	hdmi_writeb(hdmi, (uint8_t)hdelay, HDMI_FC_HSYNCINDELAY0);
	hdmi_writeb(hdmi, (uint8_t)vdelay, HDMI_FC_VSYNCINDELAY);
	hdmi_writeb(hdmi, (uint8_t)(hwidth >> 8), HDMI_FC_HSYNCINWIDTH1);
	hdmi_writeb(hdmi, (uint8_t)hwidth, HDMI_FC_HSYNCINWIDTH0);
	hdmi_writeb(hdmi, (uint8_t)vwidth, HDMI_FC_VSYNCINWIDTH);
}

/*
 * dw_hdmi_video_path -- control period lengths, preambles, then the pixel
 * and TMDS clocks on; the colour space converter is not in the path
 */
static void dw_hdmi_video_path(dw_hdmi* hdmi) {
	/* minimum control period between data islands, in pixel clocks */
	hdmi_writeb(hdmi, 12, HDMI_FC_CTRLDUR);
	hdmi_writeb(hdmi, 32, HDMI_FC_EXCTRLDUR);
	hdmi_writeb(hdmi, 1, HDMI_FC_EXCTRLSPAC);

	/* preamble fill for the three TMDS channels */
	hdmi_writeb(hdmi, 0x0B, HDMI_FC_CH0PREAM);
	hdmi_writeb(hdmi, 0x16, HDMI_FC_CH1PREAM);
	hdmi_writeb(hdmi, 0x21, HDMI_FC_CH2PREAM);

	/* pixel clock first, then the TMDS clock; HDCP, CSC, audio and the
	 * pixel repeater stay gated */
	mc_clkdis |= HDMI_MC_CLKDIS_HDCPCLK_DISABLE | HDMI_MC_CLKDIS_CSCCLK_DISABLE |
				 HDMI_MC_CLKDIS_AUDCLK_DISABLE | HDMI_MC_CLKDIS_PREPCLK_DISABLE |
				 HDMI_MC_CLKDIS_TMDSCLK_DISABLE;
	mc_clkdis &= ~HDMI_MC_CLKDIS_PIXELCLK_DISABLE;
	hdmi_writeb(hdmi, mc_clkdis, HDMI_MC_CLKDIS);
	mc_clkdis &= ~HDMI_MC_CLKDIS_TMDSCLK_DISABLE;
	hdmi_writeb(hdmi, mc_clkdis, HDMI_MC_CLKDIS);

	hdmi_writeb(hdmi, HDMI_MC_FLOWCTRL_FEED_THROUGH_OFF_CSC_BYPASS, HDMI_MC_FLOWCTRL);
}

/*
 * dw_hdmi_avi_infoframe -- AVI InfoFrame for RGB 4:4:4, full range. The
 * controller assembles the packet itself from these fields; their bit
 * positions differ from the InfoFrame bytes in a few places (byte 1:
 * colour space in bits 1:0, scan info in 5:4, active format present in 6;
 * byte 5: content type in 1:0, YCC range in 3:2).
 */
static void dw_hdmi_avi_infoframe(dw_hdmi* hdmi, const hdmi_video_mode* m) {
	const uint8_t colorspace_rgb = 0;
	const uint8_t active_aspect_as_picture = 8;
	const uint8_t quant_full = 2;
	uint8_t picture_aspect = m->picture_aspect;

	hdmi_writeb(hdmi, colorspace_rgb | HDMI_FC_AVICONF0_ACTIVE_FMT_INFO_PRESENT, HDMI_FC_AVICONF0);
	/* no colorimetry (RGB), picture aspect, active area = whole picture */
	hdmi_writeb(hdmi, (uint8_t)((picture_aspect << 4) | active_aspect_as_picture), HDMI_FC_AVICONF1);
	/* RGB quantisation range: full (0..255), what the framebuffer holds */
	hdmi_writeb(hdmi, (uint8_t)(quant_full << 2), HDMI_FC_AVICONF2);
	hdmi_writeb(hdmi, m->vic & 0x7F, HDMI_FC_AVIVID);
	/* incoming pixels sent once, no output repetition */
	hdmi_writeb(hdmi, (uint8_t)(1 << HDMI_FC_PRCONF_INCOMING_PR_FACTOR_OFFSET), HDMI_FC_PRCONF);
	hdmi_writeb(hdmi, 0, HDMI_FC_AVICONF3);

	/* no bars */
	static const uint32_t bars[] = {
		HDMI_FC_AVIETB0, HDMI_FC_AVIETB1, HDMI_FC_AVISBB0, HDMI_FC_AVISBB1,
		HDMI_FC_AVIELB0, HDMI_FC_AVIELB1, HDMI_FC_AVISRB0, HDMI_FC_AVISRB1,
	};
	for (unsigned i = 0; i < sizeof(bars) / sizeof(bars[0]); i++)
		hdmi_writeb(hdmi, 0, bars[i]);
}

/*
 * dw_hdmi_packetizer_bypass -- 8 bit per component needs no packing: the
 * packetizer passes pixels straight through and no deep colour GCP is sent
 */
static void dw_hdmi_packetizer_bypass(dw_hdmi* hdmi) {
	const uint8_t depth_24bpp = 4;
	hdmi_writeb(hdmi, (uint8_t)((depth_24bpp << HDMI_VP_PR_CD_COLOR_DEPTH_OFFSET) &
								HDMI_VP_PR_CD_COLOR_DEPTH_MASK), DW_HDMI_VP_PR_CD);

	/* sinks without deep colour must not get GCPs with a colour depth */
	hdmi_modb(hdmi, 0, HDMI_FC_DATAUTO3_GCP_AUTO, HDMI_FC_DATAUTO3);

	hdmi_modb(hdmi, HDMI_VP_STUFF_PR_STUFFING_STUFFING_MODE, HDMI_VP_STUFF_PR_STUFFING_MASK,
			  DW_HDMI_VP_STUFF);
	hdmi_modb(hdmi, HDMI_VP_CONF_PR_EN_DISABLE | HDMI_VP_CONF_BYPASS_SELECT_VID_PACKETIZER,
			  HDMI_VP_CONF_PR_EN_MASK | HDMI_VP_CONF_BYPASS_SELECT_MASK, DW_HDMI_VP_CONF);
	hdmi_modb(hdmi, 1 << HDMI_VP_STUFF_IDEFAULT_PHASE_OFFSET, HDMI_VP_STUFF_IDEFAULT_PHASE_MASK,
			  DW_HDMI_VP_STUFF);
	hdmi_writeb(hdmi, HDMI_VP_REMAP_YCC422_16bit, DW_HDMI_VP_REMAP);
	hdmi_modb(hdmi, HDMI_VP_CONF_BYPASS_EN_ENABLE | HDMI_VP_CONF_PP_EN_DISABLE | HDMI_VP_CONF_YCC422_EN_DISABLE,
			  HDMI_VP_CONF_BYPASS_EN_MASK | HDMI_VP_CONF_PP_EN_ENMASK | HDMI_VP_CONF_YCC422_EN_MASK,
			  DW_HDMI_VP_CONF);
	hdmi_modb(hdmi, HDMI_VP_STUFF_PP_STUFFING_STUFFING_MODE | HDMI_VP_STUFF_YCC422_STUFFING_STUFFING_MODE,
			  HDMI_VP_STUFF_PP_STUFFING_MASK | HDMI_VP_STUFF_YCC422_STUFFING_MASK, DW_HDMI_VP_STUFF);
	hdmi_modb(hdmi, HDMI_VP_CONF_OUTPUT_SELECTOR_BYPASS, HDMI_VP_CONF_OUTPUT_SELECTOR_MASK,
			  DW_HDMI_VP_CONF);
}

/*
 * dw_hdmi_csc_identity -- the converter is bypassed (MC_FLOWCTRL), but it
 * gets 24 bpp and a unit matrix so the state is defined
 */
static void dw_hdmi_csc_identity(dw_hdmi* hdmi) {
	hdmi_writeb(hdmi, HDMI_CSC_CFG_INTMODE_DISABLE, HDMI_CSC_CFG);
	hdmi_modb(hdmi, HDMI_CSC_SCALE_CSC_COLORDE_PTH_24BPP, HDMI_CSC_SCALE_CSC_COLORDE_PTH_MASK,
			  HDMI_CSC_SCALE);

	/* 4 coefficients per output row, each MSB then LSB; 0x2000 is 1.0 */
	static const uint32_t row_msb[3] = {HDMI_CSC_COEF_A1_MSB, HDMI_CSC_COEF_B1_MSB, HDMI_CSC_COEF_C1_MSB};
	static const uint32_t row_lsb[3] = {HDMI_CSC_COEF_A1_LSB, HDMI_CSC_COEF_B1_LSB, HDMI_CSC_COEF_C1_LSB};
	for (unsigned row = 0; row < 3; row++) {
		for (unsigned col = 0; col < 4; col++) {
			uint16_t c = (col == row) ? 0x2000 : 0;
			hdmi_writeb(hdmi, (uint8_t)c, row_lsb[row] + col * 2);
			hdmi_writeb(hdmi, (uint8_t)(c >> 8), row_msb[row] + col * 2);
		}
	}
	hdmi_modb(hdmi, 1, HDMI_CSC_SCALE_CSCSCALE_MASK, HDMI_CSC_SCALE);
}

/*
 * dw_hdmi_video_sampler -- input is RGB 8:8:8 on a 24 bit bus with DE from
 * the PVI; blanking carries zeros
 */
static void dw_hdmi_video_sampler(dw_hdmi* hdmi) {
	const uint8_t map_rgb888 = 0x01;
	hdmi_writeb(hdmi, HDMI_TX_INVID0_INTERNAL_DE_GENERATOR_DISABLE |
						  ((map_rgb888 << HDMI_TX_INVID0_VIDEO_MAPPING_OFFSET) &
						   HDMI_TX_INVID0_VIDEO_MAPPING_MASK), HDMI_TX_INVID0);
	hdmi_writeb(hdmi, HDMI_TX_INSTUFFING_BDBDATA_STUFFING_ENABLE |
						  HDMI_TX_INSTUFFING_RCRDATA_STUFFING_ENABLE |
						  HDMI_TX_INSTUFFING_GYDATA_STUFFING_ENABLE, HDMI_TX_INSTUFFING);
	hdmi_writeb(hdmi, 0, HDMI_TX_GYDATA0);
	hdmi_writeb(hdmi, 0, HDMI_TX_GYDATA1);
	hdmi_writeb(hdmi, 0, HDMI_TX_RCRDATA0);
	hdmi_writeb(hdmi, 0, HDMI_TX_RCRDATA1);
	hdmi_writeb(hdmi, 0, HDMI_TX_BCBDATA0);
	hdmi_writeb(hdmi, 0, HDMI_TX_BCBDATA1);
}

/* HDCP block: no encryption, but it sits in the path and must know DE */
static void dw_hdmi_hdcp_off(dw_hdmi* hdmi) {
	hdmi_modb(hdmi, HDMI_A_HDCPCFG0_RXDETECT_DISABLE, HDMI_A_HDCPCFG0_RXDETECT_MASK, HDMI_A_HDCPCFG0);
	hdmi_modb(hdmi, HDMI_A_VIDPOLCFG_DATAENPOL_ACTIVE_HIGH, HDMI_A_VIDPOLCFG_DATAENPOL_MASK,
			  HDMI_A_VIDPOLCFG);
	hdmi_modb(hdmi, HDMI_A_HDCPCFG1_ENCRYPTIONDISABLE_DISABLE, HDMI_A_HDCPCFG1_ENCRYPTIONDISABLE_MASK,
			  HDMI_A_HDCPCFG1);
}

/**
 * @brief dw_hdmi_setup -- program the TX for one mode. The PHY must already
 * be locked at m->pixclk and LCDIF3/PVI running, so the controller sees a
 * live pixel clock when its clocks are ungated.
 * @param hdmi_mode -- true: HDMI with an AVI InfoFrame, false: plain DVI
 */
void dw_hdmi_setup(const hdmi_video_mode* m, bool hdmi_mode) {
	dw_hdmi* hdmi = &_hdmi;

	/* no overflow interrupts while the frame composer is reprogrammed */
	hdmi_writeb(hdmi, HDMI_IH_MUTE_FC_STAT2_OVERFLOW_MASK, HDMI_IH_MUTE_FC_STAT2);

	dw_hdmi_frame_composer(hdmi, m, hdmi_mode);
	dw_hdmi_video_path(hdmi);
	if (hdmi_mode)
		dw_hdmi_avi_infoframe(hdmi, m);
	dw_hdmi_packetizer_bypass(hdmi);
	dw_hdmi_csc_identity(hdmi);
	dw_hdmi_video_sampler(hdmi);
	dw_hdmi_hdcp_off(hdmi);

	/*
	 * The frame composer can drop a register write while it is busy with
	 * the previous one. Workaround from the controller errata: TMDS
	 * software reset, then rewrite one FC register (once for v2.13a).
	 */
	hdmi_writeb(hdmi, (uint8_t)~HDMI_MC_SWRSTZ_TMDSSWRST_REQ, HDMI_MC_SWRSTZ);
	hdmi_writeb(hdmi, hdmi_readb(hdmi, HDMI_FC_INVIDCONF), HDMI_FC_INVIDCONF);

	HDMI_DBG("[dw-hdmi]: %s mode %s, VIC %d, FC_INVIDCONF %x MC_CLKDIS %x \r\n",
				 hdmi_mode ? "HDMI" : "DVI", m->name, m->vic,
				 hdmi_readb(hdmi, HDMI_FC_INVIDCONF), hdmi_readb(hdmi, HDMI_MC_CLKDIS));
}

/**
 * @brief dw_hdmi_hpd -- hot plug detect as the TX sees it (needs the
 * HDMI_HPD pad muxed to HDMIMIX)
 */
bool dw_hdmi_hpd() {
	return (hdmi_readb(&_hdmi, HDMI_PHY_STAT0) & HDMI_PHY_HPD) != 0;
}

/**
 * @brief dw_hdmi_dump -- link state for the boot log
 */
void dw_hdmi_dump() {
	uint8_t stat = hdmi_readb(&_hdmi, HDMI_PHY_STAT0);
	HDMI_DBG("[dw-hdmi]: PHY_STAT0 %x (hpd %d rx_sense %x) IH_FC_STAT0..2 %x %x %x IH_PHY_STAT0 %x \r\n",
				 stat, (stat & HDMI_PHY_HPD) ? 1 : 0, (stat >> 4) & 0xF,
				 hdmi_readb(&_hdmi, HDMI_IH_FC_STAT0), hdmi_readb(&_hdmi, HDMI_IH_FC_STAT1),
				 hdmi_readb(&_hdmi, HDMI_IH_FC_STAT2), hdmi_readb(&_hdmi, HDMI_IH_PHY_STAT0));
}

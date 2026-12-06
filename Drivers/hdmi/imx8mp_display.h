/**
* @file imx8mp_display.h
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

#ifndef __IMX8MP_DISPLAY_H__
#define __IMX8MP_DISPLAY_H__

#include <stdint.h>
#include "edid/edid.h"

/*
 * The i.MX8M Plus HDMI pipeline, all inside HDMIMIX:
 *
 *   DRAM --AXI--> LCDIF3 (0x32FC6000) --parallel RGB--> PVI (0x32FC4000)
 *        --> DesignWare HDMI TX (0x32FD8000) --TMDS--> Samsung PHY
 *
 * One clock runs the whole chain: the Samsung PHY PLL output is the pixel
 * clock of LCDIF3 ("pix"), of PVI, and of the TX ("pix"). So the PHY must
 * be locked at the mode's pixel clock before LCDIF3 starts fetching.
 */

/* LCDIF3 + PVI (imx8mp_lcdif.cpp) */
extern int imx8mp_lcdif_map();
extern void imx8mp_lcdif_setup(const hdmi_video_mode* m, uint64_t fb_phys, uint32_t pitch);
extern void imx8mp_lcdif_enable();
extern void imx8mp_pvi_enable(const hdmi_video_mode* m);
extern void imx8mp_lcdif_dump();

/* DesignWare HDMI TX (synopsys/dw_hdmi.cpp) */
extern int dw_hdmi_probe(uint64_t base);
extern void dw_hdmi_phy_reset();
extern void dw_hdmi_setup(const hdmi_video_mode* m, bool hdmi_mode);
extern bool dw_hdmi_hpd();
extern void dw_hdmi_dump();

/* Samsung HDMI PHY (imx8mp-samsung-phy.cpp) */
extern int fsl_samsung_hdmi_phy_init();
extern int samsung_phy_set_rate(uint32_t pixclk);
extern uint32_t samsung_phy_rate();
extern uint32_t samsung_phy_round_rate(uint32_t pixclk);

/* EDID over DDC: on Verdin the DDC pads go to the SoC's I2C5
 * (edid/ddc_imx8mp.cpp); buf holds EDID_MAX_BLOCKS blocks */
extern int imx8mp_ddc_read_edid(uint8_t* buf);

#endif

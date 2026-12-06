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

#include <aurora.h>
#include <Drivers/uart.h>
#include "xhci.h"
#include <bordoisila_io.h>

/*
 * Synopsys DWC3 core, host mode only.
 *
 * The DWC3 is a dual role controller whose host side is a standard xHCI:
 * once the core is reset and its port capability direction is host, the
 * xHCI registers at the bottom of the block take over (xhci_hcd.cpp).
 *
 * Reset: core and PHY soft reset through GCTL / GUSB2PHYCFG /
 * GUSB3PIPECTL, the way boot loaders hand the controller over clean (the
 * Pi 5 bootloader or U-Boot may have used it for USB boot). Quirks come
 * from the board (its device tree's snps,* properties): RP1's two hosts
 * want dis_rxdet_inp3 and parkmode-disable-{ss,hs,fsls}, the i.MX8M Plus
 * parkmode-disable-ss and gfladj-refclk-lpm-sel. PHY suspend stays off.
 *
 * With the rate of the "ref" clock known, the reference clock period
 * (GUCTL.REFCLKPER) and the frame length adjustment that derives the
 * 125 us microframe from it (GFLADJ) are programmed as the DWC3 databook
 * describes: REFCLK_FLADJ = 125000 * (1e9 / (rate * period) - 1) in units
 * of 8 ppm, 240MHZDECR = 480 MHz / rate split into its upper bits and the
 * PLS1 bit.
 */

static inline uint32_t rd(volatile uint8_t* base, uint32_t off) {
	return bordoisila_rd32(base, off);
}

static inline void wr(volatile uint8_t* base, uint32_t off, uint32_t v) {
	bordoisila_wr32(base, off, v);
}

/**
 * @brief dwc3_core_init -- reset the core and put it in host mode
 * @param base -- controller base (Device memory)
 * @param index -- controller number, for messages
 * @return USB_OK, or USB_ENODEV if no DWC3 answers
 */
int dwc3_core_init(volatile uint8_t* base, int index, const dwc3_config_t* cfg) {
	uint32_t quirks = cfg ? cfg->quirks : 0;
	uint32_t id = rd(base, DWC3_GSNPSID);
	uint32_t product = id >> 16;
	if (product != DWC3_ID_USB3 && product != DWC3_ID_USB31 && product != DWC3_ID_USB32) {
		UARTDebugOut("[dwc3]: host %d: no DWC3 core (GSNPSID %x) \r\n", index, id);
		return USB_ENODEV;
	}
	UARTDebugOut("[dwc3]: host %d: DWC3 core id %x \r\n", index, id);

	/* core and both PHYs in reset, then out again */
	wr(base, DWC3_GCTL, rd(base, DWC3_GCTL) | GCTL_CORESOFTRESET);
	wr(base, DWC3_GUSB3PIPECTL0, rd(base, DWC3_GUSB3PIPECTL0) | GUSB3PIPECTL_PHYSOFTRST);
	wr(base, DWC3_GUSB2PHYCFG0, rd(base, DWC3_GUSB2PHYCFG0) | GUSB2PHYCFG_PHYSOFTRST);
	dwc2_delay_ms(100);
	wr(base, DWC3_GUSB3PIPECTL0, rd(base, DWC3_GUSB3PIPECTL0) & ~GUSB3PIPECTL_PHYSOFTRST);
	wr(base, DWC3_GUSB2PHYCFG0, rd(base, DWC3_GUSB2PHYCFG0) & ~GUSB2PHYCFG_PHYSOFTRST);
	dwc2_delay_ms(100);
	wr(base, DWC3_GCTL, rd(base, DWC3_GCTL) & ~GCTL_CORESOFTRESET);

	/* PHYs never suspend; the board's quirks */
	uint32_t pipe = rd(base, DWC3_GUSB3PIPECTL0);
	pipe &= ~GUSB3PIPECTL_SUSPHY;
	if (quirks & DWC3_QUIRK_DIS_RXDET_INP3)
		pipe |= GUSB3PIPECTL_DISRXDETINP3;
	wr(base, DWC3_GUSB3PIPECTL0, pipe);
	wr(base, DWC3_GUSB2PHYCFG0, rd(base, DWC3_GUSB2PHYCFG0) & ~GUSB2PHYCFG_SUSPHY);
	uint32_t park = 0;
	if (quirks & DWC3_QUIRK_PARKMODE_SS)
		park |= GUCTL1_PARKMODE_DISABLE_SS;
	if (quirks & DWC3_QUIRK_PARKMODE_HS)
		park |= GUCTL1_PARKMODE_DISABLE_HS;
	if (quirks & DWC3_QUIRK_PARKMODE_FSLS)
		park |= GUCTL1_PARKMODE_DISABLE_FSLS;
	if (park)
		wr(base, DWC3_GUCTL1, rd(base, DWC3_GUCTL1) | park);

	if (cfg && cfg->ref_clk_hz) {
		uint32_t rate = cfg->ref_clk_hz;
		uint32_t period = 1000000000u / rate;
		uint32_t guctl = rd(base, DWC3_GUCTL);
		guctl = (guctl & ~GUCTL_REFCLKPER_MASK) | (period << GUCTL_REFCLKPER_SHIFT);
		wr(base, DWC3_GUCTL, guctl);

		uint32_t fladj = (uint32_t)(125000ull * 1000000000ull / ((uint64_t)rate * period)) - 125000u;
		uint32_t decr = 480000000u / rate;
		uint32_t gfladj = rd(base, DWC3_GFLADJ);
		gfladj &= ~(GFLADJ_REFCLK_FLADJ_MASK | GFLADJ_240MHZDECR_MASK | GFLADJ_240MHZDECR_PLS1);
		gfladj |= ((fladj << GFLADJ_REFCLK_FLADJ_SHIFT) & GFLADJ_REFCLK_FLADJ_MASK) |
				  (((decr >> 1) << GFLADJ_240MHZDECR_SHIFT) & GFLADJ_240MHZDECR_MASK) |
				  ((decr & 1) ? GFLADJ_240MHZDECR_PLS1 : 0);
		if (quirks & DWC3_QUIRK_GFLADJ_LPM_SEL)
			gfladj |= GFLADJ_REFCLK_LPM_SEL;
		wr(base, DWC3_GFLADJ, gfladj);
		UARTDebugOut("[dwc3]: host %d: ref clock %d Hz, period %d ns, GFLADJ %x \r\n", index,
					 rate, period, gfladj);
	}

	/* host role; IN transfers retried by the core without software
	 * (host mode only) */
	if (quirks & DWC3_QUIRK_HOST_IN_RETRY)
		wr(base, DWC3_GUCTL, rd(base, DWC3_GUCTL) | GUCTL_HSTINAUTORETRY);
	uint32_t gctl = rd(base, DWC3_GCTL);
	gctl = (gctl & ~GCTL_PRTCAPDIR_MASK) | GCTL_PRTCAPDIR_HOST;
	wr(base, DWC3_GCTL, gctl);
	dwc2_delay_ms(10);
	return USB_OK;
}

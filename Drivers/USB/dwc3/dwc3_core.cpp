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
 * Pi 5 bootloader may have used it for USB boot). Quirks: the ones the
 * Raspberry Pi device tree sets on RP1's two hosts (snps,dis_rxdet_inp3,
 * snps,parkmode-disable-{ss,hs,fsls}); PHY suspend stays off.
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
int dwc3_core_init(volatile uint8_t* base, int index) {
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

	/* PHYs never suspend; RP1 quirks from the device tree */
	uint32_t pipe = rd(base, DWC3_GUSB3PIPECTL0);
	pipe &= ~GUSB3PIPECTL_SUSPHY;
	pipe |= GUSB3PIPECTL_DISRXDETINP3;
	wr(base, DWC3_GUSB3PIPECTL0, pipe);
	wr(base, DWC3_GUSB2PHYCFG0, rd(base, DWC3_GUSB2PHYCFG0) & ~GUSB2PHYCFG_SUSPHY);
	wr(base, DWC3_GUCTL1, rd(base, DWC3_GUCTL1) | GUCTL1_PARKMODE_DISABLE_SS |
							  GUCTL1_PARKMODE_DISABLE_HS | GUCTL1_PARKMODE_DISABLE_FSLS);

	/* host role */
	uint32_t gctl = rd(base, DWC3_GCTL);
	gctl = (gctl & ~GCTL_PRTCAPDIR_MASK) | GCTL_PRTCAPDIR_HOST;
	wr(base, DWC3_GCTL, gctl);
	dwc2_delay_ms(10);
	return USB_OK;
}

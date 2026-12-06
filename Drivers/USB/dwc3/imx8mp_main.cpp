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
#include <aucon.h>
#include <Mm/vmmngr.h>
#include <bordoisila_io.h>
#include "xhci.h"
#include "../dwc2-otg/usb_hid.h"
#include "../dwc2-otg/usb_midi.h"

/*
 * USB host on the Toradex Verdin iMX8M Plus (Dahlia carrier).
 *
 * The i.MX8M Plus has two Synopsys DWC3 controllers in HSIOMIX, each with
 * an NXP glue block and a Synopsys USB 3 PHY:
 *   USB_1  DWC3 0x38100000, glue 0x381F0000, PHY 0x381F0040: the Verdin's
 *          USB-C, dual role and peripheral by default (left alone here)
 *   USB_2  DWC3 0x38200000, glue 0x382F0000, PHY 0x382F0040: host only,
 *          on the Dahlia wired to a Microchip USB5744 (USB 3) / USB2744
 *          (USB 2) hub, which serves every USB-A port of the carrier
 *
 * The kernel powers HSIOMIX, the HSIO USB domain and the PHY domains and
 * runs the HSIO AXI, USB root, DWC3 reference and PHY reference clocks at
 * boot (Board/imx8mp/imx8mp_board.c). This file does what the device tree
 * describes around the controller (pads, VBUS and hub supply, glue, PHY),
 * then the DWC3 core comes up in host mode and its xHCI is the same polled
 * host and class drivers as on the Raspberry Pi 5 (xhci_*.cpp).
 *
 * DMA: the controllers reach only the first 4 GiB (imx8mp.dtsi
 * dma-ranges 0x40000000 + 3 GiB), so everything they touch is allocated
 * below that (xhci_dma_limit); addresses are physical as is.
 */

#define USB2_DWC3_PHYS	0x38200000ULL
#define USB2_DWC3_PAGES 16
#define USB2_GLUE_PHYS	0x382F0000ULL /* glue at +0x00, PHY at +0x40, same page */
#define USB_PHY_OFFSET	0x40

/* glue (dwc3 wrapper) registers */
#define USB_CTRL0			   0x00
#define USB_CTRL0_PORTPWR_EN   (1u << 12) /* the glue switches VBUS (port power control) */
#define USB_CTRL0_USB3_FIXED   (1u << 22) /* USB 3 port permanently attached */
#define USB_CTRL0_USB2_FIXED   (1u << 23) /* USB 2 port permanently attached */
#define USB_CTRL1			   0x04
#define USB_CTRL1_OC_POLARITY  (1u << 16) /* over-current active low */
#define USB_CTRL1_PWR_POLARITY (1u << 17) /* port power active low */

/* USB PHY registers */
#define PHY_CTRL0				 0x00
#define PHY_CTRL0_REF_SSP_EN	 (1u << 2)
#define PHY_CTRL0_FSEL_MASK		 (0x3Fu << 5)
#define PHY_CTRL0_FSEL_24M		 (0x2Au << 5)
#define PHY_CTRL1				 0x04
#define PHY_CTRL1_RESET			 (1u << 0)
#define PHY_CTRL1_ATERESET		 (1u << 3)
#define PHY_CTRL1_VDATSRCENB0	 (1u << 19)
#define PHY_CTRL1_VDATDETENB0	 (1u << 20)
#define PHY_CTRL2				 0x08
#define PHY_CTRL2_TXENABLEN0	 (1u << 8)
#define PHY_CTRL2_OTG_DISABLE	 (1u << 9)
#define PHY_CTRL6				 0x18
#define PHY_CTRL6_ALT_CLK_SEL	 (1u << 0)
#define PHY_CTRL6_ALT_CLK_EN	 (1u << 1)
#define PHY_CTRL6_RXTERM_OVERRIDE_SEL (1u << 29)

/* pads and GPIOs (imx8mp-verdin.dtsi): USB_2_EN = GPIO1_IO14 (SODIMM 185,
 * VBUS of USB_2), CTRL_SLEEP_MOCI# = GPIO4_IO29 (SODIMM 256, carrier
 * peripheral supply; on the Dahlia also the hub's HUB_PWR_EN) */
#define IOMUXC_PHYS			0x30330000ULL
#define MUX_GPIO1_IO14		0x04C
#define PAD_GPIO1_IO14		0x2AC
#define MUX_SAI3_RXC		0x1BC
#define PAD_SAI3_RXC		0x41C
#define GPIO1_PHYS			0x30200000ULL
#define GPIO4_PHYS			0x30230000ULL
#define GPIO_DR				0x00
#define GPIO_GDIR			0x04
#define USB2_EN_BIT			14
#define SLEEP_MOCI_BIT		29

/* the hub's supply: how long it takes to come out of reset and attach */
#define HUB_POWER_UP_MS		300

static xhci_hc_t usb2_host;

static inline uint32_t rd(uint64_t base, uint32_t off) {
	return _bordoisila_readl(base + off);
}

static inline void wr(uint64_t base, uint32_t off, uint32_t v) {
	_bordoisila_writel(v, base + off);
}

/*
 * gpio_drive_high -- an output that reads 1; the level is set before the
 * direction so the pin never glitches low
 * @return true when it was not driven high before
 */
static bool gpio_drive_high(uint64_t gpio, uint32_t bit) {
	bool was_high = (rd(gpio, GPIO_GDIR) & (1u << bit)) && (rd(gpio, GPIO_DR) & (1u << bit));
	wr(gpio, GPIO_DR, rd(gpio, GPIO_DR) | (1u << bit));
	wr(gpio, GPIO_GDIR, rd(gpio, GPIO_GDIR) | (1u << bit));
	return !was_high;
}

/*
 * usb2_supplies -- VBUS for USB_2 and the carrier supply that powers the
 * Dahlia's hub (the device tree keeps both on)
 */
static void usb2_supplies() {
	uint64_t iomuxc = (uint64_t)AuMapMMIO(IOMUXC_PHYS, 1);
	uint64_t gpio1 = (uint64_t)AuMapMMIO(GPIO1_PHYS, 1);
	uint64_t gpio4 = (uint64_t)AuMapMMIO(GPIO4_PHYS, 1);
	if (!iomuxc || !gpio1 || !gpio4)
		return;
	wr(iomuxc, MUX_GPIO1_IO14, 0);	  /* ALT0: GPIO1_IO14 */
	wr(iomuxc, PAD_GPIO1_IO14, 0x106);
	wr(iomuxc, MUX_SAI3_RXC, 5);	  /* ALT5: GPIO4_IO29 */
	wr(iomuxc, PAD_SAI3_RXC, 0x1C4);
	bool vbus_new = gpio_drive_high(gpio1, USB2_EN_BIT);
	bool hub_new = gpio_drive_high(gpio4, SLEEP_MOCI_BIT);
	if (vbus_new || hub_new) {
		UARTDebugOut("[dwc3]: USB_2 VBUS %s, hub supply %s \r\n", vbus_new ? "switched on" : "on",
					 hub_new ? "switched on" : "on");
		dwc2_delay_ms(HUB_POWER_UP_MS);
	}
}

/*
 * usb2_glue -- the Dahlia's hub is soldered on (fsl,permanently-attached)
 * and its VBUS is a GPIO switched supply, not the glue's port power
 * control (fsl,disable-port-power-control); no over-current input
 */
static void usb2_glue(uint64_t glue) {
	uint32_t c0 = rd(glue, USB_CTRL0);
	c0 |= USB_CTRL0_USB2_FIXED | USB_CTRL0_USB3_FIXED;
	c0 &= ~USB_CTRL0_PORTPWR_EN;
	wr(glue, USB_CTRL0, c0);
	uint32_t c1 = rd(glue, USB_CTRL1);
	c1 &= ~(USB_CTRL1_OC_POLARITY | USB_CTRL1_PWR_POLARITY);
	wr(glue, USB_CTRL1, c1);
}

/*
 * usb_phy_init -- the 8M Plus USB PHY on its 24 MHz reference: frequency
 * select, internal MPLL (no alternate clock), held in reset while the
 * SuperSpeed reference and the transmitter are enabled and the charger
 * detection is switched off, then released (10 us later). Rx termination
 * goes back to the PHY's own control.
 */
static void usb_phy_init(uint64_t phy) {
	wr(phy, PHY_CTRL0, (rd(phy, PHY_CTRL0) & ~PHY_CTRL0_FSEL_MASK) | PHY_CTRL0_FSEL_24M);
	wr(phy, PHY_CTRL6, rd(phy, PHY_CTRL6) & ~(PHY_CTRL6_ALT_CLK_SEL | PHY_CTRL6_ALT_CLK_EN));

	uint32_t c1 = rd(phy, PHY_CTRL1);
	c1 &= ~(PHY_CTRL1_VDATSRCENB0 | PHY_CTRL1_VDATDETENB0);
	c1 |= PHY_CTRL1_RESET | PHY_CTRL1_ATERESET;
	wr(phy, PHY_CTRL1, c1);
	wr(phy, PHY_CTRL0, rd(phy, PHY_CTRL0) | PHY_CTRL0_REF_SSP_EN);
	wr(phy, PHY_CTRL2, rd(phy, PHY_CTRL2) | PHY_CTRL2_TXENABLEN0 | PHY_CTRL2_OTG_DISABLE);
	dwc2_delay_us(10);
	wr(phy, PHY_CTRL1, rd(phy, PHY_CTRL1) & ~(PHY_CTRL1_RESET | PHY_CTRL1_ATERESET));

	wr(phy, PHY_CTRL6, rd(phy, PHY_CTRL6) & ~PHY_CTRL6_RXTERM_OVERRIDE_SEL);
}

/* imx8mp.dtsi usb_dwc3_1: snps,gfladj-refclk-lpm-sel-quirk and
 * snps,parkmode-disable-ss-quirk; "ref" is USB_CORE_REF at 24 MHz */
static const dwc3_config_t imx8mp_dwc3 = {
	DWC3_QUIRK_PARKMODE_SS | DWC3_QUIRK_GFLADJ_LPM_SEL | DWC3_QUIRK_HOST_IN_RETRY,
	24000000,
};

AU_EXTERN AU_EXPORT int AuDriverMain(void* drv) {
	(void)drv;
	UARTDebugOut("[dwc3]: i.MX8M Plus USB_2 (carrier hub) \r\n");

	xhci_dma_offset = 0;
	xhci_dma_limit = 0xFFFFFFFFULL;

	uint64_t glue = (uint64_t)AuMapMMIO(USB2_GLUE_PHYS, 1);
	volatile uint8_t* base = (volatile uint8_t*)AuMapMMIO(USB2_DWC3_PHYS, USB2_DWC3_PAGES);
	if (!glue || !base) {
		AuTextOut("[dwc3]: USB_2 mapping failed \r\n");
		return 1;
	}

	usb2_supplies();
	usb2_glue(glue);
	usb_phy_init(glue + USB_PHY_OFFSET);

	if (dwc3_core_init(base, 1, &imx8mp_dwc3) != USB_OK) {
		AuTextOut("[dwc3]: USB_2: no DWC3 core answering (HSIOMIX power?) \r\n");
		return 1;
	}
	if (xhci_hc_init(&usb2_host, base, 1) != USB_OK) {
		AuTextOut("[dwc3]: USB_2: xHCI initialization failed \r\n");
		return 1;
	}
	int found = xhci_enumerate(&usb2_host);
	AuTextOut("[dwc3]: USB_2: %d port(s), %d device(s) \r\n", usb2_host.max_ports, found);

	/* /dev/midi, even with no MIDI device yet: one may be plugged later */
	usb_midi_publish();
	usb_hid_start();
	return 0;
}

AU_EXTERN AU_EXPORT int AuDriverUnload(void* drv) {
	(void)drv;
	return 0;
}

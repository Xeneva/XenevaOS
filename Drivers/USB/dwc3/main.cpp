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
#include <Board/Rpi5/rpi5_pcie.h>
#include "xhci.h"
#include "../dwc2-otg/usb_hid.h"
#include "../dwc2-otg/usb_midi.h"

/*
 * Synopsys DWC3 USB host driver for the Raspberry Pi 5 (dwc3.dll), loaded
 * by the driver manager from /board.cnf.
 *
 * The Pi 5's USB ports hang off the two DWC3 cores in RP1, which the
 * kernel brought up behind PCIe (Board/Rpi5/rpi5PCIe.c). Each core is
 * reset into host mode and run as a polled xHCI; the devices on its
 * root ports are enumerated and HID keyboards and mice are handed to the
 * DWC2 driver's HID class code (usb_hid.cpp), which polls them from its
 * own thread once the scheduler runs.
 *
 * The summary goes to the kernel console (HDMI, readable with
 * build_rpi5.sh --term), the details to the serial console.
 *
 * Eyate jiman paru, kernel heap memory aru physical memory komai use
 * koribo sesta korisu, nohole memory usage besi dekhai dibo os khane
 */

static xhci_hc_t xhci_hosts[XHCI_MAX_CONTROLLERS];
/* RP1's two hosts: the quirks the Raspberry Pi device tree sets on them */
static const dwc3_config_t rp1_dwc3 = {
	DWC3_QUIRK_DIS_RXDET_INP3 | DWC3_QUIRK_PARKMODE_SS | DWC3_QUIRK_PARKMODE_HS |
		DWC3_QUIRK_PARKMODE_FSLS,
	0,
};
static const uint64_t rp1_usb_offset[XHCI_MAX_CONTROLLERS] = {RP1_USBHOST0_OFFSET,
															  RP1_USBHOST1_OFFSET};

/*
 * AuDriverMain -- driver entry
 */
AU_EXTERN AU_EXPORT int AuDriverMain(void* drv) {
	(void)drv;
	AuTextOut("[dwc3]: Synopsys DWC3 USB host (RP1) \r\n");
	if (!AuRPI5RP1Available()) {
		AuTextOut("[dwc3]: RP1 is not up, no USB \r\n");
		return 1;
	}

	/* In RPI5 --RP1 masters reach RAM through the root complex's inbound window:
	 * PCIe 0x10_00000000 + physical (bcm2712.dtsi pcie2 dma-ranges, the
	 * same offset Circle's XHCI_TO_DMA adds on the Pi 5) */
	xhci_dma_offset = BCM2712_PCIE2_DMA_PCI;

	int devices = 0;
	for (int i = 0; i < XHCI_MAX_CONTROLLERS; i++) {
		volatile uint8_t* base = (volatile uint8_t*)AuMapMMIO(RP1_PERIPH_BASE + rp1_usb_offset[i],
															  RP1_USBHOST_SIZE / PAGE_SIZE);
		if (dwc3_core_init(base, i, &rp1_dwc3) != USB_OK) {
			AuTextOut("[dwc3]: host %d: no DWC3 core answering \r\n", i);
			continue;
		}
		if (xhci_hc_init(&xhci_hosts[i], base, i) != USB_OK) {
			AuTextOut("[dwc3]: host %d: xHCI initialization failed \r\n", i);
			continue;
		}
		int found = xhci_enumerate(&xhci_hosts[i]);
		AuTextOut(
			"[dwc3]: host %d: %d port(s), %d device(s) \r\n", i, xhci_hosts[i].max_ports, found);
		devices += found;
	}

	/* Using AuTextOut here because!! sometimes I (Manas Kamal Choudhury) feel
	 * lazy to search and connect UART cable so print it on screen, haha
	 * kuno care koribole nai! aru manuhe porhi nasai no, screenot, bas
	 * graphics tuhe buji pai...heavy coder ba scientific manuhe sabo pare baru
	 * buji pai na baal keitai
	 */
	AuTextOut("[dwc3]: %d device(s) on the root ports \r\n", devices);

	/* /dev/midi, even with no MIDI device yet: one may be plugged later */
	usb_midi_publish();
	usb_hid_start();

	return 0;
}

/*
 * AuDriverUnload -- the driver stays resident
 */
AU_EXTERN AU_EXPORT int AuDriverUnload(void* drv) {
	(void)drv;
	return 0;
}

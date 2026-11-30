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
#include <Board/RPI3bp/rpi3bp.h>
#include "dwc2_hw.h"
#include "usb.h"
#include "usb_hid.h"
#include "usb_midi.h"

/*
 * Synopsys DWC2 USB host driver for the Raspberry Pi 3B/3B+, loaded by
 * the driver manager from /board.cnf.
 *
 * AuDriverMain powers the controller through the VideoCore firmware,
 * initializes it, enumerates the bus (hubs included) with polled
 * transfers and binds HID boot mice; their polling starts from a kernel
 * timer once the scheduler runs (usb_hid.cpp).
 */

/*
 * DWC2_SCREEN_DEBUG: AuDriverMain never returns. It keeps polling the hub
 * ports (late connects, enumeration retries) and the MIDI ports itself and
 * prints MIDI events on screen, so a board without a serial console can
 * be debugged on HDMI. Boot does not go on past this driver: set to 0 for
 * normal use.
 */
#define DWC2_SCREEN_DEBUG 0

/*
 * AuDriverMain -- driver entry
 */
AU_EXTERN AU_EXPORT int AuDriverMain(void* drv) {
	(void)drv;
	UARTDebugOut("[dwc2]: Synopsys DWC2 USB host \r\n");
	AuTextOut("[dwc2]: Synopsys DWC2 USB host \r\n");

	/* the USB controller sits in a firmware power domain */
	if (!AuRPISetPowerState(RPI_POWERUP_USB_HCD)) {
		UARTDebugOut("[dwc2]: firmware did not confirm USB power, continuing \r\n");
		AuTextOut("[dwc2]: firmware did not confirm USB power, continuing \r\n");
	}

	if (dwc2_hcd_init() != USB_OK) {
		UARTDebugOut("[dwc2]: controller initialization failed \r\n");
		AuTextOut("[dwc2]: controller initialization failed \r\n");
		return 1;
	}
	int ret = usb_enumerate_root();
	if (ret != USB_OK) {
		UARTDebugOut("[dwc2]: enumeration stopped (%d) \r\n", ret);
		AuTextOut("[dwc2]: enumeration stopped (%d) \r\n", ret);
	}

	usb_midi_publish();
#if DWC2_SCREEN_DEBUG
	AuTextOut("[dwc2]: screen debug: holding boot, %d MIDI port(s); plug, replug, play \r\n",
			  usb_midi_count());
	int midi_seen = usb_midi_count();
	for (;;) {
		uint64_t now = dwc2_now_us() / 1000;
		uint64_t next = usb_hub_poll(now);
		uint64_t midi_next = usb_midi_poll(now);
		if (midi_next < next)
			next = midi_next;
		if (usb_midi_count() != midi_seen) {
			midi_seen = usb_midi_count();
			AuTextOut("[dwc2]: now %d MIDI port(s) \r\n", midi_seen);
		}
		usb_midi_screen_dump();
		now = dwc2_now_us() / 1000;
		if (next > now)
			dwc2_delay_ms(next - now > 4 ? 4 : next - now);
	}
#endif
	usb_hid_start();
	UARTDebugOut("[dwc2]: ready \r\n");
	AuTextOut("[dwc2]: ready \r\n");

	return 0;
}

/*
 * AuDriverUnload -- the driver stays resident
 */
AU_EXTERN AU_EXPORT int AuDriverUnload(void* drv) {
	(void)drv;
	return 0;
}

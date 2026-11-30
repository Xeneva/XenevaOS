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
#include <string.h>
#include "../dwc2-otg/usb_hid.h"
#include "../dwc2-otg/usb_midi.h"
#include "../usb-uvc/uvc.h"
#include "../usb-msc/msc.h"
#include "../usb-audio/uac.h"
#include "xhci.h"

/*
 * Enumeration of the devices on an xHCI root hub.
 *
 * The controller assigns the address (Address Device); from there the
 * USB 2.0 chapter 9 sequence is the same as on the DWC2: device and
 * configuration descriptors, SET_CONFIGURATION, then each HID interface's
 * interrupt IN endpoint is added to the slot (Configure Endpoint) and
 * handed to the HID class driver.
 *
 * Root ports only for now: a hub needs its own slot context fields
 * (hub flag, route strings, TT info) and is reported, not used.
 *
 * Ports are watched for the whole run, as Linux's hub driver watches its
 * ports (hub_port_connect_change, hub_port_debounce): the poll thread
 * reads every root port's status, a connection that stays up for 100 ms
 * is reset and enumerated, a disconnect detaches the class drivers. A
 * camera boots its own firmware and often connects a second or more
 * after the port is powered, long after the boot scan.
 */

static const char* xhci_speed_name(uint8_t xspeed) {
	switch (xspeed) {
	case XHCI_SPEED_LOW:
		return "low";
	case XHCI_SPEED_FULL:
		return "full";
	case XHCI_SPEED_HIGH:
		return "high";
	case XHCI_SPEED_SUPER:
		return "super";
	default:
		return "unknown";
	}
}

/* configuration descriptor buffer: enumeration runs once, at boot */
static uint8_t xhci_cfg[4096];

/**
 * @brief xhci_bind_interfaces -- walk the configuration and bind HID
 * interfaces' interrupt IN endpoints
 */
static void xhci_bind_interfaces(xhci_device_t* d, uint8_t* cfg, uint16_t total) {
	usb_device_t* dev = &d->udev;
	usb_interface_desc_t* intf = NULL;
	uint16_t hid_report_len = 0;
	for (uint16_t off = 0; off + 2 <= total;) {
		uint8_t len = cfg[off];
		uint8_t type = cfg[off + 1];
		if (len < 2 || off + len > total)
			break;
		if (type == USB_DT_INTERFACE && len >= sizeof(usb_interface_desc_t)) {
			usb_interface_desc_t* i = (usb_interface_desc_t*)&cfg[off];
			intf = (i->bAlternateSetting == 0) ? i : NULL;
			hid_report_len = 0;
			if (intf) {
				UARTDebugOut("[xhci]: device %d: interface %d class %x/%x/%x \r\n", dev->address,
							 intf->bInterfaceNumber, intf->bInterfaceClass,
							 intf->bInterfaceSubClass, intf->bInterfaceProtocol);
				if (intf->bInterfaceClass == USB_CLASS_HUB) {
					UARTDebugOut("[xhci]: device %d: hubs are not supported yet \r\n",
								 dev->address);
					intf = NULL;
				}
			}
		} else if (type == USB_DT_HID && intf && len >= 9) {
			/* bNumDescriptors entries of (type, wLength) from offset 6 */
			for (uint8_t i = 0; i < cfg[off + 5] && 6 + i * 3 + 2 < len; i++) {
				if (cfg[off + 6 + i * 3] == USB_DT_REPORT)
					hid_report_len =
						(uint16_t)(cfg[off + 7 + i * 3] | (cfg[off + 8 + i * 3] << 8));
			}
		} else if (type == USB_DT_ENDPOINT && intf && len >= sizeof(usb_endpoint_desc_t)) {
			usb_endpoint_desc_t* ep = (usb_endpoint_desc_t*)&cfg[off];
			if (intf->bInterfaceClass == USB_CLASS_HID && (ep->bmAttributes & 3) == 3 &&
				(ep->bEndpointAddress & USB_DIR_IN)) {
				if (xhci_configure_endpoint(d, ep) == USB_OK)
					usb_hid_attach(dev, intf, ep, hid_report_len);
				else
					UARTDebugOut("[xhci]: device %d: endpoint %x not configured \r\n",
								 dev->address, ep->bEndpointAddress);
				intf = NULL; /* one interrupt IN endpoint per HID interface */
			} else if (intf->bInterfaceClass == USB_CLASS_AUDIO &&
					   intf->bInterfaceSubClass == USB_SUBCLASS_MIDISTREAMING &&
					   ((ep->bmAttributes & 3) == 2 || (ep->bmAttributes & 3) == 3) &&
					   (ep->bEndpointAddress & USB_DIR_IN)) {
				/* USB MIDI: the MIDIStreaming interface's bulk (or interrupt)
				 * IN endpoint, as snd_usbmidi_in_endpoint_create takes it.
				 * Root ports only, so never a split transaction here. */
				if (xhci_configure_endpoint(d, ep) == USB_OK) {
					usb_midi_attach(dev, intf, ep);
				} else {
					UARTDebugOut("[xhci]: device %d: MIDI endpoint %x not configured \r\n",
								 dev->address, ep->bEndpointAddress);
					AuTextOut("[xhci]: device %d: MIDI endpoint %x not configured \r\n",
							  (uint64_t)dev->address, (uint64_t)ep->bEndpointAddress);
				}
			}
		}
		off += len;
	}
}

/**
 * @brief xhci_enumerate_port -- address, describe and configure the
 * device on one root port
 */
static int xhci_enumerate_port(xhci_hc_t* hc, uint32_t port, xhci_device_t** out) {
	*out = NULL;
	uint8_t xspeed = 0;
	int ret = xhci_port_reset(hc, port, &xspeed);
	if (ret != USB_OK)
		return ret;
	UARTDebugOut("[xhci]: host %d port %d: %s speed device \r\n", hc->index, port,
				 xhci_speed_name(xspeed));

	xhci_device_t* d = xhci_address_device(hc, port, xspeed);
	if (!d) {
		AuTextOut("[xhci]: host %d port %d: could not address the device \r\n", hc->index,
					 port);
		return USB_EIO;
	}
	usb_device_t* dev = &d->udev;
	*out = d;

	/* first 8 bytes: EP0's real max packet size */
	uint8_t* desc = (uint8_t*)&dev->desc;
	ret = usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
						  USB_REQ_GET_DESCRIPTOR, USB_DT_DEVICE << 8, 0, desc, 8);
	if (ret < 8)
		return ret < 0 ? ret : USB_EIO;
	uint16_t mps0 = (xspeed == XHCI_SPEED_SUPER) ? (uint16_t)(1u << desc[7]) : desc[7];
	if (mps0 && xhci_set_ep0_mps(d, mps0) != USB_OK)
		return USB_EIO;

	ret = usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
						  USB_REQ_GET_DESCRIPTOR, USB_DT_DEVICE << 8, 0, desc,
						  sizeof(usb_device_desc_t));
	if (ret < (int)sizeof(usb_device_desc_t))
		return ret < 0 ? ret : USB_EIO;
	AuTextOut("[xhci]: host %d port %d: device %x:%x (%s speed) \r\n", hc->index, port,
			  dev->desc.idVendor, dev->desc.idProduct, xhci_speed_name(xspeed));
	{
		/* names, to tell on screen which device is which */
		char mfr[48], prod[48];
		usb_get_string(dev, dev->desc.iManufacturer, mfr, sizeof(mfr));
		usb_get_string(dev, dev->desc.iProduct, prod, sizeof(prod));
		if (mfr[0] || prod[0])
			AuTextOut("[xhci]: host %d port %d: \"%s\" \"%s\" \r\n", hc->index, port, mfr, prod);
	}

	ret = usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
						  USB_REQ_GET_DESCRIPTOR, USB_DT_CONFIG << 8, 0, xhci_cfg,
						  sizeof(usb_config_desc_t));
	if (ret < (int)sizeof(usb_config_desc_t))
		return ret < 0 ? ret : USB_EIO;
	usb_config_desc_t* cfgd = (usb_config_desc_t*)xhci_cfg;
	uint16_t total = cfgd->wTotalLength;
	if (total > sizeof(xhci_cfg)) {
		AuTextOut("[xhci]: host %d port %d: configuration is %d bytes, reading %d \r\n",
				  hc->index, port, total, (int)sizeof(xhci_cfg));
		total = sizeof(xhci_cfg);
	}
	ret = usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
						  USB_REQ_GET_DESCRIPTOR, USB_DT_CONFIG << 8, 0, xhci_cfg, total);
	if (ret < (int)sizeof(usb_config_desc_t)) {
		AuTextOut("[xhci]: host %d port %d: configuration descriptor failed (%d) \r\n", hc->index,
				  port, ret);
		return ret < 0 ? ret : USB_EIO;
	}
	total = (uint16_t)ret;

	ret = usb_control_msg(dev, USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
						  USB_REQ_SET_CONFIGURATION, cfgd->bConfigurationValue, 0, NULL, 0);
	if (ret < 0) {
		AuTextOut("[xhci]: host %d port %d: SET_CONFIGURATION failed (%d) \r\n", hc->index, port,
				  ret);
		return ret;
	}

	xhci_bind_interfaces(d, xhci_cfg, total);
	/* a camera: /dev/videoN */
	uvc_probe(dev, xhci_cfg, total);
	/* a USB disk: a vdisk per partition (at boot, before the kernel looks
	 * for LLM weight stores) */
	usb_msc_probe(dev, xhci_cfg, total);
	/* a USB sound card or speaker: the "usb-audio" sound card */
	usb_audio_probe(dev, xhci_cfg, total);
	return USB_OK;
}

/* root port state, per controller */
#define XHCI_ENUM_TRIES		 3
#define XHCI_DEBOUNCE_MS	 100
#define XHCI_PORT_POLL_MS	 200

typedef struct {
	xhci_hc_t* hc;
	xhci_device_t* dev[XHCI_MAX_PORTS + 1];
	uint64_t connect_ms[XHCI_MAX_PORTS + 1]; /* when the connection was first seen */
	uint8_t tries[XHCI_MAX_PORTS + 1];
	uint32_t last_sc[XHCI_MAX_PORTS + 1]; /* for the log */
} xhci_root_t;

static xhci_root_t xhci_roots[XHCI_MAX_CONTROLLERS];
static int xhci_nroots;
static uint64_t xhci_next_port_poll;

/* enumerate one port; a device that fails halfway gives its slot back */
static int xhci_port_attach(xhci_root_t* r, uint32_t port) {
	xhci_device_t* d = NULL;
	int ret = xhci_enumerate_port(r->hc, port, &d);
	if (ret == USB_OK) {
		r->dev[port] = d;
		return USB_OK;
	}
	if (d)
		xhci_release_device(d);
	if (ret != USB_ENODEV)
		AuTextOut("[xhci]: host %d port %d: enumeration failed (%d) \r\n", r->hc->index, port,
				  ret);
	return ret;
}

static void xhci_port_detach(xhci_root_t* r, uint32_t port) {
	xhci_device_t* d = r->dev[port];
	r->dev[port] = NULL;
	if (!d)
		return;
	AuTextOut("[xhci]: host %d port %d: device %x:%x unplugged \r\n", r->hc->index, port,
			  d->udev.desc.idVendor, d->udev.desc.idProduct);
	uvc_detach(&d->udev);
	usb_msc_detach(&d->udev);
	usb_hid_detach(&d->udev);
	usb_midi_detach(&d->udev);
	usb_audio_detach(&d->udev);
	xhci_release_device(d);
}

/**
 * @brief xhci_enumerate -- every device on the controller's root ports
 * now; later connections are picked up by usb_hub_poll
 * @return number of devices brought up
 */
int xhci_enumerate(xhci_hc_t* hc) {
	if (xhci_nroots >= XHCI_MAX_CONTROLLERS)
		return 0;
	xhci_root_t* r = &xhci_roots[xhci_nroots++];
	memset(r, 0, sizeof(xhci_root_t));
	r->hc = hc;
	int found = 0;
	for (uint32_t port = 1; port <= hc->max_ports; port++) {
		uint32_t sc = xhci_port_status(hc, port);
		if (!(sc & PORTSC_CCS))
			continue;
		r->tries[port] = 1;
		if (xhci_port_attach(r, port) == USB_OK)
			found++;
	}
	return found;
}

/* ------------------------------------------------------------------
 * Hooks the class drivers poll: root port changes (MIDI is polled by
 * the shared usb_midi.cpp)
 * ------------------------------------------------------------------ */

/* the poll thread starts when there is something to poll: the ports */
int usb_hub_count() {
	return xhci_nroots;
}

uint64_t usb_hub_poll(uint64_t now_ms) {
	if (now_ms < xhci_next_port_poll)
		return xhci_next_port_poll;
	xhci_next_port_poll = now_ms + XHCI_PORT_POLL_MS;
	for (int i = 0; i < xhci_nroots; i++) {
		xhci_root_t* r = &xhci_roots[i];
		for (uint32_t port = 1; port <= r->hc->max_ports; port++) {
			uint32_t sc = xhci_port_status(r->hc, port);
			bool connected = (sc & PORTSC_CCS) != 0;
			/* what the port does, for the log: connect, enable, speed, link state */
			uint32_t view = sc & (PORTSC_CCS | PORTSC_PED | PORTSC_PP | (0xFu << 10) | PORTSC_PLS_MASK);
			if (view != r->last_sc[port]) {
				r->last_sc[port] = view;
				AuTextOut("[xhci]: host %d port %d: status %x (%s, link state %d, speed %d) \r\n",
						  r->hc->index, port, sc, connected ? "connected" : "empty",
						  (sc >> 5) & 0xF, PORTSC_SPEED(sc));
			}
			/* a disconnect and reconnect between two polls */
			bool replugged = (sc & PORTSC_CSC) && r->dev[port];
			xhci_port_ack(r->hc, port);
			if (!connected || replugged) {
				if (r->dev[port])
					xhci_port_detach(r, port);
				r->connect_ms[port] = 0;
				r->tries[port] = 0;
				if (!connected)
					continue;
			}
			if (r->dev[port] || r->tries[port] >= XHCI_ENUM_TRIES)
				continue;
			/* debounce: the connection must hold for 100 ms */
			if (!r->connect_ms[port]) {
				r->connect_ms[port] = now_ms;
				continue;
			}
			if (now_ms - r->connect_ms[port] < XHCI_DEBOUNCE_MS)
				continue;
			r->tries[port]++;
			AuTextOut("[xhci]: host %d port %d: device connected \r\n", r->hc->index, port);
			if (xhci_port_attach(r, port) != USB_OK)
				r->connect_ms[port] = now_ms; /* wait again before a retry */
		}
	}
	return xhci_next_port_poll;
}


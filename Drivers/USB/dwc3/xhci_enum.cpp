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
 * Enumeration of the devices on an xHCI controller: its root ports and
 * the hubs behind them.
 *
 * The controller assigns the address (Address Device); from there the
 * USB 2.0 chapter 9 sequence is the same as on the DWC2: device and
 * configuration descriptors, SET_CONFIGURATION, then each HID interface's
 * interrupt IN endpoint is added to the slot (Configure Endpoint) and
 * handed to the HID class driver.
 *
 * Hubs (USB 2.0 chapter 11, USB 3.2 chapter 10). What the controller has
 * to know about a device behind a hub sits in its slot context:
 *   - the route string: the hub port taken at each tier below the root
 *     port, four bits per tier, and the root port the tree hangs off
 *   - a low or full speed device behind a high speed hub: that hub's slot
 *     and port, whose transaction translator turns its traffic into split
 *     transactions
 * and in the hub's own slot context: the hub flag, its number of ports and
 * (high speed hub) the TT think time. A USB 3 hub also needs its depth
 * (SET_HUB_DEPTH) to find its tier in route strings.
 *
 * A USB 3 hub is two hubs: a SuperSpeed one on the root port's USB 3 port
 * and a USB 2 one on its USB 2 port (the Verdin Dahlia's USB5744 and
 * USB2744). Each is enumerated on its own; a USB 2 device always ends up
 * behind the USB 2 half.
 *
 * Ports are watched for the whole run, as Linux's hub driver watches its
 * ports (hub_port_connect_change, hub_port_debounce): the poll thread
 * reads every root port's status and every hub port's status (GET_STATUS
 * on the hub, no status change endpoint: everything here is polled), a
 * connection that stays up for 100 ms is reset and enumerated, a
 * disconnect detaches the class drivers, and a hub that goes away takes
 * everything behind it along. A camera boots its own firmware and often
 * connects a second or more after the port is powered, long after the
 * boot scan.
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

/* "3" for root port 3, "3.2.4" for port 4 of a hub on port 2 of a hub on
 * root port 3: how Linux names a device's place in the tree */
static void xhci_where(const xhci_route_t* rt, char* out, int max) {
	int n = 0;
	uint32_t parts[6];
	int np = 0;
	parts[np++] = rt->root_port;
	for (int tier = 0; tier < rt->depth && np < 6; tier++)
		parts[np++] = (rt->route >> (tier * 4)) & 0xF;
	for (int i = 0; i < np && n < max - 4; i++) {
		if (i)
			out[n++] = '.';
		uint32_t v = parts[i];
		if (v >= 10)
			out[n++] = (char)('0' + v / 10);
		out[n++] = (char)('0' + v % 10);
	}
	out[n] = 0;
}

/* configuration descriptor buffer: enumeration runs on one thread at a
 * time (boot, then the poll thread) */
static uint8_t xhci_cfg[4096];

/* ------------------------------------------------------------------
 * Hubs
 * ------------------------------------------------------------------ */

#define XHCI_MAX_HUBS	   6
#define XHCI_HUB_PORTS	   15 /* a route string tier is 4 bits */
#define XHCI_ENUM_TRIES	   3
#define XHCI_DEBOUNCE_MS   100
#define XHCI_PORT_POLL_MS  200
#define XHCI_HUB_POLL_MS   300
#define XHCI_HUB_RESET_MS  500

/* hub class requests and features */
#define HUB_REQ_SET_HUB_DEPTH	  12
#define USB_DT_SS_HUB			  0x2A
#define HUB_FEAT_C_PORT_LINK_STATE 25
#define HUB_FEAT_C_PORT_CONFIG_ERROR 26
#define HUB_FEAT_C_BH_PORT_RESET	29

/* wPortChange bits that are the same on USB 2 and USB 3 hubs */
#define HUB_C_CONNECTION (1u << 0)
#define HUB_C_RESET		 (1u << 4)

typedef struct {
	xhci_device_t* dev; /* NULL: free entry */
	bool ss;			/* SuperSpeed hub (USB 3 port status layout) */
	uint8_t nports;
	xhci_device_t* child[XHCI_HUB_PORTS + 1];
	uint64_t connect_ms[XHCI_HUB_PORTS + 1];
	uint8_t tries[XHCI_HUB_PORTS + 1];
} xhci_hub_t;

static xhci_hub_t xhci_hubs[XHCI_MAX_HUBS];
static uint64_t xhci_next_hub_poll;

static xhci_hub_t* xhci_hub_of(xhci_device_t* d) {
	for (int i = 0; i < XHCI_MAX_HUBS; i++)
		if (xhci_hubs[i].dev == d)
			return &xhci_hubs[i];
	return NULL;
}

static int hub_port_feature(xhci_device_t* hub, bool set, uint16_t feature, uint16_t port) {
	return usb_control_msg(&hub->udev, USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_OTHER,
						   set ? USB_REQ_SET_FEATURE : USB_REQ_CLEAR_FEATURE, feature, port, NULL, 0);
}

static int hub_port_status(xhci_device_t* hub, uint16_t port, uint16_t* status, uint16_t* change) {
	usb_port_status_t st;
	int ret = usb_control_msg(&hub->udev, USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_OTHER,
							  USB_REQ_GET_STATUS, 0, port, &st, sizeof(st));
	if (ret < (int)sizeof(st))
		return ret < 0 ? ret : USB_EIO;
	*status = st.wPortStatus;
	*change = st.wPortChange;
	return USB_OK;
}

/* acknowledge every change bit the port reports */
static void hub_port_clear_changes(xhci_hub_t* h, uint16_t port, uint16_t change) {
	/* wPortChange bit -> C_PORT_* feature */
	static const uint8_t usb2_feat[5] = {16, 17, 18, 19, 20};
	static const uint8_t usb3_feat[8] = {16, 0, 0, 19, 20, HUB_FEAT_C_BH_PORT_RESET,
										 HUB_FEAT_C_PORT_LINK_STATE, HUB_FEAT_C_PORT_CONFIG_ERROR};
	int nbits = h->ss ? 8 : 5;
	for (int b = 0; b < nbits; b++) {
		uint8_t feat = h->ss ? usb3_feat[b] : usb2_feat[b];
		if ((change & (1u << b)) && feat)
			hub_port_feature(h->dev, false, feat, port);
	}
}

/*
 * hub_port_reset -- reset a hub port and report the speed the device
 * came up at
 */
static int hub_port_reset(xhci_hub_t* h, uint16_t port, uint8_t* xspeed) {
	int ret = hub_port_feature(h->dev, true, USB_PORT_FEAT_RESET, port);
	if (ret < 0)
		return ret;
	uint64_t start = dwc2_now_us();
	uint16_t status = 0, change = 0;
	for (;;) {
		dwc2_delay_ms(10);
		if ((ret = hub_port_status(h->dev, port, &status, &change)) != USB_OK)
			return ret;
		if ((change & HUB_C_RESET) && !(status & USB_PORT_STAT_RESET))
			break;
		if (dwc2_now_us() - start > XHCI_HUB_RESET_MS * 1000ull)
			return USB_ETIME;
	}
	hub_port_clear_changes(h, port, change);
	if (!(status & USB_PORT_STAT_CONNECTION))
		return USB_ENODEV;
	if (!(status & USB_PORT_STAT_ENABLE))
		return USB_EIO;
	if (h->ss)
		*xspeed = XHCI_SPEED_SUPER;
	else if (status & USB_PORT_STAT_LOW_SPEED)
		*xspeed = XHCI_SPEED_LOW;
	else if (status & USB_PORT_STAT_HIGH_SPEED)
		*xspeed = XHCI_SPEED_HIGH;
	else
		*xspeed = XHCI_SPEED_FULL;
	/* reset recovery (TRSTRCY) before the device has to answer */
	dwc2_delay_ms(10);
	return USB_OK;
}

/*
 * xhci_hub_attach -- a freshly configured device is a hub: tell the
 * controller, power its ports. Its ports are scanned by the caller
 * (xhci_enumerate) or the poll thread, never from here: no recursion
 * down a chain of hubs.
 */
static int xhci_hub_attach(xhci_device_t* d, uint8_t* cfg, uint16_t total, const char* where) {
	usb_device_t* dev = &d->udev;
	bool ss = d->xspeed == XHCI_SPEED_SUPER;
	if (d->route.depth >= 5) {
		AuTextOut("[xhci]: %s: hub too deep, ignored \r\n", where);
		return USB_EIO;
	}

	/* the status change endpoint: configured (it puts the slot in the
	 * Configured state) though never polled */
	usb_interface_desc_t* intf = NULL;
	for (uint16_t off = 0; off + 2 <= total;) {
		uint8_t len = cfg[off];
		if (len < 2 || off + len > total)
			break;
		if (cfg[off + 1] == USB_DT_INTERFACE && len >= sizeof(usb_interface_desc_t)) {
			usb_interface_desc_t* i = (usb_interface_desc_t*)&cfg[off];
			intf = (i->bInterfaceClass == USB_CLASS_HUB && i->bAlternateSetting == 0) ? i : NULL;
		} else if (cfg[off + 1] == USB_DT_ENDPOINT && intf && len >= sizeof(usb_endpoint_desc_t)) {
			usb_endpoint_desc_t* ep = (usb_endpoint_desc_t*)&cfg[off];
			if ((ep->bmAttributes & 3) == 3 && (ep->bEndpointAddress & USB_DIR_IN))
				xhci_configure_endpoint(d, ep);
			intf = NULL;
		}
		off += len;
	}

	/* hub descriptor: ports, characteristics (TT think time in bits 6:5),
	 * power on to power good in 2 ms units */
	uint8_t hd[16];
	int ret = usb_control_msg(dev, USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_DEVICE,
							  USB_REQ_GET_DESCRIPTOR, (uint16_t)((ss ? USB_DT_SS_HUB : USB_DT_HUB) << 8),
							  0, hd, ss ? 12 : 9);
	if (ret < 7) {
		AuTextOut("[xhci]: %s: hub descriptor failed (%d) \r\n", where, ret);
		return ret < 0 ? ret : USB_EIO;
	}
	uint8_t nports = hd[2];
	uint16_t chars = (uint16_t)(hd[3] | (hd[4] << 8));
	uint32_t pgood_ms = (uint32_t)hd[5] * 2;
	if (nports > XHCI_HUB_PORTS)
		nports = XHCI_HUB_PORTS;

	xhci_hub_t* h = NULL;
	for (int i = 0; i < XHCI_MAX_HUBS; i++)
		if (!xhci_hubs[i].dev) {
			h = &xhci_hubs[i];
			break;
		}
	if (!h) {
		AuTextOut("[xhci]: %s: too many hubs, ignored \r\n", where);
		return USB_EIO;
	}

	ret = xhci_hub_update(d, nports, (uint8_t)((chars >> 5) & 3), false);
	if (ret != USB_OK) {
		AuTextOut("[xhci]: %s: controller refused the hub context (%d) \r\n", where, ret);
		return ret;
	}
	if (ss) {
		/* the hub's tier in route strings: 0 on a root port */
		ret = usb_control_msg(dev, USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_DEVICE,
							  HUB_REQ_SET_HUB_DEPTH, d->route.depth, 0, NULL, 0);
		if (ret < 0)
			UARTDebugOut("[xhci]: %s: SET_HUB_DEPTH failed (%d) \r\n", where, ret);
	}

	memset(h, 0, sizeof(*h));
	h->dev = d;
	h->ss = ss;
	h->nports = nports;
	for (uint16_t p = 1; p <= nports; p++)
		hub_port_feature(d, true, USB_PORT_FEAT_POWER, p);
	/* power good, and at least the 100 ms a connection needs to settle */
	dwc2_delay_ms(pgood_ms + XHCI_DEBOUNCE_MS);
	AuTextOut("[xhci]: %s: %s hub, %d ports \r\n", where, ss ? "USB 3" : "USB 2", nports);
	return USB_OK;
}

/* ------------------------------------------------------------------
 * Devices
 * ------------------------------------------------------------------ */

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
				 * Behind a high speed hub the controller does the split
				 * transactions itself (TT fields of the slot). */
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

static bool xhci_is_hub(usb_device_t* dev, uint8_t* cfg, uint16_t total) {
	if (dev->desc.bDeviceClass == USB_CLASS_HUB)
		return true;
	for (uint16_t off = 0; off + 2 <= total;) {
		uint8_t len = cfg[off];
		if (len < 2 || off + len > total)
			break;
		if (cfg[off + 1] == USB_DT_INTERFACE && len >= sizeof(usb_interface_desc_t) &&
			((usb_interface_desc_t*)&cfg[off])->bInterfaceClass == USB_CLASS_HUB)
			return true;
		off += len;
	}
	return false;
}

/**
 * @brief xhci_enumerate_device -- address, describe and configure the
 * device that a port reset just enabled (root port or hub port)
 */
static int xhci_enumerate_device(xhci_hc_t* hc, const xhci_route_t* rt, uint8_t xspeed,
								 xhci_device_t** out) {
	*out = NULL;
	char where[24];
	xhci_where(rt, where, sizeof(where));
	UARTDebugOut("[xhci]: host %d port %s: %s speed device \r\n", hc->index, where,
				 xhci_speed_name(xspeed));

	xhci_device_t* d = xhci_address_device(hc, rt, xspeed);
	if (!d) {
		AuTextOut("[xhci]: host %d port %s: could not address the device \r\n", hc->index, where);
		return USB_EIO;
	}
	usb_device_t* dev = &d->udev;
	*out = d;

	/* first 8 bytes: EP0's real max packet size */
	uint8_t* desc = (uint8_t*)&dev->desc;
	int ret = usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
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
	{
		/* names, to tell on screen which device is which */
		char mfr[48], prod[48];
		usb_get_string(dev, dev->desc.iManufacturer, mfr, sizeof(mfr));
		usb_get_string(dev, dev->desc.iProduct, prod, sizeof(prod));
		AuTextOut("[xhci]: host %d port %s: %x:%x %s speed \"%s\" \r\n", hc->index, where,
				  dev->desc.idVendor, dev->desc.idProduct, xhci_speed_name(xspeed),
				  prod[0] ? prod : mfr);
	}

	ret = usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
						  USB_REQ_GET_DESCRIPTOR, USB_DT_CONFIG << 8, 0, xhci_cfg,
						  sizeof(usb_config_desc_t));
	if (ret < (int)sizeof(usb_config_desc_t))
		return ret < 0 ? ret : USB_EIO;
	usb_config_desc_t* cfgd = (usb_config_desc_t*)xhci_cfg;
	uint16_t total = cfgd->wTotalLength;
	if (total > sizeof(xhci_cfg)) {
		AuTextOut("[xhci]: host %d port %s: configuration is %d bytes, reading %d \r\n",
				  hc->index, where, total, (int)sizeof(xhci_cfg));
		total = sizeof(xhci_cfg);
	}
	ret = usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
						  USB_REQ_GET_DESCRIPTOR, USB_DT_CONFIG << 8, 0, xhci_cfg, total);
	if (ret < (int)sizeof(usb_config_desc_t)) {
		AuTextOut("[xhci]: host %d port %s: configuration descriptor failed (%d) \r\n", hc->index,
				  where, ret);
		return ret < 0 ? ret : USB_EIO;
	}
	total = (uint16_t)ret;

	ret = usb_control_msg(dev, USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
						  USB_REQ_SET_CONFIGURATION, cfgd->bConfigurationValue, 0, NULL, 0);
	if (ret < 0) {
		AuTextOut("[xhci]: host %d port %s: SET_CONFIGURATION failed (%d) \r\n", hc->index, where,
				  ret);
		return ret;
	}

	if (xhci_is_hub(dev, xhci_cfg, total)) {
		char tag[32];
		int n = 0;
		const char* hp = "host ";
		while (*hp)
			tag[n++] = *hp++;
		tag[n++] = (char)('0' + hc->index);
		const char* pp = " port ";
		while (*pp)
			tag[n++] = *pp++;
		for (const char* w = where; *w && n < 31; w++)
			tag[n++] = *w;
		tag[n] = 0;
		return xhci_hub_attach(d, xhci_cfg, total, tag);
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

/*
 * xhci_detach_device -- a device is gone: a hub first loses everything
 * behind it, then the class drivers let go and the slot is freed
 */
static void xhci_detach_device(xhci_device_t* d) {
	if (!d)
		return;
	xhci_hub_t* h = xhci_hub_of(d);
	if (h) {
		for (int p = 1; p <= h->nports; p++) {
			xhci_device_t* c = h->child[p];
			h->child[p] = NULL;
			xhci_detach_device(c);
		}
		h->dev = NULL;
	}
	char where[24];
	xhci_where(&d->route, where, sizeof(where));
	AuTextOut("[xhci]: host %d port %s: device %x:%x unplugged \r\n", d->hc->index, where,
			  d->udev.desc.idVendor, d->udev.desc.idProduct);
	uvc_detach(&d->udev);
	usb_msc_detach(&d->udev);
	usb_hid_detach(&d->udev);
	usb_midi_detach(&d->udev);
	usb_audio_detach(&d->udev);
	xhci_release_device(d);
}

/* bring up the device on a port; one that fails halfway gives its slot
 * (and, if it got as far as being a hub, its hub entry) back */
static xhci_device_t* xhci_attach(xhci_hc_t* hc, const xhci_route_t* rt, uint8_t xspeed) {
	xhci_device_t* d = NULL;
	int ret = xhci_enumerate_device(hc, rt, xspeed, &d);
	if (ret == USB_OK)
		return d;
	if (d) {
		xhci_hub_t* h = xhci_hub_of(d);
		if (h)
			h->dev = NULL;
		xhci_release_device(d);
	}
	if (ret != USB_ENODEV) {
		char where[24];
		xhci_where(rt, where, sizeof(where));
		AuTextOut("[xhci]: host %d port %s: enumeration failed (%d) \r\n", hc->index, where, ret);
	}
	return NULL;
}

/*
 * xhci_hub_port_attach -- reset a hub port and enumerate what is on it
 */
static int xhci_hub_port_attach(xhci_hub_t* h, uint16_t port) {
	xhci_device_t* hub = h->dev;
	uint8_t xspeed = 0;
	int ret = hub_port_reset(h, port, &xspeed);
	if (ret != USB_OK)
		return ret;

	xhci_route_t rt;
	rt.root_port = hub->route.root_port;
	rt.depth = (uint8_t)(hub->route.depth + 1);
	rt.route = hub->route.route | ((uint32_t)(port > 15 ? 15 : port) << (4 * hub->route.depth));
	rt.parent = &hub->udev;
	rt.parent_port = (uint8_t)port;
	rt.tt_slot = 0;
	rt.tt_port = 0;
	if (xspeed == XHCI_SPEED_LOW || xspeed == XHCI_SPEED_FULL) {
		if (hub->xspeed == XHCI_SPEED_HIGH) {
			rt.tt_slot = hub->slot;
			rt.tt_port = (uint8_t)port;
		} else {
			/* a full speed hub behind a high speed one: its TT */
			rt.tt_slot = hub->route.tt_slot;
			rt.tt_port = hub->route.tt_port;
		}
	}
	xhci_device_t* d = xhci_attach(hub->hc, &rt, xspeed);
	if (!d)
		return USB_EIO;
	h->child[port] = d;
	return USB_OK;
}

/*
 * xhci_hub_check_port -- one hub port: acknowledge its changes, detach on
 * a disconnect, enumerate a connection that has been stable for 100 ms
 * (at boot, the power good wait in xhci_hub_attach already covered it)
 */
static void xhci_hub_check_port(xhci_hub_t* h, uint16_t port, uint64_t now_ms, bool boot) {
	uint16_t status = 0, change = 0;
	if (hub_port_status(h->dev, port, &status, &change) != USB_OK)
		return;
	if (change)
		hub_port_clear_changes(h, port, change);
	bool connected = (status & USB_PORT_STAT_CONNECTION) != 0;
	bool replugged = (change & HUB_C_CONNECTION) && h->child[port];
	if (!connected || replugged) {
		if (h->child[port]) {
			xhci_device_t* c = h->child[port];
			h->child[port] = NULL;
			xhci_detach_device(c);
		}
		h->connect_ms[port] = 0;
		h->tries[port] = 0;
		if (!connected)
			return;
	}
	if (h->child[port] || h->tries[port] >= XHCI_ENUM_TRIES)
		return;
	if (!boot) {
		if (!h->connect_ms[port]) {
			h->connect_ms[port] = now_ms;
			return;
		}
		if (now_ms - h->connect_ms[port] < XHCI_DEBOUNCE_MS)
			return;
	}
	h->tries[port]++;
	if (xhci_hub_port_attach(h, port) != USB_OK)
		h->connect_ms[port] = now_ms; /* wait again before a retry */
}

/* ------------------------------------------------------------------
 * Root ports
 * ------------------------------------------------------------------ */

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

/* reset and enumerate the device on one root port */
static int xhci_port_attach(xhci_root_t* r, uint32_t port) {
	uint8_t xspeed = 0;
	int ret = xhci_port_reset(r->hc, port, &xspeed);
	if (ret != USB_OK)
		return ret;
	xhci_route_t rt;
	memset(&rt, 0, sizeof(rt));
	rt.root_port = (uint8_t)port;
	xhci_device_t* d = xhci_attach(r->hc, &rt, xspeed);
	if (!d)
		return USB_EIO;
	r->dev[port] = d;
	return USB_OK;
}

static void xhci_port_detach(xhci_root_t* r, uint32_t port) {
	xhci_device_t* d = r->dev[port];
	r->dev[port] = NULL;
	xhci_detach_device(d);
}

/* every connected port of every hub on this controller, hubs found on
 * the way included (they are appended to the table as they come) */
static int xhci_scan_hubs(xhci_hc_t* hc) {
	int found = 0;
	for (int i = 0; i < XHCI_MAX_HUBS; i++) {
		xhci_hub_t* h = &xhci_hubs[i];
		if (!h->dev || h->dev->hc != hc)
			continue;
		for (uint16_t p = 1; p <= h->nports; p++) {
			if (h->child[p])
				continue;
			xhci_hub_check_port(h, p, 0, true);
			if (h->child[p])
				found++;
		}
	}
	return found;
}

/**
 * @brief xhci_enumerate -- every device on the controller's root ports
 * and the hubs behind them now; later connections are picked up by
 * usb_hub_poll
 * @return number of devices brought up (hubs included)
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
	return found + xhci_scan_hubs(hc);
}

/* ------------------------------------------------------------------
 * Hooks the class drivers poll: root port and hub port changes (MIDI is
 * polled by the shared usb_midi.cpp)
 * ------------------------------------------------------------------ */

/* the poll thread starts when there is something to poll: the ports */
int usb_hub_count() {
	return xhci_nroots;
}

static void xhci_poll_root_ports(uint64_t now_ms) {
	for (int i = 0; i < xhci_nroots; i++) {
		xhci_root_t* r = &xhci_roots[i];
		for (uint32_t port = 1; port <= r->hc->max_ports; port++) {
			uint32_t sc = xhci_port_status(r->hc, port);
			bool connected = (sc & PORTSC_CCS) != 0;
			/* what the port does, for the log: connect, enable, speed, link state */
			uint32_t view = sc & (PORTSC_CCS | PORTSC_PED | PORTSC_PP | (0xFu << 10) | PORTSC_PLS_MASK);
			if (view != r->last_sc[port]) {
				r->last_sc[port] = view;
				UARTDebugOut("[xhci]: host %d port %d: status %x (%s, link state %d, speed %d) \r\n",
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
			UARTDebugOut("[xhci]: host %d port %d: device connected \r\n", r->hc->index, port);
			if (xhci_port_attach(r, port) != USB_OK)
				r->connect_ms[port] = now_ms; /* wait again before a retry */
		}
	}
}

uint64_t usb_hub_poll(uint64_t now_ms) {
	if (now_ms >= xhci_next_port_poll) {
		xhci_next_port_poll = now_ms + XHCI_PORT_POLL_MS;
		xhci_poll_root_ports(now_ms);
	}
	if (now_ms >= xhci_next_hub_poll) {
		xhci_next_hub_poll = now_ms + XHCI_HUB_POLL_MS;
		/* a hub attached during this pass is polled from the next one on */
		for (int i = 0; i < XHCI_MAX_HUBS; i++) {
			xhci_hub_t* h = &xhci_hubs[i];
			for (uint16_t p = 1; h->dev && p <= h->nports; p++)
				xhci_hub_check_port(h, p, now_ms, false);
		}
	}
	return xhci_next_port_poll < xhci_next_hub_poll ? xhci_next_port_poll : xhci_next_hub_poll;
}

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
#include "dwc2_hw.h"
#include "usb.h"
#include "usb_hid.h"
#include "usb_midi.h"
#include "../usb-uvc/uvc.h"

/*
 * Device enumeration and the USB 2.0 hub class driver.
 *
 * Enumeration (USB 2.0 9.1.2):
 * GET_DESCRIPTOR(device, 8) at address 0 for bMaxPacketSize0, SET_ADDRESS,
 * 10 ms, GET_DESCRIPTOR(device), GET_DESCRIPTOR(config) twice (header, then
 * wTotalLength), SET_CONFIGURATION, then hand each interface to its class
 * driver. Hubs are configured recursively (USB 2.0 chapter 11): power the
 * ports, wait bPwrOn2PwrGood, debounce 100 ms, reset each connected port
 * until it reports enabled, clear the change bits, enumerate the child.
 *
 * On the Raspberry Pi 3B+ the root port carries the LAN7515's USB2514 hub,
 * whose port 1 has a second USB2514 hub and the LAN7800 ethernet on it.
 * The external ports hang off those two hubs.
 */

#define USB_MAX_HUBS		  4
#define USB_HUB_MAX_PORTS	  15
#define USB_HUB_POLL_MS		  250
#define USB_HUB_MAX_ERRORS	  20
#define USB_PORT_TRIES		  4 /* Linux PORT_INIT_TRIES */
#define USB_PORT_RETRY_MS	  1000

/* a configured hub: its status change endpoint and what sits on each port */
typedef struct {
	usb_device_t* dev; /* NULL: free slot */
	uint8_t nports;
	uint8_t ep;		   /* 0: no status endpoint, every port is polled */
	uint16_t mps;
	uint32_t errors;
	uint16_t characteristics; /* wHubCharacteristics */
	uint32_t pgood_ms;
	uint64_t next_poll_ms;
	usb_device_t* child[USB_HUB_MAX_PORTS + 1];
	uint8_t tries[USB_HUB_MAX_PORTS + 1]; /* failed enumerations since the plug */
	uint64_t retry_ms[USB_HUB_MAX_PORTS + 1];
	uint8_t status[8];
} usb_hub_t;

static usb_device_t usb_devices[USB_MAX_DEVICES];
static usb_hub_t usb_hubs[USB_MAX_HUBS];
static uint8_t usb_root_speed;
/* descriptor scratch, also the target of GET_DESCRIPTOR */
static uint8_t usb_desc_buf[4096] __attribute__((aligned(64)));

static const char* usb_speed_name(uint8_t speed) {
	switch (speed) {
	case DWC2_SPEED_HIGH:
		return "high";
	case DWC2_SPEED_FULL:
		return "full";
	default:
		return "low";
	}
}

/* lowest address no live device uses: unplugged devices give theirs back */
static uint8_t usb_alloc_address() {
	for (uint8_t a = 1; a < 128; a++) {
		bool used = false;
		for (int i = 0; i < USB_MAX_DEVICES && !used; i++)
			used = usb_devices[i].used && usb_devices[i].address == a;
		if (!used)
			return a;
	}
	return 0;
}

static usb_device_t* usb_alloc_device() {
	for (int i = 0; i < USB_MAX_DEVICES; i++) {
		if (!usb_devices[i].used) {
			memset(&usb_devices[i], 0, sizeof(usb_device_t));
			usb_devices[i].used = 1;
			return &usb_devices[i];
		}
	}
	return NULL;
}

/*
 * usb_setup_split -- a full/low speed device that sits below a high speed
 * hub is reached through that hub's transaction translator: find the
 * nearest high speed hub upstream and the port leading to the device
 * (USB 2.0 11.14: the TT of the closest high speed hub)
 */
static void usb_setup_split(usb_device_t* dev) {
	dev->split = 0;
	if (dev->speed == DWC2_SPEED_HIGH || usb_root_speed != DWC2_SPEED_HIGH)
		return;
	usb_device_t* child = dev;
	usb_device_t* hub = dev->parent;
	while (hub && hub->speed != DWC2_SPEED_HIGH) {
		child = hub;
		hub = hub->parent;
	}
	if (!hub)
		return;
	dev->split = 1;
	dev->tt_hub = hub->address;
	dev->tt_port = child->port;
}

static int usb_get_descriptor(usb_device_t* dev, uint8_t type, uint8_t index, void* buf,
							  uint16_t len) {
	return usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
						   USB_REQ_GET_DESCRIPTOR, (uint16_t)((type << 8) | index), 0, buf, len);
}

static usb_device_t* usb_new_device(usb_device_t* parent, uint8_t port, uint8_t speed, int attempt);


/* ------------------------------------------------------------------
 * hub class driver
 * ------------------------------------------------------------------ */

static int hub_port_status(usb_device_t* hub, uint8_t port, usb_port_status_t* st) {
	int ret = usb_control_msg(hub, USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_OTHER,
							  USB_REQ_GET_STATUS, 0, port, st, sizeof(*st));
	return (ret == (int)sizeof(*st)) ? USB_OK : (ret < 0 ? ret : USB_EIO);
}

static int hub_port_feature(usb_device_t* hub, uint8_t port, uint8_t request, uint16_t feature) {
	int ret = usb_control_msg(hub, USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_OTHER, request,
							  feature, port, NULL, 0);
	return ret < 0 ? ret : USB_OK;
}

/*
 * hub_port_reset -- reset a port and wait until it is enabled (USB 2.0
 * 11.5.1.5: 10..20 ms reset, polled every 10 ms)
 */
static int hub_port_reset(usb_device_t* hub, uint8_t port, usb_port_status_t* st) {
	for (int attempt = 0; attempt < 3; attempt++) {
		if (hub_port_feature(hub, port, USB_REQ_SET_FEATURE, USB_PORT_FEAT_RESET) != USB_OK)
			return USB_EIO;
		for (int t = 0; t < 50; t++) {
			dwc2_delay_ms(10);
			if (hub_port_status(hub, port, st) != USB_OK)
				continue;
			if (!(st->wPortStatus & USB_PORT_STAT_RESET) &&
				(st->wPortStatus & USB_PORT_STAT_ENABLE)) {
				hub_port_feature(hub, port, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_RESET);
				/* TRSTRCY is 10 ms; Linux waits 10 + 40 for slow device firmware */
				dwc2_delay_ms(50);
				return USB_OK;
			}
			if (!(st->wPortStatus & USB_PORT_STAT_CONNECTION))
				return USB_ENODEV;
		}
	}
	return USB_ETIME;
}

static usb_hub_t* usb_hub_find(usb_device_t* dev) {
	for (int i = 0; i < USB_MAX_HUBS; i++)
		if (usb_hubs[i].dev == dev)
			return &usb_hubs[i];
	return NULL;
}

/*
 * hub_port_debounce -- wait until the port has been connected, with no
 * connect change, for USB_DEBOUNCE_STABLE_MS (USB 2.0 7.1.7.3 TATTDB; the
 * Linux hub_port_debounce scheme). Device firmware that is still booting,
 * or a bus powered device browning out on its inrush, can raise and drop
 * its pull-up a few times before it stays.
 */
#define USB_DEBOUNCE_STEP_MS	25
#define USB_DEBOUNCE_STABLE_MS	100
#define USB_DEBOUNCE_TIMEOUT_MS 2000

static int hub_port_debounce(usb_device_t* hub, uint8_t p, usb_port_status_t* st) {
	uint32_t stable = 0;
	for (uint32_t t = 0;; t += USB_DEBOUNCE_STEP_MS) {
		if (hub_port_status(hub, p, st) != USB_OK)
			return USB_EIO;
		bool changed = (st->wPortChange & USB_PORT_STAT_C_CONNECTION) != 0;
		if (!changed && (st->wPortStatus & USB_PORT_STAT_CONNECTION))
			stable += USB_DEBOUNCE_STEP_MS;
		else
			stable = 0;
		if (changed)
			hub_port_feature(hub, p, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_CONNECTION);
		if (stable >= USB_DEBOUNCE_STABLE_MS)
			return USB_OK;
		if (t >= USB_DEBOUNCE_TIMEOUT_MS)
			break;
		dwc2_delay_ms(USB_DEBOUNCE_STEP_MS);
	}
	UARTDebugOut("[usb]: hub %d port %d: connection not stable (status %x) \r\n", hub->address, p,
				 st->wPortStatus);
	AuTextOut("[usb]: hub %d port %d: connection not stable (status %x) \r\n", hub->address, p,
				 st->wPortStatus);
	return USB_ETIME;
}

static void usb_device_remove(usb_device_t* dev);

/*
 * usb_port_attach -- a device is on the port: debounce, reset, enumerate
 * @return the new device, NULL if nothing usable came up
 */
static usb_device_t* usb_port_attach(usb_device_t* hub, uint8_t p, int attempt) {
	usb_port_status_t st;
	/* halfway through the tries, power-cycle the port (Linux
	 * hub_port_connect): the device firmware starts over from cold. Only
	 * with per-port power switching (wHubCharacteristics bits 1:0 = 01),
	 * a ganged hub would cut its other ports too */
	usb_hub_t* h = usb_hub_find(hub);
	if (attempt == USB_PORT_TRIES / 2 && h && (h->characteristics & 3) == 1) {
		UARTDebugOut("[usb]: hub %d port %d: power cycling the port \r\n", hub->address, p);
		AuTextOut("[usb]: hub %d port %d: power cycling the port \r\n", hub->address, p);
		hub_port_feature(hub, p, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_POWER);
		dwc2_delay_ms(2 * h->pgood_ms);
		hub_port_feature(hub, p, USB_REQ_SET_FEATURE, USB_PORT_FEAT_POWER);
		dwc2_delay_ms(h->pgood_ms);
	}
	if (hub_port_debounce(hub, p, &st) != USB_OK)
		return NULL;
	if (hub_port_reset(hub, p, &st) != USB_OK) {
		UARTDebugOut("[usb]: hub %d port %d: reset failed \r\n", hub->address, p);
		AuTextOut("[usb]: hub %d port %d: reset failed \r\n", hub->address, p);
		return NULL;
	}
	hub_port_feature(hub, p, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_ENABLE);

	uint8_t speed = DWC2_SPEED_FULL;
	if (st.wPortStatus & USB_PORT_STAT_LOW_SPEED)
		speed = DWC2_SPEED_LOW;
	else if (st.wPortStatus & USB_PORT_STAT_HIGH_SPEED)
		speed = DWC2_SPEED_HIGH;
	usb_device_t* dev = usb_new_device(hub, p, speed, attempt);
	if (!dev || hub_port_status(hub, p, &st) != USB_OK ||
		!(st.wPortChange & USB_PORT_STAT_C_CONNECTION))
		return dev;
	/* C_CONNECTION latched while we enumerated. A bounce during our own
	 * resets does that and the device that answered is still there; but a
	 * device whose firmware restarted (re-init, brown-out) is back at
	 * address 0, unconfigured: ask it, and start over if it is gone */
	hub_port_feature(hub, p, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_CONNECTION);
	uint8_t devst[2];
	if (!(st.wPortStatus & USB_PORT_STAT_CONNECTION) ||
		usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE, USB_REQ_GET_STATUS,
						0, 0, devst, sizeof(devst)) < 0) {
		UARTDebugOut("[usb]: hub %d port %d: device %d reconnected during enumeration \r\n",
					 hub->address, p, dev->address);
		AuTextOut("[usb]: hub %d port %d: device %d reconnected during enumeration \r\n",
					 hub->address, p, dev->address);
		usb_device_remove(dev);
		return NULL;
	}
	return dev;
}

static int usb_hub_configure(usb_device_t* hub, usb_endpoint_desc_t* ep) {
	usb_hub_desc_t hd;
	memset(&hd, 0, sizeof(hd));
	int ret = usb_control_msg(hub, USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_DEVICE,
							  USB_REQ_GET_DESCRIPTOR, USB_DT_HUB << 8, 0, &hd, sizeof(hd));
	if (ret < (int)sizeof(hd)) {
		UARTDebugOut("[usb]: hub %d: no hub descriptor (%d) \r\n", hub->address, ret);
		AuTextOut("[usb]: hub %d: no hub descriptor (%d) \r\n", hub->address, ret);
		return USB_EIO;
	}
	uint32_t pgood_ms = (uint32_t)hd.bPwrOn2PwrGood * 2;
	if (pgood_ms < 100)
		pgood_ms = 100;
	uint8_t nports = hd.bNbrPorts > USB_HUB_MAX_PORTS ? USB_HUB_MAX_PORTS : hd.bNbrPorts;
	UARTDebugOut("[usb]: hub %d: %d ports, characteristics %x \r\n", hub->address, hd.bNbrPorts,
				 hd.wHubCharacteristics);
	AuTextOut("[usb]: hub %d: %d ports, characteristics %x \r\n", hub->address, hd.bNbrPorts,
				 hd.wHubCharacteristics);

	usb_hub_t* h = usb_hub_find(NULL);
	if (h) {
		memset(h, 0, sizeof(usb_hub_t));
		h->dev = hub;
		h->nports = nports;
		h->characteristics = hd.wHubCharacteristics;
		h->pgood_ms = pgood_ms;
		if (ep && (ep->bEndpointAddress & USB_DIR_IN)) {
			h->ep = ep->bEndpointAddress & 0xF;
			h->mps = ep->wMaxPacketSize & 0x7FF;
			if (h->mps == 0 || h->mps > sizeof(h->status))
				h->mps = sizeof(h->status);
		}
	} else {
		UARTDebugOut("[usb]: hub %d: hub table full, no hot-plug on it \r\n", hub->address);
		AuTextOut("[usb]: hub %d: hub table full, no hot-plug on it \r\n", hub->address);
	}

	for (uint8_t p = 1; p <= nports; p++)
		hub_port_feature(hub, p, USB_REQ_SET_FEATURE, USB_PORT_FEAT_POWER);
	dwc2_delay_ms(pgood_ms);

	for (uint8_t p = 1; p <= nports; p++) {
		usb_port_status_t st;
		if (hub_port_status(hub, p, &st) != USB_OK)
			continue;
		UARTDebugOut("[usb]: hub %d port %d: status %x change %x \r\n", hub->address, p,
					 st.wPortStatus, st.wPortChange);
		AuTextOut("[usb]: hub %d port %d: status %x change %x \r\n", hub->address, p,
					 st.wPortStatus, st.wPortChange);
		if (!(st.wPortStatus & USB_PORT_STAT_POWER)) {
			UARTDebugOut("[usb]: hub %d port %d: no port power \r\n", hub->address, p);
			AuTextOut("[usb]: hub %d port %d: no port power \r\n", hub->address, p);
		}
		if (st.wPortChange & USB_PORT_STAT_C_CONNECTION)
			hub_port_feature(hub, p, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_CONNECTION);
		if (!(st.wPortStatus & USB_PORT_STAT_CONNECTION))
			continue; /* a device that connects later is found by usb_hub_poll */
		usb_device_t* child = usb_port_attach(hub, p, 0);
		if (h) {
			h->child[p] = child;
			h->tries[p] = child ? 0 : 1;
			h->retry_ms[p] = dwc2_now_us() / 1000 + USB_PORT_RETRY_MS;
		}
	}
	return USB_OK;
}

int usb_hub_count() {
	int n = 0;
	for (int i = 0; i < USB_MAX_HUBS; i++)
		if (usb_hubs[i].dev)
			n++;
	return n;
}

/* a device left: its children first, then the class drivers bound to it */
static void usb_device_remove(usb_device_t* dev) {
	usb_hub_t* h = usb_hub_find(dev);
	if (h) {
		for (uint8_t p = 1; p <= h->nports; p++)
			if (h->child[p])
				usb_device_remove(h->child[p]);
		h->dev = NULL;
	}
	usb_hid_detach(dev);
	usb_midi_detach(dev);
	uvc_detach(dev);
	UARTDebugOut("[usb]: device %d removed \r\n", dev->address);
	AuTextOut("[usb]: device %d removed \r\n", dev->address);
	dev->used = 0;
}

static void usb_hub_port_event(usb_hub_t* h, uint8_t p) {
	usb_port_status_t st;
	usb_device_t* hub = h->dev;
	if (hub_port_status(hub, p, &st) != USB_OK)
		return;
	uint16_t ch = st.wPortChange;
	if (ch & USB_PORT_STAT_C_CONNECTION)
		hub_port_feature(hub, p, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_CONNECTION);
	if (ch & USB_PORT_STAT_C_ENABLE)
		hub_port_feature(hub, p, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_ENABLE);
	if (ch & USB_PORT_STAT_C_RESET)
		hub_port_feature(hub, p, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_RESET);
	if (ch & USB_PORT_STAT_C_OVER_CURRENT) {
		/* the port switched itself off: give it power back (as Linux does) */
		hub_port_feature(hub, p, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_OVER_CURRENT);
		UARTDebugOut("[usb]: hub %d port %d: over-current, powering it again \r\n",
					 hub->address, p);
		AuTextOut("[usb]: hub %d port %d: over-current, powering it again \r\n",
					 hub->address, p);
		dwc2_delay_ms(100);
		hub_port_feature(hub, p, USB_REQ_SET_FEATURE, USB_PORT_FEAT_POWER);
	}

	bool connected = (st.wPortStatus & USB_PORT_STAT_CONNECTION) != 0;
	if (h->child[p] && (!connected || (ch & USB_PORT_STAT_C_CONNECTION))) {
		UARTDebugOut("[usb]: hub %d port %d: disconnected \r\n", hub->address, p);
		AuTextOut("[usb]: hub %d port %d: disconnected \r\n", hub->address, p);
		usb_device_remove(h->child[p]);
		h->child[p] = NULL;
	}
	if (!connected || (ch & USB_PORT_STAT_C_CONNECTION))
		h->tries[p] = 0;
	if (connected && !h->child[p] && h->tries[p] < USB_PORT_TRIES) {
		UARTDebugOut("[usb]: hub %d port %d: device connected (attempt %d) \r\n", hub->address,
					 p, h->tries[p] + 1);
		AuTextOut("[usb]: hub %d port %d: device connected (attempt %d) \r\n", hub->address,
					 p, h->tries[p] + 1);
		h->child[p] = usb_port_attach(hub, p, h->tries[p]);
		h->tries[p] = h->child[p] ? 0 : h->tries[p] + 1;
		h->retry_ms[p] = dwc2_now_us() / 1000 + USB_PORT_RETRY_MS;
		if (!h->child[p] && h->tries[p] == USB_PORT_TRIES) {
			UARTDebugOut("[usb]: hub %d port %d: giving up until it is replugged \r\n",
						 hub->address, p);
			AuTextOut("[usb]: hub %d port %d: giving up until it is replugged \r\n",
						 hub->address, p);
		}
	}
}

uint64_t usb_hub_poll(uint64_t now_ms) {
	uint64_t next = now_ms + 1000;
	for (int i = 0; i < USB_MAX_HUBS; i++) {
		usb_hub_t* h = &usb_hubs[i];
		if (!h->dev || h->errors >= USB_HUB_MAX_ERRORS)
			continue;
		if (now_ms >= h->next_poll_ms) {
			h->next_poll_ms = now_ms + USB_HUB_POLL_MS;
			/* bit n: port n changed (USB 2.0 11.12.4); without an endpoint
			 * every port is looked at */
			uint32_t changed = 0xFFFEu;
			if (h->ep) {
				int ret = usb_interrupt_in(h->dev, h->ep, h->mps, h->status, h->mps);
				if (ret < 0) {
					if (++h->errors == USB_HUB_MAX_ERRORS) {
						UARTDebugOut("[usb]: hub %d: status endpoint failing (%d), hot-plug off \r\n",
									 h->dev->address, ret);
						AuTextOut("[usb]: hub %d: status endpoint failing (%d), hot-plug off \r\n",
									 h->dev->address, ret);
					}
					continue;
				}
				h->errors = 0;
				changed = 0;
				for (int b = 0; b < ret && b < 4; b++)
					changed |= (uint32_t)h->status[b] << (8 * b);
			}
			/* a port whose enumeration failed is retried, as Linux retries port init */
			for (uint8_t p = 1; p <= h->nports && h->dev; p++)
				if ((changed & (1u << p)) || (!h->child[p] && h->tries[p] &&
											   h->tries[p] < USB_PORT_TRIES && now_ms >= h->retry_ms[p]))
					usb_hub_port_event(h, p);
		}
		if (h->dev && h->next_poll_ms < next)
			next = h->next_poll_ms;
	}
	return next;
}

/* ------------------------------------------------------------------
 * device enumeration
 * ------------------------------------------------------------------ */

/*
 * usb_configure_interfaces -- walk the configuration and start a driver
 * for every interface (alternate setting 0) we have one for
 */
static void usb_configure_interfaces(usb_device_t* dev, uint8_t* cfg, uint16_t total) {
	uint16_t off = 0;
	usb_interface_desc_t* intf = NULL;
	uint16_t hid_report_len = 0;
	while (off + 2 <= total) {
		uint8_t len = cfg[off];
		uint8_t type = cfg[off + 1];
		if (len < 2 || off + len > total)
			break;
		if (type == USB_DT_INTERFACE && len >= sizeof(usb_interface_desc_t)) {
			usb_interface_desc_t* d = (usb_interface_desc_t*)&cfg[off];
			intf = (d->bAlternateSetting == 0) ? d : NULL;
			hid_report_len = 0;
			if (intf && intf->bInterfaceClass == USB_CLASS_HUB) {
				/* the status change endpoint follows the hub interface */
				usb_endpoint_desc_t* hep = NULL;
				for (uint16_t o = off + len; o + 2 <= total && cfg[o] >= 2; o += cfg[o]) {
					if (cfg[o + 1] == USB_DT_INTERFACE)
						break;
					if (cfg[o + 1] == USB_DT_ENDPOINT && cfg[o] >= 7) {
						hep = (usb_endpoint_desc_t*)&cfg[o];
						break;
					}
				}
				usb_hub_configure(dev, hep);
				return;
			}
			if (intf) {
				UARTDebugOut("[usb]: device %d: interface %d class %x/%x/%x \r\n", dev->address,
							 intf->bInterfaceNumber, intf->bInterfaceClass,
							 intf->bInterfaceSubClass, intf->bInterfaceProtocol);
				AuTextOut("[usb]: device %d: interface %d class %x/%x/%x \r\n", dev->address,
							 intf->bInterfaceNumber, intf->bInterfaceClass,
							 intf->bInterfaceSubClass, intf->bInterfaceProtocol);
			}
		} else if (type == USB_DT_HID && intf && len >= 9) {
			/* HID descriptor: bNumDescriptors entries of (type, wLength)
			 * from offset 6; the report descriptor is type 0x22 */
			for (uint8_t i = 0; i < cfg[off + 5] && 6 + i * 3 + 2 < len; i++) {
				if (cfg[off + 6 + i * 3] == USB_DT_REPORT)
					hid_report_len = (uint16_t)(cfg[off + 7 + i * 3] | (cfg[off + 8 + i * 3] << 8));
			}
		} else if (type == USB_DT_ENDPOINT && intf && len >= sizeof(usb_endpoint_desc_t)) {
			usb_endpoint_desc_t* ep = (usb_endpoint_desc_t*)&cfg[off];
			if (intf->bInterfaceClass == USB_CLASS_HID && (ep->bmAttributes & 3) == DWC2_EP_INTR &&
				(ep->bEndpointAddress & USB_DIR_IN)) {
				usb_hid_attach(dev, intf, ep, hid_report_len);
				intf = NULL; /* one interrupt IN endpoint per HID interface */
			} else if (intf->bInterfaceClass == USB_CLASS_AUDIO &&
					   intf->bInterfaceSubClass == USB_SUBCLASS_MIDISTREAMING &&
					   ((ep->bmAttributes & 3) == DWC2_EP_BULK || (ep->bmAttributes & 3) == DWC2_EP_INTR) &&
					   (ep->bEndpointAddress & USB_DIR_IN)) {
				/* bulk or interrupt, as snd_usbmidi_in_endpoint_create accepts */
				usb_midi_attach(dev, intf, ep);
			}
		}
		off += len;
	}
}

/*
 * Reset device, assign address, learn ep0's max packet size: the sequence
 * of Linux hub_port_init (drivers/usb/core/hub.c), tries included:
 *
 * new scheme (port init tries 0, 1): GET_DESCRIPTOR(device, 64) at
 * address 0 with a 64 byte ep0, reset the port again, SET_ADDRESS.
 * old scheme (tries 2, 3): SET_ADDRESS, then GET_DESCRIPTOR(device, 8).
 *
 * Each read is tried 3 times (GET_MAXPACKET0_TRIES), SET_ADDRESS twice
 * 300 ms apart (Linux SET_ADDRESS_TRIES waits 200; firmware whose ep0 stalls while
 * it handles the bus reset), the whole of it twice 100 ms apart
 * (GET_DESCRIPTOR_TRIES).
 */
#define USB_GET_DESC_TRIES	2
#define USB_SET_ADDR_TRIES	2
#define USB_GET_MAXP0_TRIES 3

/* GET_DESCRIPTOR(device, size) into usb_desc_buf: bMaxPacketSize0, or an error */
static int usb_get_maxp0(usb_device_t* dev, uint16_t size) {
	int ret = USB_EIO;
	for (int i = 0; i < USB_GET_MAXP0_TRIES; i++) {
		memset(usb_desc_buf, 0, 64);
		ret = usb_get_descriptor(dev, USB_DT_DEVICE, 0, usb_desc_buf, size);
		uint8_t m = usb_desc_buf[7];
		if (ret >= 8 && usb_desc_buf[1] == USB_DT_DEVICE && (m == 8 || m == 16 || m == 32 || m == 64))
			return m;
		if (ret >= 0)
			ret = USB_EPROTO;
	}
	return ret;
}

static int usb_set_address(usb_device_t* dev, uint8_t address) {
	int ret = USB_EIO;
	for (int i = 0; i < USB_SET_ADDR_TRIES; i++) {
		if (i)
			dwc2_delay_ms(300);
		ret = usb_control_msg(dev, USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
							  USB_REQ_SET_ADDRESS, address, 0, NULL, 0);
		if (ret >= 0)
			return USB_OK;
		const char* stage;
		char phase;
		uint32_t hcint;
		dwc2_last_error(&stage, &phase, &hcint);
		char trace[200];
		dwc2_last_trace(trace, sizeof(trace));
		/* AuTextOut reads every argument as 64 bits */
		UARTDebugOut("[usb]: SET_ADDRESS %d, try %d: error %d at %s, split %c, HCINT %x \r\n",
					 address, i + 1, ret, stage, phase, hcint);
		AuTextOut("[usb]: SET_ADDRESS %d, try %d: error %d at %s, split %c, HCINT %x \r\n",
				  (uint64_t)address, (uint64_t)(i + 1), (int64_t)ret, stage, (uint64_t)phase,
				  (uint64_t)hcint);
		UARTDebugOut("[usb]:   trace %s \r\n", trace);
		AuTextOut("[usb]:   trace %s \r\n", trace);
		/* the device may have taken the address although its status stage
		 * failed on our side: ask it there before trying again */
		uint8_t probe[8];
		dev->address = address;
		int pr = usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
								 USB_REQ_GET_DESCRIPTOR, USB_DT_DEVICE << 8, 0, probe, sizeof(probe));
		if (pr >= 8 && probe[1] == USB_DT_DEVICE) {
			UARTDebugOut("[usb]: device answers at address %d, SET_ADDRESS did work \r\n", address);
			AuTextOut("[usb]: device answers at address %d, SET_ADDRESS did work \r\n",
					  (uint64_t)address);
			return USB_OK;
		}
		dev->address = 0;
	}
	return ret;
}

static int usb_init_address(usb_device_t* dev, uint8_t address, int attempt) {
	usb_device_t* parent = dev->parent;
	uint8_t port = dev->port;
	uint8_t hub_addr = parent ? parent->address : 0;
	int ret;

	if (dev->speed == DWC2_SPEED_HIGH) {
		/* high speed (the Pi's hubs and LAN7800): the sequence that has
		 * always worked here, 8 bytes at address 0, then SET_ADDRESS */
		dev->mps0 = 8;
		ret = usb_get_maxp0(dev, 8);
		if (ret < 0) {
			UARTDebugOut("[usb]: port %d (hub %d): no device descriptor (%d) \r\n", port, hub_addr, ret);
			AuTextOut("[usb]: port %d (hub %d): no device descriptor (%d) \r\n", port, hub_addr, ret);
			return ret;
		}
		uint8_t maxp0 = (uint8_t)ret;
		ret = usb_set_address(dev, address);
		if (ret < 0)
			return ret;
		dwc2_delay_ms(10);
		dev->address = address;
		dev->mps0 = maxp0;
		return USB_OK;
	}

	bool new_scheme = attempt < USB_PORT_TRIES / 2;
	bool addressed = false;
	UARTDebugOut("[usb]: port %d (hub %d): %s speed, %s scheme (try %d) \r\n", port, hub_addr,
				 usb_speed_name(dev->speed), new_scheme ? "new" : "old", attempt + 1);
	AuTextOut("[usb]: port %d (hub %d): %s speed, %s scheme (try %d) \r\n", port, hub_addr,
			  usb_speed_name(dev->speed), new_scheme ? "new" : "old", attempt + 1);
	/* full speed ep0 is 8..64: start at 64, as Linux does in both schemes */
	dev->mps0 = dev->speed == DWC2_SPEED_LOW ? 8 : 64;
	ret = USB_EIO;
	for (int tries = 0; tries < USB_GET_DESC_TRIES; tries++) {
		if (tries)
			dwc2_delay_ms(100);
		int maxp0 = 0;
		if (new_scheme) {
			maxp0 = usb_get_maxp0(dev, 64);
			if (parent) {
				usb_port_status_t st;
				if (hub_port_reset(parent, port, &st) != USB_OK) {
					UARTDebugOut("[usb]: port %d (hub %d): second reset failed \r\n", port, hub_addr);
					AuTextOut("[usb]: port %d (hub %d): second reset failed \r\n", port, hub_addr);
					return USB_EIO;
				}
			}
			if (maxp0 < 0) {
				UARTDebugOut("[usb]: port %d (hub %d): device descriptor read/64, error %d \r\n",
							 port, hub_addr, maxp0);
				AuTextOut("[usb]: port %d (hub %d): device descriptor read/64, error %d \r\n",
						  port, hub_addr, maxp0);
				ret = maxp0;
				continue;
			}
			UARTDebugOut("[usb]: port %d (hub %d): ep0 %d bytes \r\n", port, hub_addr, maxp0);
			AuTextOut("[usb]: port %d (hub %d): ep0 %d bytes \r\n", port, hub_addr, maxp0);
		}
		if (!addressed) {
			ret = usb_set_address(dev, address);
			if (ret < 0) {
				UARTDebugOut("[usb]: port %d (hub %d): device not accepting address %d, error %d \r\n",
							 port, hub_addr, address, ret);
				AuTextOut("[usb]: port %d (hub %d): device not accepting address %d, error %d \r\n",
						  port, hub_addr, address, ret);
				return ret;
			}
			/* let SET_ADDRESS settle, some device hardware wants it */
			dwc2_delay_ms(10);
			dev->address = address;
			addressed = true;
		}
		if (!new_scheme) {
			maxp0 = usb_get_maxp0(dev, 8);
			if (maxp0 < 0) {
				UARTDebugOut("[usb]: device %d: device descriptor read/8, error %d \r\n", address, maxp0);
				AuTextOut("[usb]: device %d: device descriptor read/8, error %d \r\n", address, maxp0);
				ret = maxp0;
				continue;
			}
		}
		dev->mps0 = (uint16_t)maxp0;
		return USB_OK;
	}
	return ret;
}

/**
 * @brief usb_new_device -- enumerate the device just reset on a port
 * @param parent -- hub it sits on, NULL for the root port
 * @param port -- port on that hub
 * @param speed -- DWC2_SPEED_*
 */
static usb_device_t* usb_new_device(usb_device_t* parent, uint8_t port, uint8_t speed, int attempt) {
	uint8_t depth = parent ? parent->depth + 1 : 0;
	if (depth > USB_MAX_DEPTH)
		return NULL;
	usb_device_t* dev = usb_alloc_device();
	if (!dev) {
		UARTDebugOut("[usb]: too many devices \r\n");
		AuTextOut("[usb]: too many devices \r\n");
		return NULL;
	}
	dev->parent = parent;
	dev->port = port;
	dev->depth = depth;
	dev->speed = speed;
	dev->address = 0;
	usb_setup_split(dev);

	uint8_t address = usb_alloc_address();
	int ret = address ? usb_init_address(dev, address, attempt) : USB_EIO;
	if (ret < 0) {
		dev->used = 0;
		return NULL;
	}

	ret = usb_get_descriptor(dev, USB_DT_DEVICE, 0, &dev->desc, sizeof(usb_device_desc_t));
	if (ret < (int)sizeof(usb_device_desc_t)) {
		UARTDebugOut("[usb]: device %d: short device descriptor (%d) \r\n", address, ret);
		AuTextOut("[usb]: device %d: short device descriptor (%d) \r\n", address, ret);
		dev->used = 0;
		return NULL;
	}
	/* at most 7 arguments: older kernels read no further */
	UARTDebugOut("[usb]: device %d: %x:%x class %x, %s speed \r\n", address, dev->desc.idVendor,
				 dev->desc.idProduct, dev->desc.bDeviceClass, usb_speed_name(speed));
	AuTextOut("[usb]: device %d: %x:%x class %x, %s speed \r\n", address, dev->desc.idVendor,
				 dev->desc.idProduct, dev->desc.bDeviceClass, usb_speed_name(speed));
	UARTDebugOut("[usb]: device %d: port %d of hub %d%s \r\n", address, port,
				 parent ? parent->address : 0, dev->split ? " (split)" : "");
	AuTextOut("[usb]: device %d: port %d of hub %d%s \r\n", address, port,
				 parent ? parent->address : 0, dev->split ? " (split)" : "");
	{
		/* names, to tell on screen which device is which (a hub has none
		 * often; a failed string read is not an enumeration failure) */
		char mfr[48], prod[48];
		usb_get_string(dev, dev->desc.iManufacturer, mfr, sizeof(mfr));
		usb_get_string(dev, dev->desc.iProduct, prod, sizeof(prod));
		if (mfr[0] || prod[0]) {
			UARTDebugOut("[usb]: device %d: \"%s\" \"%s\" \r\n", address, mfr, prod);
			AuTextOut("[usb]: device %d: \"%s\" \"%s\" \r\n", address, mfr, prod);
		}
	}

	ret = usb_get_descriptor(dev, USB_DT_CONFIG, 0, usb_desc_buf, sizeof(usb_config_desc_t));
	if (ret < (int)sizeof(usb_config_desc_t)) {
		UARTDebugOut("[usb]: device %d: no configuration descriptor (%d) \r\n", address, ret);
		AuTextOut("[usb]: device %d: no configuration descriptor (%d) \r\n", address, ret);
		dev->used = 0;
		return NULL;
	}
	uint16_t total = ((usb_config_desc_t*)usb_desc_buf)->wTotalLength;
	if (total > sizeof(usb_desc_buf))
		total = sizeof(usb_desc_buf);
	ret = usb_get_descriptor(dev, USB_DT_CONFIG, 0, usb_desc_buf, total);
	if (ret < (int)sizeof(usb_config_desc_t)) {
		UARTDebugOut("[usb]: device %d: configuration read failed (%d) \r\n", address, ret);
		AuTextOut("[usb]: device %d: configuration read failed (%d) \r\n", address, ret);
		dev->used = 0;
		return NULL;
	}
	total = (uint16_t)ret;
	uint8_t config_value = ((usb_config_desc_t*)usb_desc_buf)->bConfigurationValue;

	ret = usb_control_msg(dev, USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
						  USB_REQ_SET_CONFIGURATION, config_value, 0, NULL, 0);
	if (ret < 0) {
		UARTDebugOut("[usb]: device %d: SET_CONFIGURATION failed (%d) \r\n", address, ret);
		AuTextOut("[usb]: device %d: SET_CONFIGURATION failed (%d) \r\n", address, ret);
		dev->used = 0;
		return NULL;
	}
	/* data toggles start at DATA0 after SET_CONFIGURATION */
	memset(dev->toggle_in, DWC2_PID_DATA0, sizeof(dev->toggle_in));
	memset(dev->toggle_out, DWC2_PID_DATA0, sizeof(dev->toggle_out));

	/* the descriptor buffer is reused by child devices: keep a copy */
	static uint8_t cfg_copy[USB_MAX_DEPTH + 1][sizeof(usb_desc_buf)];
	memcpy(cfg_copy[depth], usb_desc_buf, total);
	usb_configure_interfaces(dev, cfg_copy[depth], total);
	/* a camera: /dev/videoN */
	uvc_probe(dev, cfg_copy[depth], total);
	return dev;
}

/**
 * @brief usb_enumerate_root -- reset the root port and enumerate the tree
 */
int usb_enumerate_root() {
	uint8_t speed;
	int ret = dwc2_root_port_reset(&speed);
	if (ret != USB_OK)
		return ret;
	usb_root_speed = speed;
	UARTDebugOut("[usb]: root port enabled, %s speed device \r\n", usb_speed_name(speed));
	AuTextOut("[usb]: root port enabled, %s speed device \r\n", usb_speed_name(speed));
	return usb_new_device(NULL, 1, speed, 1) ? USB_OK : USB_EIO;
}

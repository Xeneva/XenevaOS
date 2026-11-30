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
#include <aucon.h>
#include <Drivers/uart.h>
#include <Drivers/usb_video_host.h>
#include <string.h>
#include "uvc.h"
#include <bordoisila_io.h>

/*
 * uvc.dll: the UVC class driver on the kernel's own xHCI driver (QEMU
 * virt). The kernel enumerates and configures the cameras; this file
 * implements the usb.h calls the class driver uses on top of the host
 * calls the kernel hands out (AuUsbVideoGetHost). Loaded from /board.cnf.
 */

typedef struct {
	usb_device_t udev; /* first: the class driver holds &udev */
	AuUsbVideoHost host;
} kx_dev_t;

struct usb_stream {
	int used;
	kx_dev_t* d;
	void* handle;
};

static kx_dev_t kx_devs[UVC_MAX_DEVICES];
static usb_stream kx_streams[UVC_MAX_DEVICES];

uint64_t dwc2_now_us() {
	return bordoisila_now_us();
}

int usb_control_msg(usb_device_t* dev, uint8_t request_type, uint8_t request, uint16_t value,
					uint16_t index, void* data, uint16_t length) {
	kx_dev_t* d = (kx_dev_t*)dev;
	return d->host.control(d->host.ctx, request_type, request, value, index, data, length);
}

uint32_t usb_stream_max_iso(usb_device_t* dev) {
	return ((kx_dev_t*)dev)->host.max_iso;
}

usb_stream_t* usb_stream_open(usb_device_t* dev, uint8_t iface, uint8_t alt,
							  const usb_endpoint_desc_t* ep, uint32_t xfer_len) {
	kx_dev_t* d = (kx_dev_t*)dev;
	usb_stream* s = NULL;
	for (int i = 0; i < UVC_MAX_DEVICES && !s; i++)
		if (!kx_streams[i].used)
			s = &kx_streams[i];
	if (!s)
		return NULL;
	void* h = d->host.stream_open(d->host.ctx, iface, alt, (const uint8_t*)ep, xfer_len);
	if (!h)
		return NULL;
	s->d = d;
	s->handle = h;
	s->used = 1;
	return s;
}

int usb_stream_reap(usb_stream_t* s, usb_stream_fn fn, void* arg) {
	if (!s || !s->used)
		return USB_ENODEV;
	return s->d->host.stream_reap(s->handle, fn, arg);
}

void usb_stream_close(usb_stream_t* s) {
	if (!s || !s->used)
		return;
	s->d->host.stream_close(s->handle);
	s->used = 0;
}

AU_EXTERN AU_EXPORT int AuDriverMain(void* drv) {
	(void)drv;
	int found = 0;
	for (int i = 0; i < UVC_MAX_DEVICES; i++) {
		kx_dev_t* d = &kx_devs[i];
		if (AuUsbVideoGetHost(i, &d->host) != 0)
			continue;
		memset(&d->udev, 0, sizeof(usb_device_t));
		d->udev.used = 1;
		d->udev.address = (uint8_t)(i + 1);
		/* the class driver reads ids and the product string index here */
		if (usb_control_msg(&d->udev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
							USB_REQ_GET_DESCRIPTOR, USB_DT_DEVICE << 8, 0, &d->udev.desc,
							sizeof(usb_device_desc_t)) < (int)sizeof(usb_device_desc_t)) {
			d->udev.desc.idVendor = d->host.vendor;
			d->udev.desc.idProduct = d->host.product;
		}
		if (uvc_probe(&d->udev, d->host.cfg, d->host.cfg_len))
			found++;
	}
	if (!found)
		AuTextOut("[uvc]: no camera on the xHCI bus \r\n");
	return 0;
}

/* /dev/videoN points into this image: stay loaded */
AU_EXTERN AU_EXPORT int AuDriverUnload(void* drv) {
	(void)drv;
	return 1;
}

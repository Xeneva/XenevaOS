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

#ifndef __AU_USB_VIDEO_HOST_H__
#define __AU_USB_VIDEO_HOST_H__

#include <stdint.h>
#include <aurora.h>

/*
 * Cameras on the kernel's own xHCI driver (KernelAA64/Usb/xhci.c, QEMU
 * virt). The kernel enumerates and configures a video class device and
 * keeps its configuration descriptor; the UVC class driver, loaded as
 * uvc.dll, picks it up through AuUsbVideoGetHost and drives it through
 * these calls. The calls have the semantics of the usb.h functions of the
 * same names (Drivers/USB/dwc2-otg/usb.h).
 */

typedef int (*AuUsbVideoPacketFn)(void* arg, const uint8_t* data, uint32_t len, int status);

typedef struct _au_usb_video_host_ {
	void* ctx;
	uint16_t vendor;
	uint16_t product;
	uint8_t speed;		/* xHCI speed id: 1 full, 2 low, 3 high, 4 super */
	uint8_t iproduct;	/* product string index */
	uint16_t cfg_len;
	const uint8_t* cfg; /* configuration descriptor, SET_CONFIGURATION done */
	uint32_t max_iso;	/* largest isochronous transfer the host streams */
	/* bytes moved, or a negative error */
	int (*control)(void* ctx, uint8_t request_type, uint8_t request, uint16_t value,
				   uint16_t index, void* data, uint16_t length);
	/* ep_desc: the 7 byte endpoint descriptor; NULL on failure */
	void* (*stream_open)(void* ctx, uint8_t iface, uint8_t alt, const uint8_t* ep_desc,
						 uint32_t xfer_len);
	int (*stream_reap)(void* stream, AuUsbVideoPacketFn fn, void* arg);
	void (*stream_close)(void* stream);
} AuUsbVideoHost;

/*
 * AuUsbVideoGetHost -- the index'th camera the kernel's xHCI driver
 * holds; 0 and *out filled, or -1 when there is none
 */
AU_EXTERN AU_EXPORT int AuUsbVideoGetHost(int index, AuUsbVideoHost* out);

#endif

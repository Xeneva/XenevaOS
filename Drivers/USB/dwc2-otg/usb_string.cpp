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
#include "usb.h"

/*
 * String descriptors (USB 2.0 9.6.7), for the DWC2 (Pi 3) and xHCI (Pi 5)
 * hosts alike: only usb_control_msg is needed.
 */

/**
 * @brief usb_get_string -- read string descriptor 'index' in the device's
 * first language (string descriptor 0 lists them) as printable ASCII;
 * anything outside ASCII becomes '?'
 * @return characters stored (out is always terminated), or a negative error
 */
int usb_get_string(usb_device_t* dev, uint8_t index, char* out, int len) {
	if (!out || len < 1)
		return USB_EIO;
	out[0] = 0;
	if (!index)
		return USB_ENODEV;
	uint8_t buf[255];
	int ret = usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
							  USB_REQ_GET_DESCRIPTOR, (uint16_t)(USB_DT_STRING << 8), 0, buf,
							  sizeof(buf));
	if (ret < 4 || buf[1] != USB_DT_STRING)
		return ret < 0 ? ret : USB_EIO;
	uint16_t lang = (uint16_t)(buf[2] | (buf[3] << 8));
	ret = usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
						  USB_REQ_GET_DESCRIPTOR, (uint16_t)((USB_DT_STRING << 8) | index), lang,
						  buf, sizeof(buf));
	if (ret < 2 || buf[1] != USB_DT_STRING)
		return ret < 0 ? ret : USB_EIO;
	int blen = buf[0] < ret ? buf[0] : ret;
	int n = 0;
	/* UTF-16LE after the 2 byte header */
	for (int i = 2; i + 1 < blen && n < len - 1; i += 2) {
		uint16_t c = (uint16_t)(buf[i] | (buf[i + 1] << 8));
		out[n++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
	}
	/* trailing blanks some firmware pads with */
	while (n > 0 && out[n - 1] == ' ')
		n--;
	out[n] = 0;
	return n;
}

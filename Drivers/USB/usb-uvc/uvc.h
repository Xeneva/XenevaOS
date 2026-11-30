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

#ifndef __USB_UVC_H__
#define __USB_UVC_H__

#include <stdint.h>
#include "../dwc2-otg/usb.h"

/*
 * USB Video Class driver, host independent.
 *
 * Written from the USB Device Class Definition for Video Devices 1.1/1.5
 * and its payload specifications (MJPEG, uncompressed, frame based). It
 * runs on any host that implements usb.h: usb_control_msg for the class
 * requests and the usb_stream_* calls for the video data. Built into
 * dwc2.dll (Pi 3) and dwc3.dll (Pi 5), and into uvc.dll on top of the
 * kernel's xHCI driver (QEMU virt).
 *
 * Nothing comes from the kernel heap: device state is static, the video
 * data lands in the host's transfer buffers and is copied once, into the
 * buffer of the process that reads /dev/videoN, by that process's read().
 * No thread either: read() reaps the host's completed transfers itself.
 */

/* class, subclasses */
#define UVC_CLASS_VIDEO		   0x0E
#define UVC_SC_VIDEOCONTROL	   0x01
#define UVC_SC_VIDEOSTREAMING  0x02

/* class specific descriptor types */
#define UVC_CS_INTERFACE 0x24
#define UVC_DT_SS_EP_COMP 0x30

/* VideoControl interface descriptor subtypes */
#define UVC_VC_HEADER 0x01

/* VideoStreaming interface descriptor subtypes */
#define UVC_VS_INPUT_HEADER		  0x01
#define UVC_VS_FORMAT_UNCOMPRESSED 0x04
#define UVC_VS_FRAME_UNCOMPRESSED  0x05
#define UVC_VS_FORMAT_MJPEG		  0x06
#define UVC_VS_FRAME_MJPEG		  0x07
#define UVC_VS_FORMAT_FRAME_BASED  0x10
#define UVC_VS_FRAME_FRAME_BASED   0x11

/* class requests */
#define UVC_SET_CUR 0x01
#define UVC_GET_CUR 0x81
#define UVC_GET_MAX 0x83
#define UVC_GET_DEF 0x87

/* VideoStreaming controls */
#define UVC_VS_PROBE_CONTROL  0x01
#define UVC_VS_COMMIT_CONTROL 0x02

/* video probe and commit control (UVC 1.5, 4.3.1.1) */
#define UVC_PROBE_LEN_10 26
#define UVC_PROBE_LEN_11 34
#define UVC_PROBE_LEN_15 48
#define UVC_PROBE_HINT		  0
#define UVC_PROBE_FORMAT	  2
#define UVC_PROBE_FRAME		  3
#define UVC_PROBE_INTERVAL	  4
#define UVC_PROBE_MAX_FRAME	  18
#define UVC_PROBE_MAX_PAYLOAD 22

/* payload header (UVC 1.5, 2.4.3.3) */
#define UVC_PH_FID (1u << 0)
#define UVC_PH_EOF (1u << 1)
#define UVC_PH_ERR (1u << 6)

#define UVC_MAX_DEVICES 4
#define UVC_MAX_MODES	48
#define UVC_MAX_ALTS	16

typedef struct {
	uint32_t fourcc;
	uint8_t format_index;
	uint8_t frame_index;
	uint16_t width;
	uint16_t height;
	uint32_t interval;
	uint32_t min_interval;
	uint32_t max_frame;
} uvc_mode_t;

typedef struct {
	uint8_t alt;
	uint32_t bytes; /* bytes per service interval */
	usb_endpoint_desc_t ep;
} uvc_alt_t;

/*
 * uvc_probe -- look for a video function in a configured device's
 * configuration descriptor and publish /dev/videoN for it
 * @return 1 when the device was taken
 */
extern int uvc_probe(usb_device_t* dev, const uint8_t* cfg, uint16_t total);

/* uvc_detach -- the device is gone: stop and forget it */
extern void uvc_detach(usb_device_t* dev);

/* uvc_count -- cameras attached */
extern int uvc_count();

#endif

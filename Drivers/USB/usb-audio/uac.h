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
#ifndef __USB_UAC_H__
#define __USB_UAC_H__

#include <stdint.h>
#include "../dwc2-otg/usb.h"

/*
 * USB Audio Class 1.0 / 2.0 playback (uac.cpp): a USB sound card,
 * headphone adapter or speaker becomes an Aurora sound card ("usb-audio")
 * that the sound layer prefers while it is plugged in. xHCI host only: it
 * needs usb_iso_out_*.
 */

/* class codes (USB Audio 1.0 A.1-A.5, 2.0 A.6-A.9) */
#define UAC_CLASS_AUDIO			   0x01
#define UAC_SC_AUDIOCONTROL		   0x01
#define UAC_SC_AUDIOSTREAMING	   0x02
#define UAC_VERSION_2			   0x20 /* bInterfaceProtocol */
#define UAC_CS_INTERFACE		   0x24
#define UAC_CS_ENDPOINT			   0x25

/* AudioControl descriptor subtypes */
#define UAC_INPUT_TERMINAL		   0x02
#define UAC_FEATURE_UNIT		   0x06
#define UAC2_CLOCK_SOURCE		   0x0A
#define UAC2_CLOCK_SELECTOR		   0x0B
#define UAC2_CLOCK_MULTIPLIER	   0x0C

/* AudioStreaming descriptor subtypes */
#define UAC_AS_GENERAL			   0x01
#define UAC_FORMAT_TYPE			   0x02
#define UAC_EP_GENERAL			   0x01
#define UAC_FORMAT_TYPE_I		   0x01
#define UAC_FORMAT_TYPE_I_PCM	   0x0001

/* requests: UAC1 SET_CUR/GET_CUR, UAC2 CUR (direction in bmRequestType) */
#define UAC_SET_CUR				   0x01
#define UAC_GET_CUR				   0x81
#define UAC2_CS_CUR				   0x01
#define UAC_EP_CS_ATTR_SAMPLE_RATE 0x01 /* UAC1 endpoint control, and its bmAttributes bit */
#define UAC2_CS_CONTROL_SAM_FREQ   0x01
#define UAC2_CX_CLOCK_SELECTOR	   0x01
#define UAC_FU_MUTE				   0x01

/**
 * @brief usb_audio_probe -- look at a configured device's configuration
 * and start playback on its best PCM output, if it has one
 */
extern void usb_audio_probe(usb_device_t* dev, uint8_t* cfg, uint16_t total);

/**
 * @brief usb_audio_detach -- the device left: the card goes away
 */
extern void usb_audio_detach(usb_device_t* dev);

/**
 * @brief usb_audio_poll -- keep the isochronous stream fed (the USB poll
 * thread); returns the next time (ms) it wants to run
 */
extern uint64_t usb_audio_poll(uint64_t now_ms);

#endif

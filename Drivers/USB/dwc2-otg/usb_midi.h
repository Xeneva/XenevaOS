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
#ifndef __DWC2_USB_MIDI_H__
#define __DWC2_USB_MIDI_H__

#include "usb.h"

/*
 * usb_midi_attach -- bind a MIDIStreaming interface's bulk IN endpoint
 * (called during enumeration); publishes /dev/midi on the first one
 */
extern void usb_midi_attach(usb_device_t* dev, usb_interface_desc_t* intf, usb_endpoint_desc_t* ep);

extern int usb_midi_count();

/*
 * usb_midi_detach -- the device left: stop polling it and tell readers
 * every note is off
 */
extern void usb_midi_detach(usb_device_t* dev);

extern void usb_midi_publish();

/*
 * usb_midi_screen_dump -- debug: take every queued event off the ring and
 * print it on screen (nobody may be reading /dev/midi meanwhile)
 */
extern void usb_midi_screen_dump();

/*
 * usb_midi_poll -- poll every endpoint that is due, from the HID thread
 * @return the next time (ms) a poll is due
 */
extern uint64_t usb_midi_poll(uint64_t now_ms);

#endif

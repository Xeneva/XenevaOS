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

#ifndef __AU_MIDI_H__
#define __AU_MIDI_H__

#include <stdint.h>

/*
 * /dev/midi -- MIDI input from USB MIDI devices. read() never blocks: it
 * returns whole AuMidiEvent records (0 bytes when nothing is pending).
 * SysEx and active sensing (0xFE) are not delivered.
 */
#define AU_MIDI_DEVICE "/dev/midi"

/* ioctl: fills an AuMidiStats */
#define AU_MIDI_IOCODE_GET_STATS 0x4D01

/* status high nibble of channel messages, channel in the low nibble */
#define AU_MIDI_NOTE_OFF	   0x80
#define AU_MIDI_NOTE_ON		   0x90
#define AU_MIDI_POLY_PRESSURE  0xA0
#define AU_MIDI_CONTROL_CHANGE 0xB0
#define AU_MIDI_PROGRAM_CHANGE 0xC0
#define AU_MIDI_CHAN_PRESSURE  0xD0
#define AU_MIDI_PITCH_BEND	   0xE0

typedef struct _au_midi_event_ {
	uint32_t time_ms; /* kernel time the packet was received */
	uint8_t port;	  /* device index << 4 | USB-MIDI cable number */
	uint8_t status;	  /* 0x80..0xFF; a note on with velocity 0 is a note off */
	uint8_t data1;
	uint8_t data2;	  /* 0 for one data byte messages */
} AuMidiEvent;

typedef struct _au_midi_stats_ {
	uint32_t devices;
	uint32_t pending;
	uint32_t dropped; /* events lost because nobody read them in time */
} AuMidiStats;

#endif

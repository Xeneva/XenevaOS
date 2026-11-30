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
#ifndef __PIANO_SYNTH_H__
#define __PIANO_SYNTH_H__

#include <stdint.h>

#define PN_KEYS 128

/* engine -> UI, written only by the audio thread; seq moves on every change */
typedef struct _pn_shared_ {
	uint32_t quit;
	uint32_t done;
	uint32_t seq;
	uint32_t voices;
	uint32_t sustain;
	int32_t midiDevices; /* -1: no /dev/midi */
	uint32_t soundOk;
	uint32_t lastNote;
	uint32_t lastVel;
	uint32_t volume;	 /* 0..127, CC 7 */
	uint32_t pad;		 /* 0..127, CC 1: the warm pad under the piano */
	/* the sound card, from AU_SOUND_GET_CARD_STATS (cardValid 0: none) */
	uint32_t cardValid;
	uint32_t cardRate, cardQueuedMs, cardLateUsb, cardLatePlayer, cardMaxGapMs;
	uint32_t usbTds, usbMissed, usbSkipped, usbOrphan, usbOrphanCc, usbErrors, usbErrorCc, usbRestarts;
	uint32_t devUac, devHighSpeed, devIntervalUs, devChannels, devBits, devMaxPacket, devSync, devRingMs;
	char cardName[32];
	uint8_t key[PN_KEYS]; /* velocity of a held key, 0 when up */
} PnShared;

extern PnShared g_pn;

static inline uint32_t PnLoad(const uint32_t* p) {
	return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

static inline void PnStore(uint32_t* p, uint32_t v) {
	__atomic_store_n(p, v, __ATOMIC_RELEASE);
}

/*
 * PianoSynthStart -- create the audio thread: it reads /dev/midi, plays the
 * piano model and streams it to /dev/sound
 */
extern void PianoSynthStart();

/*
 * PianoSynthStop -- stop the audio thread and wait for it to unregister
 */
extern void PianoSynthStop();

/*
 * PianoSend -- queue a MIDI message from the UI (mouse, computer keys)
 */
extern void PianoSend(uint8_t status, uint8_t data1, uint8_t data2);

/* the pad's level a toggle comes back to (CC 1 value) */
#define PN_PAD_DEFAULT_LEVEL 62

#endif

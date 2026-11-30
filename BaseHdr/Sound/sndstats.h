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
#ifndef __AU_SOUND_STATS_H__
#define __AU_SOUND_STATS_H__

#include <stdint.h>

/*
 * /dev/sound ioctl for players: how the card their audio goes to is
 * keeping up. XEFileIOControl.ulong_1 points to an AuSoundCardStats; the
 * kernel fills in the card's name, the card (USB audio only, for now) the
 * rest. The counters run from the card's start; max_gap_ms restarts at
 * every call.
 */
#define AU_SOUND_GET_CARD_STATS 115

typedef struct _au_sound_card_stats_ {
	char name[32];		  /* the card this player is heard on */
	uint32_t rate;		  /* the card's sample rate */
	uint32_t sync;		  /* USB endpoint synchronization: 1 async, 2 adaptive, 3 sync */
	uint32_t queued_ms;	  /* audio waiting in the card now, ring_ms included */
	uint32_t ring_ms;	  /* the part always queued on the device's endpoint */
	uint32_t late_usb;	  /* intervals sent without fresh data: refilled too late */
	uint32_t late_player; /* intervals of silence because the player wrote too late */
	uint32_t max_gap_ms;  /* longest time between two refills */
	uint32_t valid;		  /* the card filled the counters in */
	/* USB cards: where late_usb comes from (usb_iso_out_stats) */
	uint32_t usb_tds;
	uint32_t usb_missed;
	uint32_t usb_skipped;
	uint32_t usb_orphan;
	uint32_t usb_orphan_cc;
	uint32_t usb_errors;
	uint32_t usb_error_cc;
	uint32_t usb_restarts;
	/* USB cards: the device as it is being driven */
	uint32_t usb_uac;		  /* 1 or 2 */
	uint32_t usb_high_speed;  /* 0 full speed, 1 high speed */
	uint32_t usb_interval_us; /* one transfer per this */
	uint32_t usb_channels;
	uint32_t usb_bits;
	uint32_t usb_max_packet;  /* bytes per interval the endpoint takes */
} AuSoundCardStats;

#endif

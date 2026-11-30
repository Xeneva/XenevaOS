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
#include <Sound/sound.h>
#include <Sound/sndstats.h>
#include <timer.h>
#include <Hal/sched.h>
#include <Hal/cpu.h>
#include "../dwc2-otg/dwc2_hw.h"
#include "uac.h"

/*
 * USB Audio Class playback: a USB headphone adapter, sound card or speaker
 * as the Aurora sound card "usb-audio".
 *
 * Written from the USB Device Class Definition for Audio Devices 1.0 and
 * 2.0 and the Audio Data Formats 1.0/2.0 documents. Linux's sound/usb was
 * the reference for the order of things (stream.c parses the streaming
 * interfaces, clock.c sets the sample rate, endpoint.c brings the
 * endpoint up); no code is taken from it.
 *
 *   probe    every alternate setting of every AudioStreaming interface
 *            with an isochronous OUT data endpoint and PCM format type I
 *            is a candidate; the best one wins: stereo over more or fewer
 *            channels, 16 bit over 24 or 32, 48 kHz over 44.1 kHz.
 *   start    (endpoint.c snd_usb_endpoint_prepare) alternate setting 0
 *            first; UAC1: select the alternate setting, then the sample
 *            rate on the endpoint (SET_CUR SAMPLING_FREQ_CONTROL); UAC2:
 *            the sample rate on the clock source the terminal is clocked
 *            from (through selectors and multipliers), then the alternate
 *            setting. Feature units are unmuted.
 *   stream   one isochronous transfer per service interval, a ring of
 *            UAC_RING_MS of them always queued (usb_iso_out_*). Each one
 *            carries rate x interval frames, the fraction carried over in
 *            Q16.16 like Linux's next_packet_size, so 44.1 kHz at 1 ms is
 *            nine 44 frame packets and one 45 frame packet.
 *   data     the sound layer hands every card 48 kHz signed 16 bit stereo
 *            in 4096 byte blocks; write() queues them in a FIFO and waits
 *            while it is full, so the card's clock paces the player (the
 *            way the Pi 3 jack's rpisnd.dll does). The USB poll thread
 *            refills the transfers from the FIFO: resampled (linear) when
 *            the device does not run at 48 kHz, mixed down to mono or
 *            padded to more channels, widened to 24/32 bit subframes.
 *            Nothing to play is silence, never a stopped endpoint.
 *   refill   three pumps, whichever comes first (a try-lock keeps them
 *            apart): a UAC_TIMER_MS kernel timer, the USB poll thread every
 *            UAC_POLL_MS, and the player itself in write(). The timer runs
 *            from the tick whatever the scheduler does; a thread refills
 *            with interrupts masked, so it is never preempted holding the
 *            lock (which would lock the timer out for as long). A ring that
 *            ran dry anyway (an underrun: RP1's controller then waits for a
 *            restart, not a doorbell) is restarted by the poll thread at
 *            once, not after the 100 ms watchdog.
 *   stats    AU_SOUND_GET_CARD_STATS (Sound/sndstats.h, through the
 *            card's control): intervals sent without fresh data (refills
 *            too late), intervals of silence while a player was playing
 *            (the player too late), the longest gap between refills.
 *
 * Not done: asynchronous endpoints' feedback (the rate is the nominal one,
 * so such a device drifts by its clock error and slips a frame now and
 * then), capture, hardware volume (the volume is applied to the samples).
 * One USB audio device at a time.
 */

#define UAC_SRC_RATE		 48000u /* what the sound layer hands every card */
/*
 * Buffering, as the other cards do it (virtiosnd's "general" profile, the
 * Pi 3 jack's periods): in periods of what the sound layer hands every
 * card, one 4096 byte block of 1024 frames (21.3 ms).
 *
 *   period   1024 frames, 4096 bytes
 *   FIFO     UAC_PERIODS periods; write() waits while a whole one does not
 *            fit, so the card's clock paces the player
 *   ring     UAC_RING_MS more on the endpoint, refilled every UAC_POLL_MS
 *
 * A 16 ms ring with 256 frame writes, a 2 ms refill and 1 ms MIDI polls
 * lost intervals by the thousand on the Pi 5; this profile played clean.
 */
#define UAC_PERIOD_FRAMES	 1024u
#define UAC_PERIODS			 3u
#define UAC_FIFO_FRAMES		 4096u /* power of two, at least UAC_PERIODS periods */
#define UAC_FIFO_LIMIT		 (UAC_PERIOD_FRAMES * UAC_PERIODS) /* 64 ms */
/* queued on the endpoint: latency, and the refill deadline. 16 ms missed
 * services by the thousand on the Pi 5 (RP1) although refills came every
 * 6 ms; 32 ms played clean. The host never goes below its scheduling
 * threshold plus slack either way (usb_iso_out_depth_us is the real one). */
#define UAC_RING_MS			 32u
#define UAC_POLL_MS			 4u
#define UAC_TIMER_MS		 2u
#define UAC_WRITE_TIMEOUT_US 300000u
#define UAC_MAX_ALTS		 24
#define UAC_MAX_ENTITIES	 32
#define UAC_MAX_FEATURE		 8

typedef struct {
	uint8_t iface, alt;
	uint8_t channels, subframe, bits;
	uint8_t terminal; /* bTerminalLink */
	uint8_t pcm, have_format;
	uint8_t ep_rate_ctl; /* UAC1: the endpoint has a sampling frequency control */
	uint8_t sync;		 /* endpoint synchronization type */
	uint32_t rate;
	usb_endpoint_desc_t ep;
	int score;
} uac_alt_t;

/* AudioControl entities the clock lookup needs (UAC2) */
typedef struct {
	uint8_t id, subtype;
	uint8_t controls; /* clock source bmControls */
	uint8_t nsrc;
	uint8_t src[8]; /* selector inputs; terminal and multiplier: src[0] */
} uac_entity_t;

static uac_alt_t uac_alts[UAC_MAX_ALTS];
static int uac_nalts;
static uac_entity_t uac_ent[UAC_MAX_ENTITIES];
static int uac_nent;
static uint8_t uac_feature[UAC_MAX_FEATURE];
static int uac_nfeature;

static struct {
	usb_device_t* dev;
	uint8_t uac2, ctrl_iface;
	uac_alt_t fmt;
	usb_iso_out_t* stream;
	uint32_t interval_us;
	uint32_t frame_bytes;
	uint64_t td_frames_q16; /* frames per transfer, Q16.16 */
	uint64_t td_acc;
	uint32_t step_q16; /* source frames per device frame, Q16.16 */
	uint32_t pos_q16;
	int32_t prev[2], cur[2];
	volatile int ready;
	uint32_t underruns; /* silence while a player was playing: it wrote late */
	uint64_t stat_ms;
	uint64_t last_write_us; /* a player wrote this recently: silence is an underrun */
	uint64_t last_service_us;
	uint32_t max_gap_us;
	char product[48];
} uac;

/* one refill at a time: the poll thread and the writer both pump */
static volatile int uac_slock;

/* 48 kHz stereo S16 frames: write() produces, the poll thread consumes */
static int16_t uac_fifo[UAC_FIFO_FRAMES * 2];
static volatile uint32_t uac_head, uac_tail;
static volatile int uac_wlock; /* writers: the audio daemon and players alike */
static AuSound uac_card;
static volatile uint8_t uac_volume = 100;

/* ------------------------------------------------------------------
 * descriptors
 * ------------------------------------------------------------------ */

/* the rate to run a UAC1 format at: 48 kHz if it can, the sound layer's */
static uint32_t uac_pick_rate(const uint8_t* d, uint8_t len) {
	static const uint32_t pref[] = {48000, 44100, 96000, 32000};
	uint8_t n = d[7];
	if (n == 0) { /* continuous: lower and upper bound */
		if (len < 14)
			return 0;
		uint32_t lo = d[8] | (d[9] << 8) | ((uint32_t)d[10] << 16);
		uint32_t hi = d[11] | (d[12] << 8) | ((uint32_t)d[13] << 16);
		for (unsigned k = 0; k < sizeof(pref) / sizeof(pref[0]); k++)
			if (pref[k] >= lo && pref[k] <= hi)
				return pref[k];
		return hi;
	}
	if (len < 8u + 3u * n)
		return 0;
	for (unsigned k = 0; k < sizeof(pref) / sizeof(pref[0]); k++)
		for (uint8_t i = 0; i < n; i++)
			if ((uint32_t)(d[8 + 3 * i] | (d[9 + 3 * i] << 8) | ((uint32_t)d[10 + 3 * i] << 16)) ==
				pref[k])
				return pref[k];
	return d[8] | (d[9] << 8) | ((uint32_t)d[10] << 16);
}

static void uac_parse(uint8_t* cfg, uint16_t total) {
	uac_nalts = uac_nent = uac_nfeature = 0;
	uac.ctrl_iface = 0xFF;
	uac.uac2 = 0;
	uint8_t cls = 0, sub = 0;
	uac_alt_t* a = NULL;
	for (uint16_t off = 0; off + 2 <= total;) {
		uint8_t len = cfg[off];
		uint8_t type = cfg[off + 1];
		if (len < 2 || off + len > total)
			break;
		const uint8_t* d = &cfg[off];
		if (type == USB_DT_INTERFACE && len >= 9) {
			cls = d[5];
			sub = d[6];
			a = NULL;
			if (cls == UAC_CLASS_AUDIO && sub == UAC_SC_AUDIOCONTROL && uac.ctrl_iface == 0xFF) {
				uac.ctrl_iface = d[2];
				uac.uac2 = (d[7] == UAC_VERSION_2);
			}
			if (cls == UAC_CLASS_AUDIO && sub == UAC_SC_AUDIOSTREAMING && d[3] != 0 &&
				uac_nalts < UAC_MAX_ALTS) {
				a = &uac_alts[uac_nalts++];
				memset(a, 0, sizeof(uac_alt_t));
				a->iface = d[2];
				a->alt = d[3];
				a->score = -1;
			}
		} else if (type == UAC_CS_INTERFACE && cls == UAC_CLASS_AUDIO &&
				   sub == UAC_SC_AUDIOCONTROL && len >= 4) {
			uac_entity_t* e = uac_nent < UAC_MAX_ENTITIES ? &uac_ent[uac_nent] : NULL;
			switch (d[2]) {
			case UAC_INPUT_TERMINAL:
				if (e && len >= 8) {
					e->id = d[3];
					e->subtype = d[2];
					e->nsrc = uac.uac2 ? 1 : 0;
					e->src[0] = uac.uac2 ? d[7] : 0;
					uac_nent++;
				}
				break;
			case UAC2_CLOCK_SOURCE:
				if (e && len >= 8) {
					e->id = d[3];
					e->subtype = d[2];
					e->controls = d[5];
					uac_nent++;
				}
				break;
			case UAC2_CLOCK_SELECTOR:
				if (e && len >= 5) {
					e->id = d[3];
					e->subtype = d[2];
					e->nsrc = d[4] > 8 ? 8 : d[4];
					for (uint8_t i = 0; i < e->nsrc && 5u + i < len; i++)
						e->src[i] = d[5 + i];
					uac_nent++;
				}
				break;
			case UAC2_CLOCK_MULTIPLIER:
				if (e && len >= 5) {
					e->id = d[3];
					e->subtype = d[2];
					e->nsrc = 1;
					e->src[0] = d[4];
					uac_nent++;
				}
				break;
			case UAC_FEATURE_UNIT:
				if (uac_nfeature < UAC_MAX_FEATURE)
					uac_feature[uac_nfeature++] = d[3];
				break;
			}
		} else if (type == UAC_CS_INTERFACE && a && len >= 4) {
			if (d[2] == UAC_AS_GENERAL) {
				a->terminal = d[3];
				if (!uac.uac2 && len >= 7) {
					a->pcm = ((d[5] | (d[6] << 8)) == UAC_FORMAT_TYPE_I_PCM);
				} else if (uac.uac2 && len >= 11) {
					a->pcm = (d[5] == UAC_FORMAT_TYPE_I) && (d[6] & 1);
					a->channels = d[10];
				}
			} else if (d[2] == UAC_FORMAT_TYPE && d[3] == UAC_FORMAT_TYPE_I) {
				if (!uac.uac2 && len >= 8) {
					a->channels = d[4];
					a->subframe = d[5];
					a->bits = d[6];
					a->rate = uac_pick_rate(d, len);
					a->have_format = 1;
				} else if (uac.uac2 && len >= 6) {
					a->subframe = d[4];
					a->bits = d[5];
					/* the rate lives on the clock: try 48 kHz first */
					a->rate = UAC_SRC_RATE;
					a->have_format = 1;
				}
			}
		} else if (type == USB_DT_ENDPOINT && a && len >= 7) {
			/* isochronous OUT, usage "data" (a feedback endpoint is IN) */
			if ((d[3] & 3) == 1 && !(d[2] & USB_DIR_IN) && ((d[3] >> 4) & 3) == 0 &&
				!a->ep.bLength) {
				memcpy(&a->ep, d, sizeof(usb_endpoint_desc_t));
				a->sync = (d[3] >> 2) & 3;
			}
		} else if (type == UAC_CS_ENDPOINT && a && len >= 4 && d[2] == UAC_EP_GENERAL) {
			a->ep_rate_ctl = d[3] & UAC_EP_CS_ATTR_SAMPLE_RATE;
		}
		off += len;
	}
}

/* the service interval of an isochronous endpoint (USB 2.0 9.6.6) */
static uint32_t uac_interval_us(usb_device_t* dev, const usb_endpoint_desc_t* ep) {
	uint32_t b = ep->bInterval ? ep->bInterval : 1;
	if (b > 16)
		b = 16;
	return (dev->speed == DWC2_SPEED_HIGH ? 125u : 1000u) << (b - 1);
}

static uac_alt_t* uac_best(usb_device_t* dev) {
	uac_alt_t* best = NULL;
	for (int i = 0; i < uac_nalts; i++) {
		uac_alt_t* a = &uac_alts[i];
		if (!a->pcm || !a->have_format || !a->ep.bLength || !a->channels || !a->rate ||
			(a->subframe != 2 && a->subframe != 3 && a->subframe != 4))
			continue;
		/* the endpoint must carry an interval's frames (plus the odd one) */
		uint32_t cap = (a->ep.wMaxPacketSize & 0x7FF) * (1u + ((a->ep.wMaxPacketSize >> 11) & 3));
		uint64_t frames = ((uint64_t)a->rate * uac_interval_us(dev, &a->ep) + 999999) / 1000000;
		if ((frames + 1) * a->channels * a->subframe > cap &&
			frames * a->channels * a->subframe > cap)
			continue;
		a->score = (a->channels == 2 ? 100 : (a->channels > 2 ? 60 : 30)) +
				   (a->subframe == 2 ? 20 : (a->subframe == 3 ? 12 : 8)) +
				   (a->rate == 48000 ? 10 : (a->rate == 44100 ? 5 : 0));
		if (!best || a->score > best->score)
			best = a;
	}
	return best;
}

/* ------------------------------------------------------------------
 * class requests
 * ------------------------------------------------------------------ */

static uac_entity_t* uac_entity(uint8_t id) {
	for (int i = 0; i < uac_nent; i++)
		if (uac_ent[i].id == id)
			return &uac_ent[i];
	return NULL;
}

/* UAC2: the clock source behind a terminal, through selectors (their
 * current input) and multipliers (clock.c __uac_clock_find_source) */
static int uac2_find_clock(uint8_t terminal) {
	uac_entity_t* e = uac_entity(terminal);
	if (!e || e->subtype != UAC_INPUT_TERMINAL || !e->nsrc)
		return -1;
	uint8_t id = e->src[0];
	for (int depth = 0; depth < 8; depth++) {
		e = uac_entity(id);
		if (!e)
			return -1;
		if (e->subtype == UAC2_CLOCK_SOURCE)
			return e->id;
		if (e->subtype == UAC2_CLOCK_MULTIPLIER) {
			id = e->src[0];
		} else if (e->subtype == UAC2_CLOCK_SELECTOR && e->nsrc) {
			uint8_t pin = 0;
			int r = usb_control_msg(uac.dev,
									USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
									UAC2_CS_CUR,
									UAC2_CX_CLOCK_SELECTOR << 8,
									(uint16_t)((e->id << 8) | uac.ctrl_iface),
									&pin,
									1);
			id = (r == 1 && pin >= 1 && pin <= e->nsrc) ? e->src[pin - 1] : e->src[0];
		} else {
			return -1;
		}
	}
	return -1;
}

static uint32_t uac2_get_rate(uint8_t clock) {
	uint8_t data[4] = {0, 0, 0, 0};
	int r = usb_control_msg(uac.dev,
							USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
							UAC2_CS_CUR,
							UAC2_CS_CONTROL_SAM_FREQ << 8,
							(uint16_t)((clock << 8) | uac.ctrl_iface),
							data,
							sizeof(data));
	if (r != 4)
		return 0;
	return data[0] | (data[1] << 8) | ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

/* clock.c set_sample_rate_v2v3: only a host programmable clock is set */
static void uac2_set_rate(uac_alt_t* f) {
	int clock = uac2_find_clock(f->terminal);
	if (clock < 0) {
		AuTextOut("[usb-audio]: no clock source found for terminal %d, keeping %d Hz \r\n",
				  (uint64_t)f->terminal,
				  (uint64_t)f->rate);
		return;
	}
	uac_entity_t* e = uac_entity((uint8_t)clock);
	if (e && (e->controls & 3) == 3) {
		static const uint32_t tries[] = {48000, 44100, 96000};
		for (unsigned k = 0; k < sizeof(tries) / sizeof(tries[0]); k++) {
			uint32_t r = tries[k];
			uint8_t data[4] = {
				(uint8_t)r, (uint8_t)(r >> 8), (uint8_t)(r >> 16), (uint8_t)(r >> 24)};
			if (usb_control_msg(uac.dev,
								USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
								UAC2_CS_CUR,
								UAC2_CS_CONTROL_SAM_FREQ << 8,
								(uint16_t)((clock << 8) | uac.ctrl_iface),
								data,
								sizeof(data)) >= 0)
				break;
		}
	}
	/* what the clock runs at now, set by us or fixed */
	uint32_t cur = uac2_get_rate((uint8_t)clock);
	if (cur >= 8000 && cur <= 384000)
		f->rate = cur;
}

/* clock.c set_sample_rate_v1: SET_CUR on the endpoint, if it has the control */
static void uac1_set_rate(uac_alt_t* f) {
	if (!f->ep_rate_ctl)
		return;
	uint32_t r = f->rate;
	uint8_t data[3] = {(uint8_t)r, (uint8_t)(r >> 8), (uint8_t)(r >> 16)};
	if (usb_control_msg(uac.dev,
						USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_ENDPOINT,
						UAC_SET_CUR,
						UAC_EP_CS_ATTR_SAMPLE_RATE << 8,
						f->ep.bEndpointAddress,
						data,
						sizeof(data)) < 0) {
		AuTextOut("[usb-audio]: device refused %d Hz \r\n", (uint64_t)r);
		return;
	}
	/* read back; many devices cannot, which is not an error */
	if (usb_control_msg(uac.dev,
						USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_ENDPOINT,
						UAC_GET_CUR,
						UAC_EP_CS_ATTR_SAMPLE_RATE << 8,
						f->ep.bEndpointAddress,
						data,
						sizeof(data)) == 3) {
		uint32_t cur = data[0] | (data[1] << 8) | ((uint32_t)data[2] << 16);
		if (cur >= 8000 && cur <= 384000 && cur != r) {
			AuTextOut("[usb-audio]: device runs at %d Hz, not %d \r\n", (uint64_t)cur, (uint64_t)r);
			f->rate = cur;
		}
	}
}

/* master mute off on every feature unit; a STALL just means no control */
static void uac_unmute() {
	for (int i = 0; i < uac_nfeature; i++) {
		uint8_t off = 0;
		usb_control_msg(uac.dev,
						USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
						UAC_SET_CUR,
						UAC_FU_MUTE << 8,
						(uint16_t)((uac_feature[i] << 8) | uac.ctrl_iface),
						&off,
						1);
	}
}

/* ------------------------------------------------------------------
 * data path
 * ------------------------------------------------------------------ */

static inline void uac_pop(int32_t* lr) {
	uint32_t t = uac_tail;
	const int16_t* f = &uac_fifo[(t & (UAC_FIFO_FRAMES - 1)) * 2];
	lr[0] = f[0];
	lr[1] = f[1];
	__atomic_store_n(&uac_tail, t + 1, __ATOMIC_RELEASE);
}

static inline uint8_t* uac_put(uint8_t* p, int32_t s, uint8_t subframe) {
	uint32_t v = (uint32_t)s << ((subframe - 2) * 8); /* left justified */
	for (uint8_t b = 0; b < subframe; b++)
		*p++ = (uint8_t)(v >> (8 * b));
	return p;
}

/* one transfer's worth of frames (usb_iso_out_service, the poll thread) */
static uint32_t uac_fill(void* arg, uint8_t* buf, uint32_t max) {
	(void)arg;
	uac.td_acc += uac.td_frames_q16;
	uint32_t n = (uint32_t)(uac.td_acc >> 16);
	uac.td_acc &= 0xFFFF;
	if (n * uac.frame_bytes > max)
		n = max / uac.frame_bytes;
	uint32_t bytes = n * uac.frame_bytes;

	bool same = uac.fmt.rate == UAC_SRC_RATE;
	uint32_t avail = __atomic_load_n(&uac_head, __ATOMIC_ACQUIRE) - uac_tail;
	uint32_t need =
		same ? n : (uint32_t)(((uint64_t)uac.pos_q16 + (uint64_t)n * uac.step_q16) >> 16) + 1;
	if (!uac.ready || avail < need) {
		/* nothing (idle) or not enough (late writer): a whole interval of
		 * silence rather than a broken one */
		if (uac.ready && (avail || dwc2_now_us() - uac.last_write_us < 100000))
			uac.underruns++;
		memset(buf, 0, bytes);
		return bytes;
	}
	uint32_t vol = uac_volume;
	uint8_t ch = uac.fmt.channels;
	uint8_t sf = uac.fmt.subframe;
	uint8_t* p = buf;
	for (uint32_t i = 0; i < n; i++) {
		int32_t lr[2];
		if (same) {
			uac_pop(lr);
		} else {
			while (uac.pos_q16 >= 0x10000) {
				uac.prev[0] = uac.cur[0];
				uac.prev[1] = uac.cur[1];
				uac_pop(uac.cur);
				uac.pos_q16 -= 0x10000;
			}
			int64_t frac = uac.pos_q16;
			lr[0] = uac.prev[0] + (int32_t)(((int64_t)(uac.cur[0] - uac.prev[0]) * frac) >> 16);
			lr[1] = uac.prev[1] + (int32_t)(((int64_t)(uac.cur[1] - uac.prev[1]) * frac) >> 16);
			uac.pos_q16 += uac.step_q16;
		}
		if (vol < 100) {
			lr[0] = lr[0] * (int32_t)vol / 100;
			lr[1] = lr[1] * (int32_t)vol / 100;
		}
		if (ch == 1) {
			p = uac_put(p, (lr[0] + lr[1]) / 2, sf);
		} else {
			p = uac_put(p, lr[0], sf);
			p = uac_put(p, lr[1], sf);
			for (uint8_t c = 2; c < ch; c++)
				p = uac_put(p, 0, sf);
		}
	}
	return bytes;
}

/* refill what the endpoint has sent, unless the other pump is at it */
static inline uint64_t uac_irq_save() {
	uint64_t daif;
	__asm__ volatile("mrs %0, daif\n msr daifset, #2" : "=r"(daif)::"memory");
	return daif;
}

static inline void uac_irq_restore(uint64_t daif) {
	__asm__ volatile("msr daif, %0" ::"r"(daif) : "memory");
}

/* refill what the endpoint has sent, unless another pump is at it. Never
 * waits: the timer calls it too. Interrupts stay masked for the few tens
 * of microseconds it takes, so no thread is ever preempted holding it. */
static void uac_service() {
	uint64_t daif = uac_irq_save();
	if (!__atomic_exchange_n(&uac_slock, 1, __ATOMIC_ACQUIRE)) {
		if (uac.stream && uac.ready) {
			uint64_t now = dwc2_now_us();
			if (uac.last_service_us && now - uac.last_service_us > uac.max_gap_us)
				uac.max_gap_us = (uint32_t)(now - uac.last_service_us);
			uac.last_service_us = now;
			usb_iso_out_refill(uac.stream);
		}
		__atomic_store_n(&uac_slock, 0, __ATOMIC_RELEASE);
	}
	uac_irq_restore(daif);
}

/* the pump that no scheduling can hold off */
static void uac_timer(void* param) {
	(void)param;
	uac_service();
}

/* a stuck endpoint (underrun, no completions) is restarted: that waits on
 * controller commands, so only the poll thread does it */
static void uac_recover() {
	if (__atomic_exchange_n(&uac_slock, 1, __ATOMIC_ACQUIRE))
		return;
	if (uac.stream && uac.ready)
		usb_iso_out_recover(uac.stream);
	__atomic_store_n(&uac_slock, 0, __ATOMIC_RELEASE);
}

/* AuSound write: 48 kHz S16 stereo into the FIFO, waiting while it is full */
static int uac_write(uint8_t* buffer, size_t length) {
	if (!uac.ready || !buffer)
		return 1;
	uac.last_write_us = dwc2_now_us();
	/* the player is a second pump: it runs whether or not the poll thread
	 * gets the CPU */
	uac_service();
	const int16_t* in = (const int16_t*)buffer;
	uint32_t frames = (uint32_t)(length / 4);
	if (frames > UAC_FIFO_LIMIT)
		frames = UAC_FIFO_LIMIT;
	uint64_t start = dwc2_now_us();
	for (;;) {
		if (!uac.ready)
			return 1;
		if (!__atomic_exchange_n(&uac_wlock, 1, __ATOMIC_ACQUIRE)) {
			uint32_t h = uac_head;
			if (h - __atomic_load_n(&uac_tail, __ATOMIC_ACQUIRE) + frames <= UAC_FIFO_LIMIT) {
				for (uint32_t i = 0; i < frames; i++) {
					int16_t* f = &uac_fifo[((h + i) & (UAC_FIFO_FRAMES - 1)) * 2];
					f[0] = in[2 * i];
					f[1] = in[2 * i + 1];
				}
				__atomic_store_n(&uac_head, h + frames, __ATOMIC_RELEASE);
				__atomic_store_n(&uac_wlock, 0, __ATOMIC_RELEASE);
				return 0;
			}
			__atomic_store_n(&uac_wlock, 0, __ATOMIC_RELEASE);
		}
		if (dwc2_now_us() - start > UAC_WRITE_TIMEOUT_US) {
			UARTDebugOut("[usb-audio]: stream not draining, block dropped \r\n");
			return 1;
		}
		/* sleep, letting the scheduler hand the BKL to others */
		if (AuSchedYieldMs(2) < 0)
			AA64SleepUS(2000);
		uac_service();
	}
}

static int uac_read(uint8_t* buffer, size_t length) {
	(void)buffer;
	(void)length;
	return 0;
}

/* the stream runs for good (silence when idle): no click at start/stop */
static int uac_start_output() {
	return 0;
}

static int uac_stop_output() {
	return 0;
}

static int uac_set_vol(uint8_t vol) {
	uac_volume = vol > 100 ? 100 : vol;
	return 0;
}

static int uac_control(void* data, int code) {
	if (code != AU_SOUND_GET_CARD_STATS || !data || !uac.ready)
		return -1;
	AuSoundCardStats* st = (AuSoundCardStats*)data;
	st->rate = uac.fmt.rate;
	st->sync = uac.fmt.sync;
	uint32_t fifo = __atomic_load_n(&uac_head, __ATOMIC_ACQUIRE) - uac_tail;
	st->ring_ms = usb_iso_out_depth_us(uac.stream) / 1000u;
	st->queued_ms = fifo * 1000u / UAC_SRC_RATE + st->ring_ms;
	st->late_usb = usb_iso_out_missed(uac.stream);
	usb_iso_out_stats_t hs;
	usb_iso_out_stats(uac.stream, &hs);
	st->usb_tds = hs.tds;
	st->usb_missed = hs.missed;
	st->usb_skipped = hs.skipped;
	st->usb_orphan = hs.orphan;
	st->usb_orphan_cc = hs.orphan_cc;
	st->usb_errors = hs.errors;
	st->usb_error_cc = hs.error_cc;
	st->usb_restarts = hs.restarts;
	st->usb_uac = uac.uac2 ? 2 : 1;
	st->usb_high_speed = uac.dev && uac.dev->speed == DWC2_SPEED_HIGH;
	st->usb_interval_us = uac.interval_us;
	st->usb_channels = uac.fmt.channels;
	st->usb_bits = uac.fmt.bits;
	st->usb_max_packet = (uac.fmt.ep.wMaxPacketSize & 0x7FF) * (1u + ((uac.fmt.ep.wMaxPacketSize >> 11) & 3));
	st->late_player = uac.underruns;
	st->max_gap_ms = uac.max_gap_us / 1000u;
	uac.max_gap_us = 0;
	st->valid = 1;
	return 0;
}

/* ------------------------------------------------------------------
 * attach / detach / poll
 * ------------------------------------------------------------------ */

static const char* uac_sync_name(uint8_t sync) {
	switch (sync) {
	case 1:
		return "asynchronous";
	case 2:
		return "adaptive";
	case 3:
		return "synchronous";
	default:
		return "no sync";
	}
}

static void uac_pacing() {
	uac.frame_bytes = (uint32_t)uac.fmt.channels * uac.fmt.subframe;
	uac.td_frames_q16 = ((uint64_t)uac.fmt.rate * uac.interval_us << 16) / 1000000u;
	uac.td_acc = 0;
	uac.step_q16 = (uint32_t)(((uint64_t)UAC_SRC_RATE << 16) / uac.fmt.rate);
	uac.pos_q16 = 0x10000;
	uac.prev[0] = uac.prev[1] = uac.cur[0] = uac.cur[1] = 0;
}

void usb_audio_probe(usb_device_t* dev, uint8_t* cfg, uint16_t total) {
	if (uac.dev)
		return; /* one USB audio device at a time */
	uac.dev = dev;
	uac_parse(cfg, total);
	if (uac.ctrl_iface == 0xFF) {
		uac.dev = NULL;
		return; /* not an audio device */
	}
	uac_alt_t* best = uac_best(dev);
	if (!best) {
		/* microphones, MIDI-only audio class devices and the like */
		UARTDebugOut("[usb-audio]: device %d: no PCM output it can play \r\n", dev->address);
		uac.dev = NULL;
		return;
	}
	uac.fmt = *best;
	uac.interval_us = uac_interval_us(dev, &uac.fmt.ep);
	if (usb_get_string(dev, dev->desc.iProduct, uac.product, sizeof(uac.product)) <= 0)
		memcpy(uac.product, "USB audio", 10);

	/* endpoint.c snd_usb_endpoint_prepare: alternate setting 0 first */
	usb_control_msg(dev,
					USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_INTERFACE,
					11 /* SET_INTERFACE */,
					0,
					uac.fmt.iface,
					NULL,
					0);
	/* UAC2: the rate before the alternate setting */
	if (uac.uac2)
		uac2_set_rate(&uac.fmt);
	uac_pacing();
	uac_head = uac_tail = 0;
	uac.ready = 0;
	uint32_t ntd = (UAC_RING_MS * 1000u) / uac.interval_us;
	uac.stream =
		usb_iso_out_open(dev, uac.fmt.iface, uac.fmt.alt, &uac.fmt.ep, ntd, uac_fill, NULL);
	if (!uac.stream) {
		AuTextOut("[usb-audio]: %s: the isochronous endpoint did not start \r\n", uac.product);
		uac.dev = NULL;
		return;
	}
	/* UAC1: the rate after the alternate setting, on the endpoint */
	if (!uac.uac2) {
		uint32_t asked = uac.fmt.rate;
		uac1_set_rate(&uac.fmt);
		if (uac.fmt.rate != asked)
			uac_pacing();
	}
	if (usb_iso_out_interval_us(uac.stream) &&
		usb_iso_out_interval_us(uac.stream) != uac.interval_us) {
		uac.interval_us = usb_iso_out_interval_us(uac.stream);
		uac_pacing();
	}
	uac_unmute();

	memset(&uac_card, 0, sizeof(uac_card));
	memcpy(uac_card.name, "usb-audio", 10);
	uac_card.write = uac_write;
	uac_card.read = uac_read;
	uac_card.start_output = uac_start_output;
	uac_card.stop_output = uac_stop_output;
	uac_card.set_vol = uac_set_vol;
	uac_card.control = uac_control;
	uac_card._force_write = true;
	uac.underruns = 0;
	uac.stat_ms = 0;
	uac.last_write_us = 0;
	uac.last_service_us = 0;
	uac.max_gap_us = 0;
	uac.ready = 1;
	/* the timer pump, started once; it does nothing while no stream runs */
	static int timer_started;
	if (!timer_started && AuroraTimerStartPeriodic(UAC_TIMER_MS, uac_timer, NULL) >= 0)
		timer_started = 1;
	if (AuSoundRegisterCard(&uac_card)) {
		uac.ready = 0;
		usb_iso_out_close(uac.stream, false);
		uac.stream = NULL;
		uac.dev = NULL;
		AuTextOut("[usb-audio]: the sound layer refused the card \r\n");
		return;
	}
	AuTextOut("[usb-audio]: \"%s\": UAC%d, %d ch, %d bit, %d Hz \r\n",
			  uac.product,
			  (uint64_t)(uac.uac2 ? 2 : 1),
			  (uint64_t)uac.fmt.channels,
			  (uint64_t)uac.fmt.bits,
			  (uint64_t)uac.fmt.rate);
	AuTextOut("[usb-audio]: interface %d alt %d, endpoint %x (%s), %d us interval, %d ms ring \r\n",
			  (uint64_t)uac.fmt.iface,
			  (uint64_t)uac.fmt.alt,
			  (uint64_t)uac.fmt.ep.bEndpointAddress,
			  uac_sync_name(uac.fmt.sync),
			  (uint64_t)uac.interval_us,
			  (uint64_t)(usb_iso_out_depth_us(uac.stream) / 1000u));
	if (uac.fmt.sync == 1)
		AuTextOut("[usb-audio]: asynchronous endpoint, no feedback yet: nominal rate \r\n");
}

void usb_audio_detach(usb_device_t* dev) {
	if (!uac.dev || uac.dev != dev)
		return;
	uac.ready = 0;
	AuSoundUnregisterCard(&uac_card);
	/* a player may be refilling right now */
	while (__atomic_exchange_n(&uac_slock, 1, __ATOMIC_ACQUIRE))
		dwc2_delay_us(100);
	usb_iso_out_close(uac.stream, true);
	uac.stream = NULL;
	uac.dev = NULL;
	__atomic_store_n(&uac_slock, 0, __ATOMIC_RELEASE);
	AuTextOut("[usb-audio]: %s unplugged \r\n", uac.product);
}

uint64_t usb_audio_poll(uint64_t now_ms) {
	if (!uac.stream)
		return now_ms + 1000;
	uac_recover();
	uac_service();
	if (!uac.stat_ms)
		uac.stat_ms = now_ms;
	if (now_ms - uac.stat_ms >= 5000) {
		UARTDebugOut("[usb-audio]: late USB %d, late player %d (since start) \r\n",
					 usb_iso_out_missed(uac.stream),
					 uac.underruns);
		uac.stat_ms = now_ms;
	}
	return now_ms + UAC_POLL_MS;
}

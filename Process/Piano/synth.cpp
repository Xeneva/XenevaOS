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
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <_xeneva.h>
#include <sys/_kefile.h>
#include <sys/_keproc.h>
#include <sys/_ketime.h>
#include <sys/iocodes.h>
#include <Drivers/midi.h>
#include <Sound/sndstats.h>
#include "synth.h"

/*
 * Piano engine: additive model of struck strings. Each voice sums stretched
 * (inharmonic) partials with a fast "prompt" and a slow "aftersound" decay,
 * the two lowest partials doubled by a slightly sharp second string, plus a
 * filtered hammer thump. Dampers, sustain pedal, pitch bend and a small
 * stereo room. Nothing is allocated: every buffer is static.
 *
 * Warm pad, layered under the piano (MIDI CC 1 sets its level, the UI's M
 * key toggles it): per note three detuned stacks of soft harmonics (a slow
 * chorus), panned left, centre and right, through a gentle low-pass. It
 * swells in (~0.35 s), holds while the key or the sustain pedal does,
 * and fades over ~1.2 s, with more of it sent to the room than the piano.
 *
 * Nothing is ever cut mid-waveform: a stolen piano voice moves to a fade
 * slot and dies away in 6 ms, a re-struck string fades its old strike in
 * 80 ms, and a pad voice that is played again (or taken over by another
 * note) keeps its phase and level and glides to its new target.
 */

#define PN_RATE		   48000
#define PN_BLOCK	   1024 /* frames per /dev/sound write: 4096 bytes, 21.3 ms */
/* every card gets the sound layer's general block, 1024 frames: smaller
 * writes on a USB card (256 frames) lost intervals on the Pi 5. Set this
 * to 256 to try low latency again. */
#define PN_BLOCK_USB   PN_BLOCK
#define PN_LEAD_USB	   PN_LEAD
#define PN_IDLE_FRAMES (3 * 48000)
#define PN_LEAD		   2	/* blocks kept queued ahead of the device */
#define PN_VOICES	   24
#define PN_HARMONICS   16
/* a grand's unison: one string in the deep bass, two in the tenor, three
 * above; the extra strings, tuned a little apart, carry the lowest
 * PN_UNISON partials (where the beating and the two-stage decay are heard) */
#define PN_UNISON	   6
#define PN_STRINGS	   3
#define PN_PARTIALS	   (PN_HARMONICS + PN_UNISON * (PN_STRINGS - 1))
#define PN_SINE_BITS   12
#define PN_SINE_SIZE   (1 << PN_SINE_BITS)
#define PN_SILENT	   1.0e-5f
#define PN_PI		   3.14159265f
#define PN_LN1000	   6.9077553f /* -60 dB */
#define PN_ATTACK_STEP (1.0f / 72.0f) /* 1.5 ms onset ramp */
#define PN_UI_RING	   256
#define PN_GAIN		   0.58f /* three strings and a hall tail: the same loudness as before */
#define PN_LIMIT	   0.85f
#define PN_SUB		   32 /* partial envelopes step every 32 samples */
#define PN_RVB_IN	   0.028f
#define PN_RVB_WET	   0.30f
#define PN_IDLE_BLOCKS 150 /* ~3 s of silence: stop running the room */
#define PN_FADES	   8	  /* stolen piano voices die away here */
#define PN_STEAL_FADE  0.006f /* seconds */
#define PN_PADS		   12
#define PN_PAD_DETUNE  3
#define PN_PAD_HARM	   5
#define PN_PAD_OSC	   (PN_PAD_DETUNE * PN_PAD_HARM)
#define PN_PAD_ATTACK  0.35f /* seconds to ~63% */
#define PN_PAD_RELEASE 0.70f
#define PN_PAD_XFADE   0.25f /* a new chord fades out the released one */
#define PN_PAD_DEFAULT PN_PAD_DEFAULT_LEVEL /* CC 1 value the pad starts at */
#define PN_PAD_RVB	   1.4f	 /* the pad's room send against the piano's */

typedef struct {
	uint8_t active;
	uint8_t note;
	uint8_t held;  /* key still down */
	uint8_t pedal; /* released while the sustain pedal holds it */
	int np;
	float gain;	   /* damper envelope */
	float rel;	   /* per sample damper factor, 1 while undamped */
	float attack;
	float panL, panR;
	float noise, noiseDec, noiseCoef, noiseLp;
	uint32_t seed;
	uint32_t age;
	uint32_t phase[PN_PARTIALS];
	uint32_t base[PN_PARTIALS]; /* phase step before pitch bend */
	uint32_t inc[PN_PARTIALS];
	float a1[PN_PARTIALS], e1[PN_PARTIALS]; /* prompt sound, decay per PN_SUB */
	float a2[PN_PARTIALS], e2[PN_PARTIALS]; /* aftersound */
} PnVoice;

typedef struct {
	float* buf;
	int len;
	int pos;
	float lp;
} PnDelay;

/* one pad note: PN_PAD_DETUNE stacks of PN_PAD_HARM harmonics */
typedef struct {
	uint8_t active;
	uint8_t note;
	uint8_t held;
	uint8_t pedal;
	float env;	  /* follows target: attack up, release down, never a jump */
	float target; /* level while sounding, 0 once let go */
	float sus;	  /* where the held level settles */
	float relRate; /* release per sample: normal, or the chord crossfade */
	float lpCoef; /* low-pass: brighter for harder playing */
	float lpL, lpR;
	uint32_t age;
	uint32_t phase[PN_PAD_OSC];
	uint32_t base[PN_PAD_OSC];
	uint32_t inc[PN_PAD_OSC];
	float amp[PN_PAD_OSC];
} PnPad;

PnShared g_pn;
/* PN_VOICES to play on, then PN_FADES for stolen voices dying away */
static PnVoice pn_voice[PN_VOICES + PN_FADES];
static PnPad pn_pad[PN_PADS];
static float pn_padL[PN_BLOCK], pn_padR[PN_BLOCK];
static float pn_pad_mix;	   /* from CC 1 */
static float pn_pad_mix_cur; /* follows pn_pad_mix sample by sample: no click */
static float pn_padtmp[PN_PAD_DETUNE][PN_BLOCK];
static float pn_pad_att, pn_pad_rel, pn_pad_xfade;
/* master: a warm top (one-pole 10 kHz), and the sustain pedal's
 * sympathetic resonance as more room */
static float pn_warmL, pn_warmR, pn_warm;
static float pn_send_cur = 1.0f;
static float pn_sine[PN_SINE_SIZE];
static int pn_block = PN_BLOCK; /* frames per write, multiple of PN_SUB */
static uint32_t pn_lead = PN_LEAD;
static float pn_vbuf[PN_BLOCK];
static float pn_mixL[PN_BLOCK], pn_mixR[PN_BLOCK];
static int16_t pn_out[PN_BLOCK * 2];
static uint32_t pn_age;
static float pn_bend = 1.0f;
static int pn_pedal;
static float pn_master = 0.8f;
static float pn_limit_env;
static float pn_limit_rel;
static int pn_snd = -1;
static int pn_midi = -1;

static uint8_t pn_ring[PN_UI_RING][3];
static uint32_t pn_ring_w, pn_ring_r;

/* Schroeder room: 4 damped combs into 2 allpasses per side, at 48 kHz */
static const int pn_comb_len[4] = {1214, 1293, 1390, 1476};
static const int pn_ap_len[2] = {605, 480};
#define PN_STEREO_SPREAD 25
static float pn_rvb_mem[2 * (1214 + 1293 + 1390 + 1476 + 605 + 480) + 12 * PN_STEREO_SPREAD];
static PnDelay pn_comb[2][4], pn_ap[2][2];

/* ------------------------------------------------------------------ */

/* XEClib has no exp/powf: 2^x and log2 for setup work (never per sample) */
static double PnExp2(double x) {
	if (x < -1000.0)
		return 0;
	int i = (int)(x < 0 ? x - 0.5 : x + 0.5);
	double t = (x - i) * 0.69314718055994531;
	double p = 1 + t * (1 + t * (0.5 + t * (1 / 6.0 + t * (1 / 24.0 + t * (1 / 120.0 + t * (1 / 720.0 + t / 5040.0))))));
	union {
		double d;
		uint64_t u;
	} v;
	v.u = (uint64_t)(i + 1023) << 52;
	return p * v.d;
}

static double PnLog2(double x) {
	union {
		double d;
		uint64_t u;
	} v;
	v.d = x;
	int e = (int)((v.u >> 52) & 0x7FF) - 1023;
	v.u = (v.u & 0xFFFFFFFFFFFFFull) | 0x3FF0000000000000ull;
	double s = (v.d - 1) / (v.d + 1), s2 = s * s;
	double ln = 2 * s * (1 + s2 * (1 / 3.0 + s2 * (1 / 5.0 + s2 * (1 / 7.0 + s2 * (1 / 9.0 + s2 / 11.0)))));
	return e + ln * 1.4426950408889634;
}

static inline float PnExp(double x) {
	return (float)PnExp2(x * 1.4426950408889634);
}

static inline float PnPow(double a, double b) {
	return a > 0 ? (float)PnExp2(b * PnLog2(a)) : 0.0f;
}

static void PnReverbInit() {
	float* p = pn_rvb_mem;
	memset(pn_rvb_mem, 0, sizeof(pn_rvb_mem));
	for (int s = 0; s < 2; s++) {
		for (int c = 0; c < 4; c++) {
			pn_comb[s][c].buf = p;
			pn_comb[s][c].len = pn_comb_len[c] + s * PN_STEREO_SPREAD;
			pn_comb[s][c].pos = 0;
			pn_comb[s][c].lp = 0;
			p += pn_comb[s][c].len;
		}
		for (int a = 0; a < 2; a++) {
			pn_ap[s][a].buf = p;
			pn_ap[s][a].len = pn_ap_len[a] + s * PN_STEREO_SPREAD;
			pn_ap[s][a].pos = 0;
			p += pn_ap[s][a].len;
		}
	}
}

static inline float PnReverbSide(int s, float in) {
	float out = 0;
	for (int c = 0; c < 4; c++) {
		PnDelay* d = &pn_comb[s][c];
		float y = d->buf[d->pos];
		d->lp = y * 0.75f + d->lp * 0.25f;
		d->buf[d->pos] = in + d->lp * 0.83f; /* a hall's tail, not a small room */
		if (++d->pos >= d->len)
			d->pos = 0;
		out += y;
	}
	for (int a = 0; a < 2; a++) {
		PnDelay* d = &pn_ap[s][a];
		float b = d->buf[d->pos];
		d->buf[d->pos] = out + b * 0.5f;
		if (++d->pos >= d->len)
			d->pos = 0;
		out = b - out;
	}
	return out;
}

/* ------------------------------------------------------------------ */

static void PnSetPartial(PnVoice* v, int k, float freq, float amp, float t60) {
	v->phase[k] = 0;
	v->base[k] = (uint32_t)((double)freq / PN_RATE * 4294967296.0);
	v->inc[k] = (uint32_t)((float)v->base[k] * pn_bend);
	v->a1[k] = amp * 0.62f;
	v->a2[k] = amp * 0.38f;
	v->e1[k] = PnExp(-PN_LN1000 * PN_SUB / (t60 * 0.22f * PN_RATE));
	v->e2[k] = PnExp(-PN_LN1000 * PN_SUB / (t60 * PN_RATE));
}

/* note 21..108 -> 0..1 across the keyboard */
static float PnKeyPos(uint8_t note) {
	float p = (note - 21) / 87.0f;
	return p < 0 ? 0 : (p > 1 ? 1 : p);
}

static void PnVoiceStrike(PnVoice* v, uint8_t note, uint8_t vel) {
	float vn = vel / 127.0f;
	float loud = PnPow(vn, 1.4f);
	float bright = 0.3f + 0.7f * vn;
	float pos = PnKeyPos(note);
	float f0 = 440.0f * (float)PnExp2((note - 69) / 12.0f);
	/* string stiffness stretches the partials, most in the treble */
	float B = 0.0003f * (float)PnExp2((note - 60) / 16.0f);
	float t60 = 16.0f * (float)PnExp2(-(note - 21) / 19.0f);
	if (t60 < 0.5f)
		t60 = 0.5f;
	float tilt = 2.4f - 1.5f * bright;
	float norm = 0;
	int np = 0;
	for (int k = 1; k <= PN_HARMONICS; k++) {
		float fk = k * f0 * sqrtf(1.0f + B * k * k);
		if (fk > 15000.0f)
			break;
		float a = 1.0f / PnPow((float)k, tilt);
		/* the hammer strikes near 1/8.5 of the string: those modes are weak */
		a *= 0.35f + 0.65f * fabsf(sinf(PN_PI * k / 8.5f));
		if (k == 1 && f0 < 130.0f)
			a *= 0.45f + 0.55f * f0 / 130.0f;
		float tk = t60 / (1.0f + 0.3f * (k - 1) * (1.0f + f0 / 800.0f));
		PnSetPartial(v, np++, fk, a, tk);
		norm += a * a;
	}
	/* the other strings of the unison, a little sharp and a little flat:
	 * slow beating, and an aftersound that decays at slightly different
	 * rates per string (the "bloom" and double decay of a grand) */
	int strings = note < 34 ? 1 : (note < 50 ? 2 : PN_STRINGS);
	int nu = np < PN_UNISON ? np : PN_UNISON;
	float cents[PN_STRINGS - 1] = {0.5f + 0.7f * pos, -(0.35f + 0.5f * pos)};
	float share = strings == 3 ? 0.42f : (strings == 2 ? 0.56f : 1.0f);
	int extra = 0;
	for (int e = 0; e < strings - 1; e++) {
		float ratio = (float)PnExp2(cents[e] / 1200.0f);
		for (int u = 0; u < nu; u++) {
			int k = np + extra++;
			v->phase[k] = 0x18000000u * (uint32_t)(e + 1) * (uint32_t)(u + 1);
			v->base[k] = (uint32_t)((float)v->base[u] * ratio);
			v->inc[k] = (uint32_t)((float)v->base[k] * pn_bend);
			v->a1[k] = v->a1[u] * share;
			v->a2[k] = v->a2[u] * share;
			v->e1[k] = v->e1[u];
			v->e2[k] = v->e2[u] * (e ? 1.00025f : 0.99965f);
			if (v->e2[k] > 0.99999f)
				v->e2[k] = 0.99999f;
		}
	}
	for (int u = 0; u < nu && strings > 1; u++) {
		v->a1[u] *= share;
		v->a2[u] *= share;
	}
	np += extra;
	float scale = norm > 0 ? loud / sqrtf(norm) : 0;
	for (int k = 0; k < np; k++) {
		v->a1[k] *= scale;
		v->a2[k] *= scale;
	}
	v->np = np;
	v->note = note;
	v->held = 1;
	v->pedal = 0;
	v->gain = 1.0f;
	v->rel = 1.0f;
	v->attack = 0;
	float pan = (pos - 0.5f) * 0.6f;
	v->panL = 1.0f - pan;
	v->panR = 1.0f + pan;
	v->noise = 0.35f * loud * bright;
	v->noiseDec = PnExp(-1.0f / ((0.003f + 0.006f * (1.0f - pos)) * PN_RATE));
	v->noiseCoef = 0.08f + 0.35f * bright * (0.5f + 0.5f * pos);
	v->noiseLp = 0;
	v->seed = 0x9E3779B9u ^ ((uint32_t)note << 16) ^ pn_age;
	v->age = ++pn_age;
	v->active = 1;
}

/* damper on: bass strings ring a little longer; the top strings have none */
static float PnDamper(uint8_t note) {
	if (note >= 89)
		return 1.0f;
	float t = 0.12f + 0.25f * (1.0f - PnKeyPos(note));
	return PnExp(-PN_LN1000 / (t * PN_RATE));
}

static void PnKeyState(uint8_t note, uint8_t vel) {
	g_pn.key[note & 0x7F] = vel;
	if (vel) {
		PnStore(&g_pn.lastNote, note);
		PnStore(&g_pn.lastVel, vel);
	}
	PnStore(&g_pn.seq, g_pn.seq + 1);
}

static float PnVoiceLevel(PnVoice* v) {
	return (v->a1[0] + v->a2[0]) * v->gain;
}

/* a free voice, else the quietest one (released ones first). A voice still
 * sounding is never cut: it moves to a fade slot and dies away there. */
static PnVoice* PnAllocVoice() {
	PnVoice* best = &pn_voice[0];
	float bestLevel = 1.0e30f;
	for (int i = 0; i < PN_VOICES; i++) {
		PnVoice* v = &pn_voice[i];
		if (!v->active)
			return v;
		float level = PnVoiceLevel(v);
		if (!v->held)
			level *= 0.25f;
		if (level < bestLevel) {
			bestLevel = level;
			best = v;
		}
	}
	/* a free fade slot, else the quietest fade (it is nearly gone anyway) */
	PnVoice* fade = &pn_voice[PN_VOICES];
	float fadeLevel = 1.0e30f;
	for (int i = PN_VOICES; i < PN_VOICES + PN_FADES; i++) {
		PnVoice* f = &pn_voice[i];
		if (!f->active) {
			fade = f;
			break;
		}
		if (PnVoiceLevel(f) < fadeLevel) {
			fadeLevel = PnVoiceLevel(f);
			fade = f;
		}
	}
	*fade = *best;
	fade->held = 0;
	fade->pedal = 0;
	fade->rel = PnExp(-PN_LN1000 / (PN_STEAL_FADE * PN_RATE));
	return best;
}

/* ------------------------------------------------------------------
 * pad
 * ------------------------------------------------------------------ */

/* tune a pad voice to a note. A fresh voice starts its partials at spread
 * phases; one that is sounding keeps its phases (and level): only the
 * pitch and the target move, so taking it over never clicks. */
static void PnPadSetNote(PnPad* p, uint8_t note, uint8_t vel, bool fresh) {
	static const float cents[PN_PAD_DETUNE] = {-7.0f, 0.0f, 6.0f};
	float vn = vel / 127.0f;
	float pos = PnKeyPos(note);
	float f0 = 440.0f * (float)PnExp2((note - 69) / 12.0f);
	float norm = 0;
	for (int d = 0; d < PN_PAD_DETUNE; d++) {
		float ratio = (float)PnExp2(cents[d] / 1200.0f);
		for (int h = 0; h < PN_PAD_HARM; h++) {
			int k = h + 1, i = d * PN_PAD_HARM + h;
			float f = f0 * k * ratio;
			/* soft harmonics, nothing above 5 kHz: warm, never buzzy */
			float a = f < 5000.0f ? 1.0f / PnPow((float)k, 1.7f) : 0.0f;
			p->base[i] = (uint32_t)((double)f / PN_RATE * 4294967296.0);
			p->inc[i] = (uint32_t)((float)p->base[i] * pn_bend);
			if (fresh)
				p->phase[i] = (uint32_t)(i * 0x9E3779B9u) ^ ((uint32_t)note << 24);
			p->amp[i] = a;
			norm += a * a;
		}
	}
	float scale = norm > 0 ? 1.0f / sqrtf(norm) : 0;
	for (int i = 0; i < PN_PAD_OSC; i++)
		p->amp[i] *= scale;
	/* quieter in the bass, where a pad turns to mud */
	float bass = note < 36 ? 0.4f : (note < 60 ? 0.4f + 0.6f * (note - 36) / 24.0f : 1.0f);
	p->sus = 0.22f * (0.45f + 0.55f * vn) * bass;
	p->relRate = pn_pad_rel;
	p->target = p->sus;
	float fc = 700.0f + 1600.0f * vn + 1400.0f * pos;
	p->lpCoef = 1.0f - PnExp(-2.0 * PN_PI * fc / PN_RATE);
	p->note = note;
	p->held = 1;
	p->pedal = 0;
	p->age = ++pn_age;
	p->active = 1;
}

static void PnPadOn(uint8_t note, uint8_t vel) {
	if (pn_pad_mix <= 0)
		return;
	/* a new note: whatever pad the released keys left (under the pedal or
	 * fading) crossfades out quickly instead of smearing into the new
	 * chord. The pad follows the keys; the pedal sustains the piano. */
	for (int i = 0; i < PN_PADS; i++) {
		PnPad* p = &pn_pad[i];
		if (p->active && !p->held && p->note != note) {
			p->pedal = 0;
			p->target = 0;
			p->relRate = pn_pad_xfade;
		}
	}
	/* the note's pad still sounding (released, or under the pedal): take it
	 * up again from where it is */
	for (int i = 0; i < PN_PADS; i++) {
		if (pn_pad[i].active && pn_pad[i].note == note) {
			PnPadSetNote(&pn_pad[i], note, vel, false);
			return;
		}
	}
	PnPad* best = NULL;
	float bestLevel = 1.0e30f;
	for (int i = 0; i < PN_PADS; i++) {
		PnPad* p = &pn_pad[i];
		if (!p->active) {
			p->env = 0;
			p->lpL = p->lpR = 0;
			PnPadSetNote(p, note, vel, true);
			return;
		}
		float level = p->env * (p->held ? 4.0f : 1.0f);
		if (level < bestLevel) {
			bestLevel = level;
			best = p;
		}
	}
	/* all busy: the quietest glides over to the new note */
	PnPadSetNote(best, note, vel, false);
}

static void PnPadOff(uint8_t note) {
	for (int i = 0; i < PN_PADS; i++) {
		PnPad* p = &pn_pad[i];
		if (!p->active || p->note != note || !p->held)
			continue;
		p->held = 0;
		p->relRate = pn_pad_rel;
		if (pn_pedal)
			p->pedal = 1;
		else
			p->target = 0;
	}
}

/* every pad voice into pn_padL/R, returns how many still sound */
static int PnPadRender() {
	memset(pn_padL, 0, sizeof(float) * pn_block);
	memset(pn_padR, 0, sizeof(float) * pn_block);
	/* a held pad settles to 70% over ~4 s: it breathes out, not stays flat */
	float settle = 1.0f - PnExp(-(double)pn_block / (4.0 * PN_RATE));
	int live = 0;
	for (int v = 0; v < PN_PADS; v++) {
		PnPad* p = &pn_pad[v];
		if (!p->active)
			continue;
		if (p->target > 0)
			p->target += (0.55f * p->sus - p->target) * settle;
		for (int d = 0; d < PN_PAD_DETUNE; d++) {
			float* t = pn_padtmp[d];
			memset(t, 0, sizeof(float) * pn_block);
			for (int h = 0; h < PN_PAD_HARM; h++) {
				int k = d * PN_PAD_HARM + h;
				float a = p->amp[k];
				if (a <= 0)
					continue;
				uint32_t ph = p->phase[k], inc = p->inc[k];
				for (int i = 0; i < pn_block; i++) {
					t[i] += pn_sine[ph >> (32 - PN_SINE_BITS)] * a;
					ph += inc;
				}
				p->phase[k] = ph;
			}
		}
		float env = p->env, tgt = p->target, lp = p->lpCoef, lpL = p->lpL, lpR = p->lpR;
		const float* t0 = pn_padtmp[0];
		const float* t1 = pn_padtmp[1];
		const float* t2 = pn_padtmp[2];
		for (int i = 0; i < pn_block; i++) {
			env += (tgt - env) * (tgt > env ? pn_pad_att : p->relRate);
			/* the detuned stacks spread left, centre, right */
			float l = (t0[i] + 0.7f * t1[i] + 0.25f * t2[i]) * env;
			float r = (0.25f * t0[i] + 0.7f * t1[i] + t2[i]) * env;
			lpL += (l - lpL) * lp;
			lpR += (r - lpR) * lp;
			pn_padL[i] += lpL;
			pn_padR[i] += lpR;
		}
		p->env = env;
		p->lpL = lpL;
		p->lpR = lpR;
		if (tgt <= 0 && env < 1.0e-4f)
			p->active = 0;
		else
			live++;
	}
	return live;
}

static void PnNoteOff(uint8_t note) {
	for (int i = 0; i < PN_VOICES; i++) {
		PnVoice* v = &pn_voice[i];
		if (!v->active || v->note != note || !v->held)
			continue;
		v->held = 0;
		if (pn_pedal)
			v->pedal = 1;
		else
			v->rel = PnDamper(note);
	}
	PnPadOff(note);
	PnKeyState(note, 0);
}

static void PnNoteOn(uint8_t note, uint8_t vel) {
	if (!vel) {
		PnNoteOff(note);
		return;
	}
	/* re-striking a ringing string: fade the old strike out quickly */
	float quick = PnExp(-PN_LN1000 / (0.08f * PN_RATE));
	for (int i = 0; i < PN_VOICES + PN_FADES; i++) {
		PnVoice* v = &pn_voice[i];
		if (v->active && v->note == note) {
			v->held = 0;
			v->pedal = 0;
			if (quick < v->rel)
				v->rel = quick;
		}
	}
	PnVoiceStrike(PnAllocVoice(), note, vel);
	PnPadOn(note, vel);
	PnKeyState(note, vel);
}

static void PnSetPedal(int down) {
	if (down == pn_pedal)
		return;
	pn_pedal = down;
	if (!down) {
		for (int i = 0; i < PN_VOICES; i++) {
			PnVoice* v = &pn_voice[i];
			if (v->active && v->pedal) {
				v->pedal = 0;
				v->rel = PnDamper(v->note);
			}
		}
		for (int i = 0; i < PN_PADS; i++) {
			PnPad* p = &pn_pad[i];
			if (p->active && p->pedal) {
				p->pedal = 0;
				p->target = 0;
			}
		}
	}
	PnStore(&g_pn.sustain, (uint32_t)down);
	PnStore(&g_pn.seq, g_pn.seq + 1);
}

static void PnSetBend(int value) {
	pn_bend = (float)PnExp2(((value - 8192) / 8192.0f) * 2.0f / 12.0f);
	for (int i = 0; i < PN_VOICES + PN_FADES; i++) {
		PnVoice* v = &pn_voice[i];
		if (!v->active)
			continue;
		for (int k = 0; k < v->np; k++)
			v->inc[k] = (uint32_t)((float)v->base[k] * pn_bend);
	}
	for (int i = 0; i < PN_PADS; i++)
		for (int k = 0; k < PN_PAD_OSC; k++)
			pn_pad[i].inc[k] = (uint32_t)((float)pn_pad[i].base[k] * pn_bend);
}

static void PnAllNotesOff(int hard) {
	for (int i = 0; i < PN_VOICES + PN_FADES; i++) {
		PnVoice* v = &pn_voice[i];
		if (hard)
			v->active = 0;
		else if (i < PN_VOICES && v->active && v->held)
			PnNoteOff(v->note);
	}
	for (int i = 0; i < PN_PADS; i++) {
		if (hard)
			pn_pad[i].active = 0;
		else if (pn_pad[i].active && !pn_pad[i].held)
			pn_pad[i].target = 0, pn_pad[i].pedal = 0;
	}
	for (int n = 0; n < PN_KEYS; n++)
		g_pn.key[n] = 0;
	PnStore(&g_pn.seq, g_pn.seq + 1);
}

static void PnHandle(uint8_t status, uint8_t d1, uint8_t d2) {
	switch (status & 0xF0) {
	case AU_MIDI_NOTE_ON:
		PnNoteOn(d1 & 0x7F, d2 & 0x7F);
		break;
	case AU_MIDI_NOTE_OFF:
		PnNoteOff(d1 & 0x7F);
		break;
	case AU_MIDI_PITCH_BEND:
		PnSetBend((d1 & 0x7F) | ((d2 & 0x7F) << 7));
		break;
	case AU_MIDI_CONTROL_CHANGE:
		switch (d1) {
		case 1: /* modulation: the pad's level */
			pn_pad_mix = (d2 / 127.0f) * (d2 / 127.0f) * 1.6f;
			PnStore(&g_pn.pad, d2);
			PnStore(&g_pn.seq, g_pn.seq + 1);
			break;
		case 7:
			pn_master = (d2 / 127.0f) * (d2 / 127.0f);
			PnStore(&g_pn.volume, d2);
			PnStore(&g_pn.seq, g_pn.seq + 1);
			break;
		case 64:
			PnSetPedal(d2 >= 64);
			break;
		case 120:
			PnAllNotesOff(1);
			break;
		case 121:
			PnSetBend(8192);
			PnSetPedal(0);
			break;
		case 123:
			PnAllNotesOff(0);
			break;
		}
		break;
	}
}

/* ------------------------------------------------------------------ */

/* one voice into the mix, returns false once it has died away */
static bool PnVoiceRender(PnVoice* v) {
	memset(pn_vbuf, 0, sizeof(float) * pn_block);
	int live = 0;
	for (int k = 0; k < v->np; k++) {
		float a1 = v->a1[k], a2 = v->a2[k];
		if (a1 + a2 < PN_SILENT)
			continue;
		live++;
		uint32_t ph = v->phase[k], inc = v->inc[k];
		float e1 = v->e1[k], e2 = v->e2[k];
		for (int c = 0; c < pn_block; c += PN_SUB) {
			float a = a1 + a2;
			a1 *= e1;
			a2 *= e2;
			float da = (a1 + a2 - a) * (1.0f / PN_SUB);
			for (int i = c; i < c + PN_SUB; i++) {
				pn_vbuf[i] += pn_sine[ph >> (32 - PN_SINE_BITS)] * a;
				a += da;
				ph += inc;
			}
		}
		v->phase[k] = ph;
		v->a1[k] = a1;
		v->a2[k] = a2;
	}

	float g = v->gain, rel = v->rel, att = v->attack;
	float n = v->noise, nlp = v->noiseLp;
	uint32_t seed = v->seed;
	for (int i = 0; i < pn_block; i++) {
		float s = pn_vbuf[i];
		if (n > PN_SILENT) {
			seed = seed * 1664525u + 1013904223u;
			nlp += v->noiseCoef * ((float)(int32_t)seed * (1.0f / 2147483648.0f) - nlp);
			s += nlp * n;
			n *= v->noiseDec;
		}
		if (att < 1.0f) {
			att += PN_ATTACK_STEP;
			s *= att < 1.0f ? att : 1.0f;
		}
		s *= g;
		g *= rel;
		pn_mixL[i] += s * v->panL;
		pn_mixR[i] += s * v->panR;
	}
	v->gain = g;
	v->attack = att;
	v->noise = n;
	v->noiseLp = nlp;
	v->seed = seed;
	if ((!live && n <= PN_SILENT) || g < PN_SILENT)
		v->active = 0;
	return v->active != 0;
}

static inline int16_t PnToPcm(float x) {
	/* linear up to 0.8, then a soft knee instead of hard clipping */
	float a = x < 0 ? -x : x;
	if (a > 0.8f) {
		float t = (a - 0.8f) * 5.0f;
		a = 0.8f + 0.2f * t / (1.0f + t);
		x = x < 0 ? -a : a;
	}
	return (int16_t)(x * 32767.0f);
}

/* render one block into pn_out, returns the number of sounding voices */
static int PnRender(bool room) {
	memset(pn_mixL, 0, sizeof(float) * pn_block);
	memset(pn_mixR, 0, sizeof(float) * pn_block);
	int voices = 0;
	for (int i = 0; i < PN_VOICES + PN_FADES; i++)
		if (pn_voice[i].active && PnVoiceRender(&pn_voice[i]))
			voices++;
	/* the pad, unless it is off and has faded out */
	bool pad = pn_pad_mix > 0 || pn_pad_mix_cur > 1.0e-4f;
	if (pad)
		voices += PnPadRender();
	else
		for (int i = 0; i < PN_PADS; i++)
			pn_pad[i].active = 0;
	float mixStep = 1.0f - PnExp(-1.0 / (0.05 * PN_RATE)); /* 50 ms */
	float gain = PN_GAIN * pn_master * 0.5f;
	/* sustain pedal down: every damper lifted, the other strings ring along */
	float sendTarget = pn_pedal ? 1.5f : 1.0f;
	for (int i = 0; i < pn_block; i++) {
		float l = pn_mixL[i], r = pn_mixR[i];
		float padl = 0, padr = 0;
		if (pad) {
			pn_pad_mix_cur += (pn_pad_mix - pn_pad_mix_cur) * mixStep;
			padl = pn_padL[i] * pn_pad_mix_cur;
			padr = pn_padR[i] * pn_pad_mix_cur;
		}
		if (room) {
			pn_send_cur += (sendTarget - pn_send_cur) * mixStep;
			float in = (l + r) * PN_RVB_IN * pn_send_cur + (padl + padr) * PN_RVB_IN * PN_PAD_RVB;
			l += padl;
			r += padr;
			l += PnReverbSide(0, in) * PN_RVB_WET * 2.0f;
			r += PnReverbSide(1, in) * PN_RVB_WET * 2.0f;
		} else {
			l += padl;
			r += padr;
		}
		l *= gain;
		r *= gain;
		/* a warm top: the digital edge above ~10 kHz rolled off */
		pn_warmL += (l - pn_warmL) * pn_warm;
		pn_warmR += (r - pn_warmR) * pn_warm;
		l = pn_warmL;
		r = pn_warmR;
		/* peak limiter: instant attack, slow release, so chords stay clean */
		float pk = l < 0 ? -l : l;
		float pr = r < 0 ? -r : r;
		if (pr > pk)
			pk = pr;
		pn_limit_env = pk > pn_limit_env ? pk : pn_limit_env * pn_limit_rel;
		if (pn_limit_env > PN_LIMIT) {
			float g = PN_LIMIT / pn_limit_env;
			l *= g;
			r *= g;
		}
		pn_out[2 * i] = PnToPcm(l);
		pn_out[2 * i + 1] = PnToPcm(r);
	}
	return voices;
}

/* ------------------------------------------------------------------ */

static void PnSoundOpen() {
	pn_snd = _KeOpenFile((char*)"/dev/sound", FILE_OPEN_WRITE);
	if (pn_snd < 0)
		return;
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	/* the kernel keys the player by thread id: register from this thread */
	_KeFileIoControl(pn_snd, SOUND_REGISTER_SNDPLR, &io);
	PnStore(&g_pn.soundOk, 1);
}

static void PnSoundClose() {
	if (pn_snd < 0)
		return;
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	_KeFileIoControl(pn_snd, SOUND_UNREGISTER_SNDPLR, &io);
	_KeCloseFile(pn_snd);
	pn_snd = -1;
}

static void PnPollMidi() {
	if (pn_midi < 0)
		return;
	AuMidiEvent ev[64];
	for (;;) {
		size_t got = _KeReadFile(pn_midi, ev, sizeof(ev));
		if (got == (size_t)-1)
			return;
		int n = (int)(got / sizeof(AuMidiEvent));
		for (int i = 0; i < n; i++)
			PnHandle(ev[i].status, ev[i].data1, ev[i].data2);
		if (n < 64)
			return;
	}
}

static void PnPollUi() {
	uint32_t w = PnLoad(&pn_ring_w);
	uint32_t r = pn_ring_r;
	while (r != w) {
		uint8_t* m = pn_ring[r & (PN_UI_RING - 1)];
		PnHandle(m[0], m[1], m[2]);
		r++;
	}
	PnStore(&pn_ring_r, r);
}

/* the card's queue past its fixed ring (ms), from the latest stats */
static uint32_t pn_card_queue_ms;
static uint32_t pn_card_stats;

static void PnPollDevices() {
	int32_t devices = -1;
	if (pn_midi >= 0) {
		AuMidiStats st;
		memset(&st, 0, sizeof(st));
		if (_KeFileIoControl(pn_midi, AU_MIDI_IOCODE_GET_STATS, &st) == 0)
			devices = (int32_t)st.devices;
	}
	if (devices != g_pn.midiDevices) {
		__atomic_store_n(&g_pn.midiDevices, devices, __ATOMIC_RELEASE);
		PnStore(&g_pn.seq, g_pn.seq + 1);
	}
	/* how the sound card keeps up: shown in the header */
	if (pn_snd >= 0) {
		AuSoundCardStats st;
		memset(&st, 0, sizeof(st));
		XEFileIOControl io;
		memset(&io, 0, sizeof(io));
		io.syscall_magic = AURORA_SYSCALL_MAGIC;
		io.ulong_1 = (uint64_t)&st;
		if (_KeFileIoControl(pn_snd, AU_SOUND_GET_CARD_STATS, &io) == 0) {
			pn_card_queue_ms = st.valid && st.queued_ms > st.ring_ms ? st.queued_ms - st.ring_ms : 0;
			pn_card_stats = st.valid;
			memcpy(g_pn.cardName, st.name, sizeof(g_pn.cardName));
			g_pn.cardName[sizeof(g_pn.cardName) - 1] = 0;
			PnStore(&g_pn.cardRate, st.rate);
			PnStore(&g_pn.cardQueuedMs, st.queued_ms);
			PnStore(&g_pn.cardLateUsb, st.late_usb);
			PnStore(&g_pn.cardLatePlayer, st.late_player);
			PnStore(&g_pn.cardMaxGapMs, st.max_gap_ms);
			PnStore(&g_pn.usbTds, st.usb_tds);
			PnStore(&g_pn.usbMissed, st.usb_missed);
			PnStore(&g_pn.usbSkipped, st.usb_skipped);
			PnStore(&g_pn.usbOrphan, st.usb_orphan);
			PnStore(&g_pn.usbOrphanCc, st.usb_orphan_cc);
			PnStore(&g_pn.usbErrors, st.usb_errors);
			PnStore(&g_pn.usbErrorCc, st.usb_error_cc);
			PnStore(&g_pn.usbRestarts, st.usb_restarts);
			PnStore(&g_pn.devUac, st.usb_uac);
			PnStore(&g_pn.devHighSpeed, st.usb_high_speed);
			PnStore(&g_pn.devIntervalUs, st.usb_interval_us);
			PnStore(&g_pn.devChannels, st.usb_channels);
			PnStore(&g_pn.devBits, st.usb_bits);
			PnStore(&g_pn.devMaxPacket, st.usb_max_packet);
			PnStore(&g_pn.devSync, st.sync);
			PnStore(&g_pn.devRingMs, st.ring_ms);
			PnStore(&g_pn.cardValid, st.valid ? 2u : 1u);
		} else {
			PnStore(&g_pn.cardValid, 0);
		}
		PnStore(&g_pn.seq, g_pn.seq + 1);
	}
}

static void PianoAudioThread() {
	PnSoundOpen();
	pn_midi = _KeOpenFile((char*)AU_MIDI_DEVICE, FILE_OPEN_READ_ONLY);
	PnPollDevices();
	/* a USB card: small blocks, low latency */
	if (pn_card_stats && g_pn.cardName[0] == 'u' && g_pn.cardName[1] == 's' && g_pn.cardName[2] == 'b') {
		pn_block = PN_BLOCK_USB;
		pn_lead = PN_LEAD_USB;
	}

	const uint64_t blockUs = (uint64_t)pn_block * 1000000ull / PN_RATE;
	const uint32_t idleBlocks = PN_IDLE_FRAMES / pn_block;
	/* stats every ~0.7 s, as with 1024 frame blocks */
	const uint64_t pollEvery = (32u * PN_BLOCK) / pn_block;
	uint64_t t0 = _KeGetCurrentUS();
	uint64_t blocks = 0;
	uint32_t idle = idleBlocks;
	for (;;) {
		if (PnLoad(&g_pn.quit))
			break;
		/* stay pn_lead blocks ahead of the device: a short queue is low latency */
		uint64_t now = _KeGetCurrentUS();
		uint64_t ahead = blocks > pn_lead ? (blocks - pn_lead) * blockUs : 0;
		if (now + 1000 < t0 + ahead) {
			_KeProcessSleep((t0 + ahead - now) / 1000);
			continue;
		}
		if (now > t0 + ahead + 4 * blockUs)
			t0 = now - ahead; /* starved: rebase rather than burst */

		PnPollMidi();
		PnPollUi();
		int voices = PnRender(idle < idleBlocks);
		idle = voices ? 0 : idle + 1;
		if (voices != (int)g_pn.voices) {
			PnStore(&g_pn.voices, (uint32_t)voices);
			PnStore(&g_pn.seq, g_pn.seq + 1);
		}

		if (pn_snd >= 0) {
			uint64_t w0 = _KeGetCurrentUS();
			_KeWriteFile(pn_snd, pn_out, (size_t)pn_block * 4);
			uint64_t took = _KeGetCurrentUS() - w0;
			/* a write that blocked means the device is the slower clock */
			if (took > blockUs / 2)
				t0 += took;
		}
		blocks++;
		if ((blocks % pollEvery) == 0) {
			PnPollDevices();
			/* our clock and the card's drift apart: running ahead fills the
			 * card's queue (latency creeps up until writes block), so let
			 * the card catch up when it holds more than the lead plus a block */
			uint64_t leadMs = (pn_lead + 1) * blockUs / 1000;
			if (pn_card_stats && pn_card_queue_ms > leadMs)
				t0 += (pn_card_queue_ms - leadMs) * 1000;
		}
	}

	PnAllNotesOff(1);
	PnSoundClose();
	if (pn_midi >= 0)
		_KeCloseFile(pn_midi);
	pn_midi = -1;
	PnStore(&g_pn.done, 1);
	for (;;)
		_KeProcessSleep(1000); /* parked until the process exits */
}

/* ------------------------------------------------------------------ */

void PianoSend(uint8_t status, uint8_t data1, uint8_t data2) {
	uint32_t w = pn_ring_w;
	if (w - PnLoad(&pn_ring_r) >= PN_UI_RING)
		return;
	uint8_t* m = pn_ring[w & (PN_UI_RING - 1)];
	m[0] = status;
	m[1] = data1;
	m[2] = data2;
	PnStore(&pn_ring_w, w + 1);
}

void PianoSynthStart() {
	for (int i = 0; i < PN_SINE_SIZE; i++)
		pn_sine[i] = sinf(2.0f * PN_PI * i / PN_SINE_SIZE);
	PnReverbInit();
	pn_limit_rel = PnExp(-1.0 / (0.15 * PN_RATE));
	memset(pn_voice, 0, sizeof(pn_voice));
	memset(pn_pad, 0, sizeof(pn_pad));
	pn_pad_att = 1.0f - PnExp(-1.0 / (PN_PAD_ATTACK * PN_RATE));
	pn_pad_rel = 1.0f - PnExp(-1.0 / (PN_PAD_RELEASE * PN_RATE));
	pn_pad_xfade = 1.0f - PnExp(-1.0 / (PN_PAD_XFADE * PN_RATE));
	pn_warm = 1.0f - PnExp(-2.0 * PN_PI * 10000.0 / PN_RATE);
	pn_warmL = pn_warmR = 0;
	pn_send_cur = 1.0f;
	pn_pad_mix = (PN_PAD_DEFAULT / 127.0f) * (PN_PAD_DEFAULT / 127.0f) * 1.6f;
	pn_pad_mix_cur = 0;
	memset(&g_pn, 0, sizeof(g_pn));
	g_pn.pad = PN_PAD_DEFAULT;
	g_pn.midiDevices = -1;
	g_pn.volume = 113;
	pn_master = (113 / 127.0f) * (113 / 127.0f);
	_KeCreateThread(PianoAudioThread, (char*)"piano-audio");
}

void PianoSynthStop() {
	PnStore(&g_pn.quit, 1);
	for (int i = 0; i < 100 && !PnLoad(&g_pn.done); i++)
		_KeProcessSleep(10);
}

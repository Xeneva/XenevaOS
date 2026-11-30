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

/*
 * Codec side of the HDA driver: a generic output path parser (no per codec
 * tables). The audio function group's widgets form a graph through their
 * connection lists; every analog output pin that the BIOS marked as
 * connected (line out, speaker, headphone) is walked back to a DAC through
 * mixers and selectors. Each widget on the way is powered (D0), routed
 * (connection select / mixer input unmuted) and its amplifiers set to
 * 0 dB; pins get output enable (+ headphone amp) and EAPD. All DACs listen
 * to the one playback stream, so every output plays the same audio.
 */

#include "ihda.h"
#include "codec.h"
#include <Drivers/uart.h>
#include <aucon.h>
#include <string.h>

#define HDA_MAX_NODES	 128
#define HDA_MAX_CONN	 32
#define HDA_MAX_DEPTH	 6
#define HDA_MAX_OUTPUTS	 4

typedef struct _hda_node_ {
	uint32_t caps;
	uint32_t pincaps;
	uint32_t config;
	uint32_t outamp; /* output amplifier capabilities */
	uint32_t inamp;
	uint8_t type;
	uint8_t nconn;
	uint8_t conn[HDA_MAX_CONN];
} HDANode;

typedef struct _hda_path_ {
	int len;
	uint8_t nid[HDA_MAX_DEPTH + 1];	 /* nid[0] pin ... nid[len - 1] DAC */
	uint8_t sel[HDA_MAX_DEPTH + 1];	 /* connection index towards nid[i + 1] */
	uint8_t device;
} HDAPath;

static HDANode nodes[HDA_MAX_NODES];
static HDAPath paths[HDA_MAX_OUTPUTS];
static int num_paths;
static int codec_cad;
static int node_first, node_count;

static uint32_t cmd(int nid, uint32_t verb) {
	return HDACodecCommand(codec_cad, nid, verb);
}

static uint32_t param(int nid, int p) {
	return cmd(nid, HDA_VERB_GET_PARAM | p);
}

static bool valid_nid(int nid) {
	return nid >= node_first && nid < node_first + node_count && nid < HDA_MAX_NODES;
}

/* connection list, short (8 bit) or long (16 bit) entries, ranges
 * expanded (spec 7.3.3.3) */
static void read_connections(int nid, HDANode* n) {
	uint32_t len = param(nid, HDA_PARAM_CONN_LEN);
	bool longform = (len >> 7) & 1;
	int count = len & 0x7F;
	int per = longform ? 2 : 4;
	int bits = longform ? 16 : 8;
	uint32_t mask = longform ? 0x7FFF : 0x7F;
	uint32_t range = longform ? 0x8000 : 0x80;
	int prev = 0;
	n->nconn = 0;
	for (int i = 0; i < count; i += per) {
		uint32_t r = cmd(nid, HDA_VERB_GET_CONN_LIST | i);
		for (int k = 0; k < per && i + k < count; k++) {
			uint32_t e = (r >> (k * bits)) & ((1u << bits) - 1);
			int id = (int)(e & mask);
			if ((e & range) && prev) {
				for (int x = prev + 1; x <= id && n->nconn < HDA_MAX_CONN; x++)
					n->conn[n->nconn++] = (uint8_t)x;
			} else if (n->nconn < HDA_MAX_CONN) {
				n->conn[n->nconn++] = (uint8_t)id;
			}
			prev = id;
		}
	}
}

/* depth first from a pin to an analog DAC through mixers / selectors */
static bool find_dac(int nid, int depth, HDAPath* p) {
	HDANode* n = &nodes[nid];
	p->nid[depth] = (uint8_t)nid;
	if (n->type == HDA_WIDGET_DAC) {
		if (n->caps & HDA_WCAP_DIGITAL)
			return false;
		p->len = depth + 1;
		return true;
	}
	if (depth >= HDA_MAX_DEPTH)
		return false;
	if (depth > 0 && n->type != HDA_WIDGET_MIXER && n->type != HDA_WIDGET_SELECTOR)
		return false;
	for (int i = 0; i < n->nconn; i++) {
		int c = n->conn[i];
		if (!valid_nid(c))
			continue;
		bool seen = false;
		for (int d = 0; d <= depth; d++)
			if (p->nid[d] == c)
				seen = true;
		if (seen)
			continue;
		p->sel[depth] = (uint8_t)i;
		if (find_dac(c, depth + 1, p))
			return true;
	}
	return false;
}

static uint32_t out_amp_caps(HDANode* n) {
	return n->outamp;
}

/* 0 dB is the "offset" step of the amplifier */
static void set_out_amp(int nid, HDANode* n, uint32_t gain, bool mute) {
	if (!(n->caps & HDA_WCAP_OUT_AMP))
		return;
	uint32_t steps = HDA_AMPCAP_STEPS(out_amp_caps(n));
	if (gain > steps)
		gain = steps;
	cmd(nid,
		HDA_VERB_SET_AMP_GAIN | HDA_AMP_SET_OUT | HDA_AMP_SET_LEFT | HDA_AMP_SET_RIGHT |
			(mute ? HDA_AMP_MUTE : 0) | gain);
}

static void set_in_amp(int nid, HDANode* n, int index) {
	if (!(n->caps & HDA_WCAP_IN_AMP))
		return;
	cmd(nid,
		HDA_VERB_SET_AMP_GAIN | HDA_AMP_SET_IN | HDA_AMP_SET_LEFT | HDA_AMP_SET_RIGHT |
			((uint32_t)index << 8) | HDA_AMPCAP_OFFSET(n->inamp));
}

static void setup_path(HDAPath* p) {
	for (int i = 0; i < p->len; i++) {
		int nid = p->nid[i];
		HDANode* n = &nodes[nid];
		cmd(nid, HDA_VERB_SET_POWER_STATE | 0); /* D0 */
		if (i + 1 < p->len) {
			if (n->type == HDA_WIDGET_MIXER)
				set_in_amp(nid, n, p->sel[i]);
			else if (n->nconn > 1)
				cmd(nid, HDA_VERB_SET_CONN_SELECT | p->sel[i]);
		}
		set_out_amp(nid, n, HDA_AMPCAP_OFFSET(out_amp_caps(n)), false);
	}

	/* the pin: output (+ headphone amplifier), external amplifier on */
	int pin = p->nid[0];
	HDANode* pn = &nodes[pin];
	uint32_t ctl = HDA_PINCTL_OUT;
	if (p->device == HDA_DEV_HP_OUT && (pn->pincaps & HDA_PINCAP_HP))
		ctl |= HDA_PINCTL_HP;
	cmd(pin, HDA_VERB_SET_PIN_CTL | ctl);
	if (pn->pincaps & HDA_PINCAP_EAPD)
		cmd(pin, HDA_VERB_SET_EAPD_BTL | 0x02);

	/* the DAC: playback stream, channel 0 (left/right pair), format */
	int dac = p->nid[p->len - 1];
	cmd(dac, HDA_VERB_SET_STREAM_CHAN | (HDA_STREAM_TAG << 4) | 0);
	cmd(dac, HDA_VERB_SET_CONV_CHANS | 1);
	cmd(dac, HDA_VERB_SET_FORMAT | HDA_FMT_48K_S16_STEREO);
}

static const char* dev_name(uint8_t d) {
	switch (d) {
	case HDA_DEV_LINE_OUT:
		return "line out";
	case HDA_DEV_SPEAKER:
		return "speaker";
	case HDA_DEV_HP_OUT:
		return "headphone";
	default:
		return "output";
	}
}

/* speakers first, then headphones, then line outs */
static int pin_rank(uint8_t device) {
	switch (device) {
	case HDA_DEV_SPEAKER:
		return 0;
	case HDA_DEV_HP_OUT:
		return 1;
	case HDA_DEV_LINE_OUT:
		return 2;
	default:
		return 3;
	}
}

static void add_paths(bool any_pin) {
	for (int rank = 0; rank < 4 && num_paths < HDA_MAX_OUTPUTS; rank++) {
		for (int nid = node_first; nid < node_first + node_count && nid < HDA_MAX_NODES; nid++) {
			HDANode* n = &nodes[nid];
			if (num_paths >= HDA_MAX_OUTPUTS)
				break;
			if (n->type != HDA_WIDGET_PIN || !(n->pincaps & HDA_PINCAP_OUT) ||
				(n->caps & HDA_WCAP_DIGITAL))
				continue;
			uint8_t device = (uint8_t)HDA_CFG_DEVICE(n->config);
			if (!any_pin) {
				if (HDA_CFG_CONNECTIVITY(n->config) == 1)
					continue; /* nothing attached */
				if (device > HDA_DEV_HP_OUT)
					continue;
			}
			if (pin_rank(device) != rank)
				continue;
			HDAPath* p = &paths[num_paths];
			memset(p, 0, sizeof(*p));
			p->device = device;
			if (!find_dac(nid, 0, p))
				continue;
			UARTDebugOut("[ihda]: %s pin %d -> DAC %d (%d widgets)\r\n",
						 dev_name(device),
						 nid,
						 p->nid[p->len - 1],
						 p->len);
			num_paths++;
		}
	}
}

int HDACodecInitialise(int cad) {
	codec_cad = cad;
	num_paths = 0;
	memset(nodes, 0, sizeof(nodes));

	uint32_t vendor = param(0, HDA_PARAM_VENDOR_ID);
	if (vendor == 0xFFFFFFFF) {
		UARTDebugOut("[ihda]: codec %d does not answer\r\n", cad);
		return 0;
	}
	uint32_t rc = param(0, HDA_PARAM_NODE_COUNT);
	if (rc == 0xFFFFFFFF)
		return 0;
	int fg_first = (rc >> 16) & 0xFF, fg_count = rc & 0xFF;
	int afg = -1;
	for (int i = 0; i < fg_count; i++) {
		if ((param(fg_first + i, HDA_PARAM_FG_TYPE) & 0xFF) == 1) {
			afg = fg_first + i;
			break;
		}
	}
	AuTextOut("[ihda]: codec %d vendor %x, audio function group %d\r\n", cad, vendor, afg);
	if (afg < 0)
		return 0;

	cmd(afg, HDA_VERB_SET_POWER_STATE | 0); /* D0 */
	uint32_t afg_out = param(afg, HDA_PARAM_OUT_AMP_CAPS);
	uint32_t afg_in = param(afg, HDA_PARAM_IN_AMP_CAPS);

	uint32_t wc = param(afg, HDA_PARAM_NODE_COUNT);
	if (wc == 0xFFFFFFFF)
		return 0;
	node_first = (wc >> 16) & 0xFF;
	node_count = wc & 0xFF;
	for (int nid = node_first; nid < node_first + node_count && nid < HDA_MAX_NODES; nid++) {
		HDANode* n = &nodes[nid];
		n->caps = param(nid, HDA_PARAM_WIDGET_CAPS);
		n->type = (uint8_t)HDA_WCAP_TYPE(n->caps);
		bool override = n->caps & HDA_WCAP_AMP_OVERRIDE;
		n->outamp = override ? param(nid, HDA_PARAM_OUT_AMP_CAPS) : afg_out;
		n->inamp = override ? param(nid, HDA_PARAM_IN_AMP_CAPS) : afg_in;
		if (n->type == HDA_WIDGET_PIN) {
			n->pincaps = param(nid, HDA_PARAM_PIN_CAPS);
			n->config = cmd(nid, HDA_VERB_GET_CONFIG_DEF);
		}
		if (n->caps & HDA_WCAP_CONN_LIST)
			read_connections(nid, n);
	}

	add_paths(false);
	if (num_paths == 0)
		add_paths(true); /* no pin marked connected: take any output pin */
	for (int i = 0; i < num_paths; i++)
		setup_path(&paths[i]);
	return num_paths;
}

void HDACodecSetVolume(uint8_t percent) {
	if (percent > 100)
		percent = 100;
	for (int i = 0; i < num_paths; i++) {
		HDAPath* p = &paths[i];
		int dac = p->nid[p->len - 1];
		HDANode* n = &nodes[dac];
		uint32_t steps = HDA_AMPCAP_STEPS(n->outamp);
		set_out_amp(dac, n, steps * percent / 100, percent == 0);
	}
}

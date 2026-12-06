/**
* @file modes.cpp
*
* BSD 2-Clause License
*
* Copyright (c) 2022-2023, Manas Kamal Choudhury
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
 * Timing tables and mode selection.
 *
 * CEA-861 modes are the ones a TV understands by VIC (sent in the AVI
 * InfoFrame); VESA DMT modes are what monitors list in their established
 * and standard timings. Only progressive modes up to 1080p are listed: the
 * i.MX8MP path here is sized for that.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include "../hdmi_log.h"
#include "edid.h"
#include "displays.h"

/* name, pixclk, h active/sync start/sync end/total, v ..., +hsync, +vsync,
 * interlaced, VIC, picture aspect */
static const hdmi_video_mode cea_modes[] = {
	{"640x480@60", 25175000, 640, 656, 752, 800, 480, 490, 492, 525, 0, 0, 0, 1, HDMI_ASPECT_4_3},
	{"720x480@60", 27000000, 720, 736, 798, 858, 480, 489, 495, 525, 0, 0, 0, 2, HDMI_ASPECT_4_3},
	{"720x480@60", 27000000, 720, 736, 798, 858, 480, 489, 495, 525, 0, 0, 0, 3, HDMI_ASPECT_16_9},
	{"1280x720@60", 74250000, 1280, 1390, 1430, 1650, 720, 725, 730, 750, 1, 1, 0, 4, HDMI_ASPECT_16_9},
	{"1920x1080@60", 148500000, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1, 0, 16, HDMI_ASPECT_16_9},
	{"720x576@50", 27000000, 720, 732, 796, 864, 576, 581, 586, 625, 0, 0, 0, 17, HDMI_ASPECT_4_3},
	{"720x576@50", 27000000, 720, 732, 796, 864, 576, 581, 586, 625, 0, 0, 0, 18, HDMI_ASPECT_16_9},
	{"1280x720@50", 74250000, 1280, 1720, 1760, 1980, 720, 725, 730, 750, 1, 1, 0, 19, HDMI_ASPECT_16_9},
	{"1920x1080@50", 148500000, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, 1, 1, 0, 31, HDMI_ASPECT_16_9},
	{"1920x1080@24", 74250000, 1920, 2558, 2602, 2750, 1080, 1084, 1089, 1125, 1, 1, 0, 32, HDMI_ASPECT_16_9},
	{"1920x1080@25", 74250000, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, 1, 1, 0, 33, HDMI_ASPECT_16_9},
	{"1920x1080@30", 74250000, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1, 0, 34, HDMI_ASPECT_16_9},
};

static const hdmi_video_mode dmt_modes[] = {
	{"800x600@60", 40000000, 800, 840, 968, 1056, 600, 601, 605, 628, 1, 1, 0, 0, HDMI_ASPECT_NONE},
	{"1024x768@60", 65000000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, 0, 0, 0, 0, HDMI_ASPECT_NONE},
	{"1280x800@60", 83500000, 1280, 1352, 1480, 1680, 800, 803, 809, 831, 0, 1, 0, 0, HDMI_ASPECT_NONE},
	{"1280x1024@60", 108000000, 1280, 1328, 1440, 1688, 1024, 1025, 1028, 1066, 1, 1, 0, 0, HDMI_ASPECT_NONE},
	{"1440x900@60", 106500000, 1440, 1520, 1672, 1904, 900, 903, 909, 934, 0, 1, 0, 0, HDMI_ASPECT_NONE},
	{"1680x1050@60", 146250000, 1680, 1784, 1960, 2240, 1050, 1053, 1059, 1089, 0, 1, 0, 0, HDMI_ASPECT_NONE},
};

#define N_CEA (int)(sizeof(cea_modes) / sizeof(cea_modes[0]))
#define N_DMT (int)(sizeof(dmt_modes) / sizeof(dmt_modes[0]))

/* fallback when there is no EDID, or nothing in it can be driven */
static const uint8_t fallback_vics[] = {16, 4, 1};

uint32_t hdmi_mode_refresh(const hdmi_video_mode* m) {
	uint32_t frame = (uint32_t)m->htotal * m->vtotal;
	if (!frame)
		return 0;
	return (m->pixclk + frame / 2) / frame;
}

const hdmi_video_mode* hdmi_cea_mode(uint8_t vic) {
	for (int i = 0; i < N_CEA; i++)
		if (cea_modes[i].vic == vic)
			return &cea_modes[i];
	return 0;
}

static bool clk_close(uint32_t a, uint32_t b) {
	uint32_t d = a > b ? a - b : b - a;
	return (uint64_t)d * 1000 <= (uint64_t)b * 5; /* 0.5 % */
}

static bool same_timing(const hdmi_video_mode* a, const hdmi_video_mode* b) {
	return a->hactive == b->hactive && a->hsync_start == b->hsync_start &&
		   a->hsync_end == b->hsync_end && a->htotal == b->htotal && a->vactive == b->vactive &&
		   a->vsync_start == b->vsync_start && a->vsync_end == b->vsync_end &&
		   a->vtotal == b->vtotal && a->interlaced == b->interlaced && clk_close(a->pixclk, b->pixclk);
}

uint8_t hdmi_mode_vic(const hdmi_video_mode* m) {
	for (int i = 0; i < N_CEA; i++)
		if (same_timing(m, &cea_modes[i]))
			return cea_modes[i].vic;
	return 0;
}

const hdmi_video_mode* hdmi_std_mode(uint16_t width, uint16_t height, uint8_t refresh) {
	for (int i = 0; i < N_CEA; i++) {
		uint32_t hz = hdmi_mode_refresh(&cea_modes[i]);
		if (cea_modes[i].hactive == width && cea_modes[i].vactive == height &&
			(hz + 1 >= refresh && hz <= (uint32_t)refresh + 1))
			return &cea_modes[i];
	}
	for (int i = 0; i < N_DMT; i++) {
		uint32_t hz = hdmi_mode_refresh(&dmt_modes[i]);
		if (dmt_modes[i].hactive == width && dmt_modes[i].vactive == height &&
			(hz + 1 >= refresh && hz <= (uint32_t)refresh + 1))
			return &dmt_modes[i];
	}
	return 0;
}

void hdmi_mode_print(const char* tag, const hdmi_video_mode* m) {
	HDMI_DBG("%s %s %d kHz h %d %d %d %d v %d %d %d %d %c/%c VIC %d \r\n", tag, m->name,
				 m->pixclk / 1000, m->hactive, m->hsync_start, m->hsync_end, m->htotal, m->vactive,
				 m->vsync_start, m->vsync_end, m->vtotal, m->hsync_pos ? '+' : '-',
				 m->vsync_pos ? '+' : '-', m->vic);
}

/* copy, and make sure a CEA timing carries its VIC and aspect */
static void take_mode(const hdmi_video_mode* m, hdmi_video_mode* out, const char* why) {
	*out = *m;
	if (!out->vic) {
		out->vic = hdmi_mode_vic(out);
		const hdmi_video_mode* cea = out->vic ? hdmi_cea_mode(out->vic) : 0;
		if (cea)
			out->picture_aspect = cea->picture_aspect;
	}
	UARTDebugOut("[hdmi-mode]: using %s (%s) \r\n", out->name, why);
}

static bool try_mode(const hdmi_video_mode* m, hdmi_mode_check ok, hdmi_video_mode* out,
					 const char* why) {
	if (!m)
		return false;
	if (!ok(m)) {
		HDMI_DBG("[hdmi-mode]: %s (%s) cannot be driven, skipped \r\n", m->name, why);
		return false;
	}
	take_mode(m, out, why);
	return true;
}

int hdmi_select_mode(const edid_info* e, const hdmi_display_profile* p, hdmi_mode_check ok,
					 hdmi_video_mode* out) {
	if (p) {
		for (int i = 0; i < p->n_modes; i++)
			if (try_mode(&p->modes[i], ok, out, "display profile"))
				return 0;
	}

	if (e && e->valid) {
		for (int i = 0; i < e->n_dtd; i++)
			if (try_mode(&e->dtd[i], ok, out, i == 0 ? "EDID preferred" : "EDID detailed"))
				return 0;
		/* CEA short descriptors: native ones first */
		for (int pass = 0; pass < 2; pass++)
			for (int i = 0; i < e->n_svd; i++) {
				bool native = (e->svd[i] & 0x80) != 0;
				if (native != (pass == 0))
					continue;
				if (try_mode(hdmi_cea_mode(e->svd[i] & 0x7F), ok, out, "EDID CEA VIC"))
					return 0;
			}
		for (int i = 0; i < e->n_std; i++)
			if (try_mode(hdmi_std_mode(e->std[i].width, e->std[i].height, e->std[i].refresh), ok,
						 out, "EDID standard timing"))
				return 0;
		/* established timings at 60 Hz: 640x480, 800x600, 1024x768 */
		if ((e->established[1] & 0x08) && try_mode(hdmi_std_mode(1024, 768, 60), ok, out, "EDID established"))
			return 0;
		if ((e->established[0] & 0x01) && try_mode(hdmi_std_mode(800, 600, 60), ok, out, "EDID established"))
			return 0;
		if ((e->established[0] & 0x20) && try_mode(hdmi_std_mode(640, 480, 60), ok, out, "EDID established"))
			return 0;
	}

	for (unsigned i = 0; i < sizeof(fallback_vics); i++)
		if (try_mode(hdmi_cea_mode(fallback_vics[i]), ok, out, "fallback"))
			return 0;
	return -1;
}

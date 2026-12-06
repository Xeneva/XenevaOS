/**
* @file edid.h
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

#ifndef __HDMI_EDID_H__
#define __HDMI_EDID_H__

#include <stdint.h>

/*
 * Drivers/hdmi/edid -- what the display says about itself, and what we do
 * about it.
 *
 *   edid.cpp      EDID 1.3/1.4 base block + CEA-861 extension parser
 *   modes.cpp     CEA-861 / VESA DMT timing tables, mode selection
 *   displays.cpp  per-display profiles: panels whose EDID asks for the
 *                 wrong thing (small scaler-driven LCDs that claim 1080p)
 *   ddc_*.cpp     reading the EDID over DDC, one file per board (the DDC
 *                 lines go to different I2C controllers on each)
 *
 * Nothing here touches the display hardware; the board driver decides
 * which pixel clocks it can make (hdmi_mode_check) and programs the mode.
 */

#define EDID_BLOCK_SIZE  128
#define EDID_MAX_BLOCKS  2		/* base + one extension (no E-DDC segments) */
#define EDID_MAX_DTD     8
#define EDID_MAX_SVD     32
#define EDID_MAX_STD     8

/* AVI InfoFrame picture aspect codes */
#define HDMI_ASPECT_NONE 0
#define HDMI_ASPECT_4_3  1
#define HDMI_ASPECT_16_9 2

/* one video timing, counted the way a modeline is: active, then the sync
 * start / sync end / total positions on the same line or frame */
struct hdmi_video_mode {
	char name[24];
	uint32_t pixclk;		/* Hz */
	uint16_t hactive, hsync_start, hsync_end, htotal;
	uint16_t vactive, vsync_start, vsync_end, vtotal;
	uint8_t hsync_pos;		/* 1: positive (active high) hsync */
	uint8_t vsync_pos;
	uint8_t interlaced;
	uint8_t vic;			/* CEA-861 video id code, 0 for a non-CEA mode */
	uint8_t picture_aspect;	/* HDMI_ASPECT_* for the AVI InfoFrame */
};

struct edid_std_timing {
	uint16_t width, height;
	uint8_t refresh;
};

struct edid_info {
	bool valid;					/* header and base block checksum good */
	char pnp[4];				/* manufacturer PNP id, e.g. "DEL" */
	uint16_t product;
	uint32_t serial;
	uint8_t week;
	uint16_t year;
	uint8_t version, revision;
	bool digital;
	uint8_t width_cm, height_cm;
	char name[14];				/* monitor name descriptor (0xFC), "" if none */
	uint8_t blocks;				/* blocks with a good checksum */

	uint8_t established[3];		/* established timing bitmaps (bytes 35..37) */
	int n_std;
	edid_std_timing std[EDID_MAX_STD];

	/* detailed timings: the base block's first, so dtd[0] is the
	 * preferred mode; then the CEA extension's */
	int n_dtd;
	hdmi_video_mode dtd[EDID_MAX_DTD];

	/* CEA-861 extension */
	bool has_cea;
	bool hdmi;					/* HDMI vendor block present: sink takes HDMI, not just DVI */
	bool basic_audio;
	bool ycbcr444, ycbcr422;
	int n_svd;
	uint8_t svd[EDID_MAX_SVD];	/* VIC, bit 7 set for a native mode */
};

/* edid.cpp */
int edid_parse(const uint8_t* raw, int len, edid_info* e);
void edid_print(const edid_info* e);
void edid_dump(const uint8_t* raw, int len);

/* modes.cpp */
typedef bool (*hdmi_mode_check)(const hdmi_video_mode* m);
struct hdmi_display_profile;

const hdmi_video_mode* hdmi_cea_mode(uint8_t vic);
const hdmi_video_mode* hdmi_std_mode(uint16_t width, uint16_t height, uint8_t refresh);
uint8_t hdmi_mode_vic(const hdmi_video_mode* m);
uint32_t hdmi_mode_refresh(const hdmi_video_mode* m);
void hdmi_mode_print(const char* tag, const hdmi_video_mode* m);

/**
 * hdmi_select_mode -- pick the mode to drive: the display profile's list
 * first, then the EDID (preferred detailed timing, other detailed timings,
 * CEA short descriptors native first, standard and established timings),
 * then 1080p60 / 720p60 / 640x480. The first one ok() accepts wins.
 * @param e -- parsed EDID, NULL when none could be read
 * @param p -- display profile, NULL for none
 * @return 0 and *out filled, -1 when nothing passes ok()
 */
int hdmi_select_mode(const edid_info* e, const hdmi_display_profile* p, hdmi_mode_check ok,
					 hdmi_video_mode* out);

#endif

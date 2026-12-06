/**
* @file edid.cpp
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
 * EDID parser: the 128 byte base block (VESA E-EDID 1.3/1.4) and one
 * CEA-861 extension block.
 *
 * Base block layout used here:
 *   0..7    header 00 FF FF FF FF FF FF 00
 *   8..9    manufacturer, three 5 bit letters ('A' = 1), big endian
 *   10..11  product code, 12..15 serial, both little endian
 *   16, 17  week, year - 1990;  18, 19  EDID version, revision
 *   20      video input (bit 7: digital); 21, 22  size in cm
 *   35..37  established timings;  38..53  eight standard timings
 *   54..125 four 18 byte descriptors (detailed timing or display text)
 *   126     extension count;  127  checksum (all 128 bytes sum to 0)
 *
 * CEA-861 extension (tag 0x02): byte 2 is where its detailed timings start,
 * byte 3 has the YCbCr / audio flags, and bytes 4.. up to that offset are
 * data blocks (header: tag in bits 7:5, length in 4:0). Tag 2 is the video
 * block (short VIC descriptors), tag 3 vendor specific: with IEEE OUI
 * 00-0C-03 it is the HDMI block that tells an HDMI sink from a DVI one.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include "../hdmi_log.h"
#include "edid.h"

static bool edid_block_ok(const uint8_t* b) {
	uint8_t sum = 0;
	for (int i = 0; i < EDID_BLOCK_SIZE; i++)
		sum = (uint8_t)(sum + b[i]);
	return sum == 0;
}

static void edid_clear(edid_info* e) {
	uint8_t* p = (uint8_t*)e;
	for (unsigned i = 0; i < sizeof(*e); i++)
		p[i] = 0;
}

/*
 * edid_dtd -- an 18 byte detailed timing descriptor into a mode
 * @return false when the descriptor is display text, not a timing
 */
static bool edid_dtd(const uint8_t* d, hdmi_video_mode* m) {
	uint32_t clk10k = d[0] | ((uint32_t)d[1] << 8);
	if (!clk10k)
		return false;

	uint32_t hactive = d[2] | ((uint32_t)(d[4] >> 4) << 8);
	uint32_t hblank = d[3] | ((uint32_t)(d[4] & 0xF) << 8);
	uint32_t vactive = d[5] | ((uint32_t)(d[7] >> 4) << 8);
	uint32_t vblank = d[6] | ((uint32_t)(d[7] & 0xF) << 8);
	uint32_t hso = d[8] | ((uint32_t)((d[11] >> 6) & 3) << 8);
	uint32_t hsw = d[9] | ((uint32_t)((d[11] >> 4) & 3) << 8);
	uint32_t vso = (d[10] >> 4) | ((uint32_t)((d[11] >> 2) & 3) << 4);
	uint32_t vsw = (d[10] & 0xF) | ((uint32_t)(d[11] & 3) << 4);
	uint8_t flags = d[17];

	m->pixclk = clk10k * 10000;
	m->hactive = (uint16_t)hactive;
	m->hsync_start = (uint16_t)(hactive + hso);
	m->hsync_end = (uint16_t)(hactive + hso + hsw);
	m->htotal = (uint16_t)(hactive + hblank);
	m->vactive = (uint16_t)vactive;
	m->vsync_start = (uint16_t)(vactive + vso);
	m->vsync_end = (uint16_t)(vactive + vso + vsw);
	m->vtotal = (uint16_t)(vactive + vblank);
	m->interlaced = (flags & 0x80) ? 1 : 0;
	/* bits 4:3 = 11: digital separate sync, bit 2 vsync / bit 1 hsync
	 * polarity (1 = positive); anything else (analog composite) is
	 * treated as negative syncs */
	if (((flags >> 3) & 3) == 3) {
		m->vsync_pos = (flags & 0x04) ? 1 : 0;
		m->hsync_pos = (flags & 0x02) ? 1 : 0;
	} else {
		m->vsync_pos = 0;
		m->hsync_pos = 0;
	}
	m->vic = 0;
	m->picture_aspect = HDMI_ASPECT_NONE;
	return m->hactive && m->vactive && m->htotal > m->hactive && m->vtotal > m->vactive;
}

static void edid_text(const uint8_t* d, char* out, int max) {
	int n = 0;
	for (int i = 5; i < 18 && n < max - 1; i++) {
		if (d[i] == 0x0A)
			break;
		out[n++] = (d[i] >= 0x20 && d[i] < 0x7F) ? (char)d[i] : '?';
	}
	while (n > 0 && out[n - 1] == ' ')
		n--;
	out[n] = 0;
}

static void edid_add_dtd(edid_info* e, const uint8_t* d) {
	if (e->n_dtd >= EDID_MAX_DTD)
		return;
	hdmi_video_mode* m = &e->dtd[e->n_dtd];
	if (!edid_dtd(d, m))
		return;
	m->vic = hdmi_mode_vic(m);
	const hdmi_video_mode* cea = m->vic ? hdmi_cea_mode(m->vic) : 0;
	if (cea)
		m->picture_aspect = cea->picture_aspect;
	/* name: WxH@Hz */
	uint32_t hz = hdmi_mode_refresh(m);
	char* s = m->name;
	uint32_t vals[3] = {m->hactive, m->vactive, hz};
	const char seps[3] = {'x', '@', 0};
	int pos = 0;
	for (int k = 0; k < 3; k++) {
		char tmp[8];
		int t = 0;
		uint32_t v = vals[k];
		do {
			tmp[t++] = (char)('0' + v % 10);
			v /= 10;
		} while (v && t < 7);
		while (t && pos < (int)sizeof(m->name) - 2)
			s[pos++] = tmp[--t];
		if (seps[k])
			s[pos++] = seps[k];
	}
	if (m->interlaced && pos < (int)sizeof(m->name) - 1)
		s[pos++] = 'i';
	s[pos] = 0;
	e->n_dtd++;
}

static void edid_parse_base(const uint8_t* b, edid_info* e) {
	uint16_t mfg = (uint16_t)((b[8] << 8) | b[9]);
	e->pnp[0] = (char)('A' - 1 + ((mfg >> 10) & 0x1F));
	e->pnp[1] = (char)('A' - 1 + ((mfg >> 5) & 0x1F));
	e->pnp[2] = (char)('A' - 1 + (mfg & 0x1F));
	e->pnp[3] = 0;
	e->product = (uint16_t)(b[10] | (b[11] << 8));
	e->serial = b[12] | ((uint32_t)b[13] << 8) | ((uint32_t)b[14] << 16) | ((uint32_t)b[15] << 24);
	e->week = b[16];
	e->year = (uint16_t)(1990 + b[17]);
	e->version = b[18];
	e->revision = b[19];
	e->digital = (b[20] & 0x80) != 0;
	e->width_cm = b[21];
	e->height_cm = b[22];
	e->established[0] = b[35];
	e->established[1] = b[36];
	e->established[2] = b[37];

	/* standard timings: (width / 8) - 31, then aspect in bits 7:6 and
	 * refresh - 60 in 5:0; 01 01 marks an unused slot */
	for (int i = 0; i < 8; i++) {
		uint8_t x = b[38 + i * 2], a = b[39 + i * 2];
		if ((x == 0x01 && a == 0x01) || x == 0 || e->n_std >= EDID_MAX_STD)
			continue;
		uint16_t w = (uint16_t)((x + 31) * 8);
		uint16_t h;
		switch (a >> 6) {
		case 0:	/* 16:10 from EDID 1.3 on, 1:1 before */
			h = (e->version > 1 || e->revision >= 3) ? (uint16_t)(w * 10 / 16) : w;
			break;
		case 1:
			h = (uint16_t)(w * 3 / 4);
			break;
		case 2:
			h = (uint16_t)(w * 4 / 5);
			break;
		default:
			h = (uint16_t)(w * 9 / 16);
			break;
		}
		e->std[e->n_std].width = w;
		e->std[e->n_std].height = h;
		e->std[e->n_std].refresh = (uint8_t)((a & 0x3F) + 60);
		e->n_std++;
	}

	for (int i = 0; i < 4; i++) {
		const uint8_t* d = b + 54 + i * 18;
		if (d[0] || d[1]) {
			edid_add_dtd(e, d);
			continue;
		}
		if (d[3] == 0xFC)
			edid_text(d, e->name, sizeof(e->name));
	}
}

static void edid_parse_cea(const uint8_t* b, edid_info* e) {
	e->has_cea = true;
	uint8_t dtd_off = b[2];
	if (b[1] >= 2) {
		e->ycbcr444 = (b[3] & 0x20) != 0;
		e->ycbcr422 = (b[3] & 0x10) != 0;
		e->basic_audio = (b[3] & 0x40) != 0;
	}

	/* data block collection (revision 3 and later) */
	if (b[1] >= 3 && dtd_off >= 4 && dtd_off <= 127) {
		int i = 4;
		while (i < dtd_off) {
			uint8_t tag = b[i] >> 5;
			uint8_t len = b[i] & 0x1F;
			const uint8_t* p = b + i + 1;
			if (i + 1 + len > dtd_off)
				break;
			if (tag == 2) {
				for (int k = 0; k < len && e->n_svd < EDID_MAX_SVD; k++) {
					uint8_t v = p[k];
					/* 129..192: VIC 1..64 marked native; 1..127: plain
					 * VIC; 0, 128 and 193.. (VICs above 127) are skipped,
					 * none of them is in our tables */
					if (v >= 129 && v <= 192)
						e->svd[e->n_svd++] = (uint8_t)((v & 0x7F) | 0x80);
					else if (v >= 1 && v <= 127)
						e->svd[e->n_svd++] = v;
				}
			} else if (tag == 3 && len >= 3) {
				if (p[0] == 0x03 && p[1] == 0x0C && p[2] == 0x00)
					e->hdmi = true;
			}
			i += 1 + len;
		}
	}

	if (dtd_off >= 4) {
		for (int off = dtd_off; off + 18 <= 127; off += 18) {
			const uint8_t* d = b + off;
			if (!d[0] && !d[1])
				break;
			edid_add_dtd(e, d);
		}
	}
}

/**
 * @brief edid_parse -- decode a raw EDID (base block, optionally one
 * extension)
 * @return 0 when the base block is valid
 */
int edid_parse(const uint8_t* raw, int len, edid_info* e) {
	static const uint8_t header[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
	edid_clear(e);
	if (!raw || len < EDID_BLOCK_SIZE)
		return -1;
	for (int i = 0; i < 8; i++)
		if (raw[i] != header[i])
			return -1;
	if (!edid_block_ok(raw))
		return -1;

	e->valid = true;
	e->blocks = 1;
	edid_parse_base(raw, e);

	int ext = raw[126];
	for (int blk = 1; blk <= ext && blk < EDID_MAX_BLOCKS; blk++) {
		const uint8_t* b = raw + blk * EDID_BLOCK_SIZE;
		if ((blk + 1) * EDID_BLOCK_SIZE > len || !edid_block_ok(b))
			break;
		e->blocks++;
		if (b[0] == 0x02)
			edid_parse_cea(b, e);
	}
	return 0;
}

/**
 * @brief edid_print -- one summary for the boot log
 */
void edid_print(const edid_info* e) {
	if (!e || !e->valid) {
		UARTDebugOut("[edid]: no valid EDID \r\n");
		return;
	}
	HDMI_DBG("[edid]: %s product %x serial %x, made %d week %d, EDID %d.%d \r\n", e->pnp,
				 e->product, e->serial, e->year, e->week, e->version, e->revision);
	HDMI_DBG("[edid]: name \"%s\", %s, %dx%d cm, %d block(s) \r\n", e->name,
				 e->digital ? "digital" : "analog", e->width_cm, e->height_cm, e->blocks);
	HDMI_DBG("[edid]: established %x %x %x, %d standard, %d detailed timing(s) \r\n",
				 e->established[0], e->established[1], e->established[2], e->n_std, e->n_dtd);
	for (int i = 0; i < e->n_dtd; i++)
		hdmi_mode_print(i == 0 ? "[edid]: preferred" : "[edid]: detailed ", &e->dtd[i]);
	for (int i = 0; i < e->n_std; i++)
		HDMI_DBG("[edid]: standard %dx%d@%d \r\n", e->std[i].width, e->std[i].height,
					 e->std[i].refresh);
	if (e->has_cea) {
		HDMI_DBG("[edid]: CEA-861: %s sink, audio %d, YCbCr 4:4:4 %d 4:2:2 %d, %d VIC(s) \r\n",
					 e->hdmi ? "HDMI" : "DVI", e->basic_audio, e->ycbcr444, e->ycbcr422, e->n_svd);
		for (int i = 0; i < e->n_svd; i++)
			HDMI_DBG("[edid]:   VIC %d%s \r\n", e->svd[i] & 0x7F, (e->svd[i] & 0x80) ? " (native)" : "");
	}
}

/**
 * @brief edid_dump -- raw bytes, 16 per line, so a display can be added to
 * displays.cpp from a boot log
 */
void edid_dump(const uint8_t* raw, int len) {
	static const char hex[] = "0123456789ABCDEF";
	for (int off = 0; off < len; off += 16) {
		char line[16 * 3 + 1];
		int n = 0;
		for (int i = 0; i < 16 && off + i < len; i++) {
			line[n++] = hex[raw[off + i] >> 4];
			line[n++] = hex[raw[off + i] & 0xF];
			line[n++] = ' ';
		}
		line[n] = 0;
		HDMI_DBG("[edid]: %x: %s \r\n", off, line);
	}
}
